// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"log"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// cardKeep is how long a closed or merged item keeps its card, shown as it closed, before the card is deleted.
const cardKeep = 24 * time.Hour

// cardListMost is the most open issues and pull requests a round lists of one repository.
const cardListMost = 1000

// GitHub's colours for a state: open, draft, merged, closed.
const (
	colorOpen   = 0x1F883D
	colorDraft  = 0x6E7781
	colorMerged = 0x8250DF
	colorClosed = 0xCF222E
)

// cardDiscord is Discord as the cards use it.
type cardDiscord interface {
	Post(channelID string, e *discordgo.MessageEmbed) (string, error)
	Edit(channelID, messageID string, e *discordgo.MessageEmbed) error
	Remove(channelID, messageID string) error
}

// cardGitHub is GitHub as the cards use it.
type cardGitHub interface {
	ListAllIssues(ctx context.Context, owner, repo, state string, most int) ([]github.Issue, bool, error)
	GetIssue(ctx context.Context, owner, repo string, number int) (*github.Issue, error)
}

type sessionCards struct{ s *discordgo.Session }

func (c sessionCards) Post(channelID string, e *discordgo.MessageEmbed) (string, error) {
	m, err := c.s.ChannelMessageSendEmbed(channelID, e)
	if err != nil {
		return "", err
	}
	return m.ID, nil
}

func (c sessionCards) Edit(channelID, messageID string, e *discordgo.MessageEmbed) error {
	_, err := c.s.ChannelMessageEditEmbed(channelID, messageID, e)
	return err
}

func (c sessionCards) Remove(channelID, messageID string) error {
	return c.s.ChannelMessageDelete(channelID, messageID)
}

// isUnknownMessage reports whether Discord answered that the message is gone (deleted by hand).
func isUnknownMessage(err error) bool {
	var re *discordgo.RESTError
	return errors.As(err, &re) && re.Message != nil && re.Message.Code == discordgo.ErrCodeUnknownMessage
}

// cardState is an item's state as GitHub words it: open, draft, merged or closed.
func cardState(it github.Issue) string {
	switch {
	case it.State == "open" && it.IsPR() && it.Draft:
		return "draft"
	case it.State == "open":
		return "open"
	case it.IsPR() && it.PullRequest.MergedAt != nil:
		return "merged"
	default:
		return "closed"
	}
}

func stateColor(state string) int {
	switch state {
	case "draft":
		return colorDraft
	case "merged":
		return colorMerged
	case "closed":
		return colorClosed
	default:
		return colorOpen
	}
}

func cardEmbed(repo store.Repo, it github.Issue) *discordgo.MessageEmbed {
	state := cardState(it)
	return &discordgo.MessageEmbed{
		Title: fmt.Sprintf("[%s] #%d %s", repo.Alias, it.Number, it.Title),
		URL:   it.HTMLURL,
		Color: stateColor(state),
		Footer: &discordgo.MessageEmbedFooter{
			Text: fmt.Sprintf("Author: %s · State: %s", it.User.Login, state),
		},
	}
}

func cardHash(it github.Issue) string {
	h := sha256.New()
	h.Write([]byte(it.Title))
	h.Write([]byte{0})
	h.Write([]byte(cardState(it)))
	for _, l := range it.Labels {
		h.Write([]byte{0})
		h.Write([]byte(l.Name))
	}
	return hex.EncodeToString(h.Sum(nil))[:16]
}

// syncCards brings one channel's cards of one repository (kind prs or issues) to what GitHub says now: a card for each
// open item, posted or edited; an item that closed or merged has its card edited to say so, and the card deleted once
// cardKeep has passed since it closed. A card deleted by hand on Discord is posted again. A round that could not list
// the open items whole leaves the cards of the items it did not see as they are.
func syncCards(ctx context.Context, st *store.Store, gh cardGitHub, d cardDiscord, channelID string, repo store.Repo, kind string, now time.Time) {
	items, complete, err := gh.ListAllIssues(ctx, repo.Owner, repo.Name, "open", cardListMost)
	if err != nil {
		log.Printf("cards: %s %s in channel %s: listing the open items failed, cards left as they are: %v", repo.Key, kind, channelID, err)
		return
	}
	seen := make(map[int]bool, len(items))
	for _, it := range items {
		if (kind == store.BindPRs) != it.IsPR() {
			continue
		}
		seen[it.Number] = true
		drawCard(ctx, st, d, channelID, repo, kind, it)
	}
	if !complete {
		log.Printf("cards: %s %s in channel %s: more than %d open items, so the cards of items not listed are left as they are", repo.Key, kind, channelID, cardListMost)
		return
	}
	cards, err := st.ListCards(ctx, channelID, repo.Key, kind)
	if err != nil {
		log.Printf("cards: %s %s in channel %s: reading the kept cards failed: %v", repo.Key, kind, channelID, err)
		return
	}
	for _, c := range cards {
		if seen[c.Number] {
			continue
		}
		it, err := gh.GetIssue(ctx, repo.Owner, repo.Name, c.Number)
		if err != nil {
			log.Printf("cards: %s #%d: asking GitHub how it stands failed, its card left as it is: %v", repo.Key, c.Number, err)
			continue
		}
		if it.State == "open" {
			drawCard(ctx, st, d, channelID, repo, kind, *it)
			continue
		}
		closed := it.UpdatedAt
		if it.ClosedAt != nil {
			closed = *it.ClosedAt
		}
		if now.Sub(closed) >= cardKeep {
			if err := d.Remove(channelID, c.MessageID); err != nil && !isUnknownMessage(err) {
				log.Printf("cards: %s #%d: deleting its card %s failed, tried again next round: %v", repo.Key, c.Number, c.MessageID, err)
				continue
			}
			if err := st.DeleteCard(ctx, channelID, repo.Key, kind, c.Number); err != nil {
				log.Printf("cards: %s #%d: forgetting its deleted card failed: %v", repo.Key, c.Number, err)
			}
			continue
		}
		drawCard(ctx, st, d, channelID, repo, kind, *it)
	}
}

// drawCard posts item's card, or edits the one kept when what it shows changed.
func drawCard(ctx context.Context, st *store.Store, d cardDiscord, channelID string, repo store.Repo, kind string, it github.Issue) {
	hash := cardHash(it)
	existing, err := st.GetCard(ctx, channelID, repo.Key, kind, it.Number)
	if err != nil {
		log.Printf("cards: %s #%d: reading its card failed: %v", repo.Key, it.Number, err)
		return
	}
	if existing != nil && existing.StateHash == hash {
		return
	}
	embed := cardEmbed(repo, it)
	if existing != nil {
		err := d.Edit(channelID, existing.MessageID, embed)
		if err == nil {
			existing.StateHash = hash
			if err := st.UpsertCard(ctx, *existing); err != nil {
				log.Printf("cards: %s #%d: keeping its card failed: %v", repo.Key, it.Number, err)
			}
			return
		}
		if !isUnknownMessage(err) {
			log.Printf("cards: %s #%d: editing its card %s failed, tried again next round: %v", repo.Key, it.Number, existing.MessageID, err)
			return
		}
		// Deleted by hand on Discord: posted again below.
	}
	id, err := d.Post(channelID, embed)
	if err != nil {
		log.Printf("cards: %s #%d: posting its card in channel %s failed, tried again next round: %v", repo.Key, it.Number, channelID, err)
		return
	}
	if err := st.UpsertCard(ctx, store.TrackedCard{
		ChannelID: channelID,
		RepoKey:   repo.Key,
		Kind:      kind,
		Number:    it.Number,
		MessageID: id,
		StateHash: hash,
	}); err != nil {
		log.Printf("cards: %s #%d: keeping its card %s failed: %v", repo.Key, it.Number, id, err)
	}
}
