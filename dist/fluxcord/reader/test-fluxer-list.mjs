// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// The JavaScript reader's tests, on the list the bridge writes (link/list.mjs); test_fluxer_list.py reads cases.json too.
//
//   node dist/fluxcord/reader/test-fluxer-list.mjs
import assert from "node:assert/strict";
import fs from "node:fs";
import { pages } from "../link/list.mjs";
import { who } from "./fluxer-list.mjs";

const c = JSON.parse(fs.readFileSync(new URL("cases.json", import.meta.url), "utf8"));
for (const platform of ["discord", "fluxer"]) {
  // the cases' list is what list.mjs writes, on either side
  assert.deepEqual(c.list[platform], pages(platform, c.entries));
  const listed = [
    ...c.list[platform].map(content => ({ author: { id: c.bridge }, content })),
    { author: { id: "1" }, content: c.forged },
    { author: { id: c.bridge }, content: c.later },
  ];
  for (const [name, discord] of c.names) {
    const message = { webhook_id: "5", application_id: c.bridge, author: { username: name } };
    assert.equal(who(message, listed, c.bridge).discord ?? null, discord, name);
  }
  const good = { webhook_id: "5", application_id: c.bridge, author: { username: c.names[0][0] } };
  for (const bad of [{ application_id: "1" }, { application_id: undefined }, { webhook_id: undefined }]) {
    assert.match(who({ ...good, ...bad }, listed, c.bridge).why, /no webhook of the bridge/);
  }
}
console.log("ok   the reader, on both sides' lists");
