// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// The public account list (docs/FLUXER-LIST.md): which Discord account each linked Fluxer account is, kept by the
// bridge's bot in a channel only it writes, so a bot that reads a bridged message on Discord needs no secret to know
// who wrote it. Its messages are edited in place, posted again when deleted, and split under 2000 letters.

export const HEADER = "Fluxer account list v1";
export const MAX_LETTERS = 2000;
export const REFRESH_MS = 3_600_000;
export const RETRY_MS = 60_000; // a list that could not be written is tried again this soon: a stale one misleads
const INTRO = `${HEADER}: which Discord account each of these Fluxer accounts is. Only this bot writes it.
To get on it, send me \`link\` by direct message and follow what I answer; \`unlink\` takes you off.`;

// The tag patches/0002 puts in a copy's name: the discriminator kept, 0000 too
export function fluxerTag(user) {
  return `${user.username}#${String(user.discriminator ?? "0").padStart(4, "0")}`;
}

// a tag a reader can take: a username with a space, a bracket, "@" or "#" in it could read as another account's line
const TAG = /^[^\s()@#]+#\d{4}$/;

// The list's messages for one side: each id is written as a mention on its own side
export function pages(platform, entries, max = MAX_LETTERS) {
  const out = [INTRO];
  let lines = 0;
  for (const e of [...entries].sort((a, b) => (a.tag < b.tag ? -1 : 1))) {
    const ids = platform === "discord" ? `${e.fluxer} <@${e.discord}>` : `<@${e.fluxer}> ${e.discord}`;
    const line = `${e.tag} ${ids}`;
    if (lines && out.at(-1).length + 1 + line.length > max) {
      out.push(INTRO);
      lines = 0;
    }
    out[out.length - 1] += `\n${line}`;
    lines++;
  }
  return out;
}

// One channel's list messages. api: { recent(channel) -> the last 100 messages, post(path, body), patch(path, body),
// del(path) }; botId(): the bot's account id on that side
export function channelIo(api, channel, botId) {
  const path = `/channels/${channel}/messages`;
  const body = content => ({ content, allowed_mentions: { parse: [] } });
  return {
    async write(contents) {
      // without its own id every message of its list would read as another's, and be posted a second time
      if (!botId()) throw new Error(`the bot of channel ${channel} is not up yet`);
      const mine = (await api.recent(channel))
        .filter(m => m.author?.id === botId() && m.content.startsWith("Fluxer account list v"))
        .sort((a, b) => (BigInt(a.id) < BigInt(b.id) ? -1 : 1));
      for (const [i, content] of contents.entries()) {
        if (!mine[i]) await api.post(path, body(content));
        else if (mine[i].content !== content) await api.patch(`${path}/${mine[i].id}`, body(content));
      }
      for (const m of mine.slice(contents.length)) await api.del(`${path}/${m.id}`);
    },
  };
}

export class AccountList {
  // store: a LinkStore; lookup(fluxer id): that account as Fluxer has it now ({ username, discriminator });
  // sides: [{ platform, io: channelIo(...) }]
  constructor({ store, lookup, sides, log = () => {}, retryMs = RETRY_MS }) {
    Object.assign(this, { store, lookup, sides, log, retryMs });
    this.entries = new Map(); // Fluxer id -> { tag, fluxer, discord }, as last looked up
    this.queue = Promise.resolve();
    this.retry = null;
  }

  // one write at a time, in the order asked
  run(task) {
    this.queue = this.queue.then(task).catch(e => this.later(`not written (${e.message})`));
    return this.queue;
  }

  // one refresh more, retryMs from now
  later(why) {
    this.log(`list: ${why}: tried again in ${this.retryMs / 1000} s`);
    this.retry ??= setTimeout(() => {
      this.retry = null;
      this.refresh();
    }, this.retryMs).unref();
  }

  async write() {
    for (const { platform, io } of this.sides) await io.write(pages(platform, this.entries.values()));
  }

  // Every link's tag asked again, and the list written
  refresh() {
    return this.run(async () => {
      const found = new Map();
      let failed = 0;
      for (const { discord, fluxer } of this.store.links) {
        try {
          const user = await this.lookup(fluxer);
          if (!user?.username) throw new Error("Fluxer gave no username");
          const tag = fluxerTag(user);
          if (!TAG.test(tag)) {
            this.log(`list: fluxer ${fluxer} left off, ${JSON.stringify(tag)} is no tag a reader takes`);
            continue;
          }
          found.set(fluxer, { tag, fluxer, discord });
        } catch (e) {
          failed++;
          this.log(`list: fluxer ${fluxer} left off, its tag could not be looked up: ${e.message}`);
        }
      }
      this.entries = found;
      await this.write();
      if (failed) this.later(`${failed} tags not looked up`);
    });
  }

  // A Fluxer message's author. A listed tag that is another account's now, or a listed account under a new tag (letter
  // case too, as readers compare it), takes the old line off at once and then asks every tag again: a freed name must
  // not read as its old owner. Looked at in turn with the writes, so a list being filled is not missed
  seen(author) {
    if (!author?.username) return undefined;
    const tag = fluxerTag(author);
    let moved = false;
    const done = this.run(async () => {
      const stale = [...this.entries.values()].filter(e =>
        e.fluxer === author.id ? e.tag !== tag : e.tag.toLowerCase() === tag.toLowerCase());
      if (!stale.length) return;
      moved = true;
      for (const e of stale) {
        this.log(`list: ${e.tag} of fluxer ${e.fluxer} is off: fluxer ${author.id} writes as ${tag} now`);
        this.entries.delete(e.fluxer);
      }
      await this.write();
    });
    return done.then(() => (moved ? this.refresh() : undefined));
  }
}
