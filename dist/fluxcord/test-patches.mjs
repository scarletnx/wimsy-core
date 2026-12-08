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
  "discord.js": "export class MessageMentions {} export class Message {} export const ButtonStyle = {}; export const ComponentType = {};",
  "@fluxerjs/core": "export class Client {}",
  sequelize: "export const Op = {};",
  "../db/index.js": "export const BridgeEndpoint = { findAll: async () => [], findOne: async () => null };",
};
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
fs.rmSync(dir, { recursive: true, force: true });
