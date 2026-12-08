// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// config.js's tests, offline: each case an env file in a temporary folder, config.js imported by a node of its own with
// FLUXCORD_ENV_FILE pointing at it, and what it exports or the error it stops with checked.
//
//   node dist/fluxcord/test-config.mjs
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const config = path.join(path.dirname(fileURLToPath(import.meta.url)), "config.js");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fluxcord-config-"));
const TOKEN = "MTU2.discord-secret-value";
const FLUXER = "1579.fluxer-secret-value";
const full = [
  `FLUXCORD_DISCORD_TOKEN=${TOKEN}`,
  "FLUXCORD_DISCORD_CLIENT_ID=1561146939511148625",
  `FLUXCORD_FLUXER_TOKEN="${FLUXER}"`,
  "FLUXCORD_FLUXER_EMOJI_GUILD=1579641859834130432",
];
let failed = 0;

function load(lines, extraEnv = {}) {
  const file = path.join(dir, `env-${Math.random().toString(36).slice(2)}`);
  fs.writeFileSync(file, lines.join("\n") + "\n", { mode: 0o600 });
  const r = spawnSync(
    process.execPath,
    ["--input-type=module", "-e", `import c from ${JSON.stringify(config)}; console.log(JSON.stringify(c))`],
    { env: { ...process.env, FLUXCORD_ENV_FILE: file, ...extraEnv }, encoding: "utf8" },
  );
  return { status: r.status, out: r.stdout ? (r.status === 0 ? JSON.parse(r.stdout) : r.stdout) : null, err: r.stderr };
}

function check(name, fn) {
  try {
    fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    failed++;
    console.log(`FAIL ${name}: ${e.message}`);
  }
}

check("a full file gives every value, the ports off", () => {
  const r = load(["# comment", "", ...full, "FLUXCORD_ADMINS=464275051307335700, 1221517882022694992"]);
  assert.equal(r.status, 0, r.err);
  assert.equal(r.out.DiscordBotToken, TOKEN);
  assert.equal(r.out.FluxerBotToken, FLUXER);
  assert.equal(r.out.FluxerTempEmojiGuildId, "1579641859834130432");
  assert.deepEqual(r.out.AdminAccountIds, ["464275051307335700", "1221517882022694992"]);
  assert.equal(r.out.FluxerAPIBaseURL, "https://fluxer.com/api");
  assert.equal(r.out.BotPrefix, "fc!");
  assert.equal(r.out.DataFolderPath, "/var/db/fluxcord");
  assert.equal(r.out.HealthcheckEnabled, false);
  assert.equal(r.out.VoiceBridgingEnabled, false);
  assert.equal(r.out.EnableAnalytics, false);
});

check("the data folder comes from the service", () => {
  const r = load(full, { FLUXCORD_DATA_DIR: "/data/elsewhere" });
  assert.equal(r.out.DataFolderPath, "/data/elsewhere");
});

check("a needed key left empty stops it, named, with no secret said", () => {
  const r = load([...full.slice(0, 2), "FLUXCORD_FLUXER_TOKEN=", full[3]]);
  assert.notEqual(r.status, 0);
  assert.match(r.err, /FLUXCORD_FLUXER_TOKEN is empty: Fluxcord needs it/);
  assert.ok(!r.err.includes(TOKEN), "the Discord token is in the error");
});

check("a key it does not know stops it, named", () => {
  const r = load([...full, "FLUXCORD_VOICE=1"]);
  assert.notEqual(r.status, 0);
  assert.match(r.err, /FLUXCORD_VOICE is no setting of this config\.js/);
});

check("an account id that is not digits stops it, named", () => {
  const r = load([...full, "FLUXCORD_ADMINS=464275051307335700,dravee"]);
  assert.match(r.err, /FLUXCORD_ADMINS holds dravee, which is no account id/);
  const s = load([...full.slice(0, 3), "FLUXCORD_FLUXER_EMOJI_GUILD=scarlet"]);
  assert.match(s.err, /FLUXCORD_FLUXER_EMOJI_GUILD holds scarlet/);
});

check("a line with no = stops it, with its line", () => {
  const r = load([...full, "FLUXCORD_PREFIX"]);
  assert.match(r.err, /:5: no KEY=VALUE here/);
});

fs.rmSync(dir, { recursive: true, force: true });
if (failed) {
  console.log(`test-config.mjs: ${failed} failed`);
  process.exit(1);
}
