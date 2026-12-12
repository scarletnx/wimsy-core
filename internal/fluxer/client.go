// SPDX-License-Identifier: GPL-3.0-or-later
// Package fluxer provides a patch-less native Go REST v1 + WebSocket Gateway client for Fluxer.
// It uses standard net/http and gorilla/websocket without patching discordgo or running fluxcord.
package fluxer

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"math/rand/v2"
	"net/http"
	"net/url"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
)

const (
	DefaultAPIBase = "https://fluxer.com/api/v1"
	userAgent      = "DiscordBot (https://github.com/scarletnx/wimsy-core, 2.0)"

	// GUILDS (1) | GUILD_MESSAGES (512) | DIRECT_MESSAGES (4096) | MESSAGE_CONTENT (32768)
	gatewayIntents = 1 | (1 << 9) | (1 << 12) | (1 << 15)

	defaultMinBackoff = time.Second
	defaultMaxBackoff = 30 * time.Second
	maxResumeFailures = 2
)

// User represents a Fluxer account.
type User struct {
	ID         string `json:"id"`
	Username   string `json:"username"`
	GlobalName string `json:"global_name,omitempty"`
	Bot        bool   `json:"bot,omitempty"`
}

// DisplayName returns GlobalName if present, otherwise Username, otherwise ID.
func (u User) DisplayName() string {
	if u.GlobalName != "" {
		return u.GlobalName
	}
	if u.Username != "" {
		return u.Username
	}
	return u.ID
}

// EmbedField is one key/value field inside a Fluxer embed.
type EmbedField struct {
	Name   string `json:"name"`
	Value  string `json:"value"`
	Inline bool   `json:"inline,omitempty"`
}

// EmbedFooter is the footer of a Fluxer embed.
type EmbedFooter struct {
	Text string `json:"text"`
}

// Embed is a Discord-compatible rich embed accepted by Fluxer's REST API.
type Embed struct {
	Title       string       `json:"title,omitempty"`
	Description string       `json:"description,omitempty"`
	URL         string       `json:"url,omitempty"`
	Color       int          `json:"color,omitempty"`
	Fields      []EmbedField `json:"fields,omitempty"`
	Footer      *EmbedFooter `json:"footer,omitempty"`
	Timestamp   string       `json:"timestamp,omitempty"`
}

// MessageReference links a reply to an existing Fluxer message.
type MessageReference struct {
	MessageID string `json:"message_id"`
	ChannelID string `json:"channel_id,omitempty"`
}

// MessagePayload is the body for SendMessage / EditMessage.
type MessagePayload struct {
	Content          string            `json:"content,omitempty"`
	Embeds           []Embed           `json:"embeds,omitempty"`
	MessageReference *MessageReference `json:"message_reference,omitempty"`
	AllowedMentions  map[string]any    `json:"allowed_mentions,omitempty"`
}

// Message represents a Fluxer channel message (REST response or MESSAGE_CREATE event).
type Message struct {
	ID        string `json:"id"`
	ChannelID string `json:"channel_id"`
	GuildID   string `json:"guild_id,omitempty"`
	Content   string `json:"content"`
	WebhookID string `json:"webhook_id,omitempty"`
	Author    User   `json:"author"`
}

// MessageHandler is invoked asynchronously for each inbound Fluxer MESSAGE_CREATE event.
type MessageHandler func(ctx context.Context, msg Message)

// Client connects natively to Fluxer's REST API and WebSocket Gateway without patching external libraries.
type Client struct {
	BaseURL string
	Token   string
	HTTP    *http.Client
	Dialer  *websocket.Dialer

	mu         sync.RWMutex
	onMessage  MessageHandler
	selfUser   *User
	connected  atomic.Bool
	cancel     context.CancelFunc
	wg         sync.WaitGroup
	minBackoff time.Duration
	maxBackoff time.Duration
}

// New creates a native Fluxer client. If apiBase is empty, DefaultAPIBase is used.
func New(apiBase, token string) *Client {
	base := strings.TrimRight(strings.TrimSpace(apiBase), "/")
	if base == "" {
		base = DefaultAPIBase
	}
	return &Client{
		BaseURL: base,
		Token:   strings.TrimSpace(token),
		HTTP:    &http.Client{Timeout: 20 * time.Second},
		Dialer:  websocket.DefaultDialer,
	}
}

// OnMessage registers the inbound MESSAGE_CREATE callback.
func (c *Client) OnMessage(fn MessageHandler) {
	c.mu.Lock()
	c.onMessage = fn
	c.mu.Unlock()
}

// IsConnected reports whether the Fluxer gateway WebSocket is currently authenticated and ready.
func (c *Client) IsConnected() bool {
	return c.connected.Load()
}

// SelfUser returns the authenticated bot user once READY or GetMe has completed.
func (c *Client) SelfUser() *User {
	c.mu.RLock()
	defer c.mu.RUnlock()
	if c.selfUser == nil {
		return nil
	}
	u := *c.selfUser
	return &u
}

func (c *Client) doJSON(ctx context.Context, method, path string, body any, dst any) error {
	var r io.Reader
	if body != nil {
		raw, err := json.Marshal(body)
		if err != nil {
			return err
		}
		r = bytes.NewReader(raw)
	}
	req, err := http.NewRequestWithContext(ctx, method, c.BaseURL+path, r)
	if err != nil {
		return err
	}
	req.Header.Set("Authorization", "Bot "+c.Token)
	req.Header.Set("User-Agent", userAgent)
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode >= 300 {
		return fmt.Errorf("fluxer %s %s: status %d: %s", method, path, resp.StatusCode, strings.TrimSpace(string(raw)))
	}
	if dst != nil && len(raw) > 0 {
		return json.Unmarshal(raw, dst)
	}
	return nil
}

// GetMe fetches the authenticated bot user.
func (c *Client) GetMe(ctx context.Context) (*User, error) {
	var u User
	if err := c.doJSON(ctx, http.MethodGet, "/users/@me", nil, &u); err != nil {
		return nil, err
	}
	c.mu.Lock()
	c.selfUser = &u
	c.mu.Unlock()
	return &u, nil
}

// GetGatewayBot returns the Fluxer WebSocket gateway URL.
func (c *Client) GetGatewayBot(ctx context.Context) (string, error) {
	var out struct {
		URL string `json:"url"`
	}
	if err := c.doJSON(ctx, http.MethodGet, "/gateway/bot", nil, &out); err != nil {
		return "", err
	}
	if out.URL == "" {
		return "", fmt.Errorf("fluxer /gateway/bot returned empty url")
	}
	return out.URL, nil
}

// SendMessage posts a message (text and/or embeds) to a Fluxer channel.
func (c *Client) SendMessage(ctx context.Context, channelID string, payload MessagePayload) (*Message, error) {
	if payload.AllowedMentions == nil {
		payload.AllowedMentions = map[string]any{"parse": []string{}}
	}
	var out Message
	path := fmt.Sprintf("/channels/%s/messages", url.PathEscape(channelID))
	if err := c.doJSON(ctx, http.MethodPost, path, payload, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// EditMessage edits an existing Fluxer message in place (used for live CI build cards).
func (c *Client) EditMessage(ctx context.Context, channelID, messageID string, payload MessagePayload) (*Message, error) {
	var out Message
	path := fmt.Sprintf("/channels/%s/messages/%s", url.PathEscape(channelID), url.PathEscape(messageID))
	if err := c.doJSON(ctx, http.MethodPatch, path, payload, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// Start launches the background Fluxer Gateway loop (no-op if Token is empty).
func (c *Client) Start(parentCtx context.Context) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.cancel != nil || c.Token == "" {
		return nil
	}
	ctx, cancel := context.WithCancel(parentCtx)
	c.cancel = cancel
	c.wg.Add(1)
	go func() {
		defer c.wg.Done()
		c.gatewayLoop(ctx)
	}()
	return nil
}

// Stop shuts down the Fluxer Gateway loop cleanly.
func (c *Client) Stop() {
	c.mu.Lock()
	cancel := c.cancel
	c.cancel = nil
	c.mu.Unlock()
	if cancel != nil {
		cancel()
		c.wg.Wait()
	}
	c.connected.Store(false)
}

type gwFrame struct {
	Op int             `json:"op"`
	D  json.RawMessage `json:"d,omitempty"`
	S  *int64          `json:"s,omitempty"`
	T  string          `json:"t,omitempty"`
}

type gatewayResult struct {
	sessionID       string
	resumeURL       string
	seq             int64
	established     bool
	attemptedResume bool
	resetSession    bool
	invalidSession  bool
	err             error
}

func jitteredBackoff(base time.Duration) time.Duration {
	if base <= 0 {
		return 0
	}
	span := base / 2
	if span <= 0 {
		return base
	}
	return base - span/2 + time.Duration(rand.Int64N(int64(span)+1))
}

func isNonResumableClose(err error) bool {
	var ce *websocket.CloseError
	if !errors.As(err, &ce) {
		return false
	}
	switch ce.Code {
	case 4003, // Not authenticated
		4004, // Authentication failed
		4005, // Already authenticated
		4007, // Invalid seq
		4009: // Session timed out
		return true
	}
	return false
}

func (c *Client) gatewayLoop(ctx context.Context) {
	minB, maxB := c.minBackoff, c.maxBackoff
	if minB <= 0 {
		minB = defaultMinBackoff
	}
	if maxB <= 0 {
		maxB = defaultMaxBackoff
	}
	backoff := minB
	var sessionID, resumeURL string
	var seq int64
	resumeFailures := 0

	for ctx.Err() == nil {
		res := c.runOnce(ctx, sessionID, resumeURL, seq)
		c.connected.Store(false)

		if res.established {
			backoff = minB
			resumeFailures = 0
		}

		switch {
		case res.resetSession:
			if sessionID != "" || resumeURL != "" || seq != 0 {
				log.Printf("fluxer: clearing session state (%v); next reconnect will identify fresh", res.err)
			}
			sessionID = ""
			resumeURL = ""
			seq = 0
			resumeFailures = 0
		case res.attemptedResume && !res.established:
			resumeFailures++
			if resumeFailures >= maxResumeFailures {
				log.Printf("fluxer: %d consecutive resume failures (%v); clearing session state for fresh identify", resumeFailures, res.err)
				sessionID = ""
				resumeURL = ""
				seq = 0
				resumeFailures = 0
			} else {
				sessionID = res.sessionID
				resumeURL = res.resumeURL
				seq = res.seq
			}
		default:
			sessionID = res.sessionID
			resumeURL = res.resumeURL
			seq = res.seq
		}

		if ctx.Err() != nil {
			return
		}

		delay := jitteredBackoff(backoff)
		if res.invalidSession {
			invDelay := minB
			if extra := 4 * minB; extra > 0 {
				invDelay += time.Duration(rand.Int64N(int64(extra) + 1))
			}
			if invDelay > delay {
				delay = invDelay
			}
		}

		if res.err != nil {
			log.Printf("fluxer: gateway disconnected (%v); reconnecting in %s", res.err, delay.Round(time.Millisecond))
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(delay):
		}
		if backoff < maxB {
			backoff *= 2
			if backoff > maxB {
				backoff = maxB
			}
		}
	}
}

func (c *Client) runOnce(ctx context.Context, sessionID, resumeURL string, seq int64) gatewayResult {
	attemptResume := sessionID != "" && seq > 0
	established := false

	gwURL := resumeURL
	if gwURL == "" {
		var err error
		gwURL, err = c.GetGatewayBot(ctx)
		if err != nil {
			return gatewayResult{
				sessionID:       sessionID,
				resumeURL:       resumeURL,
				seq:             seq,
				attemptedResume: attemptResume,
				err:             err,
			}
		}
	}
	if u, err := url.Parse(gwURL); err == nil && u.RawQuery == "" {
		if u.Path == "" {
			u.Path = "/"
		}
		u.RawQuery = "v=1&encoding=json"
		gwURL = u.String()
	}

	dialer := c.Dialer
	if dialer == nil {
		dialer = websocket.DefaultDialer
	}
	hdr := http.Header{"User-Agent": []string{userAgent}}
	conn, _, err := dialer.DialContext(ctx, gwURL, hdr)
	if err != nil {
		// Drop a failing resume_gateway_url so the next attempt queries /gateway/bot fresh.
		return gatewayResult{
			sessionID:       sessionID,
			resumeURL:       "",
			seq:             seq,
			attemptedResume: attemptResume,
			err:             err,
		}
	}
	defer conn.Close()

	// Ensure context cancellation interrupts blocked ReadJSON.
	stopClose := make(chan struct{})
	defer close(stopClose)
	go func() {
		select {
		case <-ctx.Done():
			_ = conn.WriteControl(websocket.CloseMessage,
				websocket.FormatCloseMessage(websocket.CloseNormalClosure, ""),
				time.Now().Add(time.Second))
			_ = conn.Close()
		case <-stopClose:
		}
	}()

	var writeMu sync.Mutex
	writeJSON := func(v any) error {
		writeMu.Lock()
		defer writeMu.Unlock()
		_ = conn.SetWriteDeadline(time.Now().Add(15 * time.Second))
		return conn.WriteJSON(v)
	}

	// 1. Expect Hello (op 10)
	var hello gwFrame
	_ = conn.SetReadDeadline(time.Now().Add(20 * time.Second))
	if err := conn.ReadJSON(&hello); err != nil {
		return gatewayResult{
			sessionID:       sessionID,
			resumeURL:       resumeURL,
			seq:             seq,
			attemptedResume: attemptResume,
			resetSession:    isNonResumableClose(err),
			err:             fmt.Errorf("read hello: %w", err),
		}
	}
	if hello.Op != 10 {
		return gatewayResult{
			attemptedResume: attemptResume,
			resetSession:    true,
			err:             fmt.Errorf("expected op 10 hello, got op %d", hello.Op),
		}
	}
	var helloData struct {
		HeartbeatInterval int `json:"heartbeat_interval"`
	}
	if err := json.Unmarshal(hello.D, &helloData); err != nil || helloData.HeartbeatInterval <= 0 {
		helloData.HeartbeatInterval = 41250
	}

	// 2. Identify (op 2) or Resume (op 6)
	if attemptResume {
		if err := writeJSON(map[string]any{
			"op": 6,
			"d": map[string]any{
				"token":      c.Token,
				"session_id": sessionID,
				"seq":        seq,
			},
		}); err != nil {
			return gatewayResult{
				sessionID:       sessionID,
				resumeURL:       resumeURL,
				seq:             seq,
				attemptedResume: true,
				err:             fmt.Errorf("send resume: %w", err),
			}
		}
	} else {
		if err := writeJSON(map[string]any{
			"op": 2,
			"d": map[string]any{
				"token":   c.Token,
				"intents": gatewayIntents,
				"properties": map[string]string{
					"os":      "linux",
					"browser": "wimsy-core",
					"device":  "wimsy-core",
				},
			},
		}); err != nil {
			return gatewayResult{
				resetSession: true,
				err:          fmt.Errorf("send identify: %w", err),
			}
		}
	}

	// 3. Heartbeat goroutine
	var seqAtomic atomic.Int64
	seqAtomic.Store(seq)
	hbCtx, hbCancel := context.WithCancel(ctx)
	defer hbCancel()
	hbInterval := time.Duration(helloData.HeartbeatInterval) * time.Millisecond
	go func() {
		ticker := time.NewTicker(hbInterval)
		defer ticker.Stop()
		for {
			select {
			case <-hbCtx.Done():
				return
			case <-ticker.C:
				var sVal any
				if cur := seqAtomic.Load(); cur > 0 {
					sVal = cur
				}
				if err := writeJSON(map[string]any{"op": 1, "d": sVal}); err != nil {
					_ = conn.Close()
					return
				}
			}
		}
	}()

	// 4. Event loop
	for {
		_ = conn.SetReadDeadline(time.Now().Add(hbInterval*2 + 15*time.Second))
		var frame gwFrame
		if err := conn.ReadJSON(&frame); err != nil {
			return gatewayResult{
				sessionID:       sessionID,
				resumeURL:       resumeURL,
				seq:             seqAtomic.Load(),
				established:     established,
				attemptedResume: attemptResume,
				resetSession:    isNonResumableClose(err),
				err:             err,
			}
		}
		if frame.S != nil {
			seqAtomic.Store(*frame.S)
		}
		switch frame.Op {
		case 0: // Dispatch
			switch frame.T {
			case "READY":
				var ready struct {
					SessionID        string `json:"session_id"`
					ResumeGatewayURL string `json:"resume_gateway_url"`
					User             User   `json:"user"`
				}
				if err := json.Unmarshal(frame.D, &ready); err == nil {
					sessionID = ready.SessionID
					resumeURL = ready.ResumeGatewayURL
					established = true
					c.mu.Lock()
					c.selfUser = &ready.User
					c.mu.Unlock()
					c.connected.Store(true)
					log.Printf("fluxer: connected as %s (%s)", ready.User.DisplayName(), ready.User.ID)
				}
			case "RESUMED":
				established = true
				c.connected.Store(true)
				log.Printf("fluxer: resumed session %s (seq %d)", sessionID, seqAtomic.Load())
			case "MESSAGE_CREATE":
				var msg Message
				if err := json.Unmarshal(frame.D, &msg); err == nil {
					c.mu.RLock()
					handler := c.onMessage
					self := c.selfUser
					c.mu.RUnlock()
					if handler != nil && (self == nil || msg.Author.ID != self.ID) {
						go handler(ctx, msg)
					}
				}
			}
		case 1: // Immediate heartbeat request
			var sVal any
			if cur := seqAtomic.Load(); cur > 0 {
				sVal = cur
			}
			_ = writeJSON(map[string]any{"op": 1, "d": sVal})
		case 7: // Reconnect
			return gatewayResult{
				sessionID:       sessionID,
				resumeURL:       resumeURL,
				seq:             seqAtomic.Load(),
				established:     established,
				attemptedResume: attemptResume,
				err:             fmt.Errorf("gateway requested reconnect"),
			}
		case 9: // Invalid session (d is bool: true if resumable, false otherwise)
			var resumable bool
			_ = json.Unmarshal(frame.D, &resumable)
			if !resumable {
				return gatewayResult{
					established:     established,
					attemptedResume: attemptResume,
					resetSession:    true,
					invalidSession:  true,
					err:             fmt.Errorf("invalid session (resumable=false)"),
				}
			}
			return gatewayResult{
				sessionID:       sessionID,
				resumeURL:       resumeURL,
				seq:             seqAtomic.Load(),
				established:     established,
				attemptedResume: attemptResume,
				invalidSession:  true,
				err:             fmt.Errorf("invalid session (resumable=true)"),
			}
		}
	}
}
