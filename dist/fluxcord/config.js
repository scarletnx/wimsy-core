// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// Fluxcord's config.js for a jail of this repository's (docs/FLUXCORD.md): every token and id from an env file, its
// user's and mode 600, so that this file holds no secret; the rest fixed here. A FLUXCORD_ key the file sets that is no
// setting stops the bot, naming the key, and so does a needed one left empty.
import fs from "node:fs";

// fluxcord_env_file in rc.conf, which the service exports
const envFile = process.env.FLUXCORD_ENV_FILE || "/usr/local/etc/fluxcord.env";
const env = {};
fs.readFileSync(envFile, "utf8")
  .split("\n")
  .forEach((raw, index) => {
    const line = raw.trim();
    if (!line || line.startsWith("#")) return;
    const eq = line.indexOf("=");
    if (eq < 0) throw new Error(`${envFile}:${index + 1}: no KEY=VALUE here`);
    env[line.slice(0, eq).trim()] = line.slice(eq + 1).trim().replace(/^(["'])(.*)\1$/, "$2");
  });

const asked = new Set();
const NEEDED = Symbol("needed");
// the value the env file gives a key, or the fallback; NEEDED for one Fluxcord cannot do without
function setting(name, fallback) {
  asked.add(name);
  if (env[name]) return env[name];
  if (fallback === NEEDED) throw new Error(`${envFile}: ${name} is empty: Fluxcord needs it (docs/FLUXCORD.md)`);
  return fallback;
}
function ids(name, value) {
  const list = value ? value.split(",").map(s => s.trim()).filter(Boolean) : [];
  const bad = list.find(id => !/^\d+$/.test(id));
  if (bad) throw new Error(`${envFile}: ${name} holds ${bad}, which is no account id (digits)`);
  return list;
}

const config = {
  DiscordBotToken: setting("FLUXCORD_DISCORD_TOKEN", NEEDED),
  DiscordClientId: setting("FLUXCORD_DISCORD_CLIENT_ID", NEEDED),
  FluxerBotToken: setting("FLUXCORD_FLUXER_TOKEN", NEEDED),
  FluxerAPIBaseURL: setting("FLUXCORD_FLUXER_API", "https://fluxer.com/api"),
  FluxerTempEmojiGuildId: setting("FLUXCORD_FLUXER_EMOJI_GUILD", NEEDED),
  AdminAccountIds: ids("FLUXCORD_ADMINS", setting("FLUXCORD_ADMINS", "")),
  BotPrefix: setting("FLUXCORD_PREFIX", "fc!"),
  // fluxcord_data in rc.conf, which the service exports
  DataFolderPath: process.env.FLUXCORD_DATA_DIR || "/var/db/fluxcord",
  // no port: the jail answers no one
  HealthcheckEnabled: false,
  VoiceBridgingEnabled: false,
  EnableAnalytics: false,
};
for (const key of Object.keys(env)) {
  if (key.startsWith("FLUXCORD_") && !asked.has(key)) {
    throw new Error(`${envFile}: ${key} is no setting of this config.js (docs/FLUXCORD.md lists them)`);
  }
}
for (const name of ["FLUXCORD_DISCORD_CLIENT_ID", "FLUXCORD_FLUXER_EMOJI_GUILD"]) ids(name, env[name]);

export default config;
