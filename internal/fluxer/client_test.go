// SPDX-License-Identifier: GPL-3.0-or-later
package fluxer

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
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
