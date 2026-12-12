// SPDX-License-Identifier: GPL-3.0-or-later
package fluxer

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

func TestFluxerRESTAndGateway(t *testing.T) {
	upgrader := websocket.Upgrader{CheckOrigin: func(r *http.Request) bool { return true }}
	var (
		gotAuth     string
		gotSentBody MessagePayload
		gotEditBody MessagePayload
		srvURL      string
	)

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch {
		case r.Method == http.MethodGet && r.URL.Path == "/api/v1/gateway/bot":
			gotAuth = r.Header.Get("Authorization")
			wsURL := "ws" + strings.TrimPrefix(srvURL, "http") + "/gw"
			_ = json.NewEncoder(w).Encode(map[string]string{"url": wsURL})
		case r.Method == http.MethodPost && r.URL.Path == "/api/v1/channels/chan1/messages":
			_ = json.NewDecoder(r.Body).Decode(&gotSentBody)
			_ = json.NewEncoder(w).Encode(Message{ID: "msg99", ChannelID: "chan1", Content: gotSentBody.Content})
		case r.Method == http.MethodPatch && r.URL.Path == "/api/v1/channels/chan1/messages/msg99":
			_ = json.NewDecoder(r.Body).Decode(&gotEditBody)
			_ = json.NewEncoder(w).Encode(Message{ID: "msg99", ChannelID: "chan1", Content: gotEditBody.Content})
		case r.URL.Path == "/gw":
			conn, err := upgrader.Upgrade(w, r, nil)
			if err != nil {
				return
			}
			defer conn.Close()
			// 1. Send Hello
			_ = conn.WriteJSON(map[string]any{"op": 10, "d": map[string]any{"heartbeat_interval": 200}})
			// 2. Expect Identify
			var ident gwFrame
			if err := conn.ReadJSON(&ident); err != nil || ident.Op != 2 {
				return
			}
			// 3. Send READY
			_ = conn.WriteJSON(map[string]any{
				"op": 0,
				"s":  1,
				"t":  "READY",
				"d": map[string]any{
					"session_id": "sess-1",
					"user":       map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
				},
			})
			// 4. Send MESSAGE_CREATE from a user (and one from self that should be ignored)
			_ = conn.WriteJSON(map[string]any{
				"op": 0,
				"s":  2,
				"t":  "MESSAGE_CREATE",
				"d": map[string]any{
					"id":         "m1",
					"channel_id": "chan1",
					"content":    "!wimsy ci status",
					"author":     map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
				},
			})
			_ = conn.WriteJSON(map[string]any{
				"op": 0,
				"s":  3,
				"t":  "MESSAGE_CREATE",
				"d": map[string]any{
					"id":         "m2",
					"channel_id": "chan1",
					"content":    "!wimsy ci status",
					"author":     map[string]any{"id": "flux-owner", "username": "DraVee"},
				},
			})
			// Wait until closed
			for {
				if _, _, err := conn.ReadMessage(); err != nil {
					return
				}
			}
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()
	srvURL = srv.URL

	client := New(srv.URL+"/api/v1", "flux-secret-tok")

	// Test REST Send & Edit
	msg, err := client.SendMessage(context.Background(), "chan1", MessagePayload{
		Content: "hello fluxer",
		Embeds:  []Embed{{Title: "CI #1", Color: 0x2da44e}},
	})
	if err != nil {
		t.Fatalf("SendMessage: %v", err)
	}
	if msg.ID != "msg99" || gotSentBody.Content != "hello fluxer" {
		t.Fatalf("unexpected send result: %+v / %+v", msg, gotSentBody)
	}
	if _, err := client.EditMessage(context.Background(), "chan1", "msg99", MessagePayload{Content: "updated"}); err != nil {
		t.Fatalf("EditMessage: %v", err)
	}
	if gotEditBody.Content != "updated" {
		t.Fatalf("expected updated edit body, got %+v", gotEditBody)
	}

	// Test Gateway event delivery (self ignored, user delivered)
	received := make(chan Message, 4)
	client.OnMessage(func(_ context.Context, m Message) {
		received <- m
	})
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if err := client.Start(ctx); err != nil {
		t.Fatalf("Start: %v", err)
	}
	defer client.Stop()

	select {
	case m := <-received:
		if m.ID != "m2" || m.Author.ID != "flux-owner" || m.Content != "!wimsy ci status" {
			t.Fatalf("unexpected message: %+v", m)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for Fluxer MESSAGE_CREATE")
	}
	if !client.IsConnected() {
		t.Fatal("expected Fluxer client to report connected")
	}
	if gotAuth != "Bot flux-secret-tok" {
		t.Fatalf("expected Bot auth header, got %q", gotAuth)
	}
}

func TestFluxerInvalidSessionResetsAndReidentifies(t *testing.T) {
	upgrader := websocket.Upgrader{CheckOrigin: func(r *http.Request) bool { return true }}
	var (
		mu      sync.Mutex
		srvURL  string
		attempt int
		ops     []int
		paths   []string
	)

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/api/v1/gateway/bot":
			wsURL := "ws" + strings.TrimPrefix(srvURL, "http") + "/gw"
			_ = json.NewEncoder(w).Encode(map[string]string{"url": wsURL})
		case "/gw", "/resume":
			conn, err := upgrader.Upgrade(w, r, nil)
			if err != nil {
				return
			}
			defer conn.Close()

			_ = conn.WriteJSON(map[string]any{"op": 10, "d": map[string]any{"heartbeat_interval": 200}})
			var first gwFrame
			if err := conn.ReadJSON(&first); err != nil {
				return
			}

			mu.Lock()
			attempt++
			cur := attempt
			ops = append(ops, first.Op)
			paths = append(paths, r.URL.Path)
			mu.Unlock()

			switch cur {
			case 1:
				// Initial Identify -> READY with resume_gateway_url -> op 7 Reconnect
				resumeWS := "ws" + strings.TrimPrefix(srvURL, "http") + "/resume"
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 1, "t": "READY",
					"d": map[string]any{
						"session_id":         "sess-old",
						"resume_gateway_url": resumeWS,
						"user":               map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
					},
				})
				_ = conn.WriteJSON(map[string]any{"op": 7})
			case 2:
				// Resume attempt -> non-resumable Invalid Session (op 9, d=false)
				_ = conn.WriteJSON(map[string]any{"op": 9, "d": false})
			default:
				// After reset -> fresh Identify -> READY + MESSAGE_CREATE
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 1, "t": "READY",
					"d": map[string]any{
						"session_id": "sess-fresh",
						"user":       map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
					},
				})
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 2, "t": "MESSAGE_CREATE",
					"d": map[string]any{
						"id": "m-fresh", "channel_id": "chan1", "content": "back online",
						"author": map[string]any{"id": "user-1", "username": "Tester"},
					},
				})
				for {
					if _, _, err := conn.ReadMessage(); err != nil {
						return
					}
				}
			}
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()
	srvURL = srv.URL

	client := New(srv.URL+"/api/v1", "flux-secret-tok")
	client.minBackoff = 10 * time.Millisecond
	client.maxBackoff = 50 * time.Millisecond

	received := make(chan Message, 2)
	client.OnMessage(func(_ context.Context, m Message) { received <- m })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if err := client.Start(ctx); err != nil {
		t.Fatalf("Start: %v", err)
	}
	defer client.Stop()

	select {
	case m := <-received:
		if m.ID != "m-fresh" {
			t.Fatalf("expected m-fresh, got %+v", m)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for reconnect after non-resumable invalid session")
	}

	mu.Lock()
	defer mu.Unlock()
	if len(ops) != 3 || ops[0] != 2 || ops[1] != 6 || ops[2] != 2 {
		t.Fatalf("expected opcode sequence [2, 6, 2], got %v", ops)
	}
	if len(paths) != 3 || paths[0] != "/gw" || paths[1] != "/resume" || paths[2] != "/gw" {
		t.Fatalf("expected gateway paths [/gw, /resume, /gw], got %v", paths)
	}
}

func TestFluxerRepeatedResumableInvalidSessionResets(t *testing.T) {
	upgrader := websocket.Upgrader{CheckOrigin: func(r *http.Request) bool { return true }}
	var (
		mu      sync.Mutex
		srvURL  string
		attempt int
		ops     []int
	)

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/api/v1/gateway/bot":
			wsURL := "ws" + strings.TrimPrefix(srvURL, "http") + "/gw"
			_ = json.NewEncoder(w).Encode(map[string]string{"url": wsURL})
		case "/gw", "/resume":
			conn, err := upgrader.Upgrade(w, r, nil)
			if err != nil {
				return
			}
			defer conn.Close()

			_ = conn.WriteJSON(map[string]any{"op": 10, "d": map[string]any{"heartbeat_interval": 200}})
			var first gwFrame
			if err := conn.ReadJSON(&first); err != nil {
				return
			}

			mu.Lock()
			attempt++
			cur := attempt
			ops = append(ops, first.Op)
			mu.Unlock()

			switch cur {
			case 1:
				resumeWS := "ws" + strings.TrimPrefix(srvURL, "http") + "/resume"
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 1, "t": "READY",
					"d": map[string]any{
						"session_id":         "sess-stuck",
						"resume_gateway_url": resumeWS,
						"user":               map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
					},
				})
				_ = conn.WriteJSON(map[string]any{"op": 7})
			case 2, 3:
				// Repeated op 9 with d=true should hit maxResumeFailures and clear session state.
				_ = conn.WriteJSON(map[string]any{"op": 9, "d": true})
			default:
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 1, "t": "READY",
					"d": map[string]any{
						"session_id": "sess-recovered",
						"user":       map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
					},
				})
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 2, "t": "MESSAGE_CREATE",
					"d": map[string]any{
						"id": "m-recovered", "channel_id": "chan1", "content": "recovered",
						"author": map[string]any{"id": "user-1", "username": "Tester"},
					},
				})
				for {
					if _, _, err := conn.ReadMessage(); err != nil {
						return
					}
				}
			}
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()
	srvURL = srv.URL

	client := New(srv.URL+"/api/v1", "flux-secret-tok")
	client.minBackoff = 10 * time.Millisecond
	client.maxBackoff = 50 * time.Millisecond

	received := make(chan Message, 2)
	client.OnMessage(func(_ context.Context, m Message) { received <- m })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if err := client.Start(ctx); err != nil {
		t.Fatalf("Start: %v", err)
	}
	defer client.Stop()

	select {
	case m := <-received:
		if m.ID != "m-recovered" {
			t.Fatalf("expected m-recovered, got %+v", m)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for recovery after repeated resumable invalid sessions")
	}

	mu.Lock()
	defer mu.Unlock()
	// Identify (2) -> Resume (6, op 9 d=true) -> Resume (6, op 9 d=true -> reset) -> Identify (2)
	if len(ops) != 4 || ops[0] != 2 || ops[1] != 6 || ops[2] != 6 || ops[3] != 2 {
		t.Fatalf("expected opcode sequence [2, 6, 6, 2], got %v", ops)
	}
}

func TestFluxerNonResumableCloseCodeResets(t *testing.T) {
	upgrader := websocket.Upgrader{CheckOrigin: func(r *http.Request) bool { return true }}
	var (
		mu      sync.Mutex
		srvURL  string
		attempt int
		ops     []int
	)

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/api/v1/gateway/bot":
			wsURL := "ws" + strings.TrimPrefix(srvURL, "http") + "/gw"
			_ = json.NewEncoder(w).Encode(map[string]string{"url": wsURL})
		case "/gw":
			conn, err := upgrader.Upgrade(w, r, nil)
			if err != nil {
				return
			}
			defer conn.Close()

			_ = conn.WriteJSON(map[string]any{"op": 10, "d": map[string]any{"heartbeat_interval": 200}})
			var first gwFrame
			if err := conn.ReadJSON(&first); err != nil {
				return
			}

			mu.Lock()
			attempt++
			cur := attempt
			ops = append(ops, first.Op)
			mu.Unlock()

			switch cur {
			case 1:
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 5, "t": "READY",
					"d": map[string]any{
						"session_id": "sess-4009",
						"user":       map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
					},
				})
				_ = conn.WriteJSON(map[string]any{"op": 7})
			case 2:
				// Close with 4009 (session timed out) -> must reset immediately without extra resume retry
				_ = conn.WriteMessage(websocket.CloseMessage, websocket.FormatCloseMessage(4009, "session timed out"))
			default:
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 1, "t": "READY",
					"d": map[string]any{
						"session_id": "sess-after-4009",
						"user":       map[string]any{"id": "bot-1", "username": "Wimsy", "bot": true},
					},
				})
				_ = conn.WriteJSON(map[string]any{
					"op": 0, "s": 2, "t": "MESSAGE_CREATE",
					"d": map[string]any{
						"id": "m-4009", "channel_id": "chan1", "content": "re-identified",
						"author": map[string]any{"id": "user-1", "username": "Tester"},
					},
				})
				for {
					if _, _, err := conn.ReadMessage(); err != nil {
						return
					}
				}
			}
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()
	srvURL = srv.URL

	client := New(srv.URL+"/api/v1", "flux-secret-tok")
	client.minBackoff = 10 * time.Millisecond
	client.maxBackoff = 50 * time.Millisecond

	received := make(chan Message, 2)
	client.OnMessage(func(_ context.Context, m Message) { received <- m })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if err := client.Start(ctx); err != nil {
		t.Fatalf("Start: %v", err)
	}
	defer client.Stop()

	select {
	case m := <-received:
		if m.ID != "m-4009" {
			t.Fatalf("expected m-4009, got %+v", m)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for recovery after close code 4009")
	}

	mu.Lock()
	defer mu.Unlock()
	if len(ops) != 3 || ops[0] != 2 || ops[1] != 6 || ops[2] != 2 {
		t.Fatalf("expected opcode sequence [2, 6, 2], got %v", ops)
	}
}
