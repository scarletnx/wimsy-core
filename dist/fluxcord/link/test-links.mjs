// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// links.mjs's tests, offline: codes given and sent back on the other side, a code expired, wrong, reused or sent back
// on its own side, links made, replaced and taken away, and the lookup Fluxcord's patched mention parser makes.
//
//   node dist/fluxcord/link/test-links.mjs
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fluxcord-links-"));
process.env.FLUXCORD_DATA_DIR = dir;
const { Codes, LinkStore, linkedMention, CODE_MINUTES, MAX_WRONG } = await import("./links.mjs");
const file = path.join(dir, "links.json");
let failed = 0;

function check(name, fn) {
  try {
    fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    failed++;
    console.log(`FAIL ${name}: ${e.message}`);
  }
}

const T = 1_800_000_000_000;
const seq = s => {
  let i = 0;
  return n => s.charCodeAt(i++ % s.length) % n;
};

check("a code given on one side and sent back on the other proves the pair", () => {
  const c = new Codes(seq("abcdefgh"));
  const code = c.issue("discord", "111", "@dravee", T);
  assert.match(code, /^[A-Z2-9]{8}$/);
  const r = c.redeem(code.toLowerCase().slice(0, 4) + "-" + code.slice(4), "fluxer", "999", T + 60_000);
  assert.equal(r.ok, true);
  assert.deepEqual([r.from.platform, r.from.id, r.from.name], ["discord", "111", "@dravee"]);
});

check("a code expires after its minutes", () => {
  const c = new Codes();
  const code = c.issue("discord", "111", "@dravee", T);
  const r = c.redeem(code, "fluxer", "999", T + CODE_MINUTES * 60_000);
  assert.equal(r.ok, false);
  assert.match(r.why, /expired \(a code lasts 10 minutes\): type link again on discord/);
});

check("a wrong code is refused, named, and too many stop the next unread", () => {
  const c = new Codes();
  const code = c.issue("fluxer", "999", "@dravee", T);
  for (let i = 0; i < MAX_WRONG; i++) {
    const r = c.redeem("ZZZZZZZZ", "discord", "111", T + i);
    assert.equal(r.why, "ZZZZZZZZ is no code I gave, or it was used already");
  }
  const r = c.redeem(code, "discord", "111", T + 10);
  assert.equal(r.ok, false);
  assert.match(r.why, /5 wrong codes in 10 minutes/);
  assert.equal(c.redeem(code, "discord", "111", T + CODE_MINUTES * 60_000 + 20).ok, false); // expired by then
});

check("a code works once", () => {
  const c = new Codes();
  const code = c.issue("discord", "111", "@dravee", T);
  assert.equal(c.redeem(code, "fluxer", "999", T).ok, true);
  const again = c.redeem(code, "fluxer", "999", T + 1);
  assert.equal(again.ok, false);
  assert.match(again.why, /no code I gave, or it was used already/);
});

check("a code sent back on its own side is refused and stays good", () => {
  const c = new Codes();
  const code = c.issue("discord", "111", "@dravee", T);
  const r = c.redeem(code, "discord", "222", T);
  assert.equal(r.why, "that code goes back on fluxer, by direct message to me there, not here");
  assert.equal(c.redeem(code, "fluxer", "999", T + 1).ok, true);
});

check("a new code takes the place of the account's earlier one", () => {
  const c = new Codes();
  const first = c.issue("discord", "111", "@dravee", T);
  const second = c.issue("discord", "111", "@dravee", T + 1);
  assert.equal(c.redeem(first, "fluxer", "999", T + 2).ok, false);
  assert.equal(c.redeem(second, "fluxer", "999", T + 3).ok, true);
});

check("links are kept in a 600 file, replaced and taken away", () => {
  const s = new LinkStore(file);
  assert.deepEqual(s.link("111", "999", new Date(T)), []);
  assert.equal((fs.statSync(file).mode & 0o777).toString(8), "600");
  const again = new LinkStore(file);
  assert.equal(again.find("fluxer", "999").discord, "111");
  const replaced = again.link("111", "998", new Date(T + 1));
  assert.deepEqual(replaced.map(l => l.fluxer), ["999"]);
  assert.equal(again.find("fluxer", "999"), null);
  assert.equal(again.unlink("discord", "111").fluxer, "998");
  assert.equal(again.unlink("discord", "111"), null);
  assert.deepEqual(new LinkStore(file).links, []);
});

check("a file of another version stops the store, named", () => {
  const bad = path.join(dir, "bad.json");
  fs.writeFileSync(bad, JSON.stringify({ version: 2, links: [] }));
  assert.throws(() => new LinkStore(bad), /version 2 with object links is not what this reads \(version 1\)/);
});

check("the mention lookup: a linked account's id on the other side, else nothing", () => {
  new LinkStore(file).link("111", "999", new Date(T));
  assert.equal(linkedMention("discord", "111", "fluxer"), "<@999>");
  assert.equal(linkedMention("fluxer", "999", "discord"), "<@111>");
  assert.equal(linkedMention("discord", "222", "fluxer"), null);
  assert.equal(linkedMention("discord", "111", "discord"), null);
});

check("the lookup follows the file, and a broken file means names, said", () => {
  const s = new LinkStore(file);
  s.unlink("discord", "111");
  const t = new Date(Date.now() + 5000);
  fs.utimesSync(file, t, t);
  assert.equal(linkedMention("discord", "111", "fluxer"), null);
  fs.writeFileSync(file, "{");
  const t2 = new Date(Date.now() + 10000);
  fs.utimesSync(file, t2, t2);
  const said = [];
  const err = console.error;
  console.error = m => said.push(m);
  try {
    assert.equal(linkedMention("discord", "111", "fluxer"), null);
  } finally {
    console.error = err;
  }
  assert.match(said[0], /links.json cannot be read .*: mentions go by name until it is fixed/);
});

fs.rmSync(dir, { recursive: true, force: true });
if (failed) {
  console.log(`test-links.mjs: ${failed} failed`);
  process.exit(1);
}
