// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// The bridge's account links, answered by the same bots as Fluxcord on a gateway session of their own
// (docs/FLUXCORD.md); what it answers is commands.mjs, and with fluxcord_link_listen who wrote a bridged message
// (bridged.mjs), and with fluxcord_link_discord_guild and fluxcord_link_fluxer_guild a linked person's twinned roles
// (roles.mjs), and with fluxcord_link_list_channel the public account list (list.mjs). Installed in Fluxcord's folder (wimsy/), whose discord.js and @fluxerjs/core it uses, and whose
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
import { AccountList, channelIo, REFRESH_MS } from "./list.mjs";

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

// The public account list: the Discord channel turns it on, its Fluxer twin is beside it
const listIn = { discord: process.env.FLUXCORD_LINK_LIST_CHANNEL || "", fluxer: process.env.FLUXCORD_LINK_LIST_FLUXER_CHANNEL || "" };
for (const [side, id] of Object.entries(listIn)) {
  const name = side === "discord" ? "fluxcord_link_list_channel" : "fluxcord_link_list_fluxer_channel";
  if (id && !/^\d{17,20}$/.test(id)) throw new Error(`${name} is "${id}": not a channel id (17 to 20 digits)`);
}
if (listIn.fluxer && !listIn.discord) {
  throw new Error(`fluxcord_link_list_fluxer_channel is "${listIn.fluxer}" and fluxcord_link_list_channel is unset: ` +
    "the Discord channel turns the list on");
}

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

const apis = {
  discord: {
    recent: id => discord.rest.get(`/channels/${id}/messages`, { query: new URLSearchParams({ limit: "100" }) }),
    post: (path, body) => discord.rest.post(path, { body }),
    patch: (path, body) => discord.rest.patch(path, { body }),
    del: path => discord.rest.delete(path),
  },
  fluxer: {
    recent: id => fluxer.rest.get(`/channels/${id}/messages?limit=100`),
    post: (path, body) => fluxer.rest.post(path, { body }),
    patch: (path, body) => fluxer.rest.patch(path, { body }),
    del: path => fluxer.rest.delete(path),
  },
};
const list = listIn.discord ? new AccountList({
  store, log,
  lookup: id => fluxer.rest.get(`/users/${id}`),
  sides: Object.entries(listIn).filter(([, id]) => id)
    .map(([platform, id]) => ({ platform, io: channelIo(apis[platform], id, () => bots[platform].id) })),
}) : null;
log(list ? `list: Discord channel ${listIn.discord}, Fluxer channel ${listIn.fluxer || "none"}` :
  "list: off (fluxcord_link_list_channel unset)");

const handle = makeHandler({ store, codes: new Codes(), bots, log, onChange: () => list?.refresh(), listed: Boolean(list),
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
if (list) {
  // posted again when deleted
  discord.on(DiscordEvents.MessageDelete, m => m.channelId === listIn.discord && list.refresh());
  fluxer.on(FluxerEvents.MessageDelete, m => m.channelId === listIn.fluxer && list.refresh());
  fluxer.on(FluxerEvents.MessageCreate, m => m.webhookId || list.seen(m.author));
}
let up = 0; // both bots up: one full pass of the role sync, and the list written and then hourly
const ready = () => {
  if (++up !== 2) return;
  roles?.all().catch(e => log(`roles: full pass failed: ${e.message}`));
  if (list) {
    list.refresh();
    setInterval(() => list.refresh(), REFRESH_MS);
  }
};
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
