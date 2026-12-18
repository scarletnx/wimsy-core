// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"context"
	"fmt"
	"log"
	"os"
	"os/signal"
	"sync"
	"syscall"
	"time"

	"github.com/scarletnx/wimsy-core/internal/ci"
	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/discord"
	"github.com/scarletnx/wimsy-core/internal/fluxer"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/ha"
	"github.com/scarletnx/wimsy-core/internal/irc"
	"github.com/scarletnx/wimsy-core/internal/status"
	"github.com/scarletnx/wimsy-core/internal/store"
	"github.com/scarletnx/wimsy-core/internal/syncer"
	"github.com/scarletnx/wimsy-core/internal/web"
)

const version = "2.1.0-go"

func main() {
	cmd := "run"
	if len(os.Args) > 1 {
		cmd = os.Args[1]
	}
	switch cmd {
	case "version", "-v", "--version":
		fmt.Println("wimsy", version)
		return
	case "run", "sync-once":
	default:
		fmt.Fprintf(os.Stderr, "usage: wimsy [run|sync-once|version]\n")
		os.Exit(2)
	}

	cfg, err := config.Load()
	if err != nil {
		log.Fatalf("config error: %v", err)
	}
	st, err := store.Open(cfg.DBPath)
	if err != nil {
		log.Fatalf("store error: %v", err)
	}
	defer st.Close()

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()
	if err := discord.TrackDefaultRepo(ctx, st, cfg.DefaultRepo); err != nil {
		log.Fatalf("tracking WIMSY_DEFAULT_REPO %s: %v", cfg.DefaultRepo, err)
	}

	gh := github.New(cfg.GitHubToken)
	sy := syncer.New(gh, st, cfg.ForgejoTargets, cfg.SyncOrgs, cfg.GitHubToken)

	if cmd == "sync-once" {
		sum := sy.RunOnce(ctx)
		log.Printf("sync-once complete: repos=%d issues=%d errors=%d", sum.ReposSynced, sum.IssuesSynced, len(sum.Errors))
		for _, e := range sum.Errors {
			log.Printf("  error: %s", e)
		}
		if len(sum.Errors) > 0 {
			os.Exit(1)
		}
		return
	}

	var (
		bot       *discord.Bot
		flx       *fluxer.Client
		ciSvc     *ci.Service
		ircBridge *irc.Bridge
		activeMu  sync.Mutex
		activeCtx context.Context
		activeCan context.CancelFunc
	)

	mon := status.New(st, func(tr status.Transition) {
		if bot != nil {
			bot.SendStatusAlert(ctx, tr)
		}
		if flx != nil {
			sendFluxerStatusAlert(ctx, cfg, st, flx, tr)
		}
	})

	startActive := func() {
		activeMu.Lock()
		defer activeMu.Unlock()
		if activeCan != nil {
			return
		}
		activeCtx, activeCan = context.WithCancel(ctx)
		// Start Discord and Fluxer independently so Fluxer operates seamlessly if Discord is offline;
		// Discord's gateway is tried again until it opens (a boot before DNS left it closed for hours)
		go bot.StartRetry(activeCtx)
		if flx != nil {
			if err := flx.Start(activeCtx); err != nil {
				log.Printf("fluxer start error: %v", err)
			}
		}
		if ircBridge != nil {
			ircBridge.Start(activeCtx)
		}
		// Background GitHub -> Forgejo sync loop (runs only on active node)
		if len(cfg.ForgejoTargets) > 0 {
			go func(c context.Context) {
				ticker := time.NewTicker(cfg.SyncInterval)
				defer ticker.Stop()
				for {
					select {
					case <-c.Done():
						return
					case <-ticker.C:
						if ok, _ := st.IsCommandEnabled(c, "sync"); ok {
							sum := sy.RunOnce(c)
							log.Printf("sync: repos=%d issues=%d errs=%d", sum.ReposSynced, sum.IssuesSynced, len(sum.Errors))
						}
					}
				}
			}(activeCtx)
		}
	}

	stopActive := func() {
		activeMu.Lock()
		defer activeMu.Unlock()
		if activeCan != nil {
			activeCan()
			activeCan = nil
		}
		if bot != nil {
			bot.Stop()
		}
		if flx != nil {
			flx.Stop()
		}
		if ircBridge != nil {
			ircBridge.Stop()
		}
	}

	coord := ha.New(cfg, st, func(nowActive bool) {
		if nowActive {
			startActive()
		} else {
			stopActive()
		}
	})

	ciSvc = ci.New(cfg, st, gh)
	ciSvc.SeedDefaults(ctx)

	bot = discord.New(cfg, st, gh, sy, mon, coord)
	bot.SetCI(ciSvc)

	flx = fluxer.New(cfg.FluxerAPIBaseURL, cfg.FluxerToken)
	flx.OnMessage(func(c context.Context, msg fluxer.Message) {
		handleFluxerMessage(c, cfg, st, gh, sy, bot, ciSvc, flx, msg)
	})
	ciSvc.SetCardPoster(&multiCardPoster{discord: bot, fluxer: flx})

	ircBridge = irc.New(cfg, st, func(c context.Context, ch, nick, msg string) {
		bot.ForwardFromIRC(c, ch, nick, msg)
	})
	bot.SetIRCForwarder(ircBridge)

	// Status monitor runs on BOTH primary and standby so /status is always fresh on both devola and zero
	go func() {
		ticker := time.NewTicker(cfg.StatusInterval)
		defer ticker.Stop()
		_, _ = mon.CheckAll(ctx)
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				_, _ = mon.CheckAll(ctx)
			}
		}
	}()

	if coord.IsActive() {
		startActive()
	} else {
		go coord.Run(ctx)
	}

	srv := web.New(cfg, st, coord)
	srv.SetCI(ciSvc)
	log.Printf("wimsy %s listening on %s (node=%s role=%s active=%v fluxer=%v ci_backend=%s mcp_token=%v ci_webhook_secret=%v)",
		version, cfg.ListenAddr, cfg.NodeName, cfg.HARole, coord.IsActive(), cfg.FluxerToken != "", cfg.CIDefaultBackend,
		cfg.MCPToken != "", cfg.CIWebhookSecret != "")
	if cfg.MCPToken == "" {
		log.Printf("mcp: WIMSY_MCP_TOKEN is not set, so /mcp refuses the tools that change state (ci_dispatch)")
	}
	if cfg.CIWebhookSecret == "" {
		log.Printf("ci: WIMSY_CI_WEBHOOK_SECRET is not set, so POST /webhooks/ci refuses every webhook")
	}
	if err := srv.ListenAndServe(ctx); err != nil {
		log.Fatalf("web server error: %v", err)
	}
	stopActive()
}
