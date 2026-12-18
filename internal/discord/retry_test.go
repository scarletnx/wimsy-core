// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"errors"
	"testing"
	"time"
)

// A start that fails twice (as Open does before DNS is up) is tried until it opens.
func TestRetryStartUntilOpen(t *testing.T) {
	calls := 0
	start := func(context.Context) error {
		calls++
		if calls < 3 {
			return errors.New("dial tcp: lookup gateway.discord.gg: no route to host")
		}
		return nil
	}
	done := make(chan struct{})
	go func() {
		retryStart(context.Background(), start, time.Millisecond, 4*time.Millisecond)
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(5 * time.Second):
		t.Fatalf("retryStart did not return after the gateway opened (calls %d)", calls)
	}
	if calls != 3 {
		t.Fatalf("calls = %d, want 3 (two failures, then the open)", calls)
	}
}

// An ended context (the node demoted) stops the tries, even while every start fails.
func TestRetryStartStopsWithContext(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	calls := 0
	start := func(c context.Context) error {
		calls++
		if calls == 2 {
			cancel()
		}
		if err := c.Err(); err != nil {
			return err
		}
		return errors.New("gateway down")
	}
	done := make(chan struct{})
	go func() {
		retryStart(ctx, start, time.Millisecond, time.Millisecond)
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(5 * time.Second):
		t.Fatalf("retryStart kept trying after its context ended (calls %d)", calls)
	}
	if calls != 2 {
		t.Fatalf("calls = %d, want 2 (it stops at the try that sees the context end)", calls)
	}
}

// Start opens nothing once its context has ended, so a retry that wakes after a demotion
// does not reopen the gateway Stop closed.
func TestStartRefusesEndedContext(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	b := &Bot{}
	if err := b.Start(ctx); !errors.Is(err, context.Canceled) {
		t.Fatalf("Start with an ended context = %v, want context.Canceled", err)
	}
	if b.session != nil {
		t.Fatalf("Start with an ended context opened a session")
	}
}
