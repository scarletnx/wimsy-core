// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
//
// What the account links' bot answers (docs/FLUXCORD.md): link, unlink, whois and help, sent to it by direct message,
// or in a channel after a mention of it (@AccordWimsy link) or after aw!. A code goes only by direct message; in a
// channel the bot answers in one line. A message a bot or a webhook sent (the bridge's copy of someone's command, the
// bot's own answer) is never a command.
import { other, CODE_MINUTES } from "./links.mjs";

export const PREFIX = "aw!";
export const NAMES = { discord: "Discord", fluxer: "Fluxer" };
const WORDS = ["link", "unlink", "whois", "help"];
const OPEN_DMS = {
  discord: "in the server's menu, Privacy Settings, turn on Direct Messages",
  fluxer: "in User Settings, Privacy, let members of this community send you direct messages",
};

export function nameOf(user) {
  const d = user.discriminator && !["0", "0000"].includes(String(user.discriminator)) ? `#${user.discriminator}` : "";
  return `@${user.username}${d}`;
}

// The command a message holds: { word, rest } or null. In a channel it must open with a mention of the bot or aw!
export function parse(content, inDm, botId) {
  let text = String(content ?? "").trim();
  const mention = new RegExp(`^<@!?${botId}>\\s*`);
  if (botId && mention.test(text)) text = text.replace(mention, "");
  else if (text.toLowerCase().startsWith(PREFIX)) text = text.slice(PREFIX.length).trim();
  else if (!inDm) return null;
  const [word = "", ...rest] = text.split(/\s+/);
  const w = word.toLowerCase();
  if (WORDS.includes(w)) return { word: w, rest: rest.join(" ") };
  if (inDm) return /^[A-Za-z0-9-]{6,12}$/.test(text) ? { word: "code", rest: text } : { word: "help", rest: "" };
  return null;
}

// said before anyone links, while the account list is on (list.mjs)
const PUBLIC = "The link is shown on the public account list on both servers; `unlink` takes it off.";

export function help(botName, listed = false) {
  return `Link your Discord and Fluxer accounts, so a mention of you on one side pings you on the other:
1. On one side, send me \`link\` by direct message, or \`@${botName} link\` in a channel.
2. I send you a code by direct message, good for ${CODE_MINUTES} minutes, and where to send it.
3. Send that code by direct message to me on the other side, from your account there.
\`unlink\` takes the link away, \`whois\` says what you are linked to (\`@${botName} whois @someone\` in a channel, for them).` + (listed ? `\n${PUBLIC}` : "");
}

// handle(platform, message): bots maps each platform to its bot's { id, name }; onLink(discord, fluxer) runs after
// each link made (the role sync), and its failure is said without undoing the link; onChange() after each link made or
// taken away (the account list); listed: the account list is on, so a link is public
export function makeHandler({ store, codes, bots, log = () => {}, onLink = async () => {}, onChange = () => {},
  listed = false }) {
  return async function handle(platform, message) {
    if (message.author?.bot || message.webhookId) return;
    const inDm = !message.guildId;
    const cmd = parse(message.content, inDm, bots[platform].id);
    if (!cmd) return;
    const user = message.author;
    const there = other(platform);
    const reply = t => message.reply({ content: t, allowedMentions: { parse: [] } });
    const dm = async t => (await user.createDM()).send({ content: t });

    if (cmd.word === "link") {
      const code = codes.issue(platform, user.id, nameOf(user));
      const steps = `Now, from your ${NAMES[there]} account, DM ${bots[there].name} this code: ${code} (valid ` +
        `${CODE_MINUTES} min). It links that account to this ${NAMES[platform]} one, ${nameOf(user)}; if you did not ` +
        "ask for it, do nothing." + (listed ? ` ${PUBLIC}` : "");
      try {
        await dm(steps);
      } catch (e) {
        log(`${platform} ${user.id} asked for a code; the direct message failed: ${e.message}`);
        await reply(`I can't send you a direct message here (${e.message}): ${OPEN_DMS[platform]}, then ask again.`);
        return;
      }
      log(`${platform} ${user.id} asked for a code`);
      if (!inDm) await reply("Sent you a DM.");
      return;
    }
    if (cmd.word === "unlink") {
      const gone = store.unlink(platform, user.id);
      if (gone) onChange();
      log(gone ? `${platform} ${user.id} unlinked from ${there} ${gone[there]}` : `${platform} ${user.id} unlink: none`);
      await reply(gone ? `Unlinked from the ${NAMES[there]} account ${gone[there]}.` : "You are linked to nothing.");
      return;
    }
    if (cmd.word === "whois") {
      const mentioned = inDm ? null : (message.mentions?.users?.filter?.(u => u.id !== bots[platform].id)?.first?.() ??
        [...(message.mentions?.values?.() ?? [])].find(u => u.id !== bots[platform].id));
      const target = mentioned ?? user;
      const l = store.find(platform, target.id);
      await reply(l ? `${nameOf(target)} is linked to the ${NAMES[there]} account ${l[there]}, since ${l.linked_at}.` :
        `${nameOf(target)} is linked to nothing.`);
      return;
    }
    if (cmd.word === "help") {
      await reply(help(bots[platform].name, listed));
      return;
    }
    // a direct message that is no command: a code coming back
    const r = codes.redeem(cmd.rest, platform, user.id);
    if (!r.ok) {
      log(`${platform} ${user.id} sent a code that failed: ${r.why}`);
      await reply(`Not linked: ${r.why}.`);
      return;
    }
    const [discord, fluxer] = platform === "discord" ? [user.id, r.from.id] : [r.from.id, user.id];
    const replaced = store.link(discord, fluxer);
    onChange();
    log(`linked discord ${discord} and fluxer ${fluxer}` + (replaced.length ? `, replacing ${JSON.stringify(replaced)}` : ""));
    await reply(`Linked: this ${NAMES[platform]} account, ${nameOf(user)}, and the ${NAMES[r.from.platform]} account ` +
      `${r.from.name} are one person to the bridge now: a mention of you on either side pings you on the other.` +
      (replaced.length ? " The link each had before is gone." : "") + " `unlink` takes it away.");
    try {
      await onLink(discord, fluxer);
    } catch (e) {
      log(`roles after linking discord ${discord} and fluxer ${fluxer} failed: ${e.message}`);
    }
  };
}
