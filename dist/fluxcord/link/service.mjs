// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// The bridge's account links, answered by the same bots as Fluxcord on a gateway session of their own
// (docs/FLUXCORD.md): link, unlink, whois and help, by direct message to the bot or with aw! in a channel. Installed
// in Fluxcord's folder (wimsy/), whose discord.js and @fluxerjs/core it uses, and whose config.js gives the tokens.
import { Client as DiscordClient, GatewayIntentBits, Partials, Events as DiscordEvents } from "discord.js";
import { Client as FluxerClient, Events as FluxerEvents } from "@fluxerjs/core";
import config from "../config.js";
import { Codes, LinkStore, other, CODE_MINUTES } from "./links.mjs";

const PREFIX = "aw!";
const NAMES = { discord: "Discord", fluxer: "Fluxer" };
const store = new LinkStore();
const codes = new Codes();

function log(...args) {
  console.log("fluxcord-link:", ...args);
}

function nameOf(user) {
  const d = user.discriminator && user.discriminator !== "0" && user.discriminator !== "0000" ? `#${user.discriminator}` : "";
  return `@${user.username}${d}`;
}

const HELP = `Link your Discord and Fluxer accounts, so a mention of you on one side pings you on the other:
1. Send me \`link\` by direct message (or \`${PREFIX}link\` in a channel) on one side.
2. I answer there, by direct message, with a code good for ${CODE_MINUTES} minutes.
3. Send me that code by direct message on the other side, from your account there.
\`unlink\` takes the link away, \`whois\` says what you are linked to (\`${PREFIX}whois @someone\` in a channel, for them).`;

async function dm(user, text) {
  const ch = await user.createDM();
  await ch.send({ content: text });
}

async function handle(platform, message) {
  if (message.author.bot || message.webhookId) return;
  const inDm = !message.guildId;
  let text = (message.content ?? "").trim();
  if (!inDm) {
    if (!text.toLowerCase().startsWith(PREFIX)) return;
    text = text.slice(PREFIX.length).trim();
  } else if (text.toLowerCase().startsWith(PREFIX)) {
    text = text.slice(PREFIX.length).trim();
  }
  const [word, ...rest] = text.split(/\s+/);
  const command = (word ?? "").toLowerCase();
  const user = message.author;
  const reply = t => message.reply({ content: t, allowedMentions: { parse: [] } });

  if (command === "link") {
    const code = codes.issue(platform, user.id, nameOf(user));
    try {
      await dm(user, `Your code: **${code}**. Within ${CODE_MINUTES} minutes, send it to me by direct message on ` +
        `${NAMES[other(platform)]}, from your ${NAMES[other(platform)]} account. It links that account to this ` +
        `${NAMES[platform]} one, ${nameOf(user)}. If you did not ask for it, do nothing.`);
      if (!inDm) await reply("I sent you the code by direct message.");
      log(`${platform} ${user.id} asked for a code`);
    } catch (e) {
      await reply(`I could not send you a direct message here (${e.message}): open your direct messages to me, then ` +
        "ask again.");
    }
    return;
  }
  if (command === "unlink") {
    const gone = store.unlink(platform, user.id);
    log(gone ? `${platform} ${user.id} unlinked from ${other(platform)} ${gone[other(platform)]}` : `${platform} ${user.id} unlink: none`);
    await reply(gone ? `Unlinked: this account and the ${NAMES[other(platform)]} account ${gone[other(platform)]} are no ` +
      "longer one person to the bridge." : "This account is linked to nothing.");
    return;
  }
  if (command === "whois") {
    const target = inDm ? user : (message.mentions?.users?.first?.() ?? [...(message.mentions?.values?.() ?? [])][0] ?? user);
    const l = store.find(platform, target.id);
    await reply(l ? `${nameOf(target)} is linked to the ${NAMES[other(platform)]} account ${l[other(platform)]} ` +
      `(<@${l[other(platform)]}> there), since ${l.linked_at}.` : `${nameOf(target)} is linked to nothing.`);
    return;
  }
  if (command === "help" || command === "") {
    await reply(HELP);
    return;
  }
  if (inDm && /^[A-Za-z0-9-]{6,12}$/.test(text)) {
    const r = codes.redeem(text, platform, user.id);
    if (!r.ok) {
      log(`${platform} ${user.id} sent a code that failed: ${r.why}`);
      await reply(`Not linked: ${r.why}.`);
      return;
    }
    const [discord, fluxer] = platform === "discord" ? [user.id, r.from.id] : [r.from.id, user.id];
    const replaced = store.link(discord, fluxer);
    log(`linked discord ${discord} and fluxer ${fluxer}` + (replaced.length ? `, replacing ${JSON.stringify(replaced)}` : ""));
    await reply(`Linked: this ${NAMES[platform]} account, ${nameOf(user)}, and the ${NAMES[r.from.platform]} account ` +
      `${r.from.name} are one person to the bridge now: a mention of you on either side pings you on the other.` +
      (replaced.length ? ` The link each had before is gone.` : "") + " `unlink` takes it away.");
    return;
  }
  if (inDm) await reply(`I did not understand that.\n${HELP}`);
}

const discord = new DiscordClient({
  intents: [GatewayIntentBits.Guilds, GatewayIntentBits.GuildMessages, GatewayIntentBits.MessageContent,
    GatewayIntentBits.DirectMessages],
  partials: [Partials.Channel, Partials.Message],
});
discord.on(DiscordEvents.MessageCreate, m => handle("discord", m).catch(e => log("discord:", e)));
discord.once(DiscordEvents.ClientReady, c => log(`discord: up as ${c.user.tag}`));
discord.on(DiscordEvents.Error, e => log("discord:", e));

const fluxer = new FluxerClient({ rest: { api: config.FluxerAPIBaseURL } });
fluxer.on(FluxerEvents.MessageCreate, m => handle("fluxer", m).catch(e => log("fluxer:", e)));
fluxer.once(FluxerEvents.Ready, () => log(`fluxer: up as ${fluxer.user?.username}`));
fluxer.on(FluxerEvents.Error, e => log("fluxer:", e));

log(`links in ${store.file}: ${store.links.length}`);
await discord.login(config.DiscordBotToken);
await fluxer.login(config.FluxerBotToken);
