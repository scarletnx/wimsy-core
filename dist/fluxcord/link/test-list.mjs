// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// list.mjs's tests, offline, with a channel made by hand: the list's lines on each side, its split under 2000 letters,
// messages edited in place, posted again and taken away, a tag nobody can look up, and a tag a stranger took over.
//
//   node dist/fluxcord/link/test-list.mjs
import assert from "node:assert/strict";
import { AccountList, channelIo, fluxerTag, pages, HEADER, MAX_LETTERS } from "./list.mjs";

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

const F1 = "1000000000000000001", F2 = "1000000000000000002", F3 = "1000000000000000003";
const D1 = "2000000000000000001", D2 = "2000000000000000002";

// a channel that only remembers; "other" wrote one message there before
function channel() {
  const messages = [{ id: "1", author: { id: "7" }, content: `${HEADER}: a stranger's` }];
  const calls = [];
  let next = 10;
  const at = path => messages.findIndex(m => m.id === path.split("/").at(-1));
  return {
    messages,
    calls,
    mine: () => messages.filter(m => m.author.id === "50").map(m => m.content),
    api: {
      recent: async () => [...messages].reverse(),
      post: async (path, body) => {
        calls.push(["post", body]);
        messages.push({ id: String(next++), author: { id: "50" }, content: body.content });
      },
      patch: async (path, body) => {
        calls.push(["patch", body]);
        messages[at(path)].content = body.content;
      },
      del: async path => {
        calls.push(["del"]);
        messages.splice(at(path), 1);
      },
    },
  };
}

function world(users, links) {
  const d = channel(), f = channel(), lines = [];
  const store = { links };
  const list = new AccountList({
    store,
    lookup: async id => {
      if (!users[id]) throw new Error("Unknown User");
      return users[id];
    },
    sides: [
      { platform: "discord", io: channelIo(d.api, "300", () => "50") },
      { platform: "fluxer", io: channelIo(f.api, "600", () => "50") },
    ],
    log: l => lines.push(l),
  });
  return { d, f, store, users, list, lines };
}

const users = () => ({ [F1]: { username: "dravee", discriminator: "0001" }, [F2]: { username: "phee", discriminator: "0" } });
const links = () => [{ discord: D1, fluxer: F1 }, { discord: D2, fluxer: F2 }];

await check("the lines: a tag with its discriminator, each side's mention, no ping", async () => {
  assert.equal(fluxerTag({ username: "a", discriminator: "0" }), "a#0000");
  const w = world(users(), links());
  await w.list.refresh();
  const [first] = w.d.mine();
  assert.match(first.split("\n")[0], /^Fluxer account list v1: /);
  assert.match(first.split("\n")[1], /send me `link`/);
  assert.deepEqual(first.split("\n").slice(2), [`dravee#0001 ${F1} <@${D1}>`, `phee#0000 ${F2} <@${D2}>`]);
  assert.deepEqual(w.f.mine()[0].split("\n").slice(2), [`dravee#0001 <@${F1}> ${D1}`, `phee#0000 <@${F2}> ${D2}`]);
  assert.deepEqual(w.d.calls[0][1].allowed_mentions, { parse: [] });
});

await check("edited in place, left alone when the same, posted again when deleted, the stranger's untouched", async () => {
  const w = world(users(), links());
  await w.list.refresh();
  w.d.calls.length = 0;
  await w.list.refresh();
  assert.deepEqual(w.d.calls, []);
  w.store.links.pop();
  await w.list.refresh();
  assert.deepEqual(w.d.calls.map(c => c[0]), ["patch"]);
  w.d.messages.splice(1, 1);
  w.d.calls.length = 0;
  await w.list.refresh();
  assert.deepEqual(w.d.calls.map(c => c[0]), ["post"]);
  assert.equal(w.d.messages[0].content, `${HEADER}: a stranger's`);
});

await check("a long list is split under 2000 letters, each part with the header, and shrinks again", async () => {
  const many = Array.from({ length: 100 }, (_, i) => ({ tag: `u${i}#0001`, fluxer: F1, discord: D1 }));
  const parts = pages("discord", many);
  assert.ok(parts.length > 1 && parts.every(p => p.length <= MAX_LETTERS && p.startsWith(HEADER)));
  assert.equal(parts.join("\n").split("\n").filter(l => l.includes("#0001 ")).length, 100);
  const w = world(users(), links());
  const io = w.list.sides[0].io;
  await io.write(parts);
  assert.equal(w.d.mine().length, parts.length);
  await io.write(pages("discord", many.slice(0, 1)));
  assert.equal(w.d.mine().length, 1);
});

await check("a tag that cannot be looked up is left off, and said", async () => {
  const u = users();
  delete u[F2];
  const w = world(u, links());
  await w.list.refresh();
  assert.ok(!w.d.mine()[0].includes("phee"));
  assert.match(w.lines.join("\n"), new RegExp(`fluxer ${F2} left off, .*Unknown User`));
});

await check("a freed tag a stranger writes under leaves its old owner at once, lookups failing too", async () => {
  const w = world(users(), links());
  await w.list.refresh();
  w.d.calls.length = 0;
  await w.list.seen({ id: F1, username: "dravee", discriminator: "0001" });
  await w.list.seen({ id: F3, username: "nobody", discriminator: "0001" });
  assert.deepEqual(w.d.calls, []);
  // the old owner is renamed and cannot be looked up yet; the stranger writes under the freed name, another case
  w.list.lookup = async () => {
    throw new Error("down");
  };
  const done = w.list.seen({ id: F3, username: "DraVee", discriminator: "0001" });
  await done;
  assert.ok(!w.d.mine()[0].includes("dravee#0001"));
  assert.ok(!w.f.mine()[0].includes("dravee#0001"));
  assert.match(w.lines.join("\n"), new RegExp(`dravee#0001 of fluxer ${F1} is off: fluxer ${F3} writes`));
});

await check("a listed account under a new tag is listed under it", async () => {
  const u = users();
  const w = world(u, links());
  await w.list.refresh();
  u[F1] = { username: "robert", discriminator: "0001" };
  await w.list.seen({ id: F1, ...u[F1] });
  assert.ok(w.d.mine()[0].includes(`robert#0001 ${F1}`) && !w.d.mine()[0].includes("dravee"));
});

await check("a rename by letter case alone is listed at once; a message during the first fill is not missed", async () => {
  const u = users();
  const w = world(u, links());
  await w.list.refresh();
  u[F1] = { username: "DraVee", discriminator: "0001" };
  await w.list.seen({ id: F1, ...u[F1] });
  assert.ok(w.d.mine()[0].includes(`DraVee#0001 ${F1}`));
  const early = world(users(), links());
  early.list.refresh();
  await early.list.seen({ id: F3, username: "dravee", discriminator: "0001" });
  assert.match(early.lines.join("\n"), new RegExp(`dravee#0001 of fluxer ${F1} is off`));
});

await check("a username that would read as another's tag, or break a line, is left off and said", async () => {
  for (const username of ["x (@phee", `a\nphee#0000 ${F3} <@${D1}>`]) {
    const w = world({ ...users(), [F1]: { username, discriminator: "0000" } }, links());
    await w.list.refresh();
    assert.deepEqual(w.d.mine()[0].split("\n").slice(2), [`phee#0000 ${F2} <@${D2}>`]);
    assert.match(w.lines.join("\n"), new RegExp(`fluxer ${F1} left off, .* is no tag a reader takes`));
  }
});

await check("a lookup that fails is tried again, and the account comes back by itself", async () => {
  const u = users();
  const phee = u[F2];
  delete u[F2];
  const w = world(u, links());
  w.list.retryMs = 10;
  await w.list.refresh();
  assert.ok(!w.d.mine()[0].includes("phee"));
  u[F2] = phee;
  const keep = setTimeout(() => {}, 100);
  await new Promise(ok => setTimeout(ok, 50));
  await w.list.queue;
  clearTimeout(keep);
  assert.ok(w.d.mine()[0].includes("phee#0000"));
});

await check("a write that fails is said and tried again; without the bot's id nothing is posted", async () => {
  const w = world(users(), links());
  let up = false;
  w.list.sides[0].io = channelIo(w.d.api, "300", () => (up ? "50" : null));
  w.list.retryMs = 10;
  await w.list.refresh();
  assert.deepEqual(w.d.mine(), []);
  assert.match(w.lines.join("\n"), /list: not written \(the bot of channel 300 is not up yet\): tried again in 0.01 s/);
  up = true;
  const keep = setTimeout(() => {}, 100); // the retry's timer alone does not keep node up
  await new Promise(ok => setTimeout(ok, 50));
  await w.list.queue;
  clearTimeout(keep);
  assert.equal(w.d.mine().length, 1);
});

if (failed) {
  console.log(`test-list.mjs: ${failed} failed`);
  process.exit(1);
}
