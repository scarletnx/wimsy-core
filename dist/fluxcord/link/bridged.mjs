// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// Who wrote a message the bridge posted on Discord (docs/FLUXCORD.md, "Who wrote a bridged message"): the Fluxer
// author Fluxcord recorded for that copy, and the Discord account links.json ties it to. Read-only. A request and its
// answer each carry an HMAC of a secret both ends keep in a 600 file, so neither a stranger's question nor a forged
// answer passes, and the secret itself never crosses the network.
import crypto from "node:crypto";
import fs from "node:fs";
import http from "node:http";

export const SKEW_SECONDS = 60; // how far a request's time may be from this server's
export const FRESH_MS = 15_000; // a copy this young may not be recorded yet: Fluxcord records it once Discord answers
export const TRIES = 10;
export const RETRY_MS = 300;
export const DISCORD_EPOCH = 1420070400000n;

export function signature(secret, ...parts) {
  return crypto.createHmac("sha256", secret).update(parts.join("\n")).digest("hex");
}

// null when the request is signed with the secret within SKEW_SECONDS, else why not
export function refused(secret, headers, url, now = Date.now() / 1000) {
  const time = Number(headers["x-wimsy-time"]);
  const sign = String(headers["x-wimsy-sign"] ?? "");
  if (!/^\d{1,12}$/.test(String(headers["x-wimsy-time"] ?? ""))) return "X-Wimsy-Time is not a time in seconds";
  if (Math.abs(now - time) > SKEW_SECONDS) {
    return `X-Wimsy-Time ${time} is ${Math.round(now - time)} s from this server's ${Math.round(now)}, past ${SKEW_SECONDS} s`;
  }
  const want = Buffer.from(signature(secret, "request", time, url), "hex");
  const got = Buffer.from(/^[0-9a-f]{64}$/.test(sign) ? sign : "", "hex");
  if (got.length !== want.length || !crypto.timingSafeEqual(got, want)) return "X-Wimsy-Sign is not this secret's";
  return null;
}

function age(messageId, now) {
  return now - Number((BigInt(messageId) >> 22n) + DISCORD_EPOCH);
}

// db: a node:sqlite DatabaseSync over Fluxcord's database; store: a LinkStore; name(id): a Fluxer account's name, or
// null. {webhook: whether the webhook is one of the bridge's, bridged: whether the message is its copy of a Fluxer
// message, and then author, name and linked (the Discord id, or null); else why}
export async function lookup({ db, store, name, now = Date.now, wait = ms => new Promise(ok => setTimeout(ok, ms)) },
  messageId, webhookId) {
  const hook = db.prepare("SELECT 1 FROM BridgeEndpoints WHERE platform = 'discord' AND webhookId = ? LIMIT 1");
  if (!hook.get(webhookId)) return { webhook: false, bridged: false, why: `webhook ${webhookId} is none of the bridge's` };
  const copyOf = db.prepare(
    "SELECT ml.id, ml.linkGroup AS grp, be.webhookId AS hook, parent.webhookId AS parentHook FROM MessageLinks ml " +
      "JOIN BridgeEndpoints be ON be.id = ml.BridgeEndpointId " +
      "LEFT JOIN BridgeEndpoints parent ON parent.id = be.ParentBridgeEndpointId " +
      "WHERE ml.messageId = ? AND be.platform = 'discord' LIMIT 1"
  );
  let copy = copyOf.get(messageId);
  for (let n = 1; !copy && n < TRIES && age(messageId, now()) < FRESH_MS; n++) {
    await wait(RETRY_MS);
    copy = copyOf.get(messageId);
  }
  if (!copy) return { webhook: true, bridged: false, why: `the bridge has no record of message ${messageId}` };
  if (copy.hook !== webhookId && copy.parentHook !== webhookId) {
    return { webhook: true, bridged: false, why: `the bridge posted message ${messageId} with webhook ${copy.hook ?? copy.parentHook}, not ${webhookId}` };
  }
  // A group's first row is its source: Fluxcord records the source before any copy (pipeline/create.js, ThreadMirror.js)
  const source = db
    .prepare(
      "SELECT ml.id, ml.authorId AS author, be.platform FROM MessageLinks ml " +
        "JOIN BridgeEndpoints be ON be.id = ml.BridgeEndpointId WHERE ml.linkGroup = ? ORDER BY ml.id LIMIT 1"
    )
    .get(copy.grp);
  if (!source || source.id === copy.id) {
    return { webhook: true, bridged: false, why: `message ${messageId} is the source of its group in the bridge's records, not a copy` };
  }
  if (source.platform !== "fluxer") {
    return { webhook: true, bridged: false, why: `message ${messageId} is the bridge's copy of a ${source.platform} message, not a Fluxer one` };
  }
  if (!source.author) return { webhook: true, bridged: false, why: `the bridge recorded no author for message ${messageId}` };
  const link = store.find("fluxer", source.author);
  return {
    webhook: true,
    bridged: true,
    author: source.author,
    name: (await name(source.author)) ?? null,
    linked: link ? link.discord : null,
  };
}

// GET /bridged/discord/<message id>?webhook=<webhook id>, signed both ways
export function handler({ secret, db, store, name, log = () => {}, now }) {
  return async (req, res) => {
    const send = (status, body, time) => {
      const text = JSON.stringify(body);
      const headers = { "Content-Type": "application/json" };
      if (time !== undefined) headers["X-Wimsy-Sign"] = signature(secret, "response", time, req.url, text);
      res.writeHead(status, headers);
      res.end(text);
    };
    const why = refused(secret, req.headers, req.url, now ? now() / 1000 : undefined);
    if (why) {
      log(`bridged: refused a request from ${req.socket?.remoteAddress}: ${why}`);
      return send(401, { error: why });
    }
    const time = Number(req.headers["x-wimsy-time"]);
    const found = req.url.match(/^\/bridged\/discord\/(\d{17,20})\?webhook=(\d{17,20})$/);
    if (req.method !== "GET" || !found) {
      return send(404, { error: `${req.method} ${req.url}: GET /bridged/discord/<message id>?webhook=<webhook id> is all this answers` }, time);
    }
    try {
      send(200, await lookup({ db, store, name, ...(now ? { now } : {}) }, found[1], found[2]), time);
    } catch (e) {
      log(`bridged: message ${found[1]}: ${e.message}`);
      send(500, { error: e.message }, time);
    }
  };
}

// The secret in a file only its owner reads, of 32 letters or more; else an Error naming what is wrong
export function readSecret(file) {
  const mode = fs.statSync(file).mode & 0o777;
  if (mode & 0o077) throw new Error(`${file} has mode ${mode.toString(8)}: it must be 600 or stricter, as it holds the secret`);
  const secret = fs.readFileSync(file, "utf8").trim();
  if (secret.length < 32) throw new Error(`${file} holds ${secret.length} characters: the secret needs 32 or more`);
  return secret;
}

// host:port, or a port alone for every address
export function listenOn(text) {
  const at = text.lastIndexOf(":");
  const host = at < 0 ? "" : text.slice(0, at);
  const port = Number(at < 0 ? text : text.slice(at + 1));
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error(`FLUXCORD_LINK_LISTEN is ${JSON.stringify(text)}: not host:port nor a port from 1 to 65535`);
  }
  return { host: host || undefined, port };
}

export function serve({ listen, secret, db, store, name, log }) {
  const { host, port } = listenOn(listen);
  const server = http.createServer(handler({ secret, db, store, name, log }));
  server.listen(port, host, () => log(`bridged: answering on ${listen}`));
  return server;
}
