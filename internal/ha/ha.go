// SPDX-License-Identifier: GPL-3.0-or-later
package ha

import (
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"sync"
	"time"

	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// State describes the current HA leadership state of this node.
type State struct {
	NodeName       string    `json:"node_name"`
	Role           string    `json:"role"`   // standalone, primary, standby
	Active         bool      `json:"active"` // true if this node is running active bot/sync/irc loops
	PrimaryHealthy bool      `json:"primary_healthy"`
	LastSyncAt     time.Time `json:"last_sync_at,omitempty"`
	LastChangeAt   time.Time `json:"last_change_at"`
}

// Coordinator manages Active-Standby failover (devola primary <-> zero standby).
type Coordinator struct {
	cfg   *config.Config
	store *store.Store
	http  *http.Client

	mu             sync.RWMutex
	active         bool
	primaryHealthy bool
	lastSyncAt     time.Time
	lastChangeAt   time.Time
	failCount      int
	okCount        int

	onStateChange func(active bool)
}

func New(cfg *config.Config, st *store.Store, onStateChange func(active bool)) *Coordinator {
	initialActive := cfg.HARole != "standby"
	return &Coordinator{
		cfg:            cfg,
		store:          st,
		http:           &http.Client{Timeout: 5 * time.Second},
		active:         initialActive,
		primaryHealthy: cfg.HARole != "standby",
		lastChangeAt:   time.Now().UTC(),
		onStateChange:  onStateChange,
	}
}

func (c *Coordinator) State() State {
	c.mu.RLock()
	defer c.mu.RUnlock()
	return State{
		NodeName:       c.cfg.NodeName,
		Role:           c.cfg.HARole,
		Active:         c.active,
		PrimaryHealthy: c.primaryHealthy,
		LastSyncAt:     c.lastSyncAt,
		LastChangeAt:   c.lastChangeAt,
	}
}

func (c *Coordinator) IsActive() bool {
	c.mu.RLock()
	defer c.mu.RUnlock()
	return c.active
}

// SignPayload computes an HMAC-SHA256 hex digest using the shared HA secret.
func SignPayload(secret string, payload []byte) string {
	mac := hmac.New(sha256.New, []byte(secret))
	mac.Write(payload)
	return hex.EncodeToString(mac.Sum(nil))
}

// VerifySignature validates an HMAC-SHA256 hex signature in constant time.
func VerifySignature(secret string, payload []byte, sigHex string) bool {
	want := SignPayload(secret, payload)
	return hmac.Equal([]byte(want), []byte(sigHex))
}

// StepStandby performs one health/replication poll against primary (exported for tests).
func (c *Coordinator) StepStandby(ctx context.Context) {
	if c.cfg.HARole != "standby" {
		return
	}

	healthy := c.probePrimary(ctx)
	var changedTo *bool

	c.mu.Lock()
	if healthy {
		c.failCount = 0
		c.okCount++
		c.primaryHealthy = true
		if c.active && c.okCount >= c.cfg.HARecoverConfirm {
			c.active = false
			c.lastChangeAt = time.Now().UTC()
			v := false
			changedTo = &v
			log.Printf("ha[%s]: primary recovered (%d checks) -> demoting to STANDBY", c.cfg.NodeName, c.okCount)
		}
	} else {
		c.okCount = 0
		c.failCount++
		c.primaryHealthy = false
		if !c.active && c.failCount >= c.cfg.HAFailThreshold {
			c.active = true
			c.lastChangeAt = time.Now().UTC()
			v := true
			changedTo = &v
			log.Printf("ha[%s]: primary unreachable (%d failures) -> promoting to ACTIVE", c.cfg.NodeName, c.failCount)
		}
	}
	c.mu.Unlock()

	if healthy {
		if err := c.pullSnapshot(ctx); err != nil {
			log.Printf("ha[%s]: snapshot pull failed: %v", c.cfg.NodeName, err)
		}
	}
	if changedTo != nil && c.onStateChange != nil {
		c.onStateChange(*changedTo)
	}
}

// Run starts the standby polling loop until ctx is cancelled.
func (c *Coordinator) Run(ctx context.Context) {
	if c.cfg.HARole != "standby" {
		return
	}
	ticker := time.NewTicker(c.cfg.HAPollInterval)
	defer ticker.Stop()
	c.StepStandby(ctx)
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			c.StepStandby(ctx)
		}
	}
}

func (c *Coordinator) probePrimary(ctx context.Context) bool {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, c.cfg.HAPrimaryURL+"/healthz", nil)
	if err != nil {
		return false
	}
	resp, err := c.http.Do(req)
	if err != nil {
		return false
	}
	defer resp.Body.Close()
	return resp.StatusCode == http.StatusOK
}

func (c *Coordinator) pullSnapshot(ctx context.Context) error {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, c.cfg.HAPrimaryURL+"/internal/ha/snapshot", nil)
	if err != nil {
		return err
	}
	ts := fmt.Sprintf("%d", time.Now().Unix())
	req.Header.Set("X-Wimsy-HA-Timestamp", ts)
	req.Header.Set("X-Wimsy-HA-Auth", SignPayload(c.cfg.HASharedSecret, []byte("snapshot:"+ts)))

	resp, err := c.http.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("status %d", resp.StatusCode)
	}
	body, err := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
	if err != nil {
		return err
	}
	sig := resp.Header.Get("X-Wimsy-HA-Sig")
	if !VerifySignature(c.cfg.HASharedSecret, body, sig) {
		return fmt.Errorf("invalid snapshot HMAC signature")
	}
	var snap store.Snapshot
	if err := json.Unmarshal(body, &snap); err != nil {
		return err
	}
	if err := c.store.ImportSnapshot(ctx, &snap); err != nil {
		return err
	}
	c.mu.Lock()
	c.lastSyncAt = time.Now().UTC()
	c.mu.Unlock()
	return nil
}
