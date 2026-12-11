// SPDX-License-Identifier: GPL-3.0-or-later
package status

import (
	"context"
	"fmt"
	"net/http"
	"time"

	"github.com/scarletnx/wimsy-core/internal/store"
)

// Transition is emitted whenever a monitored endpoint changes between UP and DOWN.
type Transition struct {
	Target store.StatusTarget
	NowOK  bool
	Code   int
	ErrMsg string
}

// Monitor periodically checks all ScarletNX and infrastructure endpoints stored in SQLite.
type Monitor struct {
	store   *store.Store
	http    *http.Client
	onAlert func(Transition)
}

func New(st *store.Store, onAlert func(Transition)) *Monitor {
	return &Monitor{
		store:   st,
		http:    &http.Client{Timeout: 10 * time.Second},
		onAlert: onAlert,
	}
}

// CheckAll probes every configured status target and records results in SQLite.
func (m *Monitor) CheckAll(ctx context.Context) ([]store.StatusTarget, error) {
	targets, err := m.store.ListStatusTargets(ctx)
	if err != nil {
		return nil, err
	}
	for i := range targets {
		t := &targets[i]
		hadPrior := !t.CheckedAt.IsZero()
		prevOK := t.LastOK

		ok, code, latencyMs, errMsg := m.probe(ctx, t.URL, t.ExpectedStatus)
		_ = m.store.UpdateStatusResult(ctx, t.Name, ok, code, latencyMs, errMsg)
		t.LastOK = ok
		t.LastCode = code
		t.LastLatencyMs = latencyMs
		t.LastError = errMsg
		t.CheckedAt = time.Now().UTC()

		if hadPrior && prevOK != ok && m.onAlert != nil {
			m.onAlert(Transition{
				Target: *t,
				NowOK:  ok,
				Code:   code,
				ErrMsg: errMsg,
			})
		}
	}
	return targets, nil
}

func (m *Monitor) probe(ctx context.Context, rawURL string, expected int) (ok bool, code int, latencyMs int64, errMsg string) {
	start := time.Now()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, rawURL, nil)
	if err != nil {
		return false, 0, 0, err.Error()
	}
	req.Header.Set("User-Agent", "wimsy-status/2.0")
	resp, err := m.http.Do(req)
	latencyMs = time.Since(start).Milliseconds()
	if err != nil {
		return false, 0, latencyMs, err.Error()
	}
	defer resp.Body.Close()
	code = resp.StatusCode
	if expected <= 0 {
		expected = 200
	}
	if code == expected || (expected == 200 && code >= 200 && code < 400) {
		return true, code, latencyMs, ""
	}
	return false, code, latencyMs, fmt.Sprintf("HTTP %d (want %d)", code, expected)
}
