// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"fmt"
	"net/http"
	"testing"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

type fakeCardGitHub struct {
	open     []github.Issue
	complete bool
	listErr  error
	byNumber map[int]github.Issue
	asked    []int
}

func (f *fakeCardGitHub) ListAllIssues(_ context.Context, _, _, _ string, _ int) ([]github.Issue, bool, error) {
	return f.open, f.complete, f.listErr
}

func (f *fakeCardGitHub) GetIssue(_ context.Context, _, _ string, number int) (*github.Issue, error) {
	f.asked = append(f.asked, number)
	it, ok := f.byNumber[number]
	if !ok {
		return nil, fmt.Errorf("github: status 404")
	}
	return &it, nil
}

type fakeCardDiscord struct {
	next    int
	posted  map[string]*discordgo.MessageEmbed // message id -> embed
	edits   int
	removed []string
	gone    map[string]bool // deleted by hand: edit and remove answer Unknown Message
}

func newFakeCardDiscord() *fakeCardDiscord {
	return &fakeCardDiscord{posted: map[string]*discordgo.MessageEmbed{}, gone: map[string]bool{}}
}

func unknownMessage() error {
	return &discordgo.RESTError{
		Response: &http.Response{StatusCode: http.StatusNotFound},
		Message:  &discordgo.APIErrorMessage{Code: discordgo.ErrCodeUnknownMessage, Message: "Unknown Message"},
	}
}

func (f *fakeCardDiscord) Post(_ string, e *discordgo.MessageEmbed) (string, error) {
	f.next++
	id := fmt.Sprintf("m%d", f.next)
	f.posted[id] = e
	return id, nil
}

func (f *fakeCardDiscord) Edit(_, id string, e *discordgo.MessageEmbed) error {
	if f.gone[id] {
		return unknownMessage()
	}
	f.edits++
	f.posted[id] = e
	return nil
}

func (f *fakeCardDiscord) Remove(_, id string) error {
	if f.gone[id] {
		return unknownMessage()
	}
	f.removed = append(f.removed, id)
	delete(f.posted, id)
	return nil
}

func pr(number int, state string) github.Issue {
	return github.Issue{Number: number, Title: fmt.Sprintf("PR %d", number), State: state, PullRequest: &github.IssuePR{}}
}

func cardsStore(t *testing.T) (*store.Store, store.Repo) {
	t.Helper()
	st, err := store.Open(":memory:")
	if err != nil {
		t.Fatalf("open store: %v", err)
	}
	t.Cleanup(func() { st.Close() })
	ctx := context.Background()
	if err := st.UpsertRepo(ctx, "scarletnx", "xspe", "xspe", "main"); err != nil {
		t.Fatalf("upsert repo: %v", err)
	}
	r, err := st.ResolveRepo(ctx, "xspe")
	if err != nil || r == nil {
		t.Fatalf("resolve repo: %+v %v", r, err)
	}
	return st, *r
}

func cardOf(t *testing.T, st *store.Store, repo store.Repo, number int) *store.TrackedCard {
	t.Helper()
	c, err := st.GetCard(context.Background(), "chan", repo.Key, store.BindPRs, number)
	if err != nil {
		t.Fatalf("get card %d: %v", number, err)
	}
	return c
}

// A pull request that merged has its card say so in merged's colour, and the card deleted a day after it closed.
func TestSyncCardsClosedPRIsMarkedThenDeleted(t *testing.T) {
	ctx := context.Background()
	st, repo := cardsStore(t)
	gh := &fakeCardGitHub{open: []github.Issue{pr(1, "open"), pr(2, "open"), {Number: 3, State: "open", Title: "an issue"}}, complete: true}
	d := newFakeCardDiscord()
	now := time.Date(2026, 12, 15, 12, 0, 0, 0, time.UTC)

	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now)
	if len(d.posted) != 2 {
		t.Fatalf("first round: want 2 PR cards (the issue left out), got %d", len(d.posted))
	}

	// #2 merges an hour before the next round.
	mergedAt := now.Add(-time.Hour)
	merged := pr(2, "closed")
	merged.ClosedAt = &mergedAt
	merged.PullRequest.MergedAt = &mergedAt
	gh.open = []github.Issue{pr(1, "open")}
	gh.byNumber = map[int]github.Issue{2: merged}

	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now)
	c2 := cardOf(t, st, repo, 2)
	if c2 == nil {
		t.Fatal("merged PR's card forgotten before its day passed")
	}
	e := d.posted[c2.MessageID]
	if e == nil || e.Color != colorMerged || e.Footer == nil || e.Footer.Text != "Author:  · State: merged" {
		t.Fatalf("merged PR's card not drawn as merged: %+v", e)
	}

	// A day after it closed, the card goes.
	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now.Add(cardKeep))
	if c := cardOf(t, st, repo, 2); c != nil {
		t.Fatalf("merged PR's card kept past its day: %+v", c)
	}
	if len(d.removed) != 1 || d.removed[0] != c2.MessageID {
		t.Fatalf("want card %s deleted on Discord, got %v", c2.MessageID, d.removed)
	}
	if cardOf(t, st, repo, 1) == nil {
		t.Fatal("open PR's card lost")
	}
}

// A listing that fails, or that was cut short, never takes the cards it did not see as closed.
func TestSyncCardsIncompleteListingKeepsCards(t *testing.T) {
	ctx := context.Background()
	st, repo := cardsStore(t)
	gh := &fakeCardGitHub{open: []github.Issue{pr(1, "open"), pr(2, "open")}, complete: true}
	d := newFakeCardDiscord()
	now := time.Now()
	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now)

	gh.open, gh.complete = []github.Issue{pr(1, "open")}, false
	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now.Add(48*time.Hour))
	gh.open, gh.listErr = nil, fmt.Errorf("github: status 502")
	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now.Add(48*time.Hour))

	if len(gh.asked) != 0 || len(d.removed) != 0 || cardOf(t, st, repo, 2) == nil {
		t.Fatalf("an incomplete listing touched an unseen card: asked=%v removed=%v", gh.asked, d.removed)
	}
}

// A card deleted by hand on Discord is posted again; a card whose item GitHub does not answer for is left as it is.
func TestSyncCardsRepostsCardDeletedByHand(t *testing.T) {
	ctx := context.Background()
	st, repo := cardsStore(t)
	gh := &fakeCardGitHub{open: []github.Issue{pr(1, "open"), pr(5, "open")}, complete: true}
	d := newFakeCardDiscord()
	now := time.Now()
	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now)
	old := cardOf(t, st, repo, 1).MessageID
	d.gone[old] = true

	draft := pr(1, "open")
	draft.Draft = true
	gh.open = []github.Issue{draft} // #5 is no longer listed, and GitHub answers nothing for it
	syncCards(ctx, st, gh, d, "chan", repo, store.BindPRs, now)

	c := cardOf(t, st, repo, 1)
	if c == nil || c.MessageID == old {
		t.Fatalf("card deleted by hand not posted again: %+v", c)
	}
	if e := d.posted[c.MessageID]; e.Color != colorDraft {
		t.Fatalf("draft PR's card colour %#x, want %#x", e.Color, colorDraft)
	}
	if cardOf(t, st, repo, 5) == nil || len(d.removed) != 0 {
		t.Fatalf("card of an item GitHub did not answer for was dropped (removed=%v)", d.removed)
	}
}
