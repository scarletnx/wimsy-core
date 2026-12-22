// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"fmt"
	"net/http"
	"strings"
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

func (f *fakeCardGitHub) ListAllIssues(_ context.Context, _, _, state string, since time.Time, _ int) ([]github.Issue, bool, error) {
	if state == "closed" {
		var out []github.Issue
		for _, it := range f.byNumber {
			if it.State == "closed" && !it.UpdatedAt.Before(since) {
				out = append(out, it)
			}
		}
		return out, true, nil
	}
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

// fakeCardDiscord is one channel: its messages in order, the oldest first.
type fakeCardDiscord struct {
	next    int
	order   []*discordgo.Message
	posted  map[string]*discordgo.MessageEmbed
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

func (f *fakeCardDiscord) add(m *discordgo.Message) { f.order = append(f.order, m) }

func (f *fakeCardDiscord) Post(_ string, e *discordgo.MessageEmbed) (string, error) {
	f.next++
	id := fmt.Sprintf("m%03d", f.next)
	f.posted[id] = e
	f.add(&discordgo.Message{ID: id, Author: &discordgo.User{ID: "self"}})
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
	for i, m := range f.order {
		if m.ID == id {
			f.order = append(f.order[:i], f.order[i+1:]...)
			break
		}
	}
	return nil
}

func (f *fakeCardDiscord) History(_, before string) ([]*discordgo.Message, error) {
	var out []*discordgo.Message
	for i := len(f.order) - 1; i >= 0; i-- {
		if before == "" || f.order[i].ID < before {
			out = append(out, f.order[i])
		}
		if len(out) == 100 {
			break
		}
	}
	return out, nil
}

func (f *fakeCardDiscord) Self() string { return "self" }

// ids are the channel's message ids, the oldest first.
func (f *fakeCardDiscord) ids() string {
	var s []string
	for _, m := range f.order {
		s = append(s, m.ID)
	}
	return strings.Join(s, " ")
}

// fakeDrawer draws a card from the item alone: its state in its colour; its activity its state and its body (which
// stands for the newest comment).
type fakeDrawer struct{ draws int }

func (f *fakeDrawer) drawCard(_ context.Context, _ store.Repo, _ string, it github.Issue) (*drawnCard, error) {
	f.draws++
	state := itemState(it)
	e := &discordgo.MessageEmbed{Title: it.Title, Description: state + " " + labelChips(it.Labels), Color: stateColor(state)}
	return &drawnCard{embed: e, activity: activityHash(state, it.Body)}, nil
}

var t0 = time.Date(2026, 12, 15, 12, 0, 0, 0, time.UTC)

func pr(number int, state string) github.Issue {
	return github.Issue{Number: number, Title: fmt.Sprintf("PR %d", number), State: state, PullRequest: &github.IssuePR{}, UpdatedAt: t0}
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
	dr := &fakeDrawer{}
	now := t0

	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, now)
	if len(d.posted) != 2 {
		t.Fatalf("first round: want 2 PR cards (the issue left out), got %d", len(d.posted))
	}

	// #2 merges an hour before the next round.
	mergedAt := now.Add(-time.Hour)
	merged := pr(2, "closed")
	merged.ClosedAt = &mergedAt
	merged.UpdatedAt = mergedAt
	merged.PullRequest.MergedAt = &mergedAt
	gh.open = []github.Issue{pr(1, "open")}
	gh.byNumber = map[int]github.Issue{2: merged}

	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, now)
	c2 := cardOf(t, st, repo, 2)
	if c2 == nil {
		t.Fatal("merged PR's card forgotten before its day passed")
	}
	if e := d.posted[c2.MessageID]; e == nil || e.Color != colorMerged {
		t.Fatalf("merged PR's card not drawn as merged: %+v", e)
	}

	// A day after it closed, the card goes.
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, now.Add(cardKeep))
	if c := cardOf(t, st, repo, 2); c != nil {
		t.Fatalf("merged PR's card kept past its day: %+v", c)
	}
	if d.removed[len(d.removed)-1] != c2.MessageID {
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
	dr := &fakeDrawer{}
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0)

	gh.open, gh.complete = []github.Issue{pr(1, "open")}, false
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0.Add(48*time.Hour))
	gh.open, gh.listErr = nil, fmt.Errorf("github: status 502")
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0.Add(48*time.Hour))

	if len(gh.asked) != 0 || len(d.removed) != 0 || cardOf(t, st, repo, 2) == nil {
		t.Fatalf("an incomplete listing touched an unseen card: asked=%v removed=%v", gh.asked, d.removed)
	}
}

// GitHub's item unchanged: no card is drawn again. A change that is no activity (a label) edits the card where it is;
// activity (a comment, a change of state) posts it at the end and deletes the old one.
func TestSyncCardsEditsOrMovesOnChange(t *testing.T) {
	ctx := context.Background()
	st, repo := cardsStore(t)
	gh := &fakeCardGitHub{open: []github.Issue{pr(1, "open"), pr(2, "open")}, complete: true}
	d := newFakeCardDiscord()
	dr := &fakeDrawer{}
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0)
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0.Add(time.Minute))
	if dr.draws != 2 || d.ids() != "m001 m002" {
		t.Fatalf("unchanged items drawn again: %d draws, channel %s", dr.draws, d.ids())
	}

	labeled := pr(1, "open")
	labeled.Labels = []github.Label{{Name: "bug", Color: "d73a4a"}}
	labeled.UpdatedAt = t0.Add(2 * time.Minute)
	gh.open = []github.Issue{labeled, pr(2, "open")}
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0.Add(3*time.Minute))
	if d.edits != 1 || d.ids() != "m001 m002" || !strings.Contains(d.posted["m001"].Description, "bug") {
		t.Fatalf("a label: want #1 edited where it is, got %d edits, channel %s", d.edits, d.ids())
	}

	commented := labeled
	commented.Body = "a new comment"
	commented.UpdatedAt = t0.Add(4 * time.Minute)
	gh.open = []github.Issue{commented, pr(2, "open")}
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0.Add(5*time.Minute))
	if d.ids() != "m002 m003" || cardOf(t, st, repo, 1).MessageID != "m003" {
		t.Fatalf("a comment: want #1 moved to the end, channel %s", d.ids())
	}
}

// A card deleted by hand on Discord is posted again; a card whose item GitHub does not answer for is left as it is.
func TestSyncCardsRepostsCardDeletedByHand(t *testing.T) {
	ctx := context.Background()
	st, repo := cardsStore(t)
	gh := &fakeCardGitHub{open: []github.Issue{pr(1, "open"), pr(5, "open")}, complete: true}
	d := newFakeCardDiscord()
	dr := &fakeDrawer{}
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0)
	old := cardOf(t, st, repo, 1).MessageID
	d.gone[old] = true

	draft := pr(1, "open")
	draft.Draft = true
	draft.UpdatedAt = t0.Add(time.Minute)
	gh.open = []github.Issue{draft} // #5 is no longer listed, and GitHub answers nothing for it
	syncCards(ctx, st, gh, dr, d, "chan", repo, store.BindPRs, t0.Add(time.Minute))

	c := cardOf(t, st, repo, 1)
	if c == nil || c.MessageID == old {
		t.Fatalf("card deleted by hand not posted again: %+v", c)
	}
	if e := d.posted[c.MessageID]; e.Color != colorDraft {
		t.Fatalf("draft PR's card colour %#x, want %#x", e.Color, colorDraft)
	}
	if cardOf(t, st, repo, 5) == nil {
		t.Fatalf("card of an item GitHub did not answer for was dropped (removed=%v)", d.removed)
	}
}

// The first round's cleanup deletes our messages no card keeps and webhooks'; people's and the kept cards stay.
func TestPurgeChannel(t *testing.T) {
	d := newFakeCardDiscord()
	d.add(&discordgo.Message{ID: "a01", Author: &discordgo.User{ID: "person"}})
	d.add(&discordgo.Message{ID: "a02", Author: &discordgo.User{ID: "self"}})
	d.add(&discordgo.Message{ID: "a03", Author: &discordgo.User{ID: "hook"}, WebhookID: "w"})
	d.add(&discordgo.Message{ID: "a04", Author: &discordgo.User{ID: "self"}})
	d.add(&discordgo.Message{ID: "a05", Author: &discordgo.User{ID: "otherbot", Bot: true}})
	purgeChannel(d, "chan", map[string]bool{"a04": true})
	if d.ids() != "a01 a04 a05" {
		t.Fatalf("after the cleanup: %s, want a01 a04 a05", d.ids())
	}
}
