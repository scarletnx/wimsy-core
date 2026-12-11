// SPDX-License-Identifier: GPL-3.0-or-later
package web_test

import (
	"bytes"
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/scarletnx/wimsy-core/internal/config"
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
