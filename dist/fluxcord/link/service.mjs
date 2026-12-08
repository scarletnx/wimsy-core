// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// The bridge's account links, answered by the same bots as Fluxcord on a gateway session of their own
// (docs/FLUXCORD.md); what it answers is commands.mjs, and with fluxcord_link_listen who wrote a bridged message
// (bridged.mjs). Installed in Fluxcord's folder (wimsy/), whose discord.js and
// @fluxerjs/core it uses, and whose config.js gives the tokens.
import { Client as DiscordClient, GatewayIntentBits, Partials, Events as DiscordEvents } from "discord.js";
import { Client as FluxerClient, Events as FluxerEvents } from "@fluxerjs/core";
import path from "node:path";
import { DatabaseSync } from "node:sqlite";
import config from "../config.js";
import { Codes, LinkStore } from "./links.mjs";
import { makeHandler } from "./commands.mjs";
import { readSecret, serve } from "./bridged.mjs";

function log(...args) {
  console.log("fluxcord-link:", ...args);
}

const store = new LinkStore();
const bots = { discord: { id: null, name: "AccordWimsy" }, fluxer: { id: null, name: "AccordWimsy" } };
const handle = makeHandler({ store, codes: new Codes(), bots, log });

const discord = new DiscordClient({
  intents: [GatewayIntentBits.Guilds, GatewayIntentBits.GuildMessages, GatewayIntentBits.MessageContent,
    GatewayIntentBits.DirectMessages],
  partials: [Partials.Channel, Partials.Message],
});
discord.on(DiscordEvents.MessageCreate, m => bots.discord.id && handle("discord", m).catch(e => log("discord:", e)));
discord.once(DiscordEvents.ClientReady, c => {
  bots.discord = { id: c.user.id, name: c.user.username };
  log(`discord: up as ${c.user.tag}`);
});
discord.on(DiscordEvents.Error, e => log("discord:", e));

const fluxer = new FluxerClient({ rest: { api: config.FluxerAPIBaseURL } });
fluxer.on(FluxerEvents.MessageCreate, m => bots.fluxer.id && handle("fluxer", m).catch(e => log("fluxer:", e)));
fluxer.once(FluxerEvents.Ready, () => {
  bots.fluxer = { id: fluxer.user?.id, name: fluxer.user?.username ?? "AccordWimsy" };
  log(`fluxer: up as ${fluxer.user?.username}`);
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
