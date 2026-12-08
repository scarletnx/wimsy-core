// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// bridged.mjs's tests, offline, over Fluxcord's own tables in node's SQLite and a server on 127.0.0.1: a Fluxer
// author linked or not, a webhook not the bridge's, a copy not recorded yet or never, a Discord message's copy, a copy
// from another channel's webhook, a thread's copy, and every way a request or its answer can fail its signature.
//
//   node dist/fluxcord/link/test-bridged.mjs
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { DatabaseSync } from "node:sqlite";
import { DISCORD_EPOCH, handler, listenOn, lookup, readSecret, refused, signature } from "./bridged.mjs";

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

// Fluxcord's tables as its migrations made them on the bridge (sqlite_master, 2026-12-08)
const db = new DatabaseSync(":memory:");
db.exec(`CREATE TABLE \`BridgeEndpoints\` (\`id\` INTEGER PRIMARY KEY AUTOINCREMENT, \`platform\` TEXT NOT NULL,
  \`instanceId\` VARCHAR(255) NOT NULL DEFAULT 'default', \`channelId\` VARCHAR(255) NOT NULL,
  \`guildId\` VARCHAR(255) NOT NULL, \`webhookId\` VARCHAR(255), \`webhookToken\` VARCHAR(255),
  \`kind\` TEXT NOT NULL DEFAULT 'channel', \`autoMirrored\` TINYINT(1) NOT NULL DEFAULT 0, \`tagMap\` JSON,
  \`BridgeGroupId\` INTEGER NOT NULL, \`ParentBridgeEndpointId\` INTEGER, \`createdAt\` DATETIME NOT NULL,
  \`updatedAt\` DATETIME NOT NULL)`);
db.exec(`CREATE TABLE \`MessageLinks\` (\`id\` INTEGER PRIMARY KEY AUTOINCREMENT, \`linkGroup\` VARCHAR(255) NOT NULL,
  \`messageId\` VARCHAR(255) NOT NULL, \`replyId\` VARCHAR(255), \`authorId\` VARCHAR(255),
  \`BridgeEndpointId\` INTEGER NOT NULL REFERENCES \`BridgeEndpoints\` (\`id\`), \`createdAt\` DATETIME NOT NULL,
  \`updatedAt\` DATETIME NOT NULL)`);
const endpoint = db.prepare(
  "INSERT INTO BridgeEndpoints (platform, channelId, guildId, webhookId, kind, BridgeGroupId, ParentBridgeEndpointId, " +
    "createdAt, updatedAt) VALUES (?, ?, ?, ?, ?, 1, ?, 'now', 'now')"
);
const DISCORD = endpoint.run("discord", "300000000000000001", "200000000000000001", "700000000000000001", "channel", null).lastInsertRowid;
const FLUXER = endpoint.run("fluxer", "400000000000000001", "500000000000000001", "710000000000000001", "channel", null).lastInsertRowid;
const OTHER = endpoint.run("discord", "300000000000000002", "200000000000000001", "700000000000000002", "channel", null).lastInsertRowid;
const THREAD = endpoint.run("discord", "300000000000000003", "200000000000000001", null, "thread", DISCORD).lastInsertRowid;
const row = db.prepare(
  "INSERT INTO MessageLinks (linkGroup, messageId, authorId, BridgeEndpointId, createdAt, updatedAt) VALUES (?, ?, ?, ?, 'now', 'now')"
);
// a group as Fluxcord writes it: the source's row first, then each copy's
function group(id, source, copies, author) {
  row.run(id, source[1], author, source[0]);
  for (const [at, message] of copies) row.run(id, message, author, at);
}
const LIZ_F = "1579000000000000001"; // Fluxer accounts
const ANON_F = "1579000000000000002";
const LIZ_D = "1221517882022694992"; // the Discord account LIZ_F linked
const NOW = 1_800_000_000_000;
const old = n => String(((BigInt(NOW - 3_600_000) - DISCORD_EPOCH) << 22n) + BigInt(n)); // an hour old
const fresh = n => String(((BigInt(NOW - 1_000) - DISCORD_EPOCH) << 22n) + BigInt(n)); // a second old
group("g-liz", [FLUXER, "1579100000000000001"], [[DISCORD, old(1)]], LIZ_F);
group("g-anon", [FLUXER, "1579100000000000002"], [[DISCORD, old(2)]], ANON_F);
group("g-discord", [DISCORD, old(3)], [[FLUXER, "1579100000000000003"]], "464275051307335700");
group("g-other", [FLUXER, "1579100000000000004"], [[OTHER, old(4)]], LIZ_F);
group("g-thread", [FLUXER, "1579100000000000005"], [[THREAD, old(5)]], LIZ_F);
group("g-none", [FLUXER, "1579100000000000006"], [[DISCORD, old(6)]], null);

const store = { find: (platform, id) => (platform === "fluxer" && id === LIZ_F ? { discord: LIZ_D, fluxer: LIZ_F } : null) };
const names = { [LIZ_F]: "phanie", [ANON_F]: "someone" };
const name = async id => names[id] ?? null;
const deps = { db, store, name, now: () => NOW, wait: async () => {} };
const HOOK = "700000000000000001";

await check("a linked Fluxer author's copy names them and their Discord account", async () => {
  assert.deepEqual(await lookup(deps, old(1), HOOK), { webhook: true, bridged: true, author: LIZ_F, name: "phanie", linked: LIZ_D });
});

await check("an unlinked Fluxer author's copy names them, linked to no one", async () => {
  assert.deepEqual(await lookup(deps, old(2), HOOK), { webhook: true, bridged: true, author: ANON_F, name: "someone", linked: null });
});

await check("a webhook none of the bridge's endpoints has is not the bridge's, whatever the message", async () => {
  const got = await lookup(deps, old(1), "799999999999999999");
  assert.deepEqual(got, { webhook: false, bridged: false, why: "webhook 799999999999999999 is none of the bridge's" });
});

await check("a copy of a Discord message is not a Fluxer author's", async () => {
  const got = await lookup(deps, old(3), HOOK);
  assert.equal(got.bridged, false);
  assert.match(got.why, /is the source of its group/);
});

await check("a copy posted by another channel's webhook is refused, naming both webhooks", async () => {
  const got = await lookup(deps, old(4), HOOK);
  assert.equal(got.bridged, false);
  assert.equal(got.why, `the bridge posted message ${old(4)} with webhook 700000000000000002, not ${HOOK}`);
});

await check("a thread's copy goes through its channel's webhook", async () => {
  assert.equal((await lookup(deps, old(5), HOOK)).linked, LIZ_D);
});

await check("a copy with no author recorded says so", async () => {
  assert.equal((await lookup(deps, old(6), HOOK)).why, `the bridge recorded no author for message ${old(6)}`);
});

await check("an old message with no record is answered at once, without waiting for one", async () => {
  let waited = 0;
  const got = await lookup({ ...deps, wait: async () => waited++ }, old(9), HOOK);
  assert.deepEqual([got.why, waited], [`the bridge has no record of message ${old(9)}`, 0]);
});

await check("a fresh copy Fluxcord records while the lookup waits is found", async () => {
  let waited = 0;
  const wait = async () => {
    if (++waited === 3) group("g-late", [FLUXER, "1579100000000000010"], [[DISCORD, fresh(10)]], LIZ_F);
  };
  const got = await lookup({ ...deps, wait }, fresh(10), HOOK);
  assert.deepEqual([got.linked, waited], [LIZ_D, 3]);
});

await check("a fresh copy never recorded gives up after its tries", async () => {
  let waited = 0;
  const got = await lookup({ ...deps, wait: async () => waited++ }, fresh(11), HOOK);
  assert.deepEqual([got.bridged, waited], [false, 9]);
});

const SECRET = "s".repeat(40);
const T = NOW / 1000;
await check("a request is signed with the secret, its time and its url", () => {
  const url = `/bridged/discord/${old(1)}?webhook=${HOOK}`;
  const headers = { "x-wimsy-time": String(T), "x-wimsy-sign": signature(SECRET, "request", T, url) };
  assert.equal(refused(SECRET, headers, url, T + 59), null);
  assert.equal(refused(SECRET, headers, url, T + 61), `X-Wimsy-Time ${T} is 61 s from this server's ${T + 61}, past 60 s`);
  assert.equal(refused("t".repeat(40), headers, url, T), "X-Wimsy-Sign is not this secret's");
  assert.equal(refused(SECRET, headers, url.replace(HOOK, "700000000000000002"), T), "X-Wimsy-Sign is not this secret's");
  assert.equal(refused(SECRET, { "x-wimsy-sign": headers["x-wimsy-sign"] }, url, T), "X-Wimsy-Time is not a time in seconds");
  const answer = { ...headers, "x-wimsy-sign": signature(SECRET, "response", T, url, "{}") };
  assert.equal(refused(SECRET, answer, url, T), "X-Wimsy-Sign is not this secret's"); // an answer is no request
});

// the handler on a real socket: what AogoWimsy sends, and what it checks of the answer
const http = await import("node:http");
const logs = [];
const server = http.createServer(handler({ secret: SECRET, db, store, name, log: m => logs.push(m), now: () => NOW }));
await new Promise(ok => server.listen(0, "127.0.0.1", ok));
const base = `http://127.0.0.1:${server.address().port}`;
async function ask(url, { secret = SECRET, time = T, method = "GET" } = {}) {
  const r = await fetch(base + url, { method, headers: { "X-Wimsy-Time": String(time), "X-Wimsy-Sign": signature(secret, "request", time, url) } });
  const text = await r.text();
  return { status: r.status, text, body: JSON.parse(text), sign: r.headers.get("x-wimsy-sign") };
}

await check("a signed request gets the lookup, its answer signed with the request's time and url", async () => {
  const url = `/bridged/discord/${old(1)}?webhook=${HOOK}`;
  const got = await ask(url);
  assert.deepEqual([got.status, got.body.linked], [200, LIZ_D]);
  assert.equal(got.sign, signature(SECRET, "response", T, url, got.text));
  assert.notEqual(got.sign, signature(SECRET, "response", T + 1, url, got.text));
});

await check("a request signed with another secret gets 401, unsigned, and the refusal is logged", async () => {
  const got = await ask(`/bridged/discord/${old(1)}?webhook=${HOOK}`, { secret: "x".repeat(40) });
  assert.deepEqual([got.status, got.body.error, got.sign], [401, "X-Wimsy-Sign is not this secret's", null]);
  assert.match(logs.at(-1), /^bridged: refused a request from 127\.0\.0\.1: X-Wimsy-Sign is not this secret's$/);
});

await check("anything but the one GET is 404, naming what was asked", async () => {
  const got = await ask(`/bridged/discord/${old(1)}`);
  assert.equal(got.status, 404);
  assert.equal(got.body.error, `GET /bridged/discord/${old(1)}: GET /bridged/discord/<message id>?webhook=<webhook id> is all this answers`);
  assert.equal((await ask(`/bridged/discord/${old(1)}?webhook=${HOOK}`, { method: "POST" })).status, 404);
});
server.close();

await check("the secret's file is refused unless only its owner reads it, and too short a secret too", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fluxcord-bridged-"));
  const file = path.join(dir, "secret");
  try {
    fs.writeFileSync(file, `${SECRET}\n`, { mode: 0o644 });
    fs.chmodSync(file, 0o644);
    assert.throws(() => readSecret(file), { message: `${file} has mode 644: it must be 600 or stricter, as it holds the secret` });
    fs.chmodSync(file, 0o600);
    assert.equal(readSecret(file), SECRET);
    fs.writeFileSync(file, "short\n");
    assert.throws(() => readSecret(file), { message: `${file} holds 5 characters: the secret needs 32 or more` });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

await check("the listen address is host:port or a port", () => {
  assert.deepEqual(listenOn("192.168.28.1:8766"), { host: "192.168.28.1", port: 8766 });
  assert.deepEqual(listenOn("8766"), { host: undefined, port: 8766 });
  assert.throws(() => listenOn("192.168.28.1:http"), { message: 'FLUXCORD_LINK_LISTEN is "192.168.28.1:http": not host:port nor a port from 1 to 65535' });
});

if (failed) {
  console.log(`test-bridged.mjs: ${failed} failed`);
  process.exit(1);
}
