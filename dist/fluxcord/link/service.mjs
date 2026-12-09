// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// The bridge's account links, answered by the same bots as Fluxcord on a gateway session of their own
// (docs/FLUXCORD.md); what it answers is commands.mjs, and with fluxcord_link_listen who wrote a bridged message
// (bridged.mjs), and with fluxcord_link_discord_guild and fluxcord_link_fluxer_guild a linked person's twinned roles
// (roles.mjs). Installed in Fluxcord's folder (wimsy/), whose discord.js and @fluxerjs/core it uses, and whose
// config.js gives the tokens.
import { Client as DiscordClient, GatewayIntentBits, Partials, Events as DiscordEvents } from "discord.js";
import { Client as FluxerClient, Events as FluxerEvents } from "@fluxerjs/core";
import path from "node:path";
import { DatabaseSync } from "node:sqlite";
import config from "../config.js";
import { Codes, LinkStore } from "./links.mjs";
import { makeHandler } from "./commands.mjs";
import { readSecret, serve } from "./bridged.mjs";
import { RoleSync } from "./roles.mjs";

function log(...args) {
  console.log("fluxcord-link:", ...args);
}

const store = new LinkStore();
const bots = { discord: { id: null, name: "AccordWimsy" }, fluxer: { id: null, name: "AccordWimsy" } };

// The role sync: both servers named, or neither (off); one alone is refused with what was given
const DG = process.env.FLUXCORD_LINK_DISCORD_GUILD || "";
const FG = process.env.FLUXCORD_LINK_FLUXER_GUILD || "";
if (Boolean(DG) !== Boolean(FG)) {
  throw new Error(`the role sync needs both servers: fluxcord_link_discord_guild is "${DG}" and ` +
    `fluxcord_link_fluxer_guild is "${FG}" (set both, or neither for no role sync)`);
}
const rolesFile = process.env.FLUXCORD_LINK_ROLES_STATE ||
  path.join(process.env.FLUXCORD_DATA_DIR || "/var/db/fluxcord", "mirror-state.json");

const discord = new DiscordClient({
  // the members intent (privileged: on in the developer portal) only with the role sync, which reads role changes
  intents: [GatewayIntentBits.Guilds, GatewayIntentBits.GuildMessages, GatewayIntentBits.MessageContent,
    GatewayIntentBits.DirectMessages, ...(DG ? [GatewayIntentBits.GuildMembers] : [])],
  partials: [Partials.Channel, Partials.Message, Partials.GuildMember],
});
const fluxer = new FluxerClient({ rest: { api: config.FluxerAPIBaseURL } });

const roles = DG ? new RoleSync({
  store, file: rolesFile, discordGuild: DG, fluxerGuild: FG, log,
  discord: {
    async roles(id) {
      const guild = await discord.guilds.fetch(DG);
      try {
        return [...(await guild.members.fetch({ user: id, force: true })).roles.cache.keys()];
      } catch (e) {
        if (e.code === 10007 || e.code === 10013) return null; // Unknown Member, Unknown User
        throw e;
      }
    },
  },
  fluxer: {
    async roles(id) {
      try {
        return (await fluxer.rest.get(`/guilds/${FG}/members/${id}`)).roles ?? [];
      } catch (e) {
        if (e.statusCode === 404) return null;
        throw e;
      }
    },
    add: (id, role) => fluxer.rest.put(`/guilds/${FG}/members/${id}/roles/${role}`),
    remove: (id, role) => fluxer.rest.delete(`/guilds/${FG}/members/${id}/roles/${role}`),
  },
}) : null;
log(roles ? `roles: Discord ${DG} to Fluxer ${FG}, twins from ${rolesFile}` :
  "roles: off (fluxcord_link_discord_guild and fluxcord_link_fluxer_guild unset)");

const handle = makeHandler({ store, codes: new Codes(), bots, log,
  onLink: roles ? async d => roles.member(d) : undefined });
const roleChange = (what, member) => {
  if (roles && member.guild?.id === DG && store.find("discord", member.id)) {
    roles.member(member.id).catch(e => log(`roles: ${what} of discord ${member.id} failed: ${e.message}`));
  }
};
discord.on(DiscordEvents.GuildMemberUpdate, (before, after) => {
  const was = [...(before.roles?.cache?.keys() ?? [])].sort().join();
  const is = [...after.roles.cache.keys()].sort().join();
  if (before.partial || was !== is) roleChange("a role change", after);
});
discord.on(DiscordEvents.GuildMemberAdd, m => roleChange("joining", m));
let up = 0; // both bots up: one full pass of the role sync
const ready = () => ++up === 2 && roles && roles.all().catch(e => log(`roles: full pass failed: ${e.message}`));
discord.on(DiscordEvents.MessageCreate, m => bots.discord.id && handle("discord", m).catch(e => log("discord:", e)));
discord.once(DiscordEvents.ClientReady, c => {
  bots.discord = { id: c.user.id, name: c.user.username };
  log(`discord: up as ${c.user.tag}`);
  ready();
});
discord.on(DiscordEvents.Error, e => log("discord:", e));

fluxer.on(FluxerEvents.MessageCreate, m => bots.fluxer.id && handle("fluxer", m).catch(e => log("fluxer:", e)));
fluxer.once(FluxerEvents.Ready, () => {
  bots.fluxer = { id: fluxer.user?.id, name: fluxer.user?.username ?? "AccordWimsy" };
  log(`fluxer: up as ${fluxer.user?.username}`);
  ready();
});
fluxer.on(FluxerEvents.Error, e => log("fluxer:", e));

// Who wrote a bridged message, for whoever holds the secret (fluxcord_link_listen in rc.conf; unset: no port)
if (process.env.FLUXCORD_LINK_LISTEN) {
  const secret = readSecret(process.env.FLUXCORD_LINK_SECRET_FILE || "/usr/local/etc/fluxcord-link.secret");
  const dbFile = path.join(process.env.FLUXCORD_DATA_DIR || "/var/db/fluxcord", "fluxcord.db");
  const db = new DatabaseSync(dbFile, { readOnly: true, timeout: 1000 });
  const names = new Map();
  const name = async id => {
    if (!names.has(id)) {
      const user = await fluxer.users.fetch(id).catch(e => log(`bridged: Fluxer account ${id}: ${e.message}`));
      if (user) names.set(id, user.globalName || user.username);
    }
    return names.get(id) ?? null;
  };
  serve({ listen: process.env.FLUXCORD_LINK_LISTEN, secret, db, store, name, log });
}

log(`links in ${store.file}: ${store.links.length}`);
await discord.login(config.DiscordBotToken);
await fluxer.login(config.FluxerBotToken);
