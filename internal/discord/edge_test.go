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
