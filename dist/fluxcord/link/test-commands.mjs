// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// commands.mjs's tests, offline, with messages made by hand: @AccordWimsy link in a channel (the code by direct message
// with the next step, one line in the channel), direct messages closed, the bridge's copy and the bot's own answer
// starting nothing, a code coming back on the other side, and whois, unlink and help in the mention form.
//
//   node dist/fluxcord/link/test-commands.mjs
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { Codes, LinkStore } from "./links.mjs";
import { makeHandler, parse } from "./commands.mjs";

const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fluxcord-commands-"));
const bots = { discord: { id: "50", name: "AccordWimsy" }, fluxer: { id: "60", name: "AccordWimsy" } };
let failed = 0;

async function check(name, fn) {
  try {
    await fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    failed++;
    console.log(`FAIL ${name}: ${e.message}`);
  }
}

function world(onLink) {
  const store = new LinkStore(path.join(dir, `links-${Math.random()}.json`));
  const codes = new Codes();
  const lines = [];
  return { store, codes, lines, handle: makeHandler({ store, codes, bots, onLink, log: l => lines.push(l) }) };
}

// a message, and what the bot sent: dms (to its author) and replies (where it was sent)
function msg({ id = "111", content, guild = "9", bot = false, webhookId = null, dmClosed = false, mentions }) {
  const sent = { dms: [], replies: [] };
  return {
    sent,
    content,
    guildId: guild,
    webhookId,
    mentions,
    author: {
      id,
      bot,
      username: `user${id}`,
      createDM: async () => ({
        send: async p => {
          if (dmClosed) throw new Error("Cannot send messages to this user");
          sent.dms.push(p.content);
        },
      }),
    },
    reply: async p => sent.replies.push(p.content),
  };
}

await check("parse: the mention form, aw!, a direct message, and a channel's talk", () => {
  assert.deepEqual(parse("<@50> link", false, "50"), { word: "link", rest: "" });
  assert.deepEqual(parse("<@!50>   WHOIS <@7>", false, "50"), { word: "whois", rest: "<@7>" });
  assert.deepEqual(parse("aw!unlink", false, "50"), { word: "unlink", rest: "" });
  assert.deepEqual(parse("link", true, "50"), { word: "link", rest: "" });
  assert.deepEqual(parse("K7P2-QX9M", true, "50"), { word: "code", rest: "K7P2-QX9M" });
  assert.deepEqual(parse("hello there", true, "50"), { word: "help", rest: "" });
  assert.equal(parse("link", false, "50"), null);
  assert.equal(parse("<@50> thanks!", false, "50"), null);
  assert.equal(parse("hey <@50> link", false, "50"), null);
});

await check("@AccordWimsy link in a channel: the code and the next step by DM, one line in the channel", async () => {
  const { handle } = world();
  const m = msg({ content: "<@50> link" });
  await handle("discord", m);
  assert.equal(m.sent.dms.length, 1);
  assert.match(m.sent.dms[0], /^Now, from your Fluxer account, DM AccordWimsy this code: [A-Z2-9]{8} \(valid 10 min\)/);
  assert.deepEqual(m.sent.replies, ["Sent you a DM."]);
  const code = m.sent.dms[0].match(/code: ([A-Z2-9]{8})/)[1];
  assert.ok(!m.sent.replies.join(" ").includes(code));
});

await check("direct messages closed: said in the channel with how to open them, the code never there", async () => {
  const { handle } = world();
  const m = msg({ content: "<@60> link", dmClosed: true });
  await handle("fluxer", m);
  assert.equal(m.sent.replies.length, 1);
  assert.match(m.sent.replies[0], /^I can't send you a direct message here \(Cannot send messages to this user\): in User Settings, Privacy/);
  assert.ok(!/[A-Z2-9]{8}/.test(m.sent.replies[0].replace("Cannot send messages to this user", "")));
});

await check("the bridge's copy of someone's command, and the bot's own answer, start nothing", async () => {
  const { handle, codes } = world();
  const copy = msg({ content: "@AccordWimsy link", webhookId: "800", bot: true });
  await handle("fluxer", copy);
  const copyWithMention = msg({ content: "<@60> link", webhookId: "800", bot: true });
  await handle("fluxer", copyWithMention);
  const own = msg({ id: "60", content: "<@60> link", bot: true });
  await handle("fluxer", own);
  for (const m of [copy, copyWithMention, own]) assert.deepEqual(m.sent, { dms: [], replies: [] });
  assert.equal(codes.pending.size, 0);
});

await check("a code from the channel form, sent back by DM on the other side, links the two", async () => {
  const { handle, store } = world();
  const asked = msg({ id: "111", content: "<@50> link" });
  await handle("discord", asked);
  const code = asked.sent.dms[0].match(/code: ([A-Z2-9]{8})/)[1];
  const back = msg({ id: "999", content: code, guild: null });
  await handle("fluxer", back);
  assert.match(back.sent.replies[0], /^Linked: this Fluxer account, @user999, and the Discord account @user111/);
  assert.equal(store.find("discord", "111").fluxer, "999");
});

await check("a link made runs the role sync on the pair; its failure is said and the link stays", async () => {
  const seen = [];
  const { handle, store, lines } = world(async (d, f) => {
    seen.push([d, f]);
    throw new Error("Missing Access");
  });
  const asked = msg({ id: "111", content: "link", guild: null });
  await handle("discord", asked);
  const wrong = msg({ id: "999", content: "ZZZZZZZZ", guild: null });
  await handle("fluxer", wrong);
  assert.deepEqual(seen, []);
  const code = asked.sent.dms[0].match(/code: ([A-Z2-9]{8})/)[1];
  const back = msg({ id: "999", content: code, guild: null });
  await handle("fluxer", back);
  assert.deepEqual(seen, [["111", "999"]]);
  assert.match(back.sent.replies[0], /^Linked:/);
  assert.equal(store.find("discord", "111").fluxer, "999");
  assert.ok(lines.includes("roles after linking discord 111 and fluxer 999 failed: Missing Access"), lines.join("\n"));
});

await check("whois, unlink and help in the mention form", async () => {
  const { handle, store } = world();
  store.link("111", "999");
  const mentions = { users: new Map([["50", { id: "50" }], ["111", { id: "111", username: "user111" }]]) };
  mentions.users.filter = f => {
    const out = new Map([...mentions.users].filter(([, u]) => f(u)));
    out.first = () => [...out.values()][0];
    return out;
  };
  const who = msg({ id: "222", content: "<@50> whois <@111>", mentions });
  await handle("discord", who);
  assert.match(who.sent.replies[0], /^@user111 is linked to the Fluxer account 999/);
  const helpMsg = msg({ content: "<@50> help" });
  await handle("discord", helpMsg);
  assert.match(helpMsg.sent.replies[0], /`@AccordWimsy link` in a channel/);
  const un = msg({ id: "111", content: "<@50> unlink" });
  await handle("discord", un);
  assert.equal(un.sent.replies[0], "Unlinked from the Fluxer account 999.");
  assert.equal(store.find("discord", "111"), null);
});

await check("the account list is told of each link made and taken away, and of nothing else", async () => {
  const store = new LinkStore(path.join(dir, "links-change.json"));
  let changes = 0;
  const handle = makeHandler({ store, codes: new Codes(), bots, onChange: () => changes++ });
  const asked = msg({ content: "<@50> link" });
  await handle("discord", asked);
  await handle("fluxer", msg({ id: "999", guild: null, content: "ZZZZZZZZ" }));
  await handle("discord", msg({ content: "<@50> unlink" }));
  assert.equal(changes, 0);
  await handle("fluxer", msg({ id: "999", guild: null, content: asked.sent.dms[0].match(/code: ([A-Z2-9]{8})/)[1] }));
  assert.equal(changes, 1);
  await handle("discord", msg({ content: "<@50> unlink" }));
  assert.equal(changes, 2);
});

await check("with the account list on, the code's message and help say that the link is public; off, they do not", async () => {
  for (const listed of [true, false]) {
    const store = new LinkStore(path.join(dir, `links-public-${listed}.json`));
    const handle = makeHandler({ store, codes: new Codes(), bots, listed });
    const link = msg({ content: "<@50> link" }), ask = msg({ content: "<@50> help" });
    await handle("discord", link);
    await handle("discord", ask);
    for (const said of [link.sent.dms[0], ask.sent.replies[0]]) {
      assert.equal(said.includes("shown on the public account list on both servers; `unlink` takes it off."), listed, said);
    }
  }
});

fs.rmSync(dir, { recursive: true, force: true });
if (failed) {
  console.log(`test-commands.mjs: ${failed} failed`);
  process.exit(1);
}
