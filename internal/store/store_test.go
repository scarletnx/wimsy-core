// SPDX-License-Identifier: GPL-3.0-or-later
package store

import (
	"context"
	"testing"
)

func TestStoreCRUDAndSnapshot(t *testing.T) {
	st, err := Open(":memory:")
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	defer st.Close()
	ctx := context.Background()

	// Repos
	if err := st.UpsertRepo(ctx, "scarletnx", "xspe", "xspe", "main"); err != nil {
		t.Fatalf("upsert repo: %v", err)
	}
	r, err := st.ResolveRepo(ctx, "xspe")
	if err != nil || r == nil || r.Key != "scarletnx/xspe" {
		t.Fatalf("resolve repo: got %+v err=%v", r, err)
	}

	// Channel bindings
	if err := st.AddBinding(ctx, "12345", BindPRs, "scarletnx/xspe", ""); err != nil {
		t.Fatalf("add binding: %v", err)
	}
	if err := st.AddBinding(ctx, "99999", BindIRCBridge, "", "#scarletnx"); err != nil {
		t.Fatalf("add irc binding: %v", err)
	}
	if err := st.AddBinding(ctx, "12345", "invalid_kind", "", ""); err == nil {
		t.Fatal("expected error for invalid binding kind")
	}
	binds, err := st.ListBindings(ctx, BindPRs)
	if err != nil || len(binds) != 1 {
		t.Fatalf("list bindings: got %d err=%v", len(binds), err)
	}

	// Command toggles
	if err := st.SetCommandEnabled(ctx, "sync", false, "dravee"); err != nil {
		t.Fatalf("set command: %v", err)
	}
	if ok, _ := st.IsCommandEnabled(ctx, "sync"); ok {
		t.Fatal("expected sync command disabled")
	}

	// Reports (Tracer)
	id, err := st.CreateReport(ctx, Report{
		GameTag:    "tag-abc",
		Title:      "Vulkan hang on boot",
		BuildInfo:  "xspe main 1234abcd",
		Outcome:    "hang",
		Summary:    "GPU timeout after 5s",
		LogExcerpt: "VK_ERROR_DEVICE_LOST",
	})
	if err != nil || id <= 0 {
		t.Fatalf("create report: id=%d err=%v", id, err)
	}
	found, err := st.SearchReports(ctx, "DEVICE_LOST", 10)
	if err != nil || len(found) != 1 || found[0].ID != id {
		t.Fatalf("search reports: got %+v err=%v", found, err)
	}

	// Status targets
	if err := st.UpsertStatusTarget(ctx, "ScarletNX Web", "https://scarletnx.github.io", 200); err != nil {
		t.Fatalf("upsert status: %v", err)
	}
	if err := st.UpdateStatusResult(ctx, "ScarletNX Web", true, 200, 42, ""); err != nil {
		t.Fatalf("update status: %v", err)
	}

	// CI pipelines, per-person ACL, jobs, and Fluxer <-> Discord account links
	if err := st.UpsertCIPipeline(ctx, CIPipeline{
		Name:         "xspe-pr",
		SourceForge:  "github",
		SourceRepo:   "scarletnx/xspe",
		EventKind:    "pull_request",
		Backend:      "github",
		TargetRepo:   "scarletnx/xspe",
		ArtifactHost: "github",
		Enabled:      true,
	}); err != nil {
		t.Fatalf("upsert ci pipeline: %v", err)
	}
	if err := st.AllowCIUser(ctx, "222222222222222222", "alice", "464275051307335700"); err != nil {
		t.Fatalf("allow ci user: %v", err)
	}
	if err := st.LinkAccount(ctx, "999999999999999999", "464275051307335700"); err != nil {
		t.Fatalf("link account: %v", err)
	}
	if _, created, err := st.CreateCIJob(ctx, CIJob{
		IdempotencyKey: "k1",
		BuildID:        "pull_request",
		SourceRepo:     "scarletnx/xspe",
		Ref:            "deadbeef",
		Backend:        "github",
	}); err != nil || !created {
		t.Fatalf("create ci job 1: created=%v err=%v", created, err)
	}
	if _, created, err := st.CreateCIJob(ctx, CIJob{
		IdempotencyKey: "k1",
		BuildID:        "pull_request",
		SourceRepo:     "scarletnx/xspe",
		Ref:            "deadbeef",
		Backend:        "github",
	}); err != nil || created {
		t.Fatalf("expected idempotent dedup on duplicate key: created=%v err=%v", created, err)
	}

	// HA Snapshot round-trip to a fresh standby store
	snap, err := st.ExportSnapshot(ctx, "devola")
	if err != nil {
		t.Fatalf("export snapshot: %v", err)
	}
	standby, err := Open(":memory:")
	if err != nil {
		t.Fatalf("open standby: %v", err)
	}
	defer standby.Close()
	if err := standby.ImportSnapshot(ctx, snap); err != nil {
		t.Fatalf("import snapshot: %v", err)
	}
	sr, _ := standby.ResolveRepo(ctx, "xspe")
	if sr == nil || sr.Key != "scarletnx/xspe" {
		t.Fatalf("standby missing repo after snapshot import: %+v", sr)
	}
	if ok, _ := standby.IsCommandEnabled(ctx, "sync"); ok {
		t.Fatal("standby did not inherit disabled sync command")
	}
	stTargets, _ := standby.ListStatusTargets(ctx)
	if len(stTargets) != 1 || !stTargets[0].LastOK {
		t.Fatalf("standby missing status targets: %+v", stTargets)
	}
	if ok, _ := standby.IsCIUserAllowed(ctx, "222222222222222222"); !ok {
		t.Fatal("standby did not inherit per-person CI ACL")
	}
	if pipes, _ := standby.ListCIPipelines(ctx); len(pipes) != 1 || pipes[0].Name != "xspe-pr" {
		t.Fatalf("standby missing CI pipelines: %+v", pipes)
	}
	if did, _ := standby.ResolveDiscordIDFromFluxer(ctx, "999999999999999999"); did != "464275051307335700" {
		t.Fatalf("standby missing Fluxer->Discord link: got %q", did)
	}
}
