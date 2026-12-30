// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// Our patches to Fluxcord, run in Fluxcord's own code: its mention parser, patched, given a Discord message and a
// Fluxer message that mention a linked account and an unlinked one, with stand-ins for discord.js, @fluxerjs/core,
// sequelize and its database. SRC is a Fluxcord tree with patches/ applied and link/links.mjs at wimsy/links.mjs, as
// install.sh makes it:
//
//   node dist/fluxcord/test-patches.mjs SRC
import assert from "node:assert/strict";
import { registerHooks } from "node:module";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { pathToFileURL } from "node:url";

const src = path.resolve(process.argv[2] ?? "");
if (!process.argv[2] || !fs.existsSync(path.join(src, "utils/MessageContentParser.js"))) {
  console.error(`usage: node test-patches.mjs SRC, a Fluxcord tree (${src} has no utils/MessageContentParser.js)`);
  process.exit(2);
}
const stubs = {
  "discord.js":
    "export class MessageMentions {} export class Message {} export const ButtonStyle = {}; export const ComponentType = {};" +
    " export const MessageType = {}; export const MessageFlags = {};",
  "@fluxerjs/core": "export class Client {}",
  sequelize: "export const Op = {};",
  "../db/index.js": "export const BridgeEndpoint = { findAll: async () => [], findOne: async () => null };",
};
// render.js's own imports, for the name a copy shows: each named export a stand-in, NameIndicator's prefix kept as
// Fluxcord makes it (one name indicator, "[F] "/"[D] "), so the 80-character cut is the real one
const renderStubs = {
  "./emojiCfg.js": ["replyLineForPlatform", "loadingEmojiFor"],
  "./replies.js": ["renderReplyLine", "findReplyCopy"],
  "../MessageContentParser.js": ["parseMentions"],
  "../SanitizePings.js": ["sanitizePings"],
  "../MentionResolver.js": ["resolveMentions"],
  "../EmojiStickerParser.js": [
    "parseDiscordEmojiToFluxer",
    "parseFluxerEmojiToDiscord",
    "parseFluxerEmojiToFluxer",
    "traverseMessageLinks",
  ],
  "../EmbedConverter.js": ["discordEmbedToFluxer", "fluxerEmbedToDiscord", "isPlatformPreviewEmbed"],
  "../CdnLinkRefresher.js": ["refreshDiscordCdnLinks"],
  "../StickerProcessor.js": ["processSticker", "processLottieSticker"],
  "../CloudUpload.js": ["cloudUploadAttachments"],
  "../CheckManageServerPerms.js": ["checkEmbedPerms", "checkPingPerms"],
  "../BridgeToggle.js": ["isBridgeToggleEnabled"],
  "../GetFluxerUrls.js": ["getFluxerMediaBaseUrl"],
  "../FluxerClients.js": ["resolveFluxerClient"],
  "../SpoilerAttachments.js": ["isDiscordSpoilerAttachment", "toDiscordSpoilerFilename", "SPOILER_ATTACHMENT_FLAG"],
  "./download.js": ["downloadFluxerAttachment"],
  "../Logger.js": ["log"],
};
for (const [file, names] of Object.entries(renderStubs)) {
  stubs[file] = names.map((n) => `export const ${n} = async () => undefined;`).join(" ");
}
stubs["../ConfigHandler.js"] =
  "export const getFluxerInstanceConfig = async () => undefined; export default { FluxerCDNBaseURL: 'https://cdn.test' };";
stubs["../NameIndicator.js"] =
  "export const resolveNameIndicator = async () => ({ discord: '[D]', fluxer: '[F]' });" +
  " export function indicatorPrefix(p, i) { return i ? i[p] + ' ' : ''; }" +
  " export function withIndicator(n, p, i) { const x = indicatorPrefix(p, i); return x ? x + n.slice(0, 80 - x.length) : n; }";
registerHooks({
  resolve(specifier, context, next) {
    if (specifier in stubs) {
      return { url: "data:text/javascript," + encodeURIComponent(stubs[specifier]), shortCircuit: true };
    }
    return next(specifier, context);
  },
});

const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fluxcord-patches-"));
process.env.FLUXCORD_DATA_DIR = dir;
fs.writeFileSync(path.join(dir, "links.json"), JSON.stringify({ version: 1, links: [{ discord: "111", fluxer: "999" }] }));
const { MessageMentions } = await import("discord.js");
const { Client: FluxerClient } = await import("@fluxerjs/core");
const { parseMentions } = await import(pathToFileURL(path.join(src, "utils/MessageContentParser.js")).href);

const mentions = new MessageMentions();
mentions.channels = new Map();
mentions.roles = new Map();
mentions.users = new Map([
  ["111", { id: "111", tag: "dravee" }],
  ["222", { id: "222", tag: "liz" }],
]);
const fromDiscord = await parseMentions({ mentions, content: "hi <@111> and <@222>" }, null, null, "fluxer");
assert.equal(fromDiscord, "hi <@999> and @liz", "a Discord message's mentions on Fluxer");
console.log("ok   a linked Discord account's mention is its Fluxer account's; an unlinked one keeps its name");

const client = new FluxerClient();
client.guilds = { fetch: async () => { throw new Error("no guild in this test"); } };
const fromFluxer = await parseMentions(
  {
    client,
    guildId: "5",
    mentionRoles: [],
    content: "<@999> <@888>",
    mentions: [
      { id: "999", username: "dravee", discriminator: "0001" },
      { id: "888", username: "phee", discriminator: "0002" },
    ],
  },
  null,
  null,
  "discord"
);
assert.equal(fromFluxer, "<@111> @phee#0002", "a Fluxer message's mentions on Discord");
console.log("ok   a linked Fluxer account's mention is its Discord account's; an unlinked one keeps its name");

// A copy's name: the display name, with the account's own tag beside it (patches/0002), so a name another account
// took shows whose account wrote it; on Discord a username alone (discriminator "0") is the tag
const { renderIdentity, copyName } = await import(pathToFileURL(path.join(src, "utils/pipeline/render.js")).href);
const F = { discord: "[D]", fluxer: "[F]" };
const fluxerCopy = (display, username, discriminator) => ({
  platform: "fluxer",
  author: { id: "77", username, globalName: display },
  raw: { author: { username, discriminator }, guild: { id: "5", fetchMember: async () => ({ displayName: display }) } },
});
const discordCopy = (display, username) => ({
  platform: "discord",
  author: { id: "66", username, globalName: display },
  raw: { author: { username, discriminator: "0", tag: username }, guild: { members: { fetch: async () => ({ displayName: display }) } } },
});
assert.equal((await renderIdentity(fluxerCopy("DraVee", "robert", "1234"), F)).username, "[F] DraVee (@robert#1234)");
console.log("ok   a Fluxer copy under a name another account took shows the account's own tag beside it");
assert.equal((await renderIdentity(discordCopy("Liz", "xmatyo5"), F)).username, "[D] Liz (@xmatyo5)");
assert.equal((await renderIdentity(discordCopy("fuddles", "fuddles"), F)).username, "[D] fuddles");
console.log("ok   a Discord copy shows its username beside a display name, and the username alone when they are one");
const long = (await renderIdentity(fluxerCopy("x".repeat(120), "someone", "0042"), F)).username;
assert.ok(long.endsWith(" (@someone#0042)") && long.length <= 80, `a long name is cut before the tag: ${long}`);
assert.equal((await renderIdentity(fluxerCopy("DraVee", "robert", "1234"), null)).username, "DraVee (@robert#1234)");
console.log("ok   a long name is cut and the tag kept within 80 characters; with no indicator the tag still shows");
assert.equal((await renderIdentity(fluxerCopy("DraVee", "robert", "0000"), null)).username, "DraVee (@robert#0000)");
assert.equal((await renderIdentity(fluxerCopy("robert#0000", "robert", "0000"), null)).username, "robert#0000");
console.log("ok   a Fluxer tag keeps its discriminator, 0000 too");

// A Fluxer webhook's name is anyone's choice: its copy must not end as an account's does
for (const name of ["robert#1234", "DraVee (@robert#1234)"]) {
  const hook = { ...fluxerCopy(name, name, "0000"), webhookId: "8" };
  hook.author.globalName = name;
  assert.equal((await renderIdentity(hook, F)).username, `${name} (webhook)`);
}
assert.equal(copyName("fluxer", { webhookId: "8" }, "robert#1234"), "robert#1234 (webhook)");
// a Discord webhook's copy is left alone, unless its name could be a Fluxer tag's
assert.equal(copyName("discord", { webhookId: "8" }, "GitHub"), "GitHub");
assert.equal(copyName("discord", { webhookId: "8" }, "x (@robert#1234)"), "x (@robert#1234) (webhook)");
// ThreadMirror's name for a forum post's first message
assert.equal(copyName("fluxer", { author: { username: "robert", discriminator: "1234" } }, "DraVee"), "DraVee (@robert#1234)");
// and between Discord forums it carries the Discord username, never the display name alone
assert.equal(copyName("discord", { author: { username: "liz", discriminator: "0" } }, "robert#1234"), "robert#1234 (@liz)");
// a Discord bot's discriminator stays off, so its tag is none a reader takes
assert.equal(copyName("discord", { author: { username: "robert", discriminator: "1234", tag: "robert#1234" } }, "hi"), "hi (@robert)");
assert.match(fs.readFileSync(path.join(src, "utils/ThreadMirror.js"), "utf8"), /copyName\("fluxer", headMessage, guildUser\?\.displayName[\s\S]*/);
assert.match(fs.readFileSync(path.join(src, "utils/ThreadMirror.js"), "utf8"), /copyName\("discord", headMessage, /);
console.log("ok   a Fluxer webhook's copy says it is one; a forum post's first message carries its author's tag");
// A username that would end its tag as another account's (fuddlesworth's example): no tag at all
const forged = (await renderIdentity(fluxerCopy("hi", "x (@phee", "0000"), F)).username;
assert.equal(forged, "[F] hi (unverified)");
for (const [user, disc] of [["a b", "0001"], ["phee#0000", "0001"], ["a\nphee", "0001"], ["phee", "1) (@x"]]) {
  assert.ok((await renderIdentity(fluxerCopy("hi", user, disc), F)).username.endsWith(" (unverified)"), `${user} ${disc}`);
}
console.log("ok   a username that could end as another's tag gives a copy no reader takes for a tag");
fs.rmSync(dir, { recursive: true, force: true });
