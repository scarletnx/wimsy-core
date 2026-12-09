// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// roles.mjs's tests, offline, on fake servers: a linked person's twinned Discord roles given on Fluxer and taken back,
// roles with no twin and @everyone left alone, a side the person is not on, a state file missing or broken (said once,
// read again once it changes), and a full pass that goes on past a failure.
//
//   node dist/fluxcord/link/test-roles.mjs
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { RoleSync, readRoleMap } from "./roles.mjs";

const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fluxcord-roles-"));
const DG = "100"; // the Discord server, whose id is its @everyone role's
const FG = "900"; // the Fluxer community, the same for its @everyone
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

let n = 0;
function stateFile(roles) {
  const file = path.join(dir, `state-${n++}.json`);
  fs.writeFileSync(file, JSON.stringify({ roles, channels: {} }));
  return file;
}

// Discord roles 1 and 2 twinned as Fluxer 91 and 92; @everyone in the map too, as mirror-guild.py may keep it
const ROLES = { [DG]: FG, 1: "91", 2: "92" };

function setup({ roles = ROLES, file = stateFile(roles), discordHeld = {}, fluxerHas = {}, links } = {}) {
  const calls = [];
  const lines = [];
  const store = {
    links: links ?? [{ discord: "d1", fluxer: "f1" }],
    find(platform, id) {
      return this.links.find(l => l[platform] === id) ?? null;
    },
  };
  const fx = { ...fluxerHas };
  const sync = new RoleSync({
    store, file, discordGuild: DG, fluxerGuild: FG, log: l => lines.push(l),
    discord: { roles: async id => (id in discordHeld ? [...discordHeld[id]] : null) },
    fluxer: {
      roles: async id => (id in fx ? [...fx[id]] : null),
      add: async (id, r) => {
        if (r === "boom") throw new Error("Missing Permissions");
        calls.push(["add", id, r]);
        fx[id].push(r);
      },
      remove: async (id, r) => {
        calls.push(["remove", id, r]);
        fx[id] = fx[id].filter(x => x !== r);
      },
    },
  });
  return { sync, calls, lines, fx, store, file };
}

await check("a linked person's twinned Discord roles are given on Fluxer, the ones held already left", async () => {
  const t = setup({ discordHeld: { d1: [DG, "1", "2"] }, fluxerHas: { f1: [FG, "92"] } });
  assert.deepEqual(await t.sync.member("d1"), { add: ["91"], remove: [] });
  assert.deepEqual(t.calls, [["add", "f1", "91"]]);
  assert.ok(t.lines.some(l => l === "roles: fluxer f1 given 91, as discord d1 holds 1"), t.lines.join("\n"));
});

await check("a twinned role taken away on Discord is taken away on Fluxer", async () => {
  const t = setup({ discordHeld: { d1: ["1"] }, fluxerHas: { f1: ["91", "92"] } });
  assert.deepEqual(await t.sync.member("d1"), { add: [], remove: ["92"] });
  assert.deepEqual(t.calls, [["remove", "f1", "92"]]);
  assert.ok(t.lines.includes("roles: fluxer f1 lost 92, as discord d1 no longer holds 2"), t.lines.join("\n"));
});

await check("a Fluxer role with no Discord twin, and @everyone, are never touched", async () => {
  const t = setup({ discordHeld: { d1: [] }, fluxerHas: { f1: [FG, "77", "91"] } });
  assert.deepEqual(await t.sync.member("d1"), { add: [], remove: ["91"] });
  assert.deepEqual(t.fx.f1, [FG, "77"]);
});

await check("a Discord role with no twin (a bot's, say) and @everyone give nothing", async () => {
  const t = setup({ discordHeld: { d1: [DG, "5"] }, fluxerHas: { f1: [] } });
  assert.deepEqual(await t.sync.member("d1"), { add: [], remove: [] });
  assert.deepEqual(t.calls, []);
});

await check("the map leaves @everyone out on both sides", () => {
  const m = readRoleMap(stateFile({ [DG]: "x", y: FG, 1: "91" }), DG, FG);
  assert.deepEqual([...m], [["1", "91"]]);
});

await check("someone not in the Discord server keeps their Fluxer roles, and it is said", async () => {
  const t = setup({ discordHeld: {}, fluxerHas: { f1: ["91"] } });
  const r = await t.sync.member("d1");
  assert.match(r.skipped, /discord d1 is not in the Discord server: fluxer f1's roles stay as they are/);
  assert.deepEqual(t.calls, []);
  assert.ok(t.lines.some(l => l.includes("discord d1 is not in the Discord server")));
});

await check("someone not in the Fluxer community gets nothing, and it is said", async () => {
  const t = setup({ discordHeld: { d1: ["1"] }, fluxerHas: {} });
  const r = await t.sync.member("d1");
  assert.match(r.skipped, /fluxer f1 is not in the Fluxer community/);
  assert.deepEqual(t.calls, []);
});

await check("an account not linked moves nothing", async () => {
  const t = setup({ discordHeld: { d9: ["1"] }, fluxerHas: { f1: [] } });
  assert.equal(await t.sync.member("d9"), null);
  assert.deepEqual(t.calls, []);
});

await check("a state file missing, then broken, then fixed: said once per change, read again when fixed", async () => {
  const file = path.join(dir, "late.json");
  const t = setup({ file, discordHeld: { d1: ["1"] }, fluxerHas: { f1: [] } });
  assert.match((await t.sync.member("d1")).skipped, /no role map: ENOENT/);
  await t.sync.member("d1");
  assert.equal(t.lines.filter(l => l.includes("cannot be read")).length, 1, t.lines.join("\n"));
  fs.writeFileSync(file, JSON.stringify({ channels: {} }));
  assert.match((await t.sync.member("d1")).skipped, /has no "roles" map/);
  fs.writeFileSync(file, JSON.stringify({ roles: ROLES }));
  fs.utimesSync(file, new Date(), new Date(Date.now() + 5000));
  assert.deepEqual(await t.sync.member("d1"), { add: ["91"], remove: [] });
  assert.ok(t.lines.includes(`roles: 2 Discord roles twinned on Fluxer, from ${file}`), t.lines.join("\n"));
});

await check("a full pass goes on past a pair that fails, naming both ids and why", async () => {
  const t = setup({
    roles: { 1: "boom", 2: "92" },
    links: [{ discord: "d1", fluxer: "f1" }, { discord: "d2", fluxer: "f2" }],
    discordHeld: { d1: ["1"], d2: ["2"] },
    fluxerHas: { f1: [], f2: [] },
  });
  assert.deepEqual(await t.sync.all(), { done: 1, failed: 1 });
  assert.deepEqual(t.calls, [["add", "f2", "92"]]);
  assert.ok(t.lines.includes("roles: discord d1 and fluxer f1 failed: Missing Permissions"), t.lines.join("\n"));
  assert.ok(t.lines.includes("roles: full pass over 2 links, 1 failed"));
});

fs.rmSync(dir, { recursive: true, force: true });
if (failed) {
  console.log(`${failed} failed`);
  process.exit(1);
}
console.log("all passed");
