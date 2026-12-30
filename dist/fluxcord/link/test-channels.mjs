// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// channels.mjs's tests, offline, with fake Discord and Fluxer APIs that record each call: a dry run, the channels made,
// made once, a channel there with other permissions stopping it all, and the arguments.
//
//   node dist/fluxcord/link/test-channels.mjs
import assert from "node:assert/strict";
import { api, options, overwrites, run, settings } from "./channels.mjs";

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

const guilds = { discord: "100000000000000000", fluxer: "900000000000000000" };
const AOGO = "700000000000000000";

function fake(bot) {
  const channels = [], calls = [];
  let next = 1;
  return {
    channels,
    calls,
    async call(method, route, body) {
      calls.push(`${method} ${route}`);
      if (route === "/users/@me") return { id: bot };
      if (method === "GET") return channels;
      assert.equal(method, "POST"); // nothing is ever changed or deleted
      const c = { id: `${bot}${next++}`, ...body };
      channels.push(c);
      return c;
    },
  };
}

async function world(apply, apis = { discord: fake("50"), fluxer: fake("60") }) {
  const lines = [];
  const got = await run({ apis, guilds, aogo: AOGO, apply, log: l => lines.push(l) });
  return { apis, lines, ...got };
}

await check("a dry run makes nothing and says what it would", async () => {
  const w = await world(false);
  assert.ok(w.ok);
  assert.equal(w.apis.discord.channels.length + w.apis.fluxer.channels.length, 0);
  assert.equal(w.lines.filter(l => l.startsWith("would make")).length, 3);
});

await check("the list on both sides, the board on Discord: each read by all, written by its bot alone", async () => {
  const w = await world(true);
  assert.deepEqual(w.apis.discord.channels.map(c => c.name), ["fluxer-accounts", "builds"]);
  assert.deepEqual(w.apis.fluxer.channels.map(c => c.name), ["fluxer-accounts"]);
  const [list, board] = w.apis.discord.channels;
  assert.deepEqual(list.permission_overwrites, overwrites(guilds.discord, "50"));
  assert.deepEqual(board.permission_overwrites, overwrites(guilds.discord, AOGO));
  assert.deepEqual(w.apis.fluxer.channels[0].permission_overwrites, overwrites(guilds.fluxer, "60"));
  const [everyone, writer] = list.permission_overwrites;
  for (const bit of [6n, 11n, 35n, 36n, 38n]) assert.ok(BigInt(everyone.deny) & (1n << bit), `bit ${bit}`);
  assert.equal(BigInt(everyone.allow), (1n << 10n) | (1n << 16n));
  assert.ok(BigInt(writer.allow) & (1n << 11n));
  const text = settings(w.ids, "50");
  assert.match(text, /fluxcord_link_list_channel="501"/);
  assert.match(text, /fluxcord_link_list_fluxer_channel="601"/);
  assert.match(text, /AOGOWIMSY_FLUXER_BOT=50\n/);
  assert.match(text, /builds board \(Discord\): 502/);
  const again = await world(true, w.apis);
  assert.deepEqual(again.ids, w.ids);
  assert.equal(w.apis.discord.channels.length, 2);
});

await check("a channel there with other permissions: what differs is said and nothing at all is made", async () => {
  const apis = { discord: fake("50"), fluxer: fake("60") };
  apis.fluxer.channels.push({ id: "5", name: "fluxer-accounts", type: 0, permission_overwrites: [] });
  const w = await world(true, apis);
  assert.equal(w.ok, false);
  assert.match(w.lines.join("\n"), /fluxer: #fluxer-accounts is there and differs.*\n  it lacks: role 9/);
  assert.equal(apis.discord.channels.length, 0);
  assert.deepEqual(apis.fluxer.channels[0].permission_overwrites, []);
});

await check("the arguments: dry unless --apply, a bad or missing id named", async () => {
  const args = ["--discord-guild", guilds.discord, "--fluxer-guild", guilds.fluxer, "--aogo", AOGO];
  assert.equal(options(args).apply, false);
  assert.equal(options([...args, "--apply"]).apply, true);
  assert.throws(() => options([...args, "--apply", "--dry-run"]), /give one/);
  assert.throws(() => options(["--aogo", "abc"]), /--aogo abc/);
  assert.throws(() => options(args.slice(2)), /missing: --discord-guild/);
});

await check("the API waits out a 429 and names a refusal, without the token", async () => {
  const answers = [{ status: 429, ok: false, json: async () => ({ retry_after: 2 }) },
    { status: 403, ok: false, json: async () => ({ message: "Missing Permissions" }) }];
  const waits = [];
  const a = api("https://api.test", "tok-secret", async () => answers.shift(), async s => waits.push(s));
  const e = await a.call("POST", "/x", {}).catch(e => e);
  assert.deepEqual(waits, [2]);
  assert.match(e.message, /^POST https:\/\/api.test\/x answered 403: .*Missing Permissions/);
  assert.ok(!e.message.includes("tok-secret"));
});

if (failed) {
  console.log(`test-channels.mjs: ${failed} failed`);
  process.exit(1);
}
