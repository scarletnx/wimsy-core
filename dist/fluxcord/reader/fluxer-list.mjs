// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// Which Discord account wrote a message the bridge posted on Discord, by the public list (docs/FLUXER-LIST.md).
export const HEADER = "Fluxer account list v1";
const TAG = String.raw`[^\s()@#]+#\d{4}`;
const LINE = new RegExp(String.raw`^(${TAG}) (?:<@!?)?\d{17,20}>? (?:<@!?)?(\d{17,20})>?$`, "gm");

// the account tag in a copy's name, or null
export function tagOf(name) {
  if (name.length >= 80) return null; // Discord's limit: a name this long may be cut, and end in somebody else's text
  const tag = name.endsWith(")") && name.includes(" (@") ?
    name.slice(name.lastIndexOf(" (@") + 3, -1) : name.replace(/^\[[^\]]*\] /, "");
  return new RegExp(`^${TAG}$`).test(tag) ? tag : null;
}

// message and listed (the list channel's messages) as Discord's API gives them (not discord.js objects); bridge: the
// bridge bot's id. { discord: id }, or { why } it is not verified
export function who(message, listed, bridge) {
  if (!message.webhook_id || message.application_id !== bridge) return { why: "no webhook of the bridge's posted it" };
  const tag = tagOf(message.author.username);
  if (tag === null) return { why: "its name carries no account tag" };
  const text = listed
    .filter(m => m.author.id === bridge && !m.webhook_id && m.content.startsWith(`${HEADER}:`))
    .map(m => m.content).join("\n");
  const found = [...text.matchAll(LINE)].filter(l => l[1] === tag);
  if (found.length !== 1) return { why: `${tag} is on the list ${found.length} times` };
  return { discord: found[0][2] };
}
