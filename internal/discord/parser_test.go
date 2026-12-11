// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import "testing"

func TestParseIssueRefs(t *testing.T) {
	refs := ParseIssueRefs("Check #42, xspe#1056, scarletnx/xspe#1060, report #74, Tracer #12, C#9, `#999` and #42 again", 5)
	if len(refs) != 3 {
		t.Fatalf("want 3 refs, got %d: %+v", len(refs), refs)
	}
	if refs[0].RepoQuery != "" || refs[0].Number != 42 {
		t.Fatalf("ref 0 mismatch: %+v", refs[0])
	}
	if refs[1].RepoQuery != "xspe" || refs[1].Number != 1056 {
		t.Fatalf("ref 1 mismatch: %+v", refs[1])
	}
	if refs[2].RepoQuery != "scarletnx/xspe" || refs[2].Number != 1060 {
		t.Fatalf("ref 2 mismatch: %+v", refs[2])
	}
}

func TestParseBangCommand(t *testing.T) {
	cmd, repo, pr := ParseBangCommand("!release xspe #355")
	if cmd != "release" || repo != "xspe" || pr != 355 {
		t.Fatalf("got cmd=%q repo=%q pr=%d", cmd, repo, pr)
	}
	cmd, repo, pr = ParseBangCommand("!nightly")
	if cmd != "nightly" || repo != "" || pr != 0 {
		t.Fatalf("got cmd=%q repo=%q pr=%d", cmd, repo, pr)
	}
	cmd, _, _ = ParseBangCommand("hello world")
	if cmd != "" {
		t.Fatalf("expected empty cmd, got %q", cmd)
	}
}
