// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"sort"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// fakeGitHubAPI is GitHub as the cards ask it over HTTP: one repository's pull requests, each answer with its ETag, and
// 304 to a request that holds it. counted are the requests that GitHub's limit counts: a 304 is free.
type fakeGitHubAPI struct {
	items         map[int]*github.Issue
	counted, free int
	left          int       // the requests the limit still has, when refuseUntil is set
	refuseUntil   time.Time // until when it refuses once they are used up
	refused       int
}

func (f *fakeGitHubAPI) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if !f.refuseUntil.IsZero() && f.left <= 0 {
		f.refused++
		w.Header().Set("X-RateLimit-Remaining", "0")
		w.Header().Set("X-RateLimit-Reset", strconv.FormatInt(f.refuseUntil.Unix(), 10))
		http.Error(w, `{"message":"API rate limit exceeded"}`, http.StatusForbidden)
		return
	}
	body, _ := json.Marshal(f.answer(r))
	tag := fmt.Sprintf(`W/"%x"`, sha256.Sum256(body))
	w.Header().Set("ETag", tag)
	if r.Header.Get("If-None-Match") == tag {
		f.free++
		w.WriteHeader(http.StatusNotModified)
		return
	}
	f.counted++
	f.left--
	_, _ = w.Write(body)
}

func (f *fakeGitHubAPI) answer(r *http.Request) any {
	q := r.URL.Query()
	parts := strings.Split(strings.TrimPrefix(r.URL.Path, "/repos/o/r/"), "/")
	number := 0
	if len(parts) > 1 {
		number, _ = strconv.Atoi(parts[1])
	}
	switch {
	case parts[0] == "issues" && len(parts) == 1: // a listing: by state, updated since, the newest first
		since, _ := time.Parse(time.RFC3339, q.Get("since"))
		list := []github.Issue{}
		for _, it := range f.items {
			if (q.Get("state") == "all" || it.State == q.Get("state")) && !it.UpdatedAt.Before(since) {
				list = append(list, *it)
			}
		}
		sort.Slice(list, func(i, j int) bool {
			if !list[i].UpdatedAt.Equal(list[j].UpdatedAt) {
				return list[i].UpdatedAt.After(list[j].UpdatedAt)
			}
			return list[i].Number > list[j].Number
		})
		per, _ := strconv.Atoi(q.Get("per_page"))
		page, _ := strconv.Atoi(q.Get("page"))
		from := min((page-1)*per, len(list))
		return list[from:min(from+per, len(list))]
	case parts[0] == "issues" && len(parts) == 2:
		return f.items[number]
	case parts[0] == "pulls" && len(parts) == 2:
		it := f.items[number]
		return github.Pull{Number: number, Title: it.Title, State: it.State, Commits: 1, Comments: it.Comments}
	case parts[0] == "compare":
		return github.Comparison{}
	default: // commits, comments, reviews
		return []int{}
	}
}

// The requests that GitHub counts of each round, with as many pull requests as a busy day has: 350 open, 505 closed in
// the last 24 hours, whose cards stay that long.
func TestCardRequests(t *testing.T) {
	const open, shut = 350, 505
	now := t0
	f := &fakeGitHubAPI{items: map[int]*github.Issue{}}
	for n := 1; n <= open+shut; n++ {
		f.items[n] = &github.Issue{Number: n, Title: fmt.Sprintf("PR %d", n), State: "open", PullRequest: &github.IssuePR{}, UpdatedAt: now.Add(-time.Hour)}
	}
	srv := httptest.NewServer(f)
	defer srv.Close()
	gh := github.New("")
	gh.BaseURL = srv.URL
	st, repo := cardsStore(t)
	repo.Owner, repo.Name = "o", "r"
	d := newFakeCardDiscord()
	dr := githubDrawer{gh: gh, now: func() time.Time { return now }}
	round := func(what string, most int) {
		t.Helper()
		f.counted, f.free = 0, 0
		syncCards(context.Background(), st, gh, dr, d, "c", repo, store.BindPRs, now)
		t.Logf("%s: %d requests counted, %d free", what, f.counted, f.free)
		if f.counted > most {
			t.Errorf("%s: %d requests counted, %d at most", what, f.counted, most)
		}
		now = now.Add(5 * time.Minute)
	}
	round("the first round, a card for each", (open+shut)*4+10)
	closed := now
	for n := 1; n <= shut; n++ {
		it := f.items[n]
		it.State, it.UpdatedAt, it.ClosedAt = "closed", closed, &closed
	}
	round("505 closed", shut*3+15)
	round("nothing changed", 0)
	f.items[600].UpdatedAt = now
	round("one open changed", 4+4)
	f.items[7].UpdatedAt = now
	round("one closed changed", 3+6)
	if len(d.posted) != open+shut {
		t.Errorf("%d cards, %d are due: the closed keep theirs a day", len(d.posted), open+shut)
	}
	now = closed.Add(cardKeep)
	round("a day after they closed", 10)
	if len(d.posted) != open {
		t.Errorf("%d cards a day after %d closed, %d are due", len(d.posted), shut, open)
	}
	round("the next round", 0)
}

// GitHub's limit used up in the middle of a round: the round ends there, nothing more is sent until the time GitHub
// names, and the round after it draws the rest, each card once.
func TestCardsWaitForTheLimit(t *testing.T) {
	const open = 20
	f := &fakeGitHubAPI{items: map[int]*github.Issue{}}
	for n := 1; n <= open; n++ {
		f.items[n] = &github.Issue{Number: n, Title: fmt.Sprintf("PR %d", n), State: "open", PullRequest: &github.IssuePR{}, UpdatedAt: t0}
	}
	srv := httptest.NewServer(f)
	defer srv.Close()
	gh := github.New("")
	gh.BaseURL = srv.URL
	st, repo := cardsStore(t)
	repo.Owner, repo.Name = "o", "r"
	d := newFakeCardDiscord()
	dr := githubDrawer{gh: gh, now: time.Now}
	round := func() {
		syncCards(context.Background(), st, gh, dr, d, "c", repo, store.BindPRs, t0)
	}
	f.left, f.refuseUntil = 20, time.Now().Add(2*time.Second)
	round()
	first := len(d.posted)
	if first == 0 || first == open || f.refused != 1 {
		t.Fatalf("the limit in the middle: %d of %d cards, %d requests refused; want some, and 1", first, open, f.refused)
	}
	round()
	if f.refused != 1 || len(d.posted) != first {
		t.Fatalf("before the time GitHub named: %d requests refused, %d cards; want none sent", f.refused-1, len(d.posted)-first)
	}
	time.Sleep(time.Until(f.refuseUntil) + 1100*time.Millisecond)
	f.refuseUntil = time.Time{}
	round()
	if len(d.posted) != open || d.next != open {
		t.Fatalf("after it: %d cards, posted %d times; want %d, each once", len(d.posted), d.next, open)
	}
}
