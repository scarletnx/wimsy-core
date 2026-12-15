// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"context"
	"fmt"
	"log"
	"regexp"
	"strings"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/ci"
	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/discord"
	"github.com/scarletnx/wimsy-core/internal/fluxer"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/status"
	"github.com/scarletnx/wimsy-core/internal/store"
	"github.com/scarletnx/wimsy-core/internal/syncer"
)

// multiCardPoster posts/edits CI cards on Discord when connected and fails over seamlessly to Fluxer.
type multiCardPoster struct {
	discord *discord.Bot
	fluxer  *fluxer.Client
}

func (m *multiCardPoster) PostCICard(ctx context.Context, channelID string, card ci.Card) (string, error) {
	if m.discord != nil && m.discord.IsConnected() {
		if id, err := m.discord.PostCICard(ctx, channelID, card); err == nil {
			return "discord:" + id, nil
		}
	}
	if m.fluxer != nil && m.fluxer.IsConnected() {
		msg, err := m.fluxer.SendMessage(ctx, channelID, fluxer.MessagePayload{
			Embeds: []fluxer.Embed{ciCardToFluxerEmbed(card)},
		})
		if err != nil {
			return "", err
		}
		return "fluxer:" + msg.ID, nil
	}
	return "", fmt.Errorf("no connected Discord or Fluxer transport")
}

func (m *multiCardPoster) EditCICard(ctx context.Context, channelID, messageID string, card ci.Card) error {
	if strings.HasPrefix(messageID, "fluxer:") {
		if m.fluxer != nil && m.fluxer.IsConnected() {
			_, err := m.fluxer.EditMessage(ctx, channelID, strings.TrimPrefix(messageID, "fluxer:"), fluxer.MessagePayload{
				Embeds: []fluxer.Embed{ciCardToFluxerEmbed(card)},
			})
			return err
		}
		return fmt.Errorf("fluxer transport not connected")
	}
	rawID := strings.TrimPrefix(messageID, "discord:")
	if m.discord != nil && m.discord.IsConnected() {
		return m.discord.EditCICard(ctx, channelID, rawID, card)
	}
	// Seamless failover: if Discord went down, post a fresh status update on Fluxer instead of dropping it
	if m.fluxer != nil && m.fluxer.IsConnected() {
		_, err := m.fluxer.SendMessage(ctx, channelID, fluxer.MessagePayload{
			Embeds: []fluxer.Embed{ciCardToFluxerEmbed(card)},
		})
		return err
	}
	return fmt.Errorf("no connected Discord or Fluxer transport")
}

func ciCardToFluxerEmbed(card ci.Card) fluxer.Embed {
	e := fluxer.Embed{
		Title:       card.Title,
		Description: card.Description,
		URL:         card.URL,
		Color:       card.Color,
		Timestamp:   card.Timestamp,
	}
	if card.Footer != "" {
		e.Footer = &fluxer.EmbedFooter{Text: card.Footer}
	}
	return e
}

// customEmoji is a Discord custom emoji as a message writes it; Fluxer shows its text, so it goes.
var customEmoji = regexp.MustCompile(`<a?:[A-Za-z0-9_]+:[0-9]+> ?`)

// discordEmbedToFluxer is a Discord embed (the replies and answers internal/discord draws) as Fluxer takes it.
func discordEmbedToFluxer(e *discordgo.MessageEmbed) fluxer.Embed {
	out := fluxer.Embed{
		Title:       e.Title,
		Description: customEmoji.ReplaceAllString(e.Description, ""),
		URL:         e.URL,
		Color:       e.Color,
		Timestamp:   e.Timestamp,
	}
	for _, f := range e.Fields {
		out.Fields = append(out.Fields, fluxer.EmbedField{Name: f.Name, Value: customEmoji.ReplaceAllString(f.Value, ""), Inline: f.Inline})
	}
	if e.Footer != nil && e.Footer.Text != "" {
		out.Footer = &fluxer.EmbedFooter{Text: e.Footer.Text}
	}
	return out
}

// handleFluxerMessage gives Fluxer full command parity with Discord without any fluxcord patches.
func handleFluxerMessage(
	ctx context.Context,
	cfg *config.Config,
	st *store.Store,
	gh *github.Client,
	sy *syncer.Syncer,
	bot *discord.Bot,
	ciSvc *ci.Service,
	flx *fluxer.Client,
	msg fluxer.Message,
) {
	if msg.Author.Bot || msg.WebhookID != "" {
		return
	}
	reply := func(text string) {
		_, err := flx.SendMessage(ctx, msg.ChannelID, fluxer.MessagePayload{
			Content: text,
			MessageReference: &fluxer.MessageReference{
				MessageID: msg.ID,
				ChannelID: msg.ChannelID,
			},
		})
		if err != nil {
			log.Printf("fluxer: reply error in %s: %v", msg.ChannelID, err)
		}
	}

	replyEmbed := func(e *discordgo.MessageEmbed) {
		_, err := flx.SendMessage(ctx, msg.ChannelID, fluxer.MessagePayload{
			Embeds:           []fluxer.Embed{discordEmbedToFluxer(e)},
			MessageReference: &fluxer.MessageReference{MessageID: msg.ID, ChannelID: msg.ChannelID},
			AllowedMentions:  map[string]any{"parse": []string{}},
		})
		if err != nil {
			log.Printf("fluxer: reply error in %s: %v", msg.ChannelID, err)
		}
	}

	prefix := strings.ToLower(strings.TrimSpace(cfg.FluxerPrefix))
	if prefix == "" {
		prefix = "!wimsy"
	}
	trimmed := strings.TrimSpace(msg.Content)
	lower := strings.ToLower(trimmed)

	// 1. `!wimsy ...` unified commands (CI, status, config, link, sync, help)
	if lower == prefix || strings.HasPrefix(lower, prefix+" ") {
		tokens := strings.Fields(trimmed)
		if len(tokens) < 2 {
			reply(fmt.Sprintf("Wimsy on Fluxer: `%s ci status|run|cancel|allow|revoke|pipeline-add|pipeline-remove|config`, `%s status`, `%s config`, `%s link <fluxer_id> [discord_id]`.", prefix, prefix, prefix, prefix))
			return
		}
		if args, ok := ci.ParseTextCommand(tokens[1:]); ok {
			args.ActorID = msg.Author.ID
			args.ActorName = msg.Author.DisplayName()
			args.Platform = "fluxer"
			args.ChannelID = msg.ChannelID
			reply(ciSvc.HandleCommand(ctx, args))
			return
		}
		switch strings.ToLower(tokens[1]) {
		case "status":
			reply(bot.FormatStatusSummary(ctx))
		case "config":
			if !ciSvc.IsOwner(ctx, msg.Author.ID, "fluxer") {
				reply(fmt.Sprintf("Only the owner (`%s`) can inspect full Wimsy config.", cfg.OwnerID))
				return
			}
			reply(bot.FormatConfigSummary(ctx))
		case "link":
			if !ciSvc.IsOwner(ctx, msg.Author.ID, "fluxer") {
				reply(fmt.Sprintf("Only the owner (`%s`) can link Fluxer <-> Discord accounts.", cfg.OwnerID))
				return
			}
			if len(tokens) < 3 {
				reply(fmt.Sprintf("Usage: `%s link <fluxer_id> [discord_id]`", prefix))
				return
			}
			fluxID := tokens[2]
			discID := cfg.OwnerID
			if len(tokens) > 3 {
				discID = tokens[3]
			}
			if err := st.LinkAccount(ctx, fluxID, discID); err != nil {
				reply("Error linking account: " + err.Error())
				return
			}
			reply(fmt.Sprintf("Linked Fluxer `%s` <-> Discord `%s`.", fluxID, discID))
		case "sync":
			if !ciSvc.IsOwner(ctx, msg.Author.ID, "fluxer") {
				reply(fmt.Sprintf("Only the owner (`%s`) can trigger sync.", cfg.OwnerID))
				return
			}
			reply("Starting GitHub -> Forgejo sync in background...")
			go func() {
				sum := sy.RunOnce(context.Background())
				log.Printf("sync(fluxer): repos=%d issues=%d errs=%d", sum.ReposSynced, sum.IssuesSynced, len(sum.Errors))
			}()
		default:
			reply(fmt.Sprintf("Unknown command `%s`. Try `%s ci status`, `%s status`, or `%s config`.", tokens[1], prefix, prefix, prefix))
		}
		return
	}

	// 2. `!nightly` / `!release` bang commands on Fluxer
	if cmd, repoQ, _ := discord.ParseBangCommand(trimmed); cmd != "" {
		if ok, _ := st.IsCommandEnabled(ctx, cmd); ok {
			repoKey := fluxerRepo(ctx, cfg, st, repoQ)
			parts := strings.SplitN(repoKey, "/", 2)
			if len(parts) == 2 {
				rels, err := gh.ListReleases(ctx, parts[0], parts[1], 5)
				if err != nil || len(rels) == 0 {
					reply(fmt.Sprintf("No releases found for `%s`.", repoKey))
					return
				}
				chosen := rels[0]
				if cmd == "release" {
					for _, r := range rels {
						if !r.Prerelease && !r.Draft {
							chosen = r
							break
						}
					}
				}
				reply(fmt.Sprintf("**%s %s**\n%s", repoKey, chosen.TagName, chosen.HTMLURL))
			}
			return
		}
	}

	// 3. `#123` / `xspe#42` autolinking on Fluxer, the same reply as on Discord
	if ok, _ := st.IsCommandEnabled(ctx, "autolink"); ok {
		if e := bot.LinkEmbed(ctx, trimmed); e != nil {
			replyEmbed(e)
		}
	}
}

func fluxerRepo(ctx context.Context, cfg *config.Config, st *store.Store, query string) string {
	if query != "" {
		if r, _ := st.ResolveRepo(ctx, query); r != nil {
			return r.Key
		}
		return ""
	}
	def, reason := discord.DefaultRepo(ctx, st, cfg.DefaultRepo)
	if def == nil {
		log.Printf("fluxer: links: %s", reason)
		return ""
	}
	return def.Key
}

func sendFluxerStatusAlert(ctx context.Context, cfg *config.Config, st *store.Store, flx *fluxer.Client, tr status.Transition) {
	if flx == nil || !flx.IsConnected() {
		return
	}
	bindings, err := st.ListBindings(ctx, store.BindStatusAlerts)
	if err != nil {
		return
	}
	emoji := "🔴 DOWN"
	color := 0xd93025
	if tr.NowOK {
		emoji = "🟢 UP"
		color = 0x1e8e3e
	}
	desc := fmt.Sprintf("**%s** (`%s`) is now **%s**", tr.Target.Name, tr.Target.URL, emoji)
	if tr.ErrMsg != "" {
		desc += fmt.Sprintf("\nDetails: `%s`", tr.ErrMsg)
	}
	emb := fluxer.Embed{
		Title:       "ScarletNX Status Update",
		Description: desc,
		Color:       color,
		Footer:      &fluxer.EmbedFooter{Text: "Node: " + cfg.NodeName},
	}
	for _, b := range bindings {
		if strings.HasPrefix(b.Extra, "fluxer:") {
			ch := strings.TrimPrefix(b.Extra, "fluxer:")
			_, _ = flx.SendMessage(ctx, ch, fluxer.MessagePayload{Embeds: []fluxer.Embed{emb}})
		}
	}
}
