// SPDX-License-Identifier: GPL-3.0-or-later
package irc

import (
	"bufio"
	"context"
	"crypto/tls"
	"encoding/base64"
	"fmt"
	"log"
	"net"
	"strings"
	"sync"
	"time"

	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// MessageHandler receives a message posted in an IRC channel.
type MessageHandler func(ctx context.Context, ircChannel, nick, text string)

// Bridge is a lightweight pure-Go IRC+TLS client bridging channels bound via SQLite `irc_bridge`.
type Bridge struct {
	cfg     *config.Config
	store   *store.Store
	handler MessageHandler

	mu     sync.Mutex
	conn   net.Conn
	joined map[string]bool
	cancel context.CancelFunc
}

func New(cfg *config.Config, st *store.Store, handler MessageHandler) *Bridge {
	return &Bridge{
		cfg:     cfg,
		store:   st,
		handler: handler,
		joined:  make(map[string]bool),
	}
}

func (b *Bridge) Start(parentCtx context.Context) {
	if b.cfg.IRCServer == "" {
		return
	}
	b.mu.Lock()
	if b.cancel != nil {
		b.mu.Unlock()
		return
	}
	ctx, cancel := context.WithCancel(parentCtx)
	b.cancel = cancel
	b.mu.Unlock()

	go b.loop(ctx)
}

func (b *Bridge) Stop() {
	b.mu.Lock()
	if b.cancel != nil {
		b.cancel()
		b.cancel = nil
	}
	if b.conn != nil {
		_ = b.conn.Close()
		b.conn = nil
	}
	b.mu.Unlock()
}

// SendToIRC sends a Discord user's message to the target IRC channel.
func (b *Bridge) SendToIRC(ircChannel, author, text string) error {
	b.mu.Lock()
	conn := b.conn
	b.mu.Unlock()
	if conn == nil {
		return fmt.Errorf("irc not connected")
	}
	// Flatten newlines to prevent IRC command injection
	clean := strings.ReplaceAll(text, "\r", " ")
	clean = strings.ReplaceAll(clean, "\n", " ")
	if len(clean) > 400 {
		clean = clean[:400] + "..."
	}
	return b.writeLine(fmt.Sprintf("PRIVMSG %s :<%s> %s", ircChannel, author, clean))
}

func (b *Bridge) loop(ctx context.Context) {
	for {
		if ctx.Err() != nil {
			return
		}
		if err := b.connectAndServe(ctx); err != nil && ctx.Err() == nil {
			log.Printf("irc: disconnected (%v), reconnecting in 10s", err)
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(10 * time.Second):
		}
	}
}

func (b *Bridge) connectAndServe(ctx context.Context) error {
	dialer := &net.Dialer{Timeout: 10 * time.Second}
	var (
		conn net.Conn
		err  error
	)
	if b.cfg.IRCTLS {
		host, _, _ := net.SplitHostPort(b.cfg.IRCServer)
		conn, err = tls.DialWithDialer(dialer, "tcp", b.cfg.IRCServer, &tls.Config{
			ServerName: host,
			MinVersion: tls.VersionTLS12,
		})
	} else {
		conn, err = dialer.DialContext(ctx, "tcp", b.cfg.IRCServer)
	}
	if err != nil {
		return err
	}
	b.mu.Lock()
	b.conn = conn
	b.joined = make(map[string]bool)
	b.mu.Unlock()
	defer func() {
		b.mu.Lock()
		if b.conn == conn {
			b.conn = nil
		}
		b.mu.Unlock()
		_ = conn.Close()
	}()

	if b.cfg.IRCSASLUser != "" && b.cfg.IRCSASLPass != "" {
		_ = b.writeLine("CAP REQ :sasl")
	}
	if b.cfg.IRCPassword != "" {
		_ = b.writeLine("PASS " + b.cfg.IRCPassword)
	}
	_ = b.writeLine("NICK " + b.cfg.IRCNick)
	_ = b.writeLine(fmt.Sprintf("USER %s 0 * :Wimsy IRC Bridge", b.cfg.IRCNick))

	scanner := bufio.NewScanner(conn)
	for scanner.Scan() {
		line := scanner.Text()
		if strings.HasPrefix(line, "PING ") {
			_ = b.writeLine("PONG " + strings.TrimPrefix(line, "PING "))
			continue
		}
		if strings.Contains(line, " CAP ") && strings.Contains(line, " ACK ") && strings.Contains(line, "sasl") {
			_ = b.writeLine("AUTHENTICATE PLAIN")
			continue
		}
		if line == "AUTHENTICATE +" {
			tok := base64.StdEncoding.EncodeToString([]byte("\x00" + b.cfg.IRCSASLUser + "\x00" + b.cfg.IRCSASLPass))
			_ = b.writeLine("AUTHENTICATE " + tok)
			continue
		}
		if strings.Contains(line, " 903 ") || strings.Contains(line, " 904 ") {
			_ = b.writeLine("CAP END")
			continue
		}
		if strings.Contains(line, " 001 ") {
			b.joinBoundChannels(ctx)
			continue
		}
		if ch, nick, msg, ok := ParsePrivmsg(line); ok {
			if !strings.EqualFold(nick, b.cfg.IRCNick) && b.handler != nil {
				b.handler(ctx, ch, nick, msg)
			}
		}
	}
	return scanner.Err()
}

func (b *Bridge) joinBoundChannels(ctx context.Context) {
	binds, err := b.store.ListBindings(ctx, store.BindIRCBridge)
	if err != nil {
		return
	}
	for _, bind := range binds {
		ch := strings.TrimSpace(bind.Extra)
		if ch == "" || !strings.HasPrefix(ch, "#") {
			continue
		}
		b.mu.Lock()
		already := b.joined[strings.ToLower(ch)]
		if !already {
			b.joined[strings.ToLower(ch)] = true
		}
		b.mu.Unlock()
		if !already {
			_ = b.writeLine("JOIN " + ch)
			log.Printf("irc: joined %s", ch)
		}
	}
}

func (b *Bridge) writeLine(line string) error {
	b.mu.Lock()
	conn := b.conn
	b.mu.Unlock()
	if conn == nil {
		return fmt.Errorf("not connected")
	}
	_ = conn.SetWriteDeadline(time.Now().Add(5 * time.Second))
	_, err := fmt.Fprintf(conn, "%s\r\n", line)
	return err
}

// ParsePrivmsg extracts (channel, nick, text) from a raw RFC1459 PRIVMSG line.
func ParsePrivmsg(line string) (channel, nick, text string, ok bool) {
	if !strings.HasPrefix(line, ":") {
		return "", "", "", false
	}
	parts := strings.SplitN(line[1:], " ", 4)
	if len(parts) < 4 || parts[1] != "PRIVMSG" {
		return "", "", "", false
	}
	prefix := parts[0]
	if bang := strings.IndexByte(prefix, '!'); bang > 0 {
		nick = prefix[:bang]
	} else {
		nick = prefix
	}
	channel = parts[2]
	if !strings.HasPrefix(channel, "#") {
		return "", "", "", false
	}
	text = strings.TrimPrefix(parts[3], ":")
	return channel, nick, text, true
}
