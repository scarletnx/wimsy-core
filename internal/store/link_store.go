// SPDX-License-Identifier: GPL-3.0-or-later
package store

import (
	"context"
	"strings"
	"time"
)

// LinkReply is a reply that links issues and pull requests, kept so that it is edited when what it links changes.
type LinkReply struct {
	ChannelID string    `json:"channel_id"`
	MessageID string    `json:"message_id"`
	Refs      []string  `json:"refs"` // owner/name#N, in the reply's order
	EmbedHash string    `json:"embed_hash"`
	CreatedAt time.Time `json:"created_at"`
}

func (s *Store) AddLinkReply(ctx context.Context, r LinkReply) error {
	created := r.CreatedAt
	if created.IsZero() {
		created = time.Now()
	}
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO link_replies (channel_id, message_id, refs, embed_hash, created_at) VALUES (?, ?, ?, ?, ?)
		ON CONFLICT(channel_id, message_id) DO UPDATE SET refs=excluded.refs, embed_hash=excluded.embed_hash
	`, r.ChannelID, r.MessageID, strings.Join(r.Refs, " "), r.EmbedHash, created.UTC().Format(time.RFC3339))
	return err
}

func (s *Store) SetLinkReplyHash(ctx context.Context, channelID, messageID, hash string) error {
	_, err := s.db.ExecContext(ctx, `UPDATE link_replies SET embed_hash=? WHERE channel_id=? AND message_id=?`, hash, channelID, messageID)
	return err
}

func (s *Store) DeleteLinkReply(ctx context.Context, channelID, messageID string) error {
	_, err := s.db.ExecContext(ctx, `DELETE FROM link_replies WHERE channel_id=? AND message_id=?`, channelID, messageID)
	return err
}

// PruneLinkReplies forgets the replies made before since, and all but the newest most.
func (s *Store) PruneLinkReplies(ctx context.Context, since time.Time, most int) error {
	if _, err := s.db.ExecContext(ctx, `DELETE FROM link_replies WHERE created_at < ?`, since.UTC().Format(time.RFC3339)); err != nil {
		return err
	}
	_, err := s.db.ExecContext(ctx, `
		DELETE FROM link_replies WHERE rowid NOT IN (SELECT rowid FROM link_replies ORDER BY created_at DESC, rowid DESC LIMIT ?)
	`, most)
	return err
}

// ListLinkReplies lists the kept replies, the oldest first.
func (s *Store) ListLinkReplies(ctx context.Context) ([]LinkReply, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT channel_id, message_id, refs, embed_hash, created_at FROM link_replies ORDER BY created_at, rowid`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []LinkReply
	for rows.Next() {
		var r LinkReply
		var refs, ts string
		if err := rows.Scan(&r.ChannelID, &r.MessageID, &refs, &r.EmbedHash, &ts); err != nil {
			return nil, err
		}
		r.Refs = strings.Fields(refs)
		r.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, r)
	}
	return out, rows.Err()
}

// ChannelCardMessages are the message ids of every card kept in channelID, of any repo and kind.
func (s *Store) ChannelCardMessages(ctx context.Context, channelID string) (map[string]bool, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT message_id FROM tracked_cards WHERE channel_id=?`, channelID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := map[string]bool{}
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, err
		}
		out[id] = true
	}
	return out, rows.Err()
}
