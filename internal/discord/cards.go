// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"errors"
	"log"
	"strings"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// The cards: a message for each open pull request (its channel's) and each open issue, drawn from what GitHub says now
// (carddraw.go) and drawn again when GitHub says the item changed. Its activity (a push, a person's comment, a change
// of state) moves it to the end of its channel, posted again before the old one is deleted; the rest is edited where
// it is. An item closed keeps its card cardKeep, as it closed, then the card is deleted; reopened, it has one again.
// A round asks GitHub for two lists, the open items and those closed that changed within closedSince, and then only for
// what the cards of the items that changed show: the closed keep their cards by the hundred on a busy day, and one
// request for each of them in each round used an account's whole limit up.
// The first round of each start on a cards channel deletes the messages of ours no card keeps there, and webhooks'
// (the cards GitHub Actions used to post).

// cardKeep is how long a closed or merged item keeps its card, shown as it closed, before the card is deleted.
const cardKeep = 24 * time.Hour

// closedSince is how far back a round lists the closed items that changed: longer than a card is kept, so that an item
// closed since the last round, or one whose card is kept, is on the list.
const closedSince = cardKeep + 2*time.Hour

// cardListMost is the most open issues and pull requests a round lists of one repository, cardClosedMost the most closed
// ones; a card past the latter costs a request of its own.
const (
	cardListMost   = 1000
	cardClosedMost = 3000
)

// cardHistoryMost is the most messages of a channel the first round looks through for messages no card keeps.
const cardHistoryMost = 1000

// cardDiscord is Discord as the cards use it.
type cardDiscord interface {
	Post(channelID string, e *discordgo.MessageEmbed) (string, error)
	Edit(channelID, messageID string, e *discordgo.MessageEmbed) error
	Remove(channelID, messageID string) error
	// History is up to 100 of channel's messages older than before ("" from the newest), the newest first.
	History(channelID, before string) ([]*discordgo.Message, error)
	// Self is the bot's own user id.
	Self() string
}

// cardGitHub is GitHub as the cards list and look up items.
type cardGitHub interface {
	ListAllIssues(ctx context.Context, owner, repo, state string, since time.Time, most int) ([]github.Issue, bool, error)
	GetIssue(ctx context.Context, owner, repo string, number int) (*github.Issue, error)
}

type sessionCards struct{ s *discordgo.Session }

func (c sessionCards) Post(channelID string, e *discordgo.MessageEmbed) (string, error) {
	m, err := c.s.ChannelMessageSendComplex(channelID, &discordgo.MessageSend{Embeds: []*discordgo.MessageEmbed{e}, AllowedMentions: noPings})
	if err != nil {
		return "", err
	}
	return m.ID, nil
}

func (c sessionCards) Edit(channelID, messageID string, e *discordgo.MessageEmbed) error {
	_, err := c.s.ChannelMessageEditComplex(&discordgo.MessageEdit{
		Channel: channelID, ID: messageID, Embeds: &[]*discordgo.MessageEmbed{e}, AllowedMentions: noPings,
	})
	return err
}

func (c sessionCards) Remove(channelID, messageID string) error {
	return c.s.ChannelMessageDelete(channelID, messageID)
}

func (c sessionCards) History(channelID, before string) ([]*discordgo.Message, error) {
	return c.s.ChannelMessages(channelID, 100, before, "", "")
}

func (c sessionCards) Self() string { return c.s.State.User.ID }

// isUnknownMessage reports whether Discord answered that the message is gone (deleted by hand).
func isUnknownMessage(err error) bool {
	var re *discordgo.RESTError
	return errors.As(err, &re) && re.Message != nil && re.Message.Code == discordgo.ErrCodeUnknownMessage
}

// cardState is what a card's row keeps beside its message: when GitHub last said its item changed (as the listing
// gives it), the hash of what it shows, and the hash of its activity. A row of before (a hash alone) reads as none of
// them, so its card is drawn again and edited where it is.
type cardState struct {
	seen, drawn, activity string
}

func parseCardState(s string) cardState {
	parts := strings.Split(s, "|")
	if len(parts) != 4 || parts[0] != "v2" {
		return cardState{}
	}
	return cardState{seen: parts[1], drawn: parts[2], activity: parts[3]}
}

func (c cardState) String() string { return "v2|" + c.seen + "|" + c.drawn + "|" + c.activity }

// syncCards brings one channel's cards of one repository (kind prs or issues) to what GitHub says now: a card for each
// open item; an item that closed or merged has its card drawn so, and deleted once cardKeep has passed since it
// closed. A round that could not list the open items whole leaves the cards of the items it did not see as they are; one
// that GitHub refuses because its limit is used up ends there, and the next goes on from what is drawn.
func syncCards(ctx context.Context, st *store.Store, gh cardGitHub, dr cardDrawer, d cardDiscord, channelID string, repo store.Repo, kind string, now time.Time) {
	items, complete, err := gh.ListAllIssues(ctx, repo.Owner, repo.Name, "open", time.Time{}, cardListMost)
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
		if err := updateCard(ctx, st, dr, d, channelID, repo, kind, it); github.IsLimit(err) {
			log.Printf("cards: %s %s in channel %s: the round ends at #%d: %v", repo.Key, kind, channelID, it.Number, err)
			return
		}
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
	closed := map[int]*github.Issue{}
	if !allSeen(cards, seen) {
		// Since a full hour, so that the rounds of an hour ask for the same list and an unchanged one costs nothing.
		list, _, err := gh.ListAllIssues(ctx, repo.Owner, repo.Name, "closed", now.Add(-closedSince).Truncate(time.Hour), cardClosedMost)
		if err != nil {
			log.Printf("cards: %s %s in channel %s: listing the closed items failed, their cards left as they are: %v", repo.Key, kind, channelID, err)
			return
		}
		for i := range list {
			closed[list[i].Number] = &list[i]
		}
	}
	for _, c := range cards {
		if seen[c.Number] {
			continue
		}
		it := closed[c.Number]
		if it == nil { // closed longer ago (this program was away), past cardClosedMost, reopened since the first list, or gone
			it, err = gh.GetIssue(ctx, repo.Owner, repo.Name, c.Number)
		}
		if github.IsLimit(err) {
			log.Printf("cards: %s %s in channel %s: the round ends at #%d: %v", repo.Key, kind, channelID, c.Number, err)
			return
		}
		if err != nil {
			log.Printf("cards: %s #%d: asking GitHub how it stands failed, its card left as it is: %v", repo.Key, c.Number, err)
			continue
		}
		if it.State != "open" {
			at := it.UpdatedAt
			if it.ClosedAt != nil {
				at = *it.ClosedAt
			}
			if now.Sub(at) >= cardKeep {
				if err := d.Remove(channelID, c.MessageID); err != nil && !isUnknownMessage(err) {
					log.Printf("cards: %s #%d: deleting its card %s failed, tried again next round: %v", repo.Key, c.Number, c.MessageID, err)
					continue
				}
				if err := st.DeleteCard(ctx, channelID, repo.Key, kind, c.Number); err != nil {
					log.Printf("cards: %s #%d: forgetting its deleted card failed: %v", repo.Key, c.Number, err)
				}
				continue
			}
		}
		if err := updateCard(ctx, st, dr, d, channelID, repo, kind, *it); github.IsLimit(err) {
			log.Printf("cards: %s %s in channel %s: the round ends at #%d: %v", repo.Key, kind, channelID, c.Number, err)
			return
		}
	}
}

// allSeen reports whether every card's item is among seen.
func allSeen(cards []store.TrackedCard, seen map[int]bool) bool {
	for _, c := range cards {
		if !seen[c.Number] {
			return false
		}
	}
	return true
}

// updateCard posts item's card, or draws it again when GitHub says it changed: moved to the end of the channel when
// its activity changed, else edited where it is. A card deleted by hand on Discord is posted again; a card that could
// not be drawn whole waits for the next round, as it was, and GitHub's error is returned; Discord's and the store's are
// logged here.
func updateCard(ctx context.Context, st *store.Store, dr cardDrawer, d cardDiscord, channelID string, repo store.Repo, kind string, it github.Issue) error {
	existing, err := st.GetCard(ctx, channelID, repo.Key, kind, it.Number)
	if err != nil {
		log.Printf("cards: %s #%d: reading its card failed: %v", repo.Key, it.Number, err)
		return nil
	}
	was := cardState{}
	if existing != nil {
		was = parseCardState(existing.StateHash)
	}
	updated := it.UpdatedAt.UTC().Format(time.RFC3339)
	if existing != nil && was.seen == updated {
		return nil
	}
	card, err := dr.drawCard(ctx, repo, kind, it)
	if err != nil {
		if !github.IsLimit(err) { // the round says that one, once
			log.Printf("cards: %s #%d: GitHub did not answer all a card needs, drawn next round: %v", repo.Key, it.Number, err)
		}
		return err
	}
	now := cardState{seen: updated, drawn: embedHash(card.embed), activity: card.activity}
	keep := func(messageID string) {
		if err := st.UpsertCard(ctx, store.TrackedCard{ChannelID: channelID, RepoKey: repo.Key, Kind: kind, Number: it.Number, MessageID: messageID, StateHash: now.String()}); err != nil {
			log.Printf("cards: %s #%d: keeping its card %s failed: %v", repo.Key, it.Number, messageID, err)
		}
	}
	post := func() (string, bool) {
		id, err := d.Post(channelID, card.embed)
		if err != nil {
			log.Printf("cards: %s #%d: posting its card in channel %s failed, tried again next round: %v", repo.Key, it.Number, channelID, err)
			return "", false
		}
		return id, true
	}
	switch {
	case existing == nil:
		if id, ok := post(); ok {
			keep(id)
		}
	case was.activity != "" && was.activity != now.activity:
		// Its activity: posted at the end, then the old card deleted.
		id, ok := post()
		if !ok {
			return nil
		}
		keep(id)
		if err := d.Remove(channelID, existing.MessageID); err != nil && !isUnknownMessage(err) {
			log.Printf("cards: %s #%d: deleting its card %s after the move failed: %v", repo.Key, it.Number, existing.MessageID, err)
		}
	case was.drawn != now.drawn:
		err := d.Edit(channelID, existing.MessageID, card.embed)
		switch {
		case err == nil:
			keep(existing.MessageID)
		case isUnknownMessage(err):
			if id, ok := post(); ok {
				keep(id)
			}
		default:
			log.Printf("cards: %s #%d: editing its card %s failed, tried again next round: %v", repo.Key, it.Number, existing.MessageID, err)
		}
	default:
		keep(existing.MessageID)
	}
	return nil
}

// purgeChannel deletes the messages of ours in channelID that keep holds none of, and webhooks', as far back as
// cardHistoryMost messages; people's messages stay. It says how many went and how many Discord refused.
func purgeChannel(d cardDiscord, channelID string, keep map[string]bool) {
	self := d.Self()
	deleted, refused, before := 0, 0, ""
	for looked := 0; looked < cardHistoryMost; {
		msgs, err := d.History(channelID, before)
		if err != nil {
			log.Printf("cards: reading channel %s's messages failed, its cleanup stops here: %v", channelID, err)
			break
		}
		if len(msgs) == 0 {
			break
		}
		for _, m := range msgs {
			looked++
			before = m.ID
			ours := m.Author != nil && m.Author.ID == self
			if keep[m.ID] || !(ours || m.WebhookID != "") {
				continue
			}
			if err := d.Remove(channelID, m.ID); err != nil && !isUnknownMessage(err) {
				refused++
				continue
			}
			deleted++
		}
	}
	if deleted > 0 || refused > 0 {
		log.Printf("cards: channel %s: deleted %d messages of ours or of webhooks no card keeps; Discord refused %d (a webhook's needs Manage Messages)", channelID, deleted, refused)
	}
}
