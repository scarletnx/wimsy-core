// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"log"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/ci"
	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/ha"
	"github.com/scarletnx/wimsy-core/internal/status"
	"github.com/scarletnx/wimsy-core/internal/store"
	"github.com/scarletnx/wimsy-core/internal/syncer"
)

// IRCForwarder forwards a Discord message from a bound channel to IRC.
type IRCForwarder interface {
	SendToIRC(ircChannel, author, text string) error
}

// Bot wraps discordgo with live slash-command config, CI dispatch, auto-linking, live cards, Tracer ingestion, and status alerts.
type Bot struct {
	cfg     *config.Config
	store   *store.Store
	gh      *github.Client
	syncer  *syncer.Syncer
	monitor *status.Monitor
	ha      *ha.Coordinator
	irc     IRCForwarder
	ci      *ci.Service

	mu      sync.Mutex
	session *discordgo.Session
	cancel  context.CancelFunc
}

func New(cfg *config.Config, st *store.Store, gh *github.Client, sy *syncer.Syncer, mon *status.Monitor, coord *ha.Coordinator) *Bot {
	return &Bot{
		cfg:     cfg,
		store:   st,
		gh:      gh,
		syncer:  sy,
		monitor: mon,
		ha:      coord,
	}
}

func (b *Bot) SetIRCForwarder(f IRCForwarder) {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.irc = f
}

func (b *Bot) SetCI(svc *ci.Service) {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.ci = svc
}

// IsConnected reports whether the Discord gateway session is currently open.
func (b *Bot) IsConnected() bool {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.session != nil
}

// PostCICard posts a live CI build embed to a Discord channel.
func (b *Bot) PostCICard(_ context.Context, channelID string, card ci.Card) (string, error) {
	b.mu.Lock()
	dg := b.session
	b.mu.Unlock()
	if dg == nil {
		return "", fmt.Errorf("discord session not connected")
	}
	msg, err := dg.ChannelMessageSendEmbed(channelID, ciCardToDiscordEmbed(card))
	if err != nil {
		return "", err
	}
	return msg.ID, nil
}

// EditCICard updates an existing Discord CI build embed in place.
func (b *Bot) EditCICard(_ context.Context, channelID, messageID string, card ci.Card) error {
	b.mu.Lock()
	dg := b.session
	b.mu.Unlock()
	if dg == nil {
		return fmt.Errorf("discord session not connected")
	}
	_, err := dg.ChannelMessageEditEmbed(channelID, messageID, ciCardToDiscordEmbed(card))
	return err
}

func ciCardToDiscordEmbed(card ci.Card) *discordgo.MessageEmbed {
	e := &discordgo.MessageEmbed{
		Title:       card.Title,
		Description: card.Description,
		URL:         card.URL,
		Color:       card.Color,
		Timestamp:   card.Timestamp,
	}
	if card.Footer != "" {
		e.Footer = &discordgo.MessageEmbedFooter{Text: card.Footer}
	}
	return e
}

// Start opens the Discord gateway session and registers `/wimsy` slash commands.
func (b *Bot) Start(parentCtx context.Context) error {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.session != nil || b.cfg.DiscordToken == "" {
		return nil
	}

	dg, err := discordgo.New("Bot " + b.cfg.DiscordToken)
	if err != nil {
		return fmt.Errorf("create discord session: %w", err)
	}
	dg.Identify.Intents = discordgo.IntentsGuilds | discordgo.IntentsGuildMessages | discordgo.IntentsMessageContent

	ctx, cancel := context.WithCancel(parentCtx)
	dg.AddHandler(func(s *discordgo.Session, m *discordgo.MessageCreate) {
		b.onMessageCreate(ctx, s, m)
	})
	dg.AddHandler(func(s *discordgo.Session, i *discordgo.InteractionCreate) {
		b.onInteractionCreate(ctx, s, i)
	})

	if err := dg.Open(); err != nil {
		cancel()
		return fmt.Errorf("open discord gateway: %w", err)
	}
	b.session = dg
	b.cancel = cancel

	if err := b.registerCommands(dg); err != nil {
		log.Printf("discord: register commands failed: %v", err)
	}

	go b.cardLoop(ctx)
	log.Printf("discord: connected as %s", dg.State.User.Username)
	return nil
}

// Stop closes the Discord gateway session cleanly (used when demoting to standby or shutting down).
func (b *Bot) Stop() {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.cancel != nil {
		b.cancel()
		b.cancel = nil
	}
	if b.session != nil {
		_ = b.session.Close()
		b.session = nil
		log.Printf("discord: disconnected")
	}
}

// SendStatusAlert posts a status UP/DOWN transition into all channels bound to status_alerts.
func (b *Bot) SendStatusAlert(ctx context.Context, tr status.Transition) {
	b.mu.Lock()
	dg := b.session
	b.mu.Unlock()
	if dg == nil {
		return
	}
	bindings, err := b.store.ListBindings(ctx, store.BindStatusAlerts)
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
	embed := &discordgo.MessageEmbed{
		Title:       "ScarletNX Status Update",
		Description: desc,
		Color:       color,
		Footer:      &discordgo.MessageEmbedFooter{Text: "Node: " + b.cfg.NodeName},
		Timestamp:   time.Now().UTC().Format(time.RFC3339),
	}
	for _, bind := range bindings {
		_, _ = dg.ChannelMessageSendEmbed(bind.ChannelID, embed)
	}
}

// ForwardFromIRC posts a bridged IRC message into all Discord channels bound to that IRC channel.
func (b *Bot) ForwardFromIRC(ctx context.Context, ircChannel, nick, text string) {
	b.mu.Lock()
	dg := b.session
	b.mu.Unlock()
	if dg == nil {
		return
	}
	enabled, _ := b.store.IsCommandEnabled(ctx, "irc")
	if !enabled {
		return
	}
	bindings, err := b.store.ListBindings(ctx, store.BindIRCBridge)
	if err != nil {
		return
	}
	// Sanitize @everyone/@here mentions from IRC
	safe := strings.ReplaceAll(text, "@everyone", "@\u200beveryone")
	safe = strings.ReplaceAll(safe, "@here", "@\u200bhere")
	for _, bind := range bindings {
		if strings.EqualFold(bind.Extra, ircChannel) {
			_, _ = dg.ChannelMessageSend(bind.ChannelID, fmt.Sprintf("**[IRC] <%s>** %s", nick, safe))
		}
	}
}

func (b *Bot) registerCommands(dg *discordgo.Session) error {
	cmd := &discordgo.ApplicationCommand{
		Name:        "wimsy",
		Description: "Configure and inspect Wimsy repos, channels, commands, CI dispatch, status, and sync",
		Options: []*discordgo.ApplicationCommandOption{
			{
				Type:        discordgo.ApplicationCommandOptionSubCommand,
				Name:        "config",
				Description: "Show all active repos, channel bindings, commands, status targets, and HA node state",
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommandGroup,
				Name:        "repo",
				Description: "Manage tracked GitHub repositories",
				Options: []*discordgo.ApplicationCommandOption{
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "add",
						Description: "Track a GitHub repository (e.g. scarletnx/xspe)",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "owner/name (e.g. scarletnx/xspe)", Required: true},
							{Type: discordgo.ApplicationCommandOptionString, Name: "alias", Description: "Short alias (e.g. xspe)", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "branch", Description: "Default branch (default: main)", Required: false},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "remove",
						Description: "Stop tracking a repository",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "owner/name or alias", Required: true},
						},
					},
				},
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommandGroup,
				Name:        "channel",
				Description: "Bind or unbind features to specific Discord channels",
				Options: []*discordgo.ApplicationCommandOption{
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "bind",
						Description: "Enable a feature in a channel (prs, issues, nightly, autolink, tracer_auto, irc_bridge, status_alerts)",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionChannel, Name: "channel", Description: "Target Discord channel", Required: true},
							{
								Type:        discordgo.ApplicationCommandOptionString,
								Name:        "kind",
								Description: "Feature type",
								Required:    true,
								Choices: []*discordgo.ApplicationCommandOptionChoice{
									{Name: "Open PR cards (prs)", Value: store.BindPRs},
									{Name: "Open Issue cards (issues)", Value: store.BindIssues},
									{Name: "Nightly & main builds (nightly)", Value: store.BindNightly},
									{Name: "Auto-link #123 mentions (autolink)", Value: store.BindAutolink},
									{Name: "Auto-ingest Tracer logs (tracer_auto)", Value: store.BindTracerAuto},
									{Name: "IRC bridge (irc_bridge)", Value: store.BindIRCBridge},
									{Name: "Status outage alerts (status_alerts)", Value: store.BindStatusAlerts},
									{Name: "Live CI build cards (ci_builds)", Value: store.BindCIBuilds},
								},
							},
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "Repository (owner/name or alias, e.g. xspe)", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "extra", Description: "Extra param (e.g. #irc-channel for irc_bridge)", Required: false},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "unbind",
						Description: "Disable a feature binding in a channel",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionChannel, Name: "channel", Description: "Target Discord channel", Required: true},
							{Type: discordgo.ApplicationCommandOptionString, Name: "kind", Description: "Feature type (empty = all)", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "Repo key (optional)", Required: false},
						},
					},
				},
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommandGroup,
				Name:        "command",
				Description: "Enable or disable Wimsy commands live",
				Options: []*discordgo.ApplicationCommandOption{
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "set",
						Description: "Enable or disable a command/module",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "name", Description: "Command name (autolink, nightly, release, cards, tracer, status, sync, irc, ci)", Required: true},
							{Type: discordgo.ApplicationCommandOptionBoolean, Name: "enabled", Description: "true to enable, false to disable", Required: true},
						},
					},
				},
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommandGroup,
				Name:        "status",
				Description: "Inspect or manage ScarletNX status monitors",
				Options: []*discordgo.ApplicationCommandOption{
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "show",
						Description: "Show current ScarletNX & infra status + HA node role",
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "add",
						Description: "Add or update an HTTP status check endpoint",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "name", Description: "Service name (e.g. ScarletNX Site)", Required: true},
							{Type: discordgo.ApplicationCommandOptionString, Name: "url", Description: "HTTP/HTTPS URL to probe", Required: true},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "remove",
						Description: "Remove a status check endpoint",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "name", Description: "Service name", Required: true},
						},
					},
				},
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommand,
				Name:        "sync",
				Description: "Trigger immediate GitHub -> Forgejo sync (git + issues + PRs)",
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommandGroup,
				Name:        "ci",
				Description: "Dispatch, inspect, and configure CI builds (owner default; per-person ACL)",
				Options: []*discordgo.ApplicationCommandOption{
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "status",
						Description: "Show recent CI jobs and statuses",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "Filter by repo (owner/name or alias)", Required: false},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "run",
						Description: "Dispatch a CI build (defaults to scarletnx/xspe in default CI channels, GitHub Actions)",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "Source repo (default: channel default or scarletnx/xspe)", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "ref", Description: "Branch, tag, or commit SHA (default: main)", Required: false},
							{
								Type:        discordgo.ApplicationCommandOptionString,
								Name:        "build_id",
								Description: "Build type (default: manual)",
								Required:    false,
								Choices: []*discordgo.ApplicationCommandOptionChoice{
									{Name: "manual", Value: "manual"},
									{Name: "pull_request", Value: "pull_request"},
									{Name: "main", Value: "main"},
									{Name: "nightly", Value: "nightly"},
									{Name: "tag", Value: "tag"},
									{Name: "test", Value: "test"},
								},
							},
							{Type: discordgo.ApplicationCommandOptionString, Name: "targets", Description: "Comma-separated target subset (e.g. linux-x64,android-a64)", Required: false},
							{
								Type:        discordgo.ApplicationCommandOptionString,
								Name:        "backend",
								Description: "CI backend (default: github)",
								Required:    false,
								Choices: []*discordgo.ApplicationCommandOptionChoice{
									{Name: "GitHub Actions (github)", Value: "github"},
									{Name: "Forgejo Actions (forgejo)", Value: "forgejo"},
									{Name: "Self-hosted LAN runners (lan)", Value: "lan"},
								},
							},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "cancel",
						Description: "Cancel an in-flight CI job by numeric ID",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionInteger, Name: "job_id", Description: "CI job numeric ID", Required: true},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "allow",
						Description: "Owner only: grant one person CI access by user ID",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "user_id", Description: "Discord or Fluxer numeric user ID", Required: true},
							{Type: discordgo.ApplicationCommandOptionString, Name: "note", Description: "Optional label/name", Required: false},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "revoke",
						Description: "Owner only: revoke one person's CI access by user ID",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "user_id", Description: "Discord or Fluxer numeric user ID", Required: true},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "pipeline-add",
						Description: "Owner only: add or update a CI webhook dispatch pipeline",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "name", Description: "Pipeline name (e.g. xspe-pr)", Required: true},
							{Type: discordgo.ApplicationCommandOptionString, Name: "repo", Description: "Source repo owner/name", Required: true},
							{Type: discordgo.ApplicationCommandOptionString, Name: "target_repo", Description: "Workflow repo owner/name (default: source repo)", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "event", Description: "Event kind: pull_request, main, tag, any", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "backend", Description: "github (default), forgejo, or lan", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "workflow", Description: "Workflow filename (default: dispatch-build.yml)", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "targets", Description: "Default comma-separated targets", Required: false},
							{Type: discordgo.ApplicationCommandOptionString, Name: "artifacts", Description: "Artifact host: github (default), forgejo, b2", Required: false},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "pipeline-remove",
						Description: "Owner only: remove a CI dispatch pipeline",
						Options: []*discordgo.ApplicationCommandOption{
							{Type: discordgo.ApplicationCommandOptionString, Name: "name", Description: "Pipeline name", Required: true},
						},
					},
					{
						Type:        discordgo.ApplicationCommandOptionSubCommand,
						Name:        "config",
						Description: "Show CI pipelines, per-person ACLs, and backend/artifact defaults",
					},
				},
			},
			{
				Type:        discordgo.ApplicationCommandOptionSubCommand,
				Name:        "link",
				Description: "Owner only: link a Fluxer user ID to a Discord user ID for unified ACLs & failover",
				Options: []*discordgo.ApplicationCommandOption{
					{Type: discordgo.ApplicationCommandOptionString, Name: "fluxer_id", Description: "Fluxer numeric user ID", Required: true},
					{Type: discordgo.ApplicationCommandOptionString, Name: "discord_id", Description: "Discord numeric user ID (default: yours)", Required: false},
				},
			},
		},
	}

	_, err := dg.ApplicationCommandCreate(dg.State.User.ID, b.cfg.DiscordGuildID, cmd)
	return err
}

func (b *Bot) onInteractionCreate(ctx context.Context, s *discordgo.Session, i *discordgo.InteractionCreate) {
	if i.Type != discordgo.InteractionApplicationCommand {
		return
	}
	data := i.ApplicationCommandData()
	if data.Name != "wimsy" || len(data.Options) == 0 {
		return
	}

	reply := func(msg string) {
		_ = s.InteractionRespond(i.Interaction, &discordgo.InteractionResponse{
			Type: discordgo.InteractionResponseChannelMessageWithSource,
			Data: &discordgo.InteractionResponseData{
				Content: msg,
				Flags:   discordgo.MessageFlagsEphemeral,
			},
		})
	}

	actorID, actorName := interactionActor(i)
	top := data.Options[0]
	if top.Name != "ci" && top.Name != "status" && !b.isAdminOrOwner(ctx, i, actorID) {
		reply(fmt.Sprintf("Only the owner (`%s`) or server managers can run `/wimsy %s`.", b.cfg.OwnerID, top.Name))
		return
	}

	switch top.Name {
	case "config":
		reply(b.FormatConfigSummary(ctx))

	case "repo":
		sub := top.Options[0]
		opts := optionMap(sub.Options)
		switch sub.Name {
		case "add":
			raw := opts["repo"].StringValue()
			parts := strings.SplitN(raw, "/", 2)
			if len(parts) != 2 {
				reply("Invalid repo format. Use `owner/name` (e.g. `scarletnx/xspe`).")
				return
			}
			alias, branch := "", "main"
			if v, ok := opts["alias"]; ok {
				alias = v.StringValue()
			}
			if v, ok := opts["branch"]; ok {
				branch = v.StringValue()
			}
			if err := b.store.UpsertRepo(ctx, parts[0], parts[1], alias, branch); err != nil {
				reply("Error adding repo: " + err.Error())
				return
			}
			reply(fmt.Sprintf("Tracked repo `%s/%s` (branch `%s`).", parts[0], parts[1], branch))
		case "remove":
			ok, err := b.store.RemoveRepo(ctx, opts["repo"].StringValue())
			if err != nil {
				reply("Error removing repo: " + err.Error())
				return
			}
			if !ok {
				reply("Repo not found.")
				return
			}
			reply("Removed repo `" + opts["repo"].StringValue() + "`.")
		}

	case "channel":
		sub := top.Options[0]
		opts := optionMap(sub.Options)
		ch := opts["channel"].ChannelValue(s)
		if ch == nil {
			reply("Invalid channel.")
			return
		}
		switch sub.Name {
		case "bind":
			kind := opts["kind"].StringValue()
			repoKey := ""
			if v, ok := opts["repo"]; ok {
				q := v.StringValue()
				if r, _ := b.store.ResolveRepo(ctx, q); r != nil {
					repoKey = r.Key
				} else {
					repoKey = strings.ToLower(q)
				}
			}
			extra := ""
			if v, ok := opts["extra"]; ok {
				extra = v.StringValue()
			}
			if err := b.store.AddBinding(ctx, ch.ID, kind, repoKey, extra); err != nil {
				reply("Error binding channel: " + err.Error())
				return
			}
			reply(fmt.Sprintf("Bound <#%s> -> `%s` (repo=`%s`, extra=`%s`).", ch.ID, kind, repoKey, extra))
		case "unbind":
			kind, repoKey := "", ""
			if v, ok := opts["kind"]; ok {
				kind = v.StringValue()
			}
			if v, ok := opts["repo"]; ok {
				repoKey = v.StringValue()
			}
			n, err := b.store.RemoveBinding(ctx, ch.ID, kind, repoKey)
			if err != nil {
				reply("Error unbinding: " + err.Error())
				return
			}
			reply(fmt.Sprintf("Removed %d binding(s) from <#%s>.", n, ch.ID))
		}

	case "command":
		sub := top.Options[0]
		opts := optionMap(sub.Options)
		name := opts["name"].StringValue()
		en := opts["enabled"].BoolValue()
		by := "admin"
		if i.Member != nil && i.Member.User != nil {
			by = i.Member.User.Username
		}
		if err := b.store.SetCommandEnabled(ctx, name, en, by); err != nil {
			reply("Error updating command: " + err.Error())
			return
		}
		state := "disabled"
		if en {
			state = "enabled"
		}
		reply(fmt.Sprintf("Command/module `%s` is now **%s**.", name, state))

	case "status":
		sub := top.Options[0]
		opts := optionMap(sub.Options)
		switch sub.Name {
		case "show":
			reply(b.FormatStatusSummary(ctx))
		case "add":
			if err := b.store.UpsertStatusTarget(ctx, opts["name"].StringValue(), opts["url"].StringValue(), 200); err != nil {
				reply("Error adding status target: " + err.Error())
				return
			}
			reply(fmt.Sprintf("Added status monitor `%s` -> `%s`.", opts["name"].StringValue(), opts["url"].StringValue()))
		case "remove":
			ok, err := b.store.RemoveStatusTarget(ctx, opts["name"].StringValue())
			if err != nil || !ok {
				reply("Status target not found.")
				return
			}
			reply("Removed status monitor `" + opts["name"].StringValue() + "`.")
		}

	case "sync":
		enabled, _ := b.store.IsCommandEnabled(ctx, "sync")
		if !enabled {
			reply("Sync command is currently disabled (`/wimsy command set sync true`).")
			return
		}
		reply("Starting GitHub -> Forgejo sync in background...")
		go func() {
			sum := b.syncer.RunOnce(context.Background())
			log.Printf("sync(manual): repos=%d issues=%d errs=%d", sum.ReposSynced, sum.IssuesSynced, len(sum.Errors))
		}()

	case "ci":
		if b.ci == nil {
			reply("CI dispatch service is not enabled on this node.")
			return
		}
		if len(top.Options) == 0 {
			reply("Specify a CI subcommand (`status`, `run`, `cancel`, `allow`, `revoke`, `pipeline-add`, `pipeline-remove`, `config`).")
			return
		}
		sub := top.Options[0]
		opts := optionMap(sub.Options)
		cmdArgs := ci.CommandArgs{
			Subcommand:   sub.Name,
			ActorID:      actorID,
			ActorName:    actorName,
			Platform:     "discord",
			ChannelID:    i.ChannelID,
			Repo:         optStr(opts, "repo"),
			Ref:          optStr(opts, "ref"),
			BuildID:      optStr(opts, "build_id"),
			Targets:      optStr(opts, "targets"),
			Backend:      optStr(opts, "backend"),
			ArtifactHost: optStr(opts, "artifacts"),
			TargetRepo:   optStr(opts, "target_repo"),
			Workflow:     optStr(opts, "workflow"),
			PipelineName: optStr(opts, "name"),
			EventKind:    optStr(opts, "event"),
			UserID:       optStr(opts, "user_id"),
			Note:         optStr(opts, "note"),
		}
		if v, ok := opts["job_id"]; ok {
			cmdArgs.JobID = v.IntValue()
		}
		reply(b.ci.HandleCommand(ctx, cmdArgs))

	case "link":
		if b.ci == nil || !b.ci.IsOwner(ctx, actorID, "discord") {
			reply(fmt.Sprintf("Only the owner (`%s`) can link Fluxer <-> Discord accounts.", b.cfg.OwnerID))
			return
		}
		opts := optionMap(top.Options)
		fluxID := optStr(opts, "fluxer_id")
		discID := optStr(opts, "discord_id")
		if discID == "" {
			discID = actorID
		}
		if err := b.store.LinkAccount(ctx, fluxID, discID); err != nil {
			reply("Error linking account: " + err.Error())
			return
		}
		reply(fmt.Sprintf("Linked Fluxer `%s` <-> Discord `%s`.", fluxID, discID))
	}
}

func interactionActor(i *discordgo.InteractionCreate) (string, string) {
	if i.Member != nil && i.Member.User != nil {
		return i.Member.User.ID, i.Member.User.Username
	}
	if i.User != nil {
		return i.User.ID, i.User.Username
	}
	return "", ""
}

func (b *Bot) isAdminOrOwner(ctx context.Context, i *discordgo.InteractionCreate, actorID string) bool {
	if actorID != "" && actorID == b.cfg.OwnerID {
		return true
	}
	if i.Member != nil && (i.Member.Permissions&discordgo.PermissionManageServer != 0 || i.Member.Permissions&discordgo.PermissionAdministrator != 0) {
		return true
	}
	if i.Member != nil && len(b.cfg.AdminRoleIDs) > 0 {
		for _, r := range i.Member.Roles {
			for _, adm := range b.cfg.AdminRoleIDs {
				if r == adm {
					return true
				}
			}
		}
	}
	_ = ctx
	return false
}

func optStr(opts map[string]*discordgo.ApplicationCommandInteractionDataOption, key string) string {
	if v, ok := opts[key]; ok {
		return v.StringValue()
	}
	return ""
}

func (b *Bot) FormatConfigSummary(ctx context.Context) string {
	var sb strings.Builder
	st := b.ha.State()
	sb.WriteString(fmt.Sprintf("**Wimsy Config** (node=`%s`, role=`%s`, active=`%v`)\n\n", st.NodeName, st.Role, st.Active))

	repos, _ := b.store.ListRepos(ctx)
	sb.WriteString("**Tracked Repos:**\n")
	if len(repos) == 0 {
		sb.WriteString("- *(none — add with `/wimsy repo add scarletnx/xspe`)*\n")
	}
	for _, r := range repos {
		sb.WriteString(fmt.Sprintf("- `%s` (alias: `%s`, branch: `%s`)\n", r.Key, r.Alias, r.DefaultBranch))
	}

	binds, _ := b.store.ListBindings(ctx, "")
	sb.WriteString("\n**Channel Bindings:**\n")
	if len(binds) == 0 {
		sb.WriteString("- *(none — add with `/wimsy channel bind`)*\n")
	}
	for _, bd := range binds {
		sb.WriteString(fmt.Sprintf("- <#%s>: `%s`", bd.ChannelID, bd.Kind))
		if bd.RepoKey != "" {
			sb.WriteString(fmt.Sprintf(" repo=`%s`", bd.RepoKey))
		}
		if bd.Extra != "" {
			sb.WriteString(fmt.Sprintf(" extra=`%s`", bd.Extra))
		}
		sb.WriteString("\n")
	}

	cmds, _ := b.store.ListCommands(ctx)
	sb.WriteString("\n**Commands:** ")
	var parts []string
	for _, c := range cmds {
		mark := "on"
		if !c.Enabled {
			mark = "off"
		}
		parts = append(parts, fmt.Sprintf("`%s:%s`", c.Name, mark))
	}
	sb.WriteString(strings.Join(parts, " "))
	return sb.String()
}

func (b *Bot) FormatStatusSummary(ctx context.Context) string {
	var sb strings.Builder
	st := b.ha.State()
	sb.WriteString(fmt.Sprintf("**ScarletNX Status** (node=`%s` role=`%s` active=`%v`)\n", st.NodeName, st.Role, st.Active))
	sb.WriteString(fmt.Sprintf("Web status page: %s/status\n\n", b.cfg.PublicURL))
	targets, _ := b.store.ListStatusTargets(ctx)
	if len(targets) == 0 {
		sb.WriteString("*(No status endpoints configured yet — add with `/wimsy status add`)*")
		return sb.String()
	}
	for _, t := range targets {
		icon := "🔴"
		if t.LastOK {
			icon = "🟢"
		}
		sb.WriteString(fmt.Sprintf("%s **%s** — HTTP %d (%dms)\n", icon, t.Name, t.LastCode, t.LastLatencyMs))
	}
	return sb.String()
}

func (b *Bot) onMessageCreate(ctx context.Context, s *discordgo.Session, m *discordgo.MessageCreate) {
	if m.Author == nil || m.Author.ID == s.State.User.ID || m.WebhookID != "" {
		return
	}

	// 1. IRC Bridge forwarding (for non-bot messages in irc_bridge bound channels)
	if !m.Author.Bot && b.irc != nil {
		if ok, _ := b.store.IsCommandEnabled(ctx, "irc"); ok {
			binds, _ := b.store.ListBindings(ctx, store.BindIRCBridge)
			for _, bind := range binds {
				if bind.ChannelID == m.ChannelID && bind.Extra != "" && strings.TrimSpace(m.Content) != "" {
					_ = b.irc.SendToIRC(bind.Extra, m.Author.Username, m.Content)
				}
			}
		}
	}

	// 2. Tracer auto-ingest on log attachments (no RecompReady)
	if len(m.Attachments) > 0 {
		if ok, _ := b.store.IsCommandEnabled(ctx, "tracer"); ok {
			binds, _ := b.store.ListBindings(ctx, store.BindTracerAuto)
			for _, bind := range binds {
				if bind.ChannelID == m.ChannelID {
					b.handleTracerAttachments(ctx, s, m)
					break
				}
			}
		}
	}

	// 3. !wimsy ci ... / !nightly / !release bang commands
	if !m.Author.Bot {
		prefix := b.cfg.FluxerPrefix
		if prefix == "" {
			prefix = "!wimsy"
		}
		trimmed := strings.TrimSpace(m.Content)
		if b.ci != nil && (strings.EqualFold(trimmed, prefix) || strings.HasPrefix(strings.ToLower(trimmed), strings.ToLower(prefix)+" ")) {
			tokens := strings.Fields(trimmed)
			if len(tokens) > 1 {
				if args, ok := ci.ParseTextCommand(tokens[1:]); ok {
					args.ActorID = m.Author.ID
					args.ActorName = m.Author.Username
					args.Platform = "discord"
					args.ChannelID = m.ChannelID
					out := b.ci.HandleCommand(ctx, args)
					_, _ = s.ChannelMessageSendReply(m.ChannelID, out, m.Reference())
					return
				}
			}
		}
		if cmd, repoQ, prNum := ParseBangCommand(m.Content); cmd != "" {
			if ok, _ := b.store.IsCommandEnabled(ctx, cmd); ok {
				b.handleBangCommand(ctx, s, m, cmd, repoQ, prNum)
				return
			}
		}
	}

	// 4. Issue/PR auto-link (#123, xspe#52)
	if ok, _ := b.store.IsCommandEnabled(ctx, "autolink"); ok {
		if m.Author.Bot {
			// Allow bot messages only in explicitly bound autolink channels
			allowed := false
			binds, _ := b.store.ListBindings(ctx, store.BindAutolink)
			for _, bind := range binds {
				if bind.ChannelID == m.ChannelID {
					allowed = true
					break
				}
			}
			if !allowed {
				return
			}
		}
		refs := ParseIssueRefs(m.Content, 5)
		if len(refs) > 0 {
			b.handleIssueRefs(ctx, s, m, refs)
		}
	}
}

func (b *Bot) handleIssueRefs(ctx context.Context, s *discordgo.Session, m *discordgo.MessageCreate, refs []IssueRef) {
	repos, err := b.store.ListRepos(ctx)
	if err != nil || len(repos) == 0 {
		return
	}
	defaultRepo := repos[0]
	var lines []string
	for _, ref := range refs {
		target := &defaultRepo
		if ref.RepoQuery != "" {
			resolved, _ := b.store.ResolveRepo(ctx, ref.RepoQuery)
			if resolved == nil {
				continue
			}
			target = resolved
		}
		iss, err := b.gh.GetIssue(ctx, target.Owner, target.Name, ref.Number)
		if err != nil {
			continue
		}
		kind := "Issue"
		if iss.IsPR() {
			kind = "PR"
		}
		lines = append(lines, fmt.Sprintf("**%s#%d** (%s · %s): [%s](%s)", target.Alias, iss.Number, kind, iss.State, iss.Title, iss.HTMLURL))
	}
	if len(lines) > 0 {
		_, _ = s.ChannelMessageSendReply(m.ChannelID, strings.Join(lines, "\n"), m.Reference())
	}
}

func (b *Bot) handleBangCommand(ctx context.Context, s *discordgo.Session, m *discordgo.MessageCreate, cmd, repoQ string, _ int) {
	repos, err := b.store.ListRepos(ctx)
	if err != nil || len(repos) == 0 {
		return
	}
	target := &repos[0]
	if repoQ != "" {
		if r, _ := b.store.ResolveRepo(ctx, repoQ); r != nil {
			target = r
		}
	}
	releases, err := b.gh.ListReleases(ctx, target.Owner, target.Name, 5)
	if err != nil || len(releases) == 0 {
		_, _ = s.ChannelMessageSendReply(m.ChannelID, fmt.Sprintf("No releases found for `%s`.", target.Key), m.Reference())
		return
	}
	chosen := releases[0]
	if cmd == "release" {
		for _, r := range releases {
			if !r.Prerelease && !r.Draft {
				chosen = r
				break
			}
		}
	}
	var sb strings.Builder
	sb.WriteString(fmt.Sprintf("**%s %s**\n%s\n", target.Alias, chosen.TagName, chosen.HTMLURL))
	for idx, a := range chosen.Assets {
		if idx >= 6 {
			break
		}
		sb.WriteString(fmt.Sprintf("- [%s](%s) (%.1f MB)\n", a.Name, a.BrowserDownloadURL, float64(a.Size)/(1024*1024)))
	}
	_, _ = s.ChannelMessageSendReply(m.ChannelID, sb.String(), m.Reference())
}

func (b *Bot) handleTracerAttachments(ctx context.Context, s *discordgo.Session, m *discordgo.MessageCreate) {
	var logURL string
	var atts []string
	for _, a := range m.Attachments {
		atts = append(atts, a.URL)
		lower := strings.ToLower(a.Filename)
		if logURL == "" && (strings.HasSuffix(lower, ".log") || strings.HasSuffix(lower, ".txt")) && a.Size < 10<<20 {
			logURL = a.URL
		}
	}
	if logURL == "" {
		return
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, logURL, nil)
	if err != nil {
		return
	}
	resp, err := (&http.Client{Timeout: 15 * time.Second}).Do(req)
	if err != nil {
		return
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 32*1024))
	excerpt := strings.TrimSpace(string(raw))
	if len(excerpt) > 2000 {
		excerpt = excerpt[len(excerpt)-2000:]
	}

	title := strings.TrimSpace(m.Content)
	if title == "" {
		title = "Log report"
	}
	if len(title) > 120 {
		title = title[:120]
	}

	id, err := b.store.CreateReport(ctx, store.Report{
		GameTag:     "general",
		Title:       title,
		Outcome:     "captured",
		Summary:     fmt.Sprintf("%d attachment(s) from Discord", len(atts)),
		LogExcerpt:  excerpt,
		ChannelID:   m.ChannelID,
		MessageID:   m.ID,
		Attachments: atts,
	})
	if err != nil {
		return
	}
	_, _ = s.ChannelMessageSendReply(m.ChannelID,
		fmt.Sprintf("Tracer report #%d saved: %s/reports/%d", id, b.cfg.PublicURL, id), m.Reference())
}

func (b *Bot) cardLoop(ctx context.Context) {
	ticker := time.NewTicker(b.cfg.CardInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			if ok, _ := b.store.IsCommandEnabled(ctx, "cards"); ok {
				b.refreshCards(ctx)
			}
		}
	}
}

func (b *Bot) refreshCards(ctx context.Context) {
	b.mu.Lock()
	dg := b.session
	b.mu.Unlock()
	if dg == nil {
		return
	}
	for _, bindKind := range []string{store.BindPRs, store.BindIssues} {
		binds, err := b.store.ListBindings(ctx, bindKind)
		if err != nil {
			continue
		}
		for _, bind := range binds {
			if bind.RepoKey == "" {
				continue
			}
			repo, err := b.store.ResolveRepo(ctx, bind.RepoKey)
			if err != nil || repo == nil {
				continue
			}
			items, err := b.gh.ListIssues(ctx, repo.Owner, repo.Name, "open", 30)
			if err != nil {
				continue
			}
			for _, it := range items {
				if bindKind == store.BindPRs && !it.IsPR() {
					continue
				}
				if bindKind == store.BindIssues && it.IsPR() {
					continue
				}
				hash := cardHash(it)
				existing, _ := b.store.GetCard(ctx, bind.ChannelID, repo.Key, bindKind, it.Number)
				if existing != nil && existing.StateHash == hash {
					continue
				}
				embed := &discordgo.MessageEmbed{
					Title: fmt.Sprintf("[%s] #%d %s", repo.Alias, it.Number, it.Title),
					URL:   it.HTMLURL,
					Color: 0x2da44e,
					Footer: &discordgo.MessageEmbedFooter{
						Text: fmt.Sprintf("Author: %s · State: %s", it.User.Login, it.State),
					},
				}
				if existing == nil {
					msg, err := dg.ChannelMessageSendEmbed(bind.ChannelID, embed)
					if err == nil {
						_ = b.store.UpsertCard(ctx, store.TrackedCard{
							ChannelID: bind.ChannelID,
							RepoKey:   repo.Key,
							Kind:      bindKind,
							Number:    it.Number,
							MessageID: msg.ID,
							StateHash: hash,
						})
					}
				} else {
					if _, err := dg.ChannelMessageEditEmbed(bind.ChannelID, existing.MessageID, embed); err == nil {
						existing.StateHash = hash
						_ = b.store.UpsertCard(ctx, *existing)
					}
				}
			}
		}
	}
}

func cardHash(it github.Issue) string {
	h := sha256.New()
	h.Write([]byte(it.Title))
	h.Write([]byte(it.State))
	for _, l := range it.Labels {
		h.Write([]byte(l.Name))
	}
	return hex.EncodeToString(h.Sum(nil))[:16]
}

func optionMap(opts []*discordgo.ApplicationCommandInteractionDataOption) map[string]*discordgo.ApplicationCommandInteractionDataOption {
	m := make(map[string]*discordgo.ApplicationCommandInteractionDataOption, len(opts))
	for _, o := range opts {
		m[o.Name] = o
	}
	return m
}
