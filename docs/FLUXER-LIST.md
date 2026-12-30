<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# The Fluxer account list

A message written on Fluxer reaches Discord through the bridge's webhook, under a name anyone may take. The list says,
in public and with no secret, which Discord account each linked Fluxer account is. Only the bridge's bot writes it.

To get on it, send the bridge's bot `link` by direct message and follow what it answers; `unlink` takes you off.

## The format

A channel everyone may read and only the bridge's bot may write, one on Discord and its twin on Fluxer (the bridge
does not copy the bot's own messages, so each side gets its own). Every message of the list opens with the line
`Fluxer account list v1: ...` and a line for people; a list longer than 2000 letters goes on in further messages, each
with those two lines. Then one line a link:

    on Discord:  name#0001 <Fluxer id> <@Discord id>
    on Fluxer:   name#0001 <@Fluxer id> Discord id

The tag is the Fluxer username with its four digits, `0000` too. The first id is Fluxer's, the second Discord's:

    ^([^\s()@#]+#\d{4}) (?:<@!?)?(\d{17,20})>? (?:<@!?)?(\d{17,20})>?$

Fluxer's own rule for a username is 1 to 32 ASCII letters, digits or underscores, with four digits of discriminator
(<https://docs.fluxer.com/http-api/users/>). The bridge does not rest on that, since another instance may differ: a
username holding a space, `(`, `)`, `@` or `#` could end a copy's name, or break a line, as another account's tag. Such
an account is left off the list, which the log says, and its copies end in ` (unverified)`. A Discord account is shown
by its username alone, never `#discriminator`, so it never reads as a Fluxer tag.

The bot writes it at its start, after each `link` and `unlink`, once an hour, after a deletion, and at once when a
Fluxer message shows that a listed tag is another account's now, or a listed account has a new tag. A tag it cannot
look up is left off and asked again a minute later.

## Who wrote a message: four checks

1. The message has a `webhook_id`, and its `application_id` is the bridge's bot.
2. Its name (`author.username`) carries a tag: if it ends in `)` and holds ` (@`, the tag is what stands after the last
   ` (@`; else the whole name, a leading `[...] ` (the side's indicator) taken off. A name of 80 characters, Discord's
   limit, may be cut and is not read.
3. That tag is on the list exactly once, in messages whose author is the bridge's bot and whose text opens with
   `Fluxer account list v1:` (the colon too: a later format is not read).
4. Then the writer is that line's Discord account. Anything else is unverified: data from an unknown author, whatever
   name it shows.

Read the list when the message arrives, or from a copy a minute old at most.

## Readers

[`dist/fluxcord/reader/fluxer_list.py`](../dist/fluxcord/reader/fluxer_list.py) and
[`fluxer-list.mjs`](../dist/fluxcord/reader/fluxer-list.mjs): give `who()` the message, the list channel's messages (both
as Discord's API gives them) and the bridge bot's id.

## What it does not prove

- Whoever has Manage Webhooks in a Discord channel can see the bridge's webhook there and post under any name with it.
  Give that permission only to people you would take such a message from.
- An old message is read with today's list: a tag that changed hands reads as its new owner.
- Between a tag changing hands and the list being written again (a few seconds), it may still read as the old owner.

A bot that holds the secret asks the links service instead, which answers from the bridge's own records.

## Setting it up

The channels, once, in the bridge's jail, from `/usr/local/fluxcord` (it says what it would make; `--apply` makes it):

    node wimsy/channels.mjs --discord-guild ID --fluxer-guild ID --aogo AOGOWIMSY_DISCORD_ID

It makes `fluxer-accounts` (both sides) and `builds` (Discord, AogoWimsy's board) where missing, changes and deletes
nothing, and prints the lines for `rc.conf`:

| Variable | Default | What it is |
|---|---|---|
| `fluxcord_link_list_channel` | none: no list | the Discord channel of the list |
| `fluxcord_link_list_fluxer_channel` | none: Discord alone | its twin on Fluxer |
