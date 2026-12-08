<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Security

## Index

* [The secrets, and where each lives](#the-secrets-and-where-each-lives)
* [How little each token may do](#how-little-each-token-may-do)
* [What each jail reaches](#what-each-jail-reaches)
* [Tracer's workers](#tracers-workers)
* [The site and the MCP server](#the-site-and-the-mcp-server)
* [What the bots keep of people](#what-the-bots-keep-of-people)

What the services hold that must not leak, where each secret lives and how little each token may do, what the files
strangers send can reach, and what the bots keep of people. How the jails are made: [Install](./INSTALL.md) and
[Forge](./FORGE.md).

## The secrets, and where each lives

None is in this repository; each is made or put in place on the host. `.gitignore` keeps any `*.env` out.

| Secret | Where |
|---|---|
| ReiWimsy's Discord token, its GitHub token | `discordbots`: `/usr/local/etc/reiwimsy.env` (root's, 600) |
| Tracer's Discord token, its issues token | `tracer`: `/usr/local/etc/tracer.env` (root's, 600); or, Tracer beside ReiWimsy, `discordbots`: `/usr/local/etc/reiwimsy.env` |
| AccordWimsy's Forgejo token, its GitHub token | `gitsync`: `/usr/local/etc/accordwimsy/accordwimsy.env` (its user's, 600) |
| chatbackup's Discord and Fluxer bot tokens | `chatbackup`: `/usr/local/etc/chatbackup/chatbackup.env` (its user's, 600) |
| Fluxcord's Discord and Fluxer bot tokens | `fluxcord`: `/usr/local/etc/fluxcord.env` (its user's, 600), read by its `config.js` |
| Forgejo's `SECRET_KEY`, `INTERNAL_TOKEN`, `JWT_SECRET` | `gitscarlet`: `app.ini`, made in place, never leaving the jail |
| Each tunnel's connector token | the file `--token-file` names, in `gitedge`, `tracerweb` and `status` |
| The Cloudflare API token | the file `CLOUDFLARE_TOKEN_FILE` names, on the host |
| Gatus's push token | the host: `/usr/local/etc/status-scarletnx/push-header` (root's, 600), made by `dist/status/install.sh`; the jail's `gatus.yaml` (root:www, 640); `@PUSH_TOKEN@` in `dist/status` |

ReiWimsy's and Tracer's env files are read by rc.subr as root and exported to the program, which runs as its own user;
AccordWimsy reads its own, as its user. No token goes on a command line: AccordWimsy gives git its tokens in git's
environment (`GIT_CONFIG_*`), and `push.sh` gives curl the push token from its header file.

## How little each token may do

| Token | Of | What it may do |
|---|---|---|
| ReiWimsy's `GITHUB_TOKEN` | GitHub, fine-grained | public repositories, read-only |
| Tracer's `TRACER_ISSUES_TOKEN` | GitHub, fine-grained | the issues' repository alone: Issues, read and write; Pull requests and Contents, read |
| AccordWimsy's `GITHUB_TOKEN` | GitHub, fine-grained, of the organization | read-only: Contents, Issues, Pull requests, Metadata |
| AccordWimsy's `ACCORDWIMSY_FORGEJO_TOKEN` | the forge, its own user | `write:repository`, `write:issue`, `write:organization`, `read:user` |
| ReiWimsy's Discord invite | the server | View Channels, Send Messages, Send Messages in Threads, Embed Links, Read Message History, Manage Messages (its first round deletes the webhooks' cards) |
| Tracer's Discord invite | the server | View Channels, Send Messages, Send Messages in Threads, Embed Links, Read Message History; the scope `applications.commands`, for `/tracer` |
| chatbackup's Discord invite | the server | View Channels, Read Message History, Manage Threads (to list the private threads; it changes none) |
| chatbackup's Fluxer bot | the community | View Channels, Read Message History |
| Fluxcord's Discord invite | the server | what it checks for in a bridged channel ([Fluxcord](./FLUXCORD.md#its-discord-application)): sending, webhooks, messages and threads managed, channels managed for their topics; no Mention Everyone |

ReiWimsy's gateway asks for the Message Content intent (it reads a message's text for the numbers it names, and with
`TRACER_AUTO` hands Tracer the messages with files that do not mention it); Tracer's asks for no privileged intent,
and the reactions only when it files issues ([Tracer](./TRACER.md#what-it-keeps-of-people)). Tracer's application is no
Public Bot. A file handed over is read as a mention's is, by a worker ([Tracer's workers](#tracers-workers)), never by
the bots' process. chatbackup's Discord application has the Message Content intent on (without it the history comes
with no text) and opens no gateway: it only reads, through the REST API, and writes nothing to either platform.

## What each jail reaches

Each program runs in a jail of its own, as its own user ([Install](./INSTALL.md#the-jails)); Tracer beside ReiWimsy
runs in ReiWimsy's process and jail, its workers keeping both bots' tokens away
([ReiWimsy](./REIWIMSY.md#tracer-beside-it)). The bots listen on no port. Tracer's bot writes its site into a folder
that the web jail, `tracerweb`, mounts read-only: the jail that
answers the internet holds no token and cannot change the site. The forge's three jails are isolated: the one that
holds the GitHub token (`gitsync`) answers no one, the one that answers the internet (`gitedge`) holds no token, and
Forgejo (`gitscarlet`) reaches nothing but DNS; a guard stops the three at the first process, socket or file it never
learned ([Forge](./FORGE.md#the-guard)). chatbackup's jail answers no one either, and holds the backup in a dataset of
the host's mounted into it, whose snapshots, taken by the host, the jail can neither change nor destroy. Fluxcord's
jail runs code that is not this repository's, at a commit read before it runs, its dependencies by its lockfile's
checksums, with its voice bridging and its healthcheck's HTTP server off, so that it listens on no port; it reaches
Discord, Fluxer and its author's site ([Fluxcord](./FLUXCORD.md#its-jail)).

## Tracer's workers

Tracer reads the files strangers send. Each message's files are read by a worker, the bot run again as `tracer
--report` ([Tracer](./TRACER.md#the-worker)):

- its environment without the settings and tokens of either bot the program runs (every `TRACER_`, `REIWIMSY_` and
  `GITHUB_` key, and any name that holds `TOKEN`, `KEY` or `SECRET`, taken out);
- within 1 GiB of memory, 120 s of processor, 600 s in all and 128 MiB a file, with no core file (a crash's core
  would hold what a stranger sent), and every descriptor it inherited but the standard three closed (the bot's
  gateway, its database);
- the bot itself not dumpable on Linux (`PR_SET_DUMPABLE`), out of reach of ptrace and the debugging sysctls on
  FreeBSD (`PROC_TRACE_CTL`), so that a worker a file took over, though it runs as the same user, cannot read the bot's
  memory or environment; the bot does not start without it;
- shut in its own folder before it reads any file (Capsicum's capability mode on FreeBSD, Landlock on Linux), so that
  it can write neither the site nor the database, nor read any other file; one that cannot reads nothing, and the bot
  takes no answer that does not say it was shut in;
- its answer checked before any file moves from the work folder into the site.

GitHub is asked from the bot's own process; the worker never holds the issues token.

## The site and the MCP server

The site is static: everything a log or a message says is escaped in the pages, and nginx
(`dist/freebsd/tracer-nginx.conf`) serves it with `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer`
and a Content-Security-Policy that lets a page load only the site's own images, videos, style and `site.js`, with no
form, no base and no other page framing it; a page the bot is writing (`*.new`) is not served. [tracer-mcp](./TRACER-MCP.md#limits) is
read-only, reads the site's folder and never the database, refuses another site's Origin and a request over 1 MiB, and
searches in time linear in what it reads; nginx limits its requests by client and in all.

## What the bots keep of people

- ReiWimsy reads a message's text only for the numbers it names, sends GitHub only the numbers, and keeps no message,
  no text and no author: its state holds its replies' and cards' ids ([ReiWimsy](./REIWIMSY.md#what-it-keeps)).
- Tracer keeps the sender's user id and the ids of the messages that lead to a report, for the deletion, the updates
  and the hourly limit; the site and its JSON name no one. A log's home folders become `~`, and so do the folders of a
  path outside them (a disk's, a drive's, Android's storage), its addresses `[ip]` and `[email]`, and the crash
  report's dumps are left out; a picture loses its metadata and a video its place, time and camera
  ([Tracer](./TRACER.md#what-a-report-keeps)). A report comes from a message that mentions Tracer, a reply that asks
  for one, or, in the channels of `TRACER_AUTO`, a message with a ScarletNX log and no mention, whose reply says that
  deleting the message deletes the report ([Tracer](./TRACER.md#a-log-in-a-help-channel)).
- AccordWimsy copies what GitHub shows publicly, each issue and comment opening with its GitHub author, day and link.
- The account links ([Fluxcord](./FLUXCORD.md#mentions-and-linked-accounts)) keep, for each person who linked, their
  Discord and Fluxer account ids and when, in `/var/db/fluxcord/links.json` (600) in Fluxcord's jail, until they unlink;
  a code lives 10 minutes in the service's memory and is never logged.
- Fluxcord keeps which message here is which there with its author's id, for edits, deletions and replies, and what
  people set for themselves (opting out of the bridge), and no message's text (`/var/db/fluxcord/fluxcord.db`).
- chatbackup keeps everything its bots can read, as each platform gives it: every message with its author, its files,
  who reacted to it; that is its job. A message edited is kept as last seen and one deleted stays, marked, and the
  host's snapshots keep each day as it was: a backup forgets nothing by itself. Its folder is its user's alone (700)
  in its jail, and nothing of it leaves the host.
- The status page keeps nothing of anyone.
