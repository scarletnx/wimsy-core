// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"log"

	"github.com/scarletnx/wimsy-core/internal/store"
)

// The edge channel's card: the repository's edge build (its rolling `edge` prerelease, which xspe's dist workflow
// updates at each push to main, or the newest main-<commit>), drawn as the nightly channel's second card is (its commit,
// its changes since the nightly, its downloads; while there is none, the newest push's run), in a channel of its own.
// It is edited where it is as edge moves, as a push to main comes many times a day, and posted again if deleted by
// hand. The nightly binding is left as it is.

const (
	edgeTitle = "Edge build (main): the newest, may be less stable"
	edgeCard  = 1 // the edge card's number among the edge channel's tracked cards
)

// syncEdge brings channelID's edge card of repo to what GitHub says now.
func (b *Bot) syncEdge(ctx context.Context, d cardDiscord, channelID string, repo store.Repo) {
	_, main, _, err := b.nightlyEmbeds(ctx, repo)
	if err != nil {
		log.Printf("cards: %s's edge channel %s: GitHub did not answer all the card needs, drawn next round: %v", repo.Key, channelID, err)
		return
	}
	e := *main
	e.Title = edgeTitle
	card, err := b.store.GetCard(ctx, channelID, repo.Key, store.BindEdge, edgeCard)
	if err != nil {
		log.Printf("cards: %s's edge channel %s: reading its card failed: %v", repo.Key, channelID, err)
		return
	}
	hash := embedHash(&e)
	keep := func(id string) {
		st := cardState{drawn: hash}
		if err := b.store.UpsertCard(ctx, store.TrackedCard{ChannelID: channelID, RepoKey: repo.Key, Kind: store.BindEdge, Number: edgeCard, MessageID: id, StateHash: st.String()}); err != nil {
			log.Printf("cards: keeping edge channel %s's card %s failed: %v", channelID, id, err)
		}
	}
	post := func() {
		id, err := d.Post(channelID, &e)
		if err != nil {
			log.Printf("cards: posting edge channel %s's card failed, tried again next round: %v", channelID, err)
			return
		}
		keep(id)
	}
	switch {
	case card == nil:
		post()
	case parseCardState(card.StateHash).drawn != hash:
		err := d.Edit(channelID, card.MessageID, &e)
		switch {
		case err == nil:
			keep(card.MessageID)
		case isUnknownMessage(err):
			post()
		default:
			log.Printf("cards: editing edge channel %s's card failed, tried again next round: %v", channelID, err)
		}
	}
}
