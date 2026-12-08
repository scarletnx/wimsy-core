<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# chatbackup

## Index

* [A pass](#a-pass)
  * [A full pass](#a-full-pass)
  * [Files, reactions and pins](#files-reactions-and-pins)
  * [Threads](#threads)
* [What it keeps](#what-it-keeps)
* [When something fails](#when-something-fails)
* [Commands](#commands)
* [Settings](#settings)
* [Its files](#its-files)

`chatbackup/`: a Discord server's and a Fluxer community's history kept in a folder, a pass at a time (cron, every
hour), in Python 3 with its standard library alone. It reads through a bot token of each platform, writes nothing to
either, and listens on no port. Its folder is meant to be a ZFS dataset of its own, whose snapshots keep each day as
it was. Installing it: [Install](./INSTALL.md#chatbackup).

The two platforms answer the same way (the same routes but for the version in the address, the same message objects,
the same snowflakes), so one pass reads both, each into its own folder, `discord/` and `fluxer/`.

## A pass

`chatbackup run [ENV FILE]`, for each platform whose token the env file sets:

1. The server's layout, written to `guild.json`: the server, its roles, channels (with their permission overwrites),
   emojis and stickers, and every thread it ever saw.
2. For each channel that holds messages (text, voice, announcement and stage channels) and each thread it reads, the
   messages that came since the newest one kept: paged forward 100 at a time from that message's id, each with its
   files and reactions, appended to the channel's file of that month. A channel or a thread it never read is read whole,
   from its first message.
3. Each channel's pins.
4. The files a pass before could not keep, tried again ([Files](#files-reactions-and-pins)).
5. A report, and a line on standard output that says what the pass did.

A pass that is not full reads only the active threads and the threads it never read: an archived thread takes no
message until it is active again, which lists it among the active ones.

### A full pass

Once `CHATBACKUP_FULL_HOURS` (24) have gone by since the last full pass, or with `--full`, a pass reads every message
of every channel and thread again, from the newest back, a month at a time. A month read whole is merged with the one
kept:

- a message that changed (its text, its edit time, its reactions, anything but the signatures of its files' addresses,
  which each fetch signs anew for a day) replaces the one kept, so an edit is kept as last seen;
- a message kept that the month no longer has is marked with `missing_since`, the time of the first full pass that did
  not find it, and stays: nothing kept is ever removed;
- a month that did not change is not written, so that a snapshot keeps no copy of it.

A read that stops inside a month (an error from the platform) merges what it read and marks nothing missing there, nor
in the months it did not reach.

### Files, reactions and pins

Each attachment is downloaded once, into `files/<channel>/<message>/<attachment>-<name>`, and kept only when every byte
its address announced came and, but for an image, its size is the one the platform gives: Discord gives an image's size
as a copy of its own's (a WebP or a JPEG, smaller or larger), while the address serves the file that came. Its SHA-256
is kept beside it. A file that could not be kept (its address answers an error,
fewer or more bytes came, or Fluxer let it expire, as it does to files by their size: `expires_at`) is said with its
message, its attachment and why, and its message is fetched again on each later pass, for an address signed anew, until
the file is kept or the message is gone. Discord signs a file's address for a day and Fluxer for a day too, so a pass
fetches each file in the same pass that reads its message. A file an edit took off its message stays, its entry marked
with `removed_since`.

For each reaction, the users who reacted are kept with the message (a Discord super reaction's under its emoji and
` (burst)`); a full pass fetches them again for a message whose reactions changed. Each channel's pins are kept in
`pins.json`, the pinned message's id and when it was pinned.

The images of the server's emojis and stickers are not downloaded: `guild.json` keeps their ids and names.

### Threads

The active threads come from the server's list; the archived ones from each channel's lists, its public ones and, in a
text channel, its private ones, which Discord shows a bot only with Manage Threads (and Read Message History) there. A
channel whose list a platform refuses is said, by its name and the answer, on every pass. A full pass marks with
`missing_since` in `guild.json` a thread no list has any more, but only when every list was read: a list refused marks
nothing.

## What it keeps

In `CHATBACKUP_DIR`, for each platform:

| Path | What it is |
|---|---|
| `guild.json` | the layout of the last pass: `guild`, `roles`, `channels`, `emojis`, `stickers`, `threads` (each with `missing_since`) |
| `channels/<id>/<YYYY-MM>.jsonl` | the channel's or thread's messages of that month (by their ids), one a line, in id order |
| `channels/<id>/channel.json` | the channel or thread as last seen |
| `channels/<id>/pins.json` | its pins: `message_id`, `pinned_at` |
| `files/<channel>/<message>/<attachment>-<name>` | each file kept |
| `state.json` | the last pass, the last full pass, the threads seen, and the messages whose files wait for another try |
| `reports/<time>-<kind>.json`, `.csv` | each pass's report: its counts, a row per channel or thread, its failures |

Each line of a month's file is an envelope around the message as the platform gave it last:

    {"message": {...}, "seen": "<the pass that wrote it>", "missing_since": null, "files": [{"id": ..., "path": ...,
     "size": ..., "sha256": ...}], "reactions": {"<emoji>": ["<user id>", ...]}}

The message stays as the platform gave it, untouched, so that whatever reads that platform's messages reads it; the
envelope holds what chatbackup adds. A file's entry that could not be kept has `error` in place of `sha256`; an image
whose size is not the one the platform gives has `platform_size`, that size, and `note`, which says so (and the type
it gives, when the address serves another), beside the size of the file kept.

## When something fails

Each failure is a line on standard error that names the platform, the channel or the message, and the platform's
answer (`#staff (1559...): not read whole, discord answers 403 Missing Access`), and a line of the report. A pass goes on
past a failure to the next channel, and ends with status 1 when anything failed, 0 when nothing did.

A platform's limits are waited out: a 429 for its `retry_after`, a route whose `X-RateLimit-Remaining` is 0 for its
`X-RateLimit-Reset-After`. A 5xx or a dropped connection is tried again after 2, 4 and 8 seconds, then counts as
failed; a 429 that comes back 20 times for one request too.

One pass at a time: a pass that finds another holding `CHATBACKUP_DIR/.lock` says whose it is and ends with status 75,
doing nothing.

## Commands

    chatbackup run [--full] [ENV FILE]    a pass of each platform; --full reads every message again
    chatbackup status [ENV FILE]          each platform's last pass and its result, its last full pass, how many
                                          channels and threads it keeps, how many messages wait for their files

The env file is `/usr/local/etc/chatbackup/chatbackup.env` when none is named. A settings error (a key it does not
know, a token without its server) ends with status 2, naming it.

## Settings

A line each of its env file (the package puts `dist/freebsd/chatbackup.env.sample` there to fill in):

| Key | Default | What it is |
|---|---|---|
| `CHATBACKUP_DIR` | `/var/db/chatbackup` | where it keeps everything, a folder per platform |
| `CHATBACKUP_FULL_HOURS` | `24` | the hours from a full pass to the next, 1 or more |
| `CHATBACKUP_DISCORD_TOKEN` | none: Discord is not backed up | a Discord bot's token, its application's Message Content Intent on |
| `CHATBACKUP_DISCORD_GUILD` | none: needed with the token | the Discord server's id |
| `CHATBACKUP_DISCORD_API` | `https://discord.com/api/v10` | Discord's API |
| `CHATBACKUP_FLUXER_TOKEN` | none: Fluxer is not backed up | a Fluxer bot's token, `<application id>.<secret>` |
| `CHATBACKUP_FLUXER_GUILD` | none: needed with the token | the Fluxer community's id |
| `CHATBACKUP_FLUXER_API` | `https://fluxer.com/api/v1` | Fluxer's API; another instance's for a community there |

A `CHATBACKUP_` key it does not know stops it, naming the key; so do a server id that is not digits and a token
without its server, or a server without its token. A bot sees what its roles let it see: View Channels and Read
Message History in every channel to back up, and on Discord Manage Threads for the private threads.

## Its files

| File | What it is |
|---|---|
| `/usr/local/bin/chatbackup` | the program |
| `/usr/local/etc/chatbackup/chatbackup.env` | its settings and the tokens, its user's, 600 |
| `/usr/local/share/examples/chatbackup/chatbackup.cron` | its cron line: a pass every hour, at 17 past |
| `/usr/local/share/examples/chatbackup/chatbackup.newsyslog` | its logs' rotation |
| `/var/log/chatbackup/chatbackup.log`, `.err` | each pass's line, and its failures |
| `/var/db/chatbackup` | `CHATBACKUP_DIR`: the dataset mounted there |

It runs as the user `chatbackup`, which the package makes, with the folder its own (700). Its tests:
[Testing](./TESTING.md#chatbackup).
