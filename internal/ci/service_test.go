// SPDX-License-Identifier: GPL-3.0-or-later
package ci

import (
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

type fakePoster struct {
	posted []Card
	edited []Card
}

func (f *fakePoster) PostCICard(_ context.Context, _ string, card Card) (string, error) {
	f.posted = append(f.posted, card)
	return "card-msg-1", nil
}

func (f *fakePoster) EditCICard(_ context.Context, _, _ string, card Card) error {
	f.edited = append(f.edited, card)
	return nil
}

func newTestCI(t *testing.T, ghURL string) (*Service, *store.Store, *fakePoster) {
	t.Helper()
	st, err := store.Open(":memory:")
	if err != nil {
		t.Fatalf("open store: %v", err)
	}
	t.Cleanup(func() { _ = st.Close() })

	cfg := &config.Config{
		OwnerID:               "464275051307335700",
		FluxerOwnerID:         "999000111222333444",
		CIDefaultBackend:      "github",
		CIDefaultArtifactHost: "github",
		CIDefaultWorkflowFile: "dispatch-build.yml",
		CIDefaultRepo:         "scarletnx/xspe",
		CIWebhookSecret:       "super-secret",
	}
	gh := github.New("gh-tok")
	gh.BaseURL = ghURL
	svc := New(cfg, st, gh)
	svc.SeedDefaults(context.Background())
	poster := &fakePoster{}
	svc.SetCardPoster(poster)
	return svc, st, poster
}

func TestPerPersonACLAndFluxerOwnerIdentity(t *testing.T) {
	var dispatchedPath string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		dispatchedPath = r.URL.Path
		w.WriteHeader(http.StatusNoContent)
	}))
	defer srv.Close()

	svc, st, _ := newTestCI(t, srv.URL)
	ctx := context.Background()

	// Stranger denied on Discord
	out := svc.HandleCommand(ctx, CommandArgs{
		Subcommand: "run",
		ActorID:    "111111111111111111",
		Platform:   "discord",
		ChannelID:  "1560798248484999310",
	})
	if !strings.Contains(out, "not authorized") {
		t.Fatalf("expected stranger denied, got: %s", out)
	}

	// Stranger cannot run allow
	out = svc.HandleCommand(ctx, CommandArgs{
		Subcommand: "allow",
		ActorID:    "111111111111111111",
		Platform:   "discord",
		UserID:     "111111111111111111",
	})
	if !strings.Contains(out, "Only the owner") {
		t.Fatalf("expected owner-only refusal, got: %s", out)
	}

	// Owner via Fluxer (linked via FluxerOwnerID) CAN grant per-person access
	out = svc.HandleCommand(ctx, CommandArgs{
		Subcommand: "allow",
		ActorID:    "999000111222333444",
		Platform:   "fluxer",
		UserID:     "222222222222222222",
		Note:       "trusted dev",
	})
	if !strings.Contains(out, "Granted per-person CI access") {
		t.Fatalf("expected Fluxer owner allow to succeed, got: %s", out)
	}

	// Link that dev's Fluxer account and verify they can run from Fluxer too
	if err := st.LinkAccount(ctx, "333333333333333333", "222222222222222222"); err != nil {
		t.Fatalf("LinkAccount: %v", err)
	}
	out = svc.HandleCommand(ctx, CommandArgs{
		Subcommand: "run",
		ActorID:    "333333333333333333",
		Platform:   "fluxer",
		ChannelID:  "1560798248484999310",
	})
	if !strings.Contains(out, "Dispatched CI job `#1` for `scarletnx/xspe`") {
		t.Fatalf("expected default scarletnx/xspe dispatch, got: %s", out)
	}
	if dispatchedPath != "/repos/scarletnx/xspe/dispatches" {
		t.Fatalf("expected GitHub repository_dispatch to scarletnx/xspe, got %q", dispatchedPath)
	}

	// Owner revokes per-person access
	out = svc.HandleCommand(ctx, CommandArgs{
		Subcommand: "revoke",
		ActorID:    "464275051307335700",
		Platform:   "discord",
		UserID:     "222222222222222222",
	})
	if !strings.Contains(out, "Revoked") {
		t.Fatalf("expected revoke success, got: %s", out)
	}
	ok, _ := svc.IsAuthorized(ctx, "333333333333333333", "fluxer")
	if ok {
		t.Fatal("expected revoked user to be denied on Fluxer too")
	}
}

func TestWebhookHMACDedupAndWorkflowRunCardUpdate(t *testing.T) {
	dispatches := 0
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch {
		case r.Method == http.MethodPost && r.URL.Path == "/repos/scarletnx/xspe/dispatches":
			dispatches++
			w.WriteHeader(http.StatusNoContent)
		case r.Method == http.MethodGet && strings.HasPrefix(r.URL.Path, "/repos/scarletnx/xspe/releases"):
			_ = json.NewEncoder(w).Encode([]github.Release{{
				TagName: "v0.1.0-ci",
				HTMLURL: "https://github.com/scarletnx/xspe/releases/tag/v0.1.0-ci",
			}})
		default:
			w.WriteHeader(http.StatusOK)
		}
	}))
	defer srv.Close()

	svc, st, poster := newTestCI(t, srv.URL)
	ctx := context.Background()

	if err := st.AddBinding(ctx, "1560833104715710554", store.BindCIBuilds, "scarletnx/xspe", ""); err != nil {
		t.Fatalf("AddBinding: %v", err)
	}
	if err := st.UpsertCIPipeline(ctx, store.CIPipeline{
		Name:         "xspe-pr",
		SourceForge:  "github",
		SourceRepo:   "scarletnx/xspe",
		EventKind:    "pull_request",
		Backend:      "github",
		TargetRepo:   "scarletnx/xspe",
		ArtifactHost: "github",
		Enabled:      true,
	}); err != nil {
		t.Fatalf("UpsertCIPipeline: %v", err)
	}

	prBody := []byte(`{
		"action":"opened",
		"number":77,
		"repository":{"full_name":"scarletnx/xspe"},
		"pull_request":{
			"number":77,
			"title":"a64: improve tile emission",
			"html_url":"https://github.com/scarletnx/xspe/pull/77",
			"head":{"sha":"0123456789abcdef0123456789abcdef01234567","ref":"dravee/a64/tiles"}
		}
	}`)

	// Verify HMAC helper
	mac := hmac.New(sha256.New, []byte("super-secret"))
	mac.Write(prBody)
	sig := "sha256=" + hex.EncodeToString(mac.Sum(nil))
	if !VerifyWebhookSignature("super-secret", prBody, sig) {
		t.Fatal("expected valid HMAC signature")
	}
	if VerifyWebhookSignature("super-secret", prBody, "sha256=deadbeef") {
		t.Fatal("expected invalid HMAC signature rejected")
	}

	// First delivery dispatches + posts card
	res1, err := svc.HandleWebhook(ctx, "github", "pull_request", prBody)
	if err != nil {
		t.Fatalf("HandleWebhook 1: %v", err)
	}
	if len(res1.Dispatched) != 1 || dispatches != 1 || len(poster.posted) != 1 {
		t.Fatalf("expected 1 dispatch and 1 card, got dispatched=%d api=%d posted=%d", len(res1.Dispatched), dispatches, len(poster.posted))
	}

	// Duplicate delivery is deduplicated by idempotency_key
	if _, err := svc.HandleWebhook(ctx, "github", "pull_request", prBody); err != nil {
		t.Fatalf("HandleWebhook 2: %v", err)
	}
	if dispatches != 1 {
		t.Fatalf("expected duplicate webhook deduplicated, got dispatches=%d", dispatches)
	}

	// workflow_run completed updates state, attaches GitHub Release URL, and edits live card
	runBody := []byte(`{
		"repository":{"full_name":"scarletnx/xspe"},
		"workflow_run":{
			"id":555,
			"head_sha":"0123456789abcdef0123456789abcdef01234567",
			"status":"completed",
			"conclusion":"success",
			"html_url":"https://github.com/scarletnx/xspe/actions/runs/555"
		}
	}`)
	res3, err := svc.HandleWebhook(ctx, "github", "workflow_run", runBody)
	if err != nil || res3.Updated == nil {
		t.Fatalf("workflow_run update failed: res=%+v err=%v", res3, err)
	}
	if res3.Updated.State != "success" || res3.Updated.ReleaseURL == "" || len(poster.edited) != 1 {
		t.Fatalf("expected success + release url + card edit, got %+v edited=%d", res3.Updated, len(poster.edited))
	}
}

func TestParseTextCommandAndLANBackend(t *testing.T) {
	args, ok := ParseTextCommand([]string{"ci", "run", "scarletnx/amberlith", "main", "manual", "linux-x64", "lan"})
	if !ok || args.Subcommand != "run" || args.Repo != "scarletnx/amberlith" || args.Backend != "lan" {
		t.Fatalf("unexpected parsed args: %+v", args)
	}

	svc, _, _ := newTestCI(t, "http://127.0.0.1:1")
	args.ActorID = "464275051307335700"
	args.Platform = "fluxer"
	out := svc.HandleCommand(context.Background(), args)
	if !strings.Contains(out, "lan://scarletnx/amberlith/manual@main") {
		t.Fatalf("expected LAN dispatch url, got: %s", out)
	}
}
