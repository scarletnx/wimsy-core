// SPDX-License-Identifier: GPL-3.0-or-later
package web_test

import (
	"bytes"
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/scarletnx/wimsy-core/internal/ci"
	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/ha"
	"github.com/scarletnx/wimsy-core/internal/store"
	"github.com/scarletnx/wimsy-core/internal/web"
)

func TestWebStatusMCPAndHAFailover(t *testing.T) {
	ctx := context.Background()

	// Primary node (devola)
	primStore, err := store.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	defer primStore.Close()
	_ = primStore.UpsertRepo(ctx, "scarletnx", "xspe", "xspe", "main")
	_ = primStore.UpsertStatusTarget(ctx, "ScarletNX", "https://scarletnx.github.io", 200)
	_ = primStore.UpdateStatusResult(ctx, "ScarletNX", true, 200, 15, "")
	repID, _ := primStore.CreateReport(ctx, store.Report{
		GameTag: "g-1", Title: "Boot OK", Outcome: "ok", Summary: "60fps",
	})

	primCfg := &config.Config{
		NodeName:       "devola",
		HARole:         "primary",
		HASharedSecret: "test-secret-123",
		MCPToken:       "mcp-secret",
	}
	primCoord := ha.New(primCfg, primStore, nil)
	primSrv := web.New(primCfg, primStore, primCoord)
	ts := httptest.NewServer(primSrv.Handler())
	defer ts.Close()

	// 1. Check /status HTML
	resp, err := http.Get(ts.URL + "/status")
	if err != nil || resp.StatusCode != 200 {
		t.Fatalf("GET /status: err=%v status=%v", err, resp)
	}
	resp.Body.Close()

	// 2. Check /mcp requires auth when MCPToken set
	mcpReq := `{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"get_report","arguments":{"id":1}}}`
	resp, _ = http.Post(ts.URL+"/mcp", "application/json", strings.NewReader(mcpReq))
	if resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("expected 401 without token, got %d", resp.StatusCode)
	}
	resp.Body.Close()

	req, _ := http.NewRequest(http.MethodPost, ts.URL+"/mcp", bytes.NewBufferString(mcpReq))
	req.Header.Set("Authorization", "Bearer mcp-secret")
	resp, err = http.DefaultClient.Do(req)
	if err != nil || resp.StatusCode != 200 {
		t.Fatalf("POST /mcp authed: err=%v status=%v", err, resp)
	}
	var rpcOut map[string]any
	_ = json.NewDecoder(resp.Body).Decode(&rpcOut)
	resp.Body.Close()
	if rpcOut["error"] != nil || repID != 1 {
		t.Fatalf("unexpected MCP result: %+v", rpcOut)
	}

	// 3. Standby node (zero) pulls snapshot from primary, then fails over when primary goes down
	standbyStore, err := store.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	defer standbyStore.Close()

	standbyCfg := &config.Config{
		NodeName:         "zero",
		HARole:           "standby",
		HAPrimaryURL:     ts.URL,
		HASharedSecret:   "test-secret-123",
		HAFailThreshold:  2,
		HARecoverConfirm: 2,
	}
	promoted := false
	standbyCoord := ha.New(standbyCfg, standbyStore, func(active bool) {
		promoted = active
	})

	// Primary healthy -> stays standby and replicates config snapshot
	standbyCoord.StepStandby(ctx)
	if standbyCoord.IsActive() {
		t.Fatal("standby should remain inactive while primary is healthy")
	}
	if r, _ := standbyStore.ResolveRepo(ctx, "xspe"); r == nil {
		t.Fatal("standby failed to replicate tracked repo from primary")
	}

	// Stop primary -> after 2 failed polls standby promotes to ACTIVE
	ts.Close()
	standbyCoord.StepStandby(ctx)
	if standbyCoord.IsActive() {
		t.Fatal("should not promote on first failure")
	}
	standbyCoord.StepStandby(ctx)
	if !standbyCoord.IsActive() || !promoted {
		t.Fatal("expected standby to promote to ACTIVE after 2 consecutive primary failures")
	}
}

func TestCIWebhookHMACAndMCPDispatch(t *testing.T) {
	ctx := context.Background()
	st, err := store.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	defer st.Close()

	dispatched := 0
	ghSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method == http.MethodPost && strings.HasSuffix(r.URL.Path, "/dispatches") {
			dispatched++
			w.WriteHeader(http.StatusNoContent)
			return
		}
		w.WriteHeader(http.StatusOK)
	}))
	defer ghSrv.Close()

	cfg := &config.Config{
		NodeName:              "devola",
		HARole:                "standalone",
		OwnerID:               "464275051307335700",
		CIWebhookSecret:       "wh-secret",
		CIDefaultBackend:      "github",
		CIDefaultArtifactHost: "github",
		CIDefaultWorkflowFile: "dispatch-build.yml",
		CIDefaultRepo:         "scarletnx/xspe",
	}
	gh := github.New("tok")
	gh.BaseURL = ghSrv.URL
	ciSvc := ci.New(cfg, st, gh)
	_ = st.UpsertCIPipeline(ctx, store.CIPipeline{
		Name: "xspe-pr", SourceForge: "github", SourceRepo: "scarletnx/xspe",
		EventKind: "pull_request", Backend: "github", TargetRepo: "scarletnx/xspe", Enabled: true,
	})

	coord := ha.New(cfg, st, nil)
	srv := web.New(cfg, st, coord)
	srv.SetCI(ciSvc)
	ts := httptest.NewServer(srv.Handler())
	defer ts.Close()

	payload := []byte(`{"action":"opened","number":9,"repository":{"full_name":"scarletnx/xspe"},"pull_request":{"number":9,"title":"ci test","head":{"sha":"1234567890abcdef","ref":"feat"}}}`)

	// Bad HMAC rejected with 401
	req, _ := http.NewRequest(http.MethodPost, ts.URL+"/webhooks/ci", bytes.NewReader(payload))
	req.Header.Set("X-GitHub-Event", "pull_request")
	req.Header.Set("X-Hub-Signature-256", "sha256=bad")
	resp, err := http.DefaultClient.Do(req)
	if err != nil || resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("expected 401 on bad HMAC, got status=%v err=%v", resp, err)
	}
	resp.Body.Close()

	// Valid HMAC dispatches
	mac := hmac.New(sha256.New, []byte("wh-secret"))
	mac.Write(payload)
	req, _ = http.NewRequest(http.MethodPost, ts.URL+"/webhooks/ci", bytes.NewReader(payload))
	req.Header.Set("X-GitHub-Event", "pull_request")
	req.Header.Set("X-Hub-Signature-256", "sha256="+hex.EncodeToString(mac.Sum(nil)))
	resp, err = http.DefaultClient.Do(req)
	if err != nil || resp.StatusCode != http.StatusOK {
		t.Fatalf("expected 200 on valid HMAC, got status=%v err=%v", resp, err)
	}
	resp.Body.Close()
	if dispatched != 1 {
		t.Fatalf("expected 1 webhook dispatch, got %d", dispatched)
	}

	// MCP ci_dispatch with no WIMSY_MCP_TOKEN set: refused, nothing dispatched
	mcpBody := `{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"ci_dispatch","arguments":{"ref":"main","channel_id":"1560798248484999310"}}}`
	if msg := mcpError(t, ts.URL, "", mcpBody); !strings.Contains(msg, "WIMSY_MCP_TOKEN is not set") {
		t.Fatalf("ci_dispatch with no token configured: want a refusal naming WIMSY_MCP_TOKEN, got %q", msg)
	}
	if dispatched != 1 {
		t.Fatalf("ci_dispatch refused but dispatched anyway: %d dispatches", dispatched)
	}
	// A read-only tool still answers with no token configured
	if msg := mcpError(t, ts.URL, "", `{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"ci_jobs","arguments":{}}}`); msg != "" {
		t.Fatalf("ci_jobs with no token configured: %q", msg)
	}

	// With the token set: refused without it, dispatched with it
	cfg.MCPToken = "mcp-secret"
	resp, err = http.Post(ts.URL+"/mcp", "application/json", strings.NewReader(mcpBody))
	if err != nil || resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("ci_dispatch without the bearer token: want 401, got status=%v err=%v", resp, err)
	}
	resp.Body.Close()
	if msg := mcpError(t, ts.URL, "mcp-secret", mcpBody); msg != "" {
		t.Fatalf("ci_dispatch with the token: %q", msg)
	}
	if dispatched != 2 {
		t.Fatalf("expected 2 total dispatches after MCP ci_dispatch, got %d", dispatched)
	}

	// With no webhook secret set, a webhook is refused and dispatches nothing
	cfg.CIWebhookSecret = ""
	req, _ = http.NewRequest(http.MethodPost, ts.URL+"/webhooks/ci", bytes.NewReader(payload))
	req.Header.Set("X-GitHub-Event", "pull_request")
	resp, err = http.DefaultClient.Do(req)
	if err != nil || resp.StatusCode != http.StatusForbidden {
		t.Fatalf("unsigned webhook with no secret set: want 403, got status=%v err=%v", resp, err)
	}
	resp.Body.Close()
	if dispatched != 2 {
		t.Fatalf("refused webhook dispatched anyway: %d dispatches", dispatched)
	}
}

// mcpError posts a JSON-RPC call to /mcp (with token as the bearer when not empty) and returns its error message, ""
// when it answered a result.
func mcpError(t *testing.T, base, token, body string) string {
	t.Helper()
	req, _ := http.NewRequest(http.MethodPost, base+"/mcp", strings.NewReader(body))
	req.Header.Set("Content-Type", "application/json")
	if token != "" {
		req.Header.Set("Authorization", "Bearer "+token)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil || resp.StatusCode != http.StatusOK {
		t.Fatalf("POST /mcp: status=%v err=%v", resp, err)
	}
	defer resp.Body.Close()
	var out struct {
		Error *struct {
			Message string `json:"message"`
		} `json:"error"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&out); err != nil {
		t.Fatalf("POST /mcp: decode: %v", err)
	}
	if out.Error == nil {
		return ""
	}
	return out.Error.Message
}
