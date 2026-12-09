// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// A linked person's Discord roles, held on Fluxer too (docs/FLUXCORD.md): one way, Discord to Fluxer, and only the
// roles mirror-guild.py twinned (its state file maps each Discord role id to its Fluxer one). A Fluxer role with no
// Discord twin is never touched, and @everyone never moves.
import fs from "node:fs";

// The Discord role id -> Fluxer role id map in mirror-guild.py's state file, @everyone left out
export function readRoleMap(file, discordGuild, fluxerGuild) {
  const data = JSON.parse(fs.readFileSync(file, "utf8"));
  if (typeof data?.roles !== "object" || data.roles === null || Array.isArray(data.roles)) {
    throw new Error(`${file} has no "roles" map of Discord role id to Fluxer role id (mirror-guild.py's state)`);
  }
  return new Map(Object.entries(data.roles).filter(([d, f]) => d !== discordGuild && f !== fluxerGuild));
}

// discord: { roles(id) -> [role id] | null }; fluxer: { roles(id) -> [role id] | null, add(id, role), remove(id, role) };
// null is "not a member there"
export class RoleSync {
  constructor({ store, file, discordGuild, fluxerGuild, discord, fluxer, log = () => {} }) {
    Object.assign(this, { store, file, discordGuild, fluxerGuild, discord, fluxer, log });
    this.loaded = { mtime: null, map: null, error: null };
  }

  // The map, read again only when the file changed; a file it cannot read is said once per change
  map() {
    let mtime;
    try {
      mtime = fs.statSync(this.file).mtimeMs;
    } catch (e) {
      mtime = `missing: ${e.message}`;
    }
    if (this.loaded.mtime !== mtime) {
      try {
        this.loaded = { mtime, map: readRoleMap(this.file, this.discordGuild, this.fluxerGuild), error: null };
        this.log(`roles: ${this.loaded.map.size} Discord roles twinned on Fluxer, from ${this.file}`);
      } catch (e) {
        this.loaded = { mtime, map: null, error: e.message };
        this.log(`roles: ${this.file} cannot be read (${e.message}): no role moves until it can`);
      }
    }
    return this.loaded.map;
  }

  // One linked pair brought in line -> { add, remove } of Fluxer role ids, or { skipped: why }
  async pair(link) {
    const map = this.map();
    if (!map) return { skipped: `no role map: ${this.loaded.error}` };
    const held = await this.discord.roles(link.discord);
    if (held === null) {
      const why = `discord ${link.discord} is not in the Discord server: fluxer ${link.fluxer}'s roles stay as they are`;
      this.log(`roles: ${why}`);
      return { skipped: why };
    }
    const has = await this.fluxer.roles(link.fluxer);
    if (has === null) {
      const why = `fluxer ${link.fluxer} is not in the Fluxer community: discord ${link.discord}'s roles go nowhere`;
      this.log(`roles: ${why}`);
      return { skipped: why };
    }
    const twinOf = new Map([...map].map(([d, f]) => [f, d]));
    const want = new Set(held.filter(r => map.has(r)).map(r => map.get(r)));
    const add = [...want].filter(r => !has.includes(r));
    const remove = has.filter(r => twinOf.has(r) && !want.has(r));
    for (const r of add) {
      await this.fluxer.add(link.fluxer, r);
      this.log(`roles: fluxer ${link.fluxer} given ${r}, as discord ${link.discord} holds ${twinOf.get(r)}`);
    }
    for (const r of remove) {
      await this.fluxer.remove(link.fluxer, r);
      this.log(`roles: fluxer ${link.fluxer} lost ${r}, as discord ${link.discord} no longer holds ${twinOf.get(r)}`);
    }
    return { add, remove };
  }

  // The pair of a Discord account, if it is linked
  async member(discordId) {
    const link = this.store.find("discord", discordId);
    return link ? this.pair(link) : null;
  }

  // Every linked pair; one that fails is said and the rest go on -> { done, failed }
  async all() {
    let done = 0;
    let failed = 0;
    for (const link of [...this.store.links]) {
      try {
        await this.pair(link);
        done++;
      } catch (e) {
        failed++;
        this.log(`roles: discord ${link.discord} and fluxer ${link.fluxer} failed: ${e.message}`);
      }
    }
    this.log(`roles: full pass over ${done + failed} links, ${failed} failed`);
    return { done, failed };
  }
}
