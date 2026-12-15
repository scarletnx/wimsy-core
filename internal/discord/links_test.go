// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// fakeGitHub answers GET paths with the JSON set for them, 404 otherwise.
type fakeGitHub struct {
	mu    sync.Mutex
	paths map[string]string
	asked []string
}

func (f *fakeGitHub) set(path, body string) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.paths[path] = body
}

func (f *fakeGitHub) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.asked = append(f.asked, r.URL.RequestURI())
	body, ok := f.paths[r.URL.Path]
	if !ok {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_, _ = w.Write([]byte(body))
}

func testBot(t *testing.T, defaultRepo string) (*Bot, *store.Store, *fakeGitHub) {
	t.Helper()
	st, err := store.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { st.Close() })
	fake := &fakeGitHub{paths: map[string]string{}}
	srv := httptest.NewServer(fake)
	t.Cleanup(srv.Close)
	gh := github.New("")
	gh.BaseURL = srv.URL
	ctx := context.Background()
	for _, r := range []string{"xspe", "amberlith"} {
		if err := st.UpsertRepo(ctx, "scarletnx", r, "", "main"); err != nil {
			t.Fatal(err)
		}
	}
	return New(&config.Config{DefaultRepo: defaultRepo}, st, gh, nil, nil, nil), st, fake
}

const (
	prOpen   = `{"number":5,"title":"Fix [x]","state":"open","html_url":"https://github.com/scarletnx/xspe/pull/5","pull_request":{},"labels":[{"name":"bug","color":"d73a4a"}]}`
	prMerged = `{"number":5,"title":"Fix [x]","state":"closed","html_url":"https://github.com/scarletnx/xspe/pull/5","pull_request":{"merged_at":"2026-12-15T10:00:00Z"},"labels":[{"name":"bug","color":"d73a4a"}]}`
	issue7   = `{"number":7,"title":"Crash","state":"closed","state_reason":"not_planned","html_url":"https://github.com/scarletnx/amberlith/issues/7"}`
)

func TestLinkEmbedStatesAndNames(t *testing.T) {
	ctx := context.Background()
	b, _, fake := testBot(t, "scarletnx/xspe")
	fake.set("/repos/scarletnx/xspe/issues/5", prMerged)
	fake.set("/repos/scarletnx/amberlith/issues/7", issue7)

	one := b.LinkEmbed(ctx, "see #5")
	want := "**PR [#5](https://github.com/scarletnx/xspe/pull/5)**: Fix \\[x\\]  (merged)\n🟥 `bug`"
	if one == nil || one.Description != want || one.Color != colorMerged {
		t.Fatalf("one merged PR: got %+v, want description %q in merged's colour", one, want)
	}

	two := b.LinkEmbed(ctx, "#5 and amberlith#7, and C#9 is talk")
	if two == nil || two.Color != colorGrey || !strings.Contains(two.Description, "**Issue [amberlith#7](https://github.com/scarletnx/amberlith/issues/7)**: Crash  (not planned)") {
		t.Fatalf("two items: got %+v", two)
	}
	if strings.Count(two.Description, "\n**") != 1 {
		t.Fatalf("want two lines of items, got %q", two.Description)
	}
	if b.LinkEmbed(ctx, "nothing here, and #99 GitHub has not") != nil {
		t.Fatal("a reply for an item GitHub does not have")
	}
}

type fakeLinkEditor struct {
	edits []string
	gone  bool
}

func (f *fakeLinkEditor) EditEmbed(_, messageID string, e *discordgo.MessageEmbed) error {
	if f.gone {
		return unknownMessage()
	}
	f.edits = append(f.edits, messageID+": "+e.Description)
	return nil
}

func TestRefreshLinksEditsChangedReplies(t *testing.T) {
	ctx := context.Background()
	b, st, fake := testBot(t, "scarletnx/xspe")
	fake.set("/repos/scarletnx/xspe/issues/5", prOpen)
	now := time.Now()

	items := b.linkedItems(ctx, ParseIssueRefs("#5", linkMost), now)
	if len(items) != 1 {
		t.Fatalf("want #5, got %d items", len(items))
	}
	if err := st.AddLinkReply(ctx, store.LinkReply{ChannelID: "c", MessageID: "m1", Refs: []string{items[0].key()}, EmbedHash: embedHash(linkEmbed(items)), CreatedAt: now}); err != nil {
		t.Fatal(err)
	}
	if err := st.AddLinkReply(ctx, store.LinkReply{ChannelID: "c", MessageID: "old", Refs: []string{items[0].key()}, EmbedHash: "x", CreatedAt: now.Add(-8 * 24 * time.Hour)}); err != nil {
		t.Fatal(err)
	}

	// Unchanged: nothing edited; the week-old reply forgotten unedited.
	d := &fakeLinkEditor{}
	b.refreshLinks(ctx, d, now)
	if len(d.edits) != 0 {
		t.Fatalf("unchanged reply edited: %v", d.edits)
	}
	if kept, _ := st.ListLinkReplies(ctx); len(kept) != 1 || kept[0].MessageID != "m1" {
		t.Fatalf("want only m1 kept, got %+v", kept)
	}

	// #5 merges: once the cache's 10 minutes pass, the reply is edited, once.
	fake.set("/repos/scarletnx/xspe/issues/5", prMerged)
	b.refreshLinks(ctx, d, now.Add(5*time.Minute))
	if len(d.edits) != 0 {
		t.Fatalf("edited from a fresh cache entry: %v", d.edits)
	}
	b.refreshLinks(ctx, d, now.Add(11*time.Minute))
	b.refreshLinks(ctx, d, now.Add(12*time.Minute))
	if len(d.edits) != 1 || !strings.HasSuffix(d.edits[0], "(merged)\n🟥 `bug`") {
		t.Fatalf("want one edit to merged, got %v", d.edits)
	}

	// Deleted on Discord: forgotten.
	fake.set("/repos/scarletnx/xspe/issues/5", prOpen)
	d.gone = true
	b.refreshLinks(ctx, d, now.Add(30*time.Hour))
	if kept, _ := st.ListLinkReplies(ctx); len(kept) != 0 {
		t.Fatalf("reply deleted on Discord still kept: %+v", kept)
	}
}

func TestColorSquare(t *testing.T) {
	for color, want := range map[string]string{
		"d73a4a": "🟥", "0e8a16": "🟩", "1d76db": "🟦", "fbca04": "🟨", "5319e7": "🟪",
		"ffffff": "⬜", "000000": "⬛", "5d3a1a": "🟫", "nothex": "",
	} {
		if got := colorSquare(color); got != want {
			t.Errorf("colorSquare(%s) = %q, want %q", color, got, want)
		}
	}
}
