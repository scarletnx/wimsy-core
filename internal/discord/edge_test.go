// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"strings"
	"testing"

	"github.com/scarletnx/wimsy-core/internal/store"
)

// The edge binding keeps one card of the edge build in its channel, edited as edge moves, posted again when deleted
// by hand; the nightly binding is untouched by it.
func TestSyncEdgeCard(t *testing.T) {
	ctx := context.Background()
	b, st, fake := testBot(t, "scarletnx/xspe")
	repo, _ := st.ResolveRepo(ctx, "scarletnx/xspe")
	if !store.IsValidBindKind(store.BindEdge) {
		t.Fatal("edge is no binding kind")
	}
	fake.set("/repos/scarletnx/xspe/releases", xspeReleases)
	fake.set("/repos/scarletnx/xspe/commits/edge", `{"sha":"013b1eca9dbf0000"}`)
	fake.set("/repos/scarletnx/xspe/compare/aaaaaaa...dd7a751", `{"total_commits":0}`)
	fake.set("/repos/scarletnx/xspe/compare/dd7a751...013b1eca9dbf0000", `{"total_commits":1,"commits":[{"commit":{"message":"fix the blitter"}}]}`)
	d := newFakeCardDiscord()

	b.syncEdge(ctx, d, "edgechan", *repo)
	if d.ids() != "m001" {
		t.Fatalf("first round: channel %s", d.ids())
	}
	e := d.posted["m001"]
	if e.Title != edgeTitle || e.URL != "https://g/edge" || !strings.Contains(e.Description, "made from [`013b1ec`]") ||
		!strings.Contains(e.Description, "**1 change** since the nightly") || !strings.Contains(e.Description, "**Downloads**\nLinux") {
		t.Fatalf("edge card: %+v", e)
	}

	b.syncEdge(ctx, d, "edgechan", *repo)
	if d.edits != 0 || d.ids() != "m001" {
		t.Fatalf("unchanged round: %d edits, channel %s", d.edits, d.ids())
	}

	// edge moves to a new commit: edited where it is.
	fake.set("/repos/scarletnx/xspe/commits/edge", `{"sha":"4e2e0b351baa0000"}`)
	fake.set("/repos/scarletnx/xspe/compare/dd7a751...4e2e0b351baa0000", `{"total_commits":2,"commits":[{"commit":{"message":"a"}},{"commit":{"message":"b"}}]}`)
	b.syncEdge(ctx, d, "edgechan", *repo)
	if d.edits != 1 || d.ids() != "m001" || !strings.Contains(d.posted["m001"].Description, "`4e2e0b3`") {
		t.Fatalf("edge moved: %d edits, channel %s", d.edits, d.ids())
	}

	// Deleted by hand: posted again.
	d.gone["m001"] = true
	fake.set("/repos/scarletnx/xspe/commits/edge", `{"sha":"013b1eca9dbf0000"}`)
	b.syncEdge(ctx, d, "edgechan", *repo)
	if c, _ := st.GetCard(ctx, "edgechan", repo.Key, store.BindEdge, edgeCard); c == nil || c.MessageID != "m002" {
		t.Fatalf("card deleted by hand not posted again: %+v", c)
	}
	if n, _ := st.ListCards(ctx, "edgechan", repo.Key, store.BindNightly); len(n) != 0 {
		t.Fatalf("the edge binding drew nightly cards: %+v", n)
	}
}

// The rolling release keeps the last file of a system whose build failed: the card says which are older than edge's
// commit, with that commit and the file's day.
func TestSyncEdgeCardMarksOldFiles(t *testing.T) {
	ctx := context.Background()
	b, st, fake := testBot(t, "scarletnx/xspe")
	repo, _ := st.ResolveRepo(ctx, "scarletnx/xspe")
	fake.set("/repos/scarletnx/xspe/releases", `[{"tag_name":"edge","name":"edge","html_url":"https://g/edge","prerelease":true,
  "published_at":"2026-12-30T10:00:00Z","assets":[
    {"name":"xspe-013b1ec-linux-x86_64.tar.gz","browser_download_url":"https://g/new","updated_at":"2026-12-30T10:00:00Z"},
    {"name":"xspe-dd7a751-linux-armhf.tar.gz","browser_download_url":"https://g/old","updated_at":"2026-12-28T03:00:00Z"}]}]`)
	fake.set("/repos/scarletnx/xspe/commits/edge", `{"sha":"013b1eca9dbf0000"}`)
	d := newFakeCardDiscord()
	b.syncEdge(ctx, d, "edgechan", *repo)
	desc := ""
	if e := d.posted["m001"]; e != nil {
		desc = e.Description
	}
	if !strings.Contains(desc, "[armhf](https://g/old) (old: `dd7a751`, 2026-12-28)") {
		t.Fatalf("the older file is not marked: %q", desc)
	}
	if strings.Count(desc, "(old:") != 1 || !strings.Contains(desc, "(https://g/new)") {
		t.Fatalf("the current file is marked, or missing: %q", desc)
	}
}
