// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"strings"
	"testing"

	"github.com/scarletnx/wimsy-core/internal/store"
)

func TestDefaultRepo(t *testing.T) {
	ctx := context.Background()
	st, err := store.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	defer st.Close()

	if r, reason := DefaultRepo(ctx, st, ""); r != nil || !strings.Contains(reason, "no repo is tracked") {
		t.Fatalf("no repo: got %+v %q", r, reason)
	}
	if err := st.UpsertRepo(ctx, "scarletnx", "xspe", "", "main"); err != nil {
		t.Fatal(err)
	}
	if r, _ := DefaultRepo(ctx, st, ""); r == nil || r.Key != "scarletnx/xspe" {
		t.Fatalf("one repo tracked: got %+v", r)
	}
	// A second repo sorting first must not become the default, as the first of the list did.
	if err := st.UpsertRepo(ctx, "scarletnx", "amberlith", "", "main"); err != nil {
		t.Fatal(err)
	}
	r, reason := DefaultRepo(ctx, st, "")
	if r != nil || !strings.Contains(reason, "WIMSY_DEFAULT_REPO is not set") || !strings.Contains(reason, "scarletnx/amberlith, scarletnx/xspe") {
		t.Fatalf("two repos, none configured: got %+v %q", r, reason)
	}
	if r, _ := DefaultRepo(ctx, st, "scarletnx/xspe"); r == nil || r.Key != "scarletnx/xspe" {
		t.Fatalf("configured xspe: got %+v", r)
	}
	if r, reason := DefaultRepo(ctx, st, "scarletnx/scarletnx"); r != nil || !strings.Contains(reason, "WIMSY_DEFAULT_REPO scarletnx/scarletnx is not tracked") {
		t.Fatalf("configured, untracked: got %+v %q", r, reason)
	}

	// The start tracks the configured repo once, and leaves one tracked as it is.
	if err := TrackDefaultRepo(ctx, st, "scarletnx/scarletnx"); err != nil {
		t.Fatal(err)
	}
	if r, _ := DefaultRepo(ctx, st, "scarletnx/scarletnx"); r == nil || r.Alias != "scarletnx" {
		t.Fatalf("tracked at the start: got %+v", r)
	}
	if err := st.UpsertRepo(ctx, "scarletnx", "xspe", "x", "main"); err != nil {
		t.Fatal(err)
	}
	if err := TrackDefaultRepo(ctx, st, "scarletnx/xspe"); err != nil {
		t.Fatal(err)
	}
	if r, _ := st.ResolveRepo(ctx, "scarletnx/xspe"); r == nil || r.Alias != "x" {
		t.Fatalf("a tracked repo's alias changed by the start: %+v", r)
	}
}
