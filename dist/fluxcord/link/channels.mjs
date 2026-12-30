// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// Run once by hand at a deploy, as the bridge's bot (the tokens of config.js, as the service): makes the channels
// declared here that are missing, each readable by everyone and written by one bot, and prints their ids. A channel
// already there is never changed or deleted: one whose permissions differ is said, and nothing at all is made.
//
//   node wimsy/channels.mjs --discord-guild ID --fluxer-guild ID --aogo AOGOWIMSY_DISCORD_ID [--apply]
//
// Without --apply (or with --dry-run) it only says what it would make.
import path from "node:path";
import { pathToFileURL } from "node:url";

const VIEW = 1n << 10n;
const SEND = 1n << 11n;
const HISTORY = 1n << 16n;
// what everyone may not: send, react with a new emoji, make threads or write in them
const NO_WRITING = SEND | (1n << 6n) | (1n << 35n) | (1n << 36n) | (1n << 38n);

// writer: "bridge" (this bot on that side) or "aogo" (--aogo, Discord)
export const CHANNELS = [
  { name: "fluxer-accounts", sides: ["discord", "fluxer"], writer: "bridge",
    topic: "Which Discord account each Fluxer account is. Written by the bridge's bot." },
  { name: "builds", sides: ["discord"], writer: "aogo",
    topic: "The builds board. Written by AogoWimsy." },
];

export function overwrites(guild, writer) {
  return [
    { id: guild, type: 0, allow: String(VIEW | HISTORY), deny: String(NO_WRITING) },
    { id: writer, type: 1, allow: String(VIEW | HISTORY | SEND), deny: "0" },
  ];
}

// What of a channel there differs from the one declared, as lines; none: it is as declared
export function differs(there, want) {
  const out = [];
  if (there.type !== 0) out.push(`its type is ${there.type}, not a text channel (0)`);
  const said = o => `${o.type === 0 ? "role" : "member"} ${o.id} allow ${o.allow} deny ${o.deny}`;
  const has = (there.permission_overwrites ?? []).map(said);
  const needs = want.permission_overwrites.map(said);
  for (const n of needs) if (!has.includes(n)) out.push(`it lacks: ${n}`);
  for (const h of has) if (!needs.includes(h)) out.push(`it has besides: ${h}`);
  return out;
}

// apis, guilds: per side ("discord", "fluxer"); api.call(method, path, body). -> { ok, ids: { "name side": id } }
export async function run({ apis, guilds, aogo, apply, log = console.log }) {
  const missing = [], ids = {};
  let ok = true;
  for (const side of ["discord", "fluxer"]) {
    const me = (await apis[side].call("GET", "/users/@me")).id;
    const there = await apis[side].call("GET", `/guilds/${guilds[side]}/channels`);
    for (const c of CHANNELS.filter(c => c.sides.includes(side))) {
      const want = { name: c.name, type: 0, topic: c.topic,
        permission_overwrites: overwrites(guilds[side], c.writer === "bridge" ? me : aogo) };
      const found = there.filter(t => t.name === c.name);
      if (!found.length) {
        missing.push({ side, want });
        continue;
      }
      const why = found.length > 1 ? [`${found.length} channels have this name`] : differs(found[0], want);
      if (why.length) {
        ok = false;
        log(`${side}: #${c.name} is there and differs, left as it is:\n  ${why.join("\n  ")}`);
        continue;
      }
      ids[`${c.name} ${side}`] = found[0].id;
      log(`${side}: #${c.name} is there as declared: ${found[0].id}`);
    }
  }
  if (!ok) {
    log("nothing was made: mend or rename the channels named above");
    return { ok, ids };
  }
  for (const { side, want } of missing) {
    const what = `${side}: #${want.name} (topic "${want.topic}"; written by ${want.permission_overwrites[1].id} alone)`;
    if (!apply) {
      log(`would make ${what}`);
      continue;
    }
    ids[`${want.name} ${side}`] = (await apis[side].call("POST", `/guilds/${guilds[side]}/channels`, want)).id;
    log(`made ${what}: ${ids[`${want.name} ${side}`]}`);
  }
  return { ok, ids };
}

// the lines for rc.conf and the bots' env files
export function settings(ids, bridge) {
  const id = key => ids[key] ?? "(not made yet)";
  return [
    "rc.conf of the bridge's jail:",
    `  fluxcord_link_list_channel="${id("fluxer-accounts discord")}"`,
    `  fluxcord_link_list_fluxer_channel="${id("fluxer-accounts fluxer")}"`,
    "env file of a bot that reads the list:",
    `  AOGOWIMSY_FLUXER_LIST=${id("fluxer-accounts discord")}`,
    `  AOGOWIMSY_FLUXER_BOT=${bridge}`,
    `builds board (Discord): ${id("builds discord")}`,
  ].join("\n");
}

export function options(argv) {
  const out = { apply: false };
  const named = { "--discord-guild": "discord", "--fluxer-guild": "fluxer", "--aogo": "aogo" };
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === "--apply") out.apply = true;
    else if (argv[i] === "--dry-run") out.dry = true;
    else if (named[argv[i]] && /^\d{17,20}$/.test(argv[i + 1] ?? "")) out[named[argv[i]]] = argv[++i];
    else throw new Error(`${argv[i]} ${argv[i + 1] ?? ""}: not an option, or its id is not 17 to 20 digits`);
  }
  if (out.apply && out.dry) throw new Error("--apply and --dry-run together: give one");
  const lacks = Object.keys(named).filter(k => !out[named[k]]);
  if (lacks.length) throw new Error(`missing: ${lacks.join(", ")}`);
  return out;
}

export function api(base, token, fetcher = fetch, wait = s => new Promise(ok => setTimeout(ok, s * 1000))) {
  return {
    async call(method, route, body) {
      for (let i = 0; i < 5; i++) {
        const res = await fetcher(base + route, {
          method,
          headers: { Authorization: `Bot ${token}`, "Content-Type": "application/json",
            "User-Agent": "DiscordBot (https://github.com/scarletnx/wimsy-core, 1)" },
          body: body && JSON.stringify(body),
        });
        const got = await res.json().catch(() => ({}));
        if (res.ok) return got;
        if (res.status !== 429) throw new Error(`${method} ${base}${route} answered ${res.status}: ${JSON.stringify(got)}`);
        await wait(got.retry_after ?? 1);
      }
      throw new Error(`${method} ${base}${route}: still limited after 5 waits`);
    },
  };
}

if (import.meta.url === pathToFileURL(path.resolve(process.argv[1] ?? "")).href) {
  const o = options(process.argv.slice(2));
  const { default: config } = await import("../config.js");
  const apis = {
    discord: api("https://discord.com/api/v10", config.DiscordBotToken),
    fluxer: api(`${config.FluxerAPIBaseURL}/v1`, config.FluxerBotToken),
  };
  const { ok, ids } = await run({ apis, guilds: { discord: o.discord, fluxer: o.fluxer }, aogo: o.aogo, apply: o.apply });
  if (ok) console.log(settings(ids, (await apis.discord.call("GET", "/users/@me")).id));
  process.exitCode = ok ? 0 : 1;
}
