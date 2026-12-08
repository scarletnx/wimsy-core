// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// Account links across the bridge (docs/FLUXCORD.md): which Discord account and which Fluxer account are one person,
// proved by a one-time code given on one side and sent back by direct message on the other. The links live in one
// JSON file, links.json in Fluxcord's data folder; the codes waiting for their answer live in memory only.
import fs from "node:fs";
import path from "node:path";
import crypto from "node:crypto";

export const PLATFORMS = ["discord", "fluxer"];
export const CODE_MINUTES = 10;
export const MAX_WRONG = 5; // wrong codes one account may send in CODE_MINUTES before the next are refused unread
const ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; // no 0/O, 1/I: read from one screen, typed on another

export function other(platform) {
  return platform === "discord" ? "fluxer" : "discord";
}

export function linksPath() {
  // fluxcord_data in rc.conf, which both services export
  return path.join(process.env.FLUXCORD_DATA_DIR || "/var/db/fluxcord", "links.json");
}

export class LinkStore {
  constructor(file = linksPath()) {
    this.file = file;
    this.links = [];
    try {
      const data = JSON.parse(fs.readFileSync(file, "utf8"));
      if (data.version !== 1 || !Array.isArray(data.links)) {
        throw new Error(`${file}: version ${data.version} with ${typeof data.links} links is not what this reads (version 1)`);
      }
      this.links = data.links;
    } catch (e) {
      if (e.code !== "ENOENT") throw e;
    }
  }

  find(platform, id) {
    return this.links.find(l => l[platform] === id) ?? null;
  }

  // Links two accounts; a link either had before goes, and the ones that went are returned
  link(discord, fluxer, now = new Date()) {
    const replaced = this.links.filter(l => l.discord === discord || l.fluxer === fluxer);
    this.links = this.links.filter(l => !replaced.includes(l));
    this.links.push({ discord, fluxer, linked_at: now.toISOString() });
    this.save();
    return replaced;
  }

  unlink(platform, id) {
    const gone = this.find(platform, id);
    if (gone) {
      this.links = this.links.filter(l => l !== gone);
      this.save();
    }
    return gone;
  }

  save() {
    const tmp = `${this.file}.new`;
    fs.writeFileSync(tmp, JSON.stringify({ version: 1, links: this.links }, null, 1) + "\n", { mode: 0o600 });
    fs.renameSync(tmp, this.file);
  }
}

export class Codes {
  constructor(random = n => crypto.randomInt(n)) {
    this.random = random;
    this.pending = new Map(); // code -> { platform, id, name, expires }
    this.wrong = new Map(); // "platform:id" -> [times of wrong codes]
  }

  // A new code for an account on one side; an earlier code of that account stops working
  issue(platform, id, name, now = Date.now()) {
    for (const [code, p] of this.pending) {
      if ((p.platform === platform && p.id === id) || p.expires <= now) this.pending.delete(code);
    }
    let code;
    do {
      code = Array.from({ length: 8 }, () => ALPHABET[this.random(ALPHABET.length)]).join("");
    } while (this.pending.has(code));
    this.pending.set(code, { platform, id, name, expires: now + CODE_MINUTES * 60_000 });
    return code;
  }

  // What a code sent back by an account on the other side proves: { ok, from } or { ok: false, why }
  redeem(text, platform, id, now = Date.now()) {
    const key = `${platform}:${id}`;
    const recent = (this.wrong.get(key) ?? []).filter(t => t > now - CODE_MINUTES * 60_000);
    if (recent.length >= MAX_WRONG) {
      return { ok: false, why: `${MAX_WRONG} wrong codes in ${CODE_MINUTES} minutes: wait, then type link again` };
    }
    const code = String(text).trim().toUpperCase().replace(/[\s-]/g, "");
    const p = this.pending.get(code);
    if (!p || p.expires <= now) {
      if (p) this.pending.delete(code);
      this.wrong.set(key, [...recent, now]);
      return {
        ok: false,
        why: p
          ? `that code expired (a code lasts ${CODE_MINUTES} minutes): type link again on ${p.platform}`
          : `${code} is no code I gave, or it was used already`,
      };
    }
    if (p.platform === platform) {
      return { ok: false, why: `that code goes back on ${other(platform)}, by direct message to me there, not here` };
    }
    this.pending.delete(code);
    return { ok: true, from: p };
  }
}

// For Fluxcord's mention parser (patches/0001): the mention of a linked account in the other side's form, else null
// so that it keeps its name path. The file is read again only when it changed.
let cache = { file: null, mtime: 0, store: null };
export function linkedMention(fromPlatform, id, toPlatform) {
  if (fromPlatform === toPlatform || !PLATFORMS.includes(fromPlatform) || !PLATFORMS.includes(toPlatform)) return null;
  const file = linksPath();
  let mtime;
  try {
    mtime = fs.statSync(file).mtimeMs;
  } catch {
    return null;
  }
  if (cache.file !== file || cache.mtime !== mtime) {
    try {
      cache = { file, mtime, store: new LinkStore(file) };
    } catch (e) {
      // a mention keeps its name path rather than the message failing to cross; said once per change of the file
      console.error(`fluxcord: ${file} cannot be read (${e.message}): mentions go by name until it is fixed`);
      cache = { file, mtime, store: null };
    }
  }
  const l = cache.store?.find(fromPlatform, id);
  return l ? `<@${l[toPlatform]}>` : null;
}
