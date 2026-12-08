<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Fluxcord

## Index

* [What it bridges](#what-it-bridges)
* [Its jail](#its-jail)
* [Installing it](#installing-it)
  * [Its Discord application](#its-discord-application)
  * [Its Fluxer bot](#its-fluxer-bot)
* [Bridging the channels](#bridging-the-channels)
* [The structure, the same on Fluxer](#the-structure-the-same-on-fluxer)
* [Settings](#settings)
* [The service](#the-service)
* [A newer Fluxcord](#a-newer-fluxcord)

The Discord server and the Fluxer community, bridged both ways by [Fluxcord](https://git.gay/Fluxcord/core) (MIT,
Node.js), not a program of this repository: `dist/fluxcord/` holds what runs it in a jail at a commit read and pinned
here (`FLUXCORD_COMMIT` in `dist/fluxcord/install.sh`), its `config.js`, its rc script and their tests. The history of
both is kept apart, by [chatbackup](./CHATBACKUP.md).

## What it bridges

Every channel bridged, each way: a message is posted on the other side through a webhook, with its sender's name and
avatar; its files, edits and deletion (one at a time or many at once) follow it, and so do its reactions, its pin,
its stickers (converted with `ffmpeg`) and its embeds. A reply stays a reply on Fluxer, whose webhooks take one; on
Discord, whose webhooks do not, it shows the message it answers above it. A thread or a forum's post is bridged into
its counterpart, and a channel's topic follows it. A message a webhook of the bridge posted is never bridged back.
The limits of both are waited out: Discord's through discord.js, Fluxer's through its own queue.

What is off here: its voice bridging (`VoiceBridgingEnabled`), its healthcheck's HTTP server (`HealthcheckEnabled`,
which listens on every address by default) and its analytics (`EnableAnalytics`, off by default too). With them off it
listens on no port.

At its start it fetches three images from its author's site (`InternalAssetsPrefixUrl`, `loading.gif`,
`reply-l.webp`, `reply-r.webp`) to make the emojis it shows a reply and a wait with, once.

## Its jail

A jail of its own on the host's LAN bridge, which answers no one and reaches only:

- Discord: `discord.com`, `gateway.discord.gg` (and the regional gateway its session resumes on, `*.discord.gg`),
  `cdn.discordapp.com`, `media.discordapp.net`, and the uploads' storage Discord hands out
  (`discord-attachments-uploads-prd.storage.googleapis.com`);
- Fluxer: `fluxer.com`, `web.fluxer.app`, `gateway.fluxer.com`, `fluxerusercontent.com`, `uploads.fluxer.app`;
- its author's site, `fluxcord.jbcrn.dev`, for the three images above;
- while it is installed, the FreeBSD package mirrors and `registry.npmjs.org`.

The jail is made by the host's tools ([Install](./INSTALL.md#the-jails)); what it may reach is noirjail.sh's `firewall
jail <name> egress allow`. Its database, `/var/db/fluxcord/fluxcord.db`, holds which message here is which there with
its author's id (`MessageLink` in its `db/index.js`), the bridges, and what people set for themselves (opting out of
the bridge), and no message's text.

## Installing it

As root on the host, from a checkout:

    sh dist/fluxcord/install.sh fluxcord

`dist/fluxcord/install.sh JAIL` clones Fluxcord on the host and checks the commit by its id, then in the jail: node 24,
npm, python3, gmake and ffmpeg from its package repository; the user `fluxcord`; the commit's files, with this
repository's `config.js`, ready in `/usr/local/fluxcord.new`, where pnpm (at `PNPM_VERSION`) installs the dependencies
by the lockfile's checksums, never resolving one again, and builds the native modules (SQLite's) against node's
headers and libuv's (FreeBSD's node is built on the system's libuv). Only then does it take `/usr/local/fluxcord`'s
place, the one there before kept as `/usr/local/fluxcord.<its commit>`. A pnpm that fails leaves the installed one as
it was, and its attempt in `/usr/local/fluxcord.new`, which the next install refuses to start over until it is moved
aside. It puts the rc script in, and `/usr/local/etc/fluxcord.env` from its sample when there is none (the user's,
600). A running service is restarted on the new one; it turns no service on. A jail just made, with only pkg's
bootstrapper, gets pkg too.

Then the env file's tokens and ids ([Settings](#settings)), and:

    sysrc -j fluxcord fluxcord_enable=YES
    service -j fluxcord fluxcord start

Its log is syslog's, tag `fluxcord`, in the jail's `/var/log/messages`.

### Its Discord application

In the Developer Portal: a bot with **Message Content Intent** on (without it the messages it reads have no text),
invited with the scopes `bot` and `applications.commands` and the permissions Fluxcord checks for in a channel it
bridges (`utils/CheckBotPerms.js`): View Channels, Send Messages, Send Messages in Threads, Manage Messages, Manage
Webhooks, Embed Links, Attach Files, Read Message History, Add Reactions, Use External Emojis, Use External Stickers,
Pin Messages, Create Public Threads, Manage Threads and Manage Channels (the topics it mirrors). Mention Everyone stays
off, so a bridged `@everyone` pings no one. Its application id is `FLUXCORD_DISCORD_CLIENT_ID`, its token
`FLUXCORD_DISCORD_TOKEN`.

### Its Fluxer bot

On Fluxer, an application with a bot (User Settings, Applications); its token, `<application id>.<secret>`, shown once,
is `FLUXCORD_FLUXER_TOKEN`. Someone with Manage Community in the community installs it through Fluxer's OAuth2 with the
`bot` scope (an invite link adds people, not bots), with the permissions the Discord one has. A second community of
the bot's, `FLUXCORD_FLUXER_EMOJI_GUILD`, holds the emojis it brings over from Discord for a while: Fluxcord does not
start without one.

## Bridging the channels

By its commands, by someone with Manage Server on Discord and Manage Community on Fluxer: `fc!bridge setup-all` in one
answers with a code good for 5 minutes, and `fc!bridge setup-all <code>` in the other bridges each channel with its
namesake there (the same name, else one whose name ends with it; voice with voice). `fc!bridge setup` does it for one
channel, `fc!bridge list` lists what is bridged, `fc!bridge remove` unbridges a channel. A direction after the command
(`d2f`, `f2d`) bridges one way only; both ways is the default.

## The structure, the same on Fluxer

The bridge links channels of the same name, so the Fluxer community carries the Discord server's structure:
`dist/fluxcord/mirror-guild.py` reads the server's roles and channels with the Discord bot's token and makes the
community the same with the Fluxer bot's: the roles (name, colour, order, hoist, mentionable, permissions), the
categories and channels (name, type, order, category, topic, NSFW, slowmode, bitrate, user limit, thread defaults) and
each channel's overwrites, role to role. Discord is only read. In the jail, as root, its tokens from the env file:

    jexec fluxcord python3 - plan --env /usr/local/etc/fluxcord.env --discord-guild <ID> --fluxer-guild <ID> \
        --state /var/db/fluxcord/mirror-state.json < dist/fluxcord/mirror-guild.py

`plan` prints each change; `apply` makes them, creating before it deletes, and keeps which Discord id is which Fluxer id
in the state file, so a channel renamed on Discord is renamed on Fluxer at the next sync. `--delete` also deletes what
matches nothing on Discord (never `@everyone` nor the bot's own roles), `--fresh` matches nothing by its name, so what
was made by hand is made again, and `snapshot --out FILE` writes the community's roles, channels and messages as JSON
before an apply that deletes. The bot needs Administrator on Fluxer, its role above every role it makes: a role or an
overwrite that grants a bit the bot lacks fails, and a role above the bot's can be neither edited nor deleted.

What it cannot carry is said and left out, never opened: a role a Discord bot or integration manages, an overwrite for
one member (the members differ), a permission bit Fluxer has not (`USE_APPLICATION_COMMANDS`, `SEND_POLLS`, the
soundboard's and activities' and others), a channel type Fluxer lacks, a bitrate past 384000. A private channel stays
private, as the everyone role's deny is always carried; one only roles left out could see stays closed to all but
Fluxer's administrators. Fluxer's own bits (`VIEW_CHANNEL_MEMBERS`, `UPDATE_RTC_REGION`, `MODERATE_STAGE`) are kept as
Fluxer has them.

## Settings

A line each of `/usr/local/etc/fluxcord.env` (its user's, 600; `dist/fluxcord/fluxcord.env.sample`), which
`dist/fluxcord/config.js` reads: no secret is in `config.js`.

| Key | Default | What it is |
|---|---|---|
| `FLUXCORD_DISCORD_TOKEN` | none: needed | the Discord bot's token |
| `FLUXCORD_DISCORD_CLIENT_ID` | none: needed | the Discord application's id |
| `FLUXCORD_FLUXER_TOKEN` | none: needed | the Fluxer bot's token |
| `FLUXCORD_FLUXER_EMOJI_GUILD` | none: needed | the id of the Fluxer community that holds the emojis brought over |
| `FLUXCORD_FLUXER_API` | `https://fluxer.com/api` | Fluxer's API; another instance's for a community there |
| `FLUXCORD_ADMINS` | none: no one | account ids, Discord's or Fluxer's, comma separated, that may run Fluxcord's owner commands |
| `FLUXCORD_PREFIX` | `fc!` | its commands' prefix |

A `FLUXCORD_` key it does not know stops it, naming the key; so do a needed one left empty and an id that is not
digits. Fluxcord's other settings keep their defaults ([its config.example.js](https://git.gay/Fluxcord/core)).

## The service

`dist/fluxcord/fluxcord.rc`: daemon(8) runs `node index.js` from `fluxcord_dir` as the user `fluxcord` and starts it
again 30 s after it stops, its output in syslog. Before each start it refuses an env file with an empty token, makes the
database's folder (the user's, 700) and runs the database's migrations (`migrate.ts`); a migration that fails keeps it
from starting.

| Variable | Default | What it is |
|---|---|---|
| `fluxcord_enable` | `NO` | `YES` starts it with the jail |
| `fluxcord_dir` | `/usr/local/fluxcord` | where Fluxcord is installed |
| `fluxcord_env_file` | `/usr/local/etc/fluxcord.env` | its settings; its user's, 600, exported as `FLUXCORD_ENV_FILE` |
| `fluxcord_data` | `/var/db/fluxcord` | its database's folder, exported as `FLUXCORD_DATA_DIR` |

    service -j fluxcord fluxcord start|stop|restart|status

## A newer Fluxcord

Its commits are read before they run here: `git log -p` from `FLUXCORD_COMMIT` to the new one (what it sends where,
what it listens on, its new dependencies in `pnpm-lock.yaml` and the build scripts `pnpm-workspace.yaml` allows), then
`FLUXCORD_COMMIT` moved to it, and `install.sh` run again. Its tests: `sh dist/fluxcord/test-install.sh` (install.sh
against a fake jail and a local repository), `node dist/fluxcord/test-config.mjs` and `python3
dist/fluxcord/test-mirror-guild.py` ([Testing](./TESTING.md#fluxcord)).
