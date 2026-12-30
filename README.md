<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# wimsy-core (v2 — Unified Go)

Single static binary (`freebsd/amd64` for `devola` + `linux/amd64` for `zero`) replacing the legacy C99 stack (`ReiWimsy`, `Tracer`, `tracer-mcp`, `AccordWimsy`) and `chatbackup`, without RecompReady.

## Features

- **Live Discord configuration (`/wimsy` slash commands, persisted in SQLite):**
  - `/wimsy config` — inspect active repos, channel bindings, command toggles, and HA node state
  - `/wimsy repo add|remove` — track GitHub repositories (e.g. `scarletnx/xspe`, `scarletnx/amberlith`)
  - `/wimsy channel bind|unbind` — bind features to specific channels (`prs`, `issues`, `nightly`, `autolink`, `tracer_auto`, `irc_bridge`, `status_alerts`, `ci_builds`)
  - `/wimsy command set <name> <true|false>` — toggle commands/modules live without restarting (including `ci`)
  - `/wimsy ci status|run|cancel|pipeline-add|pipeline-remove|allow|revoke|config` — multi-backend CI job dispatch (RFC 0004: defaults to GitHub Actions + GitHub Releases and `scarletnx/xspe` in default CI channels, with Forgejo Actions & LAN runners pluggable; owner-only default with per-person `allow`/`revoke` ACLs)
  - `/wimsy link <fluxer_id> [discord_id]` — link Fluxer and Discord user IDs for unified per-person ACLs and seamless failover
  - `/wimsy status show|add|remove` — manage ScarletNX & infra HTTP status monitors
  - `/wimsy sync` — trigger immediate GitHub -> Forgejo sync
- **Patch-less native Fluxer transport (`internal/fluxer`):** connects directly to Fluxer's REST v1 + WebSocket Gateway with standard Go `net/http` and `gorilla/websocket` (zero `discordgo` or `fluxcord` patches). Runs independently alongside Discord so all `!wimsy ...` commands, CI build cards, and status alerts keep operating seamlessly on Fluxer if Discord goes offline.
- **HMAC-verified CI Webhook Ingress (`POST /webhooks/ci`, refused unless `WIMSY_CI_WEBHOOK_SECRET` is set):** handles GitHub and Forgejo `pull_request`, `push`/`tag`, and `workflow_run` events with SQLite `idempotency_key` deduplication (replicated across Active-Standby HA) and live editable CI build cards.
- **GitHub -> Forgejo multi-target sync:** creates native Forgejo pull-mirrors for Git and incrementally mirrors issues, PRs, and comments preserving original authors (`Sudo` when mapped + attribution header) across one or more Forgejo instances for redundancy and rapid migration.
- **Active-Standby High Availability (`devola` primary + `zero` Linux standby):** standby continuously replicates SQLite config (including CI pipelines, per-person ACLs, and Fluxer links) via HMAC-signed `/internal/ha/snapshot` and automatically takes over Discord bot, Fluxer client, IRC bridge, and sync if primary goes offline (e.g. during ISP outage when `zero` runs over SIM failover), demoting cleanly once primary returns.
- **Built-in Web Status, Tracer Reports & HTTP MCP:**
  - `GET /status` and `GET /api/status` — ScarletNX & HA status page
  - `GET /reports` and `GET /reports/{id}` — Tracer log reports
  - `POST /mcp` and `GET /mcp/docs` — documented JSON-RPC 2.0 MCP server (`list_reports`, `get_report`, `search_reports`, `get_status`, `list_repos`, `ci_dispatch`, `ci_jobs`, `ci_pipelines`); `ci_dispatch` only with `WIMSY_MCP_TOKEN` set and sent as a bearer token
- **Built-in TLS IRC <-> Discord bridge:** binds Discord channels to IRC channels directly via `/wimsy channel bind`.

## The bridge to Fluxer

`dist/fluxcord/` runs Fluxcord and its account links. Which Discord account a Fluxer author is, is public:
[The Fluxer account list](docs/FLUXER-LIST.md).

## Build & Test

```sh
make test          # Run unit and integration tests
make build-all     # Cross-compile static binaries for linux/amd64 and freebsd/amd64 (CGO_ENABLED=0)
```

Service templates live under `deploy/freebsd/wimsy.rc` (FreeBSD jail `wimsy`), `deploy/linux/wimsy.openrc` (Gentoo `zero`), `deploy/linux/wimsy.service`, and `deploy/wimsy.env.example`.
