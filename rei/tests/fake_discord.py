# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""Discord (its REST API, its gateway and its CDN) and GitHub as the bots reach them, over TLS on 127.0.0.1:443, for
test_gateway.sh, which runs a bot in a network namespace whose /etc/hosts sends discord.com, gateway.discord.gg,
cdn.discordapp.com and api.github.com here.

    python3 -I fake_discord.py CERT KEY DROP_AFTER

The gateway sends HELLO, answers IDENTIFY with READY and each heartbeat with its ACK. Half a second after DROP_AFTER
(github: the first GitHub request, which is held open, never answered; ready: READY; replies: Tracer's answers to two
replies, below; zombie: below) it closes with 1001, as Discord going away, and from then on GET /gateway/bot gets its
connection closed with no answer.

zombie: a heartbeat every second. The first connection sends READY and the first kilobyte of a 60000-byte
MESSAGE_CREATE, then nothing, its heartbeats unanswered: a connection that stalls in the middle of a frame, which the
bot has to take for a zombie and leave. Each later one ACKs each heartbeat 0.3 s after it, as Discord's round trip, and
its second ACK is DROP_AFTER. Each connection, its READY, heartbeats and ACKs are lines, numbered by connection.

unready: a heartbeat every second, the first connection's unanswered; each later one is closed, with no CLOSE frame,
once the bot sends IDENTIFY. Nothing is dropped: the bot has to end on its own, its session never ready again.

stalled: unready's first connection, then each GET /gateway/bot after the first held open with no answer.

replies: once READY is sent, a mention asking for help in channel 7 (which Tracer answers only with
TRACER_CHANNELS=all), then someone's reply that mentions the bot and brings no file, to message 50 of channel 6, which
has a ScarletNX log and no mention (the REST API gives it; the CDN, its log); once the bot has answered it, another
person's reply to the same message.

both, for reiwimsy running Tracer beside ReiWimsy: two tokens, each its own user (ReiWimsy's 100, Tracer's 200) in
users/@me and in its gateway's READY. Once both are ready, each gateway brings the same four messages, as Discord sends
a message to every bot that reads the channel: 80, "<@200> delete #12", which mentions Tracer, 81, "see #12", 83 with
a file that is no log (mods.txt) and 82 with a ScarletNX log (game.log), neither mentioning anyone. Tracer's gateway is
given the text and files of 80 alone, as Discord gives a bot without the Message Content intent. Each answer is a line
naming the bot whose token posted it. GitHub answers issue 12. Two seconds after Tracer has answered 80 and 82 and
ReiWimsy 81 (or 30 s), the drop.

agents, for Tracer alone (user 100): its READY names server 5, whose owner is user 8. Once Tracer has registered
/tracer there (a PUT of the server's commands, a line naming them), user 8 uses /tracer agents add on bot 300 (a line
says the answer Tracer gave it), and user 9 /tracer tests pr 1 (lines say its deferral and the message written in
after it); then bot 300 and bot 301 each send a ScarletNX log mentioning Tracer, "main, round 1" (messages 90 and
91). Tracer's answers are lines; two seconds after it answered 90 (or 30 s), the drop.

nightly: the nightly channel 5 as cards of one per nightly left it: a webhook's old card, the bot's card of nightly C
(the one test_gateway.sh's state keeps), the same card again (one the state forgot), and someone talking. GitHub answers
what drawing the nightly's card (C) and main's (its prerelease, D) asks; Discord's channel listing, POST, PATCH and
DELETE work on that channel. Once it holds two messages of the bot's and someone's alone, a line says what it holds,
oldest first, and DROP_AFTER is that. Each step is a line on stderr.
"""

import asyncio
import base64
import hashlib
import json
import ssl
import struct
import sys
import time

CERT, KEY, DROP_AFTER = sys.argv[1], sys.argv[2], sys.argv[3]
MODES = ("github", "ready", "replies", "nightly", "zombie", "unready", "stalled", "both", "agents")
if DROP_AFTER not in MODES:
    sys.exit(f"fake_discord.py: DROP_AFTER is {DROP_AFTER!r}, not one of {', '.join(MODES)}")
ME = {"id": "100", "username": "FakeBot", "discriminator": "0", "bot": True}
# both: Tracer's token (test_gateway.sh's) and user, beside ReiWimsy's (any other token, ME)
TRACER_TOKEN = "TracerTracerTracerTracer.Trace0.TracerTracerTracerTracerTr"
TRACER_ME = {"id": "200", "username": "Tracer", "discriminator": "0", "bot": True}
ready_bots = {}  # both: the send of each bot's gateway connection, by its user id, once READY went
both_started = False

cue = asyncio.Event()  # what the drop waits for
registered = asyncio.Event()  # agents: Tracer's commands registered in server 5
callbacks = asyncio.Queue()  # agents: each interaction's answer, its JSON
followed = asyncio.Queue()  # agents: a deferred answer's message, written in with PATCH, its JSON
posted = asyncio.Queue()  # each message a bot posts, its JSON
broken = False
connections = 0  # the gateway connections made so far
asked = 0  # the GET /gateway/bot asked so far
# the message the replies reply to: a person's, with a log, mentioning no one; the log, as the CDN serves it
LOG = (
    "[   0.00] ScarletNX - Fake Game\n"
    "[   0.00] build: ScarletNX main 1234abc (clang 23.1.3, Linux x86_64)\n"
    "[   0.30] game: 0100aaaabbbb0000, version 1.0.0\n"
    "[   1.00] [game] loading /home/someone/save.bin\n"
)
LOG_PATH = "/attachments/6/51/game.log"
LOGGED = {
    "id": "50",
    "channel_id": "6",
    "author": {"id": "7", "username": "someone"},
    "content": "it crashes at the title screen",
    "mentions": [],
    "attachments": [
        {
            "id": "51",
            "filename": "game.log",
            "size": len(LOG),
            "url": "https://cdn.discordapp.com" + LOG_PATH,
            "content_type": "text/plain; charset=utf-8",
        }
    ],
}
# both: the files of messages 82 and 83, by their paths on the CDN
CDN = {
    LOG_PATH: LOG,
    "/attachments/6/82/game.log": LOG,
    "/attachments/6/83/mods.txt": "a list of mods\n",
    "/attachments/6/90/game.log": LOG,
    "/attachments/6/91/game.log": LOG,
}


def attached(message, name):
    """message's attachment name, as Discord lists it, its bytes CDN's"""
    path = f"/attachments/6/{message}/{name}"
    return {"id": message + "1", "filename": name, "size": len(CDN[path]), "url": "https://cdn.discordapp.com" + path}


def given(user, message):
    """message as the gateway of user gives it: Tracer (200), with no Message Content intent, is given the text and
    files of a message that mentions it alone"""
    if user != TRACER_ME["id"] or any(m["id"] == user for m in message["mentions"]):
        return message
    return dict(message, content="", attachments=[])


def reply(message, author):
    """a reply to message 50 by author, mentioning the bot and nothing else, as MESSAGE_CREATE's data"""
    return {
        "id": message,
        "channel_id": "6",
        "guild_id": "5",
        "type": 19,
        "author": {"id": author, "username": "helper" + author},
        "member": {"roles": []},
        "content": "<@" + ME["id"] + ">",
        "mentions": [ME],
        "attachments": [],
        "message_reference": {"message_id": "50", "channel_id": "6", "guild_id": "5"},
    }


def say(line):
    print(line, file=sys.stderr, flush=True)


async def request_of(reader):
    head = (await reader.readuntil(b"\r\n\r\n")).decode("latin-1").split("\r\n")
    method, target, _ = head[0].split(" ", 2)
    headers = {k.strip().lower(): v.strip() for k, v in (h.split(":", 1) for h in head[1:] if ":" in h)}
    body = b""
    if int(headers.get("content-length", "0")):
        body = await reader.readexactly(int(headers["content-length"]))
    return method, target, headers, body


def answer(writer, obj, status="200 OK", kind="application/json"):
    data = obj.encode() if isinstance(obj, str) else json.dumps(obj).encode()
    writer.write(
        b"HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n\r\n" % (status.encode(), kind.encode(), len(data))
        + data
    )


# ---- the nightly channel ----
C, D = "c" * 40, "d" * 40
HOOK = {"id": "777", "username": "GitHub Actions", "bot": True}
PERSON = {"id": "999", "username": "someone"}
# the channel, newest first; test_gateway.sh's state keeps 1500000000000000200 as nightly C's card
channel = [
    {"id": "1500000000000000400", "author": PERSON, "content": "nice", "embeds": []},
    {"id": "1500000000000000300", "author": ME, "embeds": [{"title": f"Nightly 2026-11-26 ({C[:7]})"}]},
    {"id": "1500000000000000200", "author": ME, "embeds": [{"title": f"Nightly 2026-11-26 ({C[:7]})"}]},
    {
        "id": "1500000000000000100",
        "author": HOOK,
        "webhook_id": "778",
        "embeds": [{"title": "Nightly, the workflow's"}],
    },
]
posts = 0
COMMITTED = {"commit": {"committer": {"date": "2026-11-26T00:10:00Z"}}}
PACKAGE = {"name": "ScarletNX-linux-x86_64.AppImage", "size": 1}
GITHUB = {
    "/repos/owner/repo/actions/workflows/build.yml/runs?per_page=20": {"workflow_runs": []},
    "/repos/owner/nightly/releases?per_page=100&page=1": [
        {
            "tag_name": f"nightly-2026-11-26-{C[:7]}",
            "name": f"Nightly 2026-11-26 ({C[:7]})",
            "html_url": "https://n/c",
            "published_at": "2026-11-26T03:00:00Z",
            "body": f"Built from main at [`{C[:7]}`](https://github.com/owner/repo/commit/{C}).",
            "assets": [dict(PACKAGE, browser_download_url="https://n/c/lin")],
        }
    ],
    "/repos/owner/repo/releases?per_page=100&page=1": [
        {
            "tag_name": f"main-{D[:7]}",
            "name": f"main ({D[:7]})",
            "html_url": "https://g/main-d",
            "prerelease": True,
            "published_at": "2026-11-26T10:00:00Z",
            "body": f"The build of `main` at [`{D[:7]}`](https://github.com/owner/repo/commit/{D}).",
            "assets": [dict(PACKAGE, browser_download_url="https://g/main-d/lin")],
        }
    ],
    f"/repos/owner/repo/commits/{C}": COMMITTED,
    f"/repos/owner/repo/commits/{D}": COMMITTED,
    f"/repos/owner/repo/compare/{C}...{D}": {
        "status": "ahead",
        "commits": [{"sha": D, "parents": [{"sha": C}], "commit": {"message": "[vk] a fix"}}],
    },
    f"/repos/owner/repo/actions/workflows/build.yml/runs?head_sha={C}&per_page=100&page=1": {"workflow_runs": []},
    f"/repos/owner/repo/actions/workflows/build.yml/runs?head_sha={D}&per_page=100&page=1": {"workflow_runs": []},
}


def shown(message):
    """a message of the channel as a line says it: its author, then its embed's title or its text"""
    embeds = message.get("embeds") or [{}]
    return f"{message['author']['username']}: {embeds[0].get('title') or message.get('content', '')}"


def nightly_discord(writer, method, target, body):
    """the nightly channel's listing, its POST, PATCH and DELETE; True when target was one of them"""
    global posts
    path, _, query = target.partition("?")
    if path == "/api/v10/channels/5/messages" and method == "GET":
        args = dict(kv.split("=", 1) for kv in query.split("&") if "=" in kv)
        before = int(args.get("before", "0")) or 1 << 64
        answer(writer, [m for m in channel if int(m["id"]) < before][: int(args.get("limit", "50"))])
        return True
    if path == "/api/v10/channels/5/messages" and method == "POST":
        posts += 1
        made = {"id": str(1600000000000000000 + posts), "author": ME, "embeds": json.loads(body)["embeds"]}
        channel.insert(0, made)
        say(f"discord: POST message {made['id'][-4:]}, {shown(made)}")
        answer(writer, made)
    elif path.startswith("/api/v10/channels/5/messages/"):
        mid = path.rsplit("/", 1)[1]
        held = [m for m in channel if m["id"] == mid]
        if not held:
            answer(writer, {"message": "Unknown Message", "code": 10008}, "404 Not Found")
        elif method == "DELETE":
            channel.remove(held[0])
            writer.write(b"HTTP/1.1 204 No Content\r\n\r\n")
        elif method == "PATCH":
            held[0]["embeds"] = json.loads(body)["embeds"]
            answer(writer, held[0])
        else:
            return False
        say(f"discord: {method} message {mid[-4:]}, {shown(held[0]) if held else 'none'}")
    else:
        return False
    if not cue.is_set() and len(channel) == 3 and sum(m["author"] is ME for m in channel) == 2:
        say("nightly channel, oldest first: " + " | ".join(shown(m) for m in reversed(channel)))
        cue.set()
    return True


def frame(opcode, payload, size=None):
    """a frame of payload; size, when given, is the length its header announces, of which payload is the start"""
    n = len(payload) if size is None else size
    if n < 126:
        return struct.pack("!BB", 0x80 | opcode, n) + payload
    return struct.pack("!BBH", 0x80 | opcode, 126, n) + payload


async def frame_of(reader):
    b0, b1 = await reader.readexactly(2)
    n = b1 & 0x7F
    if n == 126:
        (n,) = struct.unpack("!H", await reader.readexactly(2))
    elif n == 127:
        (n,) = struct.unpack("!Q", await reader.readexactly(8))
    mask = await reader.readexactly(4) if b1 & 0x80 else b"\0\0\0\0"
    return b0 & 0x0F, bytes(c ^ mask[i % 4] for i, c in enumerate(await reader.readexactly(n)))


async def gateway(reader, writer, headers):
    global connections, both_started
    connections += 1
    n = connections
    acks = 0
    key = headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    accept = base64.b64encode(hashlib.sha1(key.encode()).digest()).decode()
    writer.write(
        b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        b"Sec-WebSocket-Accept: %s\r\n\r\n" % accept.encode()
    )

    def send(obj):
        writer.write(frame(1, json.dumps(obj).encode()))

    async def drop():
        global broken
        await cue.wait()
        await asyncio.sleep(0.5)
        broken = True
        say("gateway: closed with 1001, GET /gateway/bot answered by a closed connection from now on")
        writer.write(frame(8, struct.pack("!H", 1001)))
        await writer.drain()
        writer.close()

    async def replies():
        elsewhere = dict(reply("70", "10"), channel_id="7", content="<@" + ME["id"] + "> help")
        del elsewhere["message_reference"]
        send({"op": 0, "t": "MESSAGE_CREATE", "s": 2, "d": elsewhere})
        say("gateway: MESSAGE_CREATE 70, a mention asking for help in channel 7")
        for seq, (message, author) in enumerate((("60", "8"), ("61", "9")), start=3):
            send({"op": 0, "t": "MESSAGE_CREATE", "s": seq, "d": reply(message, author)})
            await writer.drain()
            say(f"gateway: MESSAGE_CREATE {message}, a reply by {author} to message 50")
            try:  # the bot answers in order: an answer to 70, when it gives one, comes first
                while True:
                    said = (await asyncio.wait_for(posted.get(), 30))["body"]
                    say(f"discord: answered {json.dumps(said)}")
                    if said.get("message_reference", {}).get("message_id") == message:
                        break
            except TimeoutError:
                say(f"discord: no answer to {message} in 30 s")
                break
        cue.set()

    async def both():
        """the four messages through each bot's gateway, then each answer, named by the bot that posted it"""
        person = {"id": "8", "username": "someone8"}
        mention = {
            "id": "80",
            "channel_id": "6",
            "guild_id": "5",
            "type": 0,
            "author": person,
            "member": {"roles": []},
            "content": "<@200> delete #12",
            "mentions": [TRACER_ME],
            "attachments": [],
        }
        plain = dict(mention, id="81", content="see #12", mentions=[])
        # the file that is no log first: Tracer reads them in order, so it has read it by the time it answers 82
        mods = dict(plain, id="83", content="my mods", attachments=[attached("83", "mods.txt")])
        logged = dict(plain, id="82", content="it crashes at the title", attachments=[attached("82", "game.log")])
        for user, bot_send in ready_bots.items():
            for seq, message in enumerate((mention, plain, mods, logged), start=2):
                bot_send({"op": 0, "t": "MESSAGE_CREATE", "s": seq, "d": given(user, message)})
            say(f"gateway: MESSAGE_CREATE 80, 81, 83 and 82 to user {user}")
        wanted = {("Tracer", "80"), ("ReiWimsy", "81"), ("Tracer", "82")}
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            try:
                got = await asyncio.wait_for(posted.get(), max(0.1, deadline - time.monotonic()))
            except TimeoutError:
                break
            to = got["body"].get("message_reference", {}).get("message_id")
            say(f"discord: answered as {got['by']} to {to}: {json.dumps(got['body'])}")
            wanted.discard((got["by"], to))
            if not wanted:
                deadline = min(deadline, time.monotonic() + 2)  # what else comes within 2 s
        if wanted:
            say(f"discord: no answer in 30 s from {sorted(wanted)}")
        cue.set()

    async def agents():
        """/tracer agents add on bot 300 by the server's owner, then a log from bot 300 and one from bot 301"""
        try:
            await asyncio.wait_for(registered.wait(), 30)
        except TimeoutError:
            say("discord: /tracer was not registered in server 5 in 30 s")
            cue.set()
            return
        use = {
            "id": "9000",
            "application_id": ME["id"],
            "type": 2,
            "token": "tok-en_1",
            "guild_id": "5",
            "channel_id": "6",
            "member": {"user": {"id": "8", "username": "owner"}, "roles": []},
            "data": {
                "name": "tracer",
                "options": [
                    {
                        "type": 2,
                        "name": "agents",
                        "options": [
                            {"type": 1, "name": "add", "options": [{"type": 6, "name": "user", "value": "300"}]}
                        ],
                    }
                ],
                "resolved": {"users": {"300": {"id": "300", "username": "agentbot", "bot": True}}},
            },
        }
        send({"op": 0, "t": "INTERACTION_CREATE", "s": 2, "d": use})
        await writer.drain()
        say("gateway: INTERACTION_CREATE 9000, /tracer agents add 300 by user 8")
        try:
            got = await asyncio.wait_for(callbacks.get(), 30)
            say(f"discord: interaction 9000 answered: {got['data']['content']}")
        except TimeoutError:
            say("discord: interaction 9000 not answered in 30 s")
            cue.set()
            return
        tests = dict(use, id="9001", token="tok-en_2", member={"user": {"id": "9", "username": "someone"}, "roles": []})
        tests["data"] = {
            "name": "tracer",
            "options": [
                {
                    "type": 2,
                    "name": "tests",
                    "options": [{"type": 1, "name": "pr", "options": [{"type": 4, "name": "number", "value": 1}]}],
                }
            ],
        }
        send({"op": 0, "t": "INTERACTION_CREATE", "s": 3, "d": tests})
        await writer.drain()
        say("gateway: INTERACTION_CREATE 9001, /tracer tests pr 1 by user 9")
        try:
            got = await asyncio.wait_for(callbacks.get(), 30)
            say(f"discord: interaction 9001 answered with type {got['type']}, flags {got.get('data', {}).get('flags')}")
            got = await asyncio.wait_for(followed.get(), 30)
            embed = got["embeds"][0]
            say(f"discord: interaction 9001's answer written in: {embed['title']}: {embed['description']}")
        except TimeoutError:
            say("discord: interaction 9001 not answered in 30 s")
            cue.set()
            return
        for seq, (message, author) in enumerate((("90", "300"), ("91", "301")), start=4):
            sent = {
                "id": message,
                "channel_id": "6",
                "guild_id": "5",
                "type": 0,
                "author": {"id": author, "username": "bot" + author, "bot": True},
                "member": {"roles": []},
                "content": "<@" + ME["id"] + "> main, round 1",
                "mentions": [ME],
                "attachments": [attached(message, "game.log")],
            }
            send({"op": 0, "t": "MESSAGE_CREATE", "s": seq, "d": sent})
        await writer.drain()
        say("gateway: MESSAGE_CREATE 90 by bot 300 and 91 by bot 301, each a log mentioning Tracer")
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            try:
                got = await asyncio.wait_for(posted.get(), max(0.1, deadline - time.monotonic()))
            except TimeoutError:
                break
            to = got["body"].get("message_reference", {}).get("message_id")
            say(f"discord: answered to {to}: {json.dumps(got['body'])}")
            if to == "90":
                deadline = min(deadline, time.monotonic() + 2)  # what else comes within 2 s
        cue.set()

    async def ack():
        nonlocal acks
        await asyncio.sleep(0.3)
        if writer.is_closing():  # the bot left this connection before its ACK
            return
        send({"op": 11, "d": None, "s": None, "t": None})
        try:
            await writer.drain()
        except ConnectionError:
            return
        acks += 1
        say(f"gateway: connection {n}: ACK {acks}")
        if acks == 2:
            cue.set()

    beating = DROP_AFTER in ("zombie", "unready", "stalled")  # a heartbeat a second, each connection numbered
    if beating:
        say(f"gateway: connection {n}")
    send({"op": 10, "d": {"heartbeat_interval": 1000 if beating else 41250}, "s": None, "t": None})
    dropping = asyncio.ensure_future(drop())
    replying = None
    try:
        while True:
            opcode, data = await frame_of(reader)
            if opcode == 8:
                break
            if opcode != 1:
                continue
            op = json.loads(data).get("op")
            if op == 2 and DROP_AFTER == "unready" and n > 1:
                say(f"gateway: connection {n}: IDENTIFY, closed with no CLOSE frame")
                break
            if op == 2:
                user = TRACER_ME if json.loads(data).get("d", {}).get("token") == TRACER_TOKEN else ME
                guilds = [{"id": "5", "unavailable": True}] if DROP_AFTER == "agents" else []
                ready = {"v": 10, "user": user, "guilds": guilds, "session_id": "fake", "shard": [0, 1]}
                ready["resume_gateway_url"] = "wss://gateway.discord.gg"
                ready["application"] = {"id": user["id"], "flags": 0}
                send({"op": 0, "t": "READY", "s": 1, "d": ready})
                say(f"gateway: connection {n}: READY" if beating else f"gateway: READY as user {user['id']}")
                if DROP_AFTER == "both":
                    ready_bots[user["id"]] = send
                    if len(ready_bots) == 2 and not both_started:
                        both_started = True
                        replying = asyncio.ensure_future(both())
                if DROP_AFTER == "zombie" and n == 1:
                    start = json.dumps({"op": 0, "t": "MESSAGE_CREATE", "s": 2, "d": {"content": "x" * 60000}})
                    writer.write(frame(1, start[:1000].encode(), 60000))
                    say("gateway: connection 1: 1000 bytes of a 60000-byte frame, and nothing more")
                elif DROP_AFTER == "ready":
                    cue.set()
                elif DROP_AFTER == "replies" and not replying:
                    replying = asyncio.ensure_future(replies())
                elif DROP_AFTER == "agents" and not replying:
                    replying = asyncio.ensure_future(agents())
            elif op == 1 and beating:
                say(f"gateway: connection {n}: heartbeat" + (", unanswered" if n == 1 else ""))
                if n > 1:
                    asyncio.ensure_future(ack())
            elif op == 1:
                send({"op": 11, "d": None, "s": None, "t": None})
            await writer.drain()
    except (asyncio.IncompleteReadError, ConnectionError):
        pass
    dropping.cancel()
    if replying:
        replying.cancel()


async def serve(reader, writer):
    global asked
    try:
        while True:
            method, target, headers, body = await request_of(reader)
            host = headers.get("host", "").split(":")[0]
            if host == "gateway.discord.gg":
                return await gateway(reader, writer, headers)
            if DROP_AFTER == "nightly" and host == "api.github.com":
                if target in GITHUB:
                    answer(writer, GITHUB[target])
                else:
                    say(f"github: {method} {target}: no answer here, 404")
                    answer(writer, {"message": "Not Found"}, "404 Not Found")
            elif DROP_AFTER == "nightly" and nightly_discord(writer, method, target, body):
                pass
            elif DROP_AFTER == "both" and host == "api.github.com":
                if method == "GET" and target == "/repos/owner/repo/issues/12":
                    say(f"github: {method} {target}")
                    answer(
                        writer,
                        {
                            "number": 12,
                            "title": "An issue",
                            "state": "open",
                            "labels": [],
                            "html_url": "https://github.com/owner/repo/issues/12",
                        },
                    )
                else:
                    say(f"github: {method} {target}: no answer here, 404")
                    answer(writer, {"message": "Not Found"}, "404 Not Found")
            elif host == "api.github.com":
                say(f"github: {method} {target} held")
                if DROP_AFTER == "github":
                    cue.set()
                await reader.read()  # until the client goes
                return
            if target.startswith("/api/v10/gateway/bot"):
                asked += 1
                if DROP_AFTER == "stalled" and asked > 1:
                    say(f"discord: GET /gateway/bot {asked}, held with no answer")
                    await reader.read()  # until the client goes
                    return
                if broken:
                    say("discord: GET /gateway/bot, its connection closed")
                    return
                answer(
                    writer,
                    {
                        "url": "wss://gateway.discord.gg",
                        "shards": 1,
                        "session_start_limit": {
                            "total": 1000,
                            "remaining": 999,
                            "reset_after": 14400000,
                            "max_concurrency": 1,
                        },
                    },
                )
            elif host == "cdn.discordapp.com":
                say(f"cdn: {method} {target}")
                answer(writer, CDN.get(target, ""), kind="text/plain")
            elif target.startswith("/api/v10/users/@me"):
                answer(writer, TRACER_ME if headers.get("authorization") == "Bot " + TRACER_TOKEN else ME)
            elif target.startswith("/api/v10/applications/@me"):
                answer(writer, {"id": ME["id"], "flags": 1 << 19})  # the Message Content intent, limited
            elif DROP_AFTER == "agents" and method == "PUT" and target == "/api/v10/applications/100/guilds/5/commands":
                names = ", ".join(c["name"] for c in json.loads(body))
                say(f"discord: PUT the commands of application 100 in server 5: {names}")
                answer(writer, json.loads(body))
                registered.set()
            elif DROP_AFTER == "agents" and method == "GET" and target == "/api/v10/guilds/5":
                answer(writer, {"id": "5", "owner_id": "8", "roles": []})
            elif (
                DROP_AFTER == "agents"
                and method == "POST"
                and target
                in ("/api/v10/interactions/9000/tok-en_1/callback", "/api/v10/interactions/9001/tok-en_2/callback")
            ):
                callbacks.put_nowait(json.loads(body))
                writer.write(b"HTTP/1.1 204 No Content\r\n\r\n")
            elif (
                DROP_AFTER == "agents"
                and method == "PATCH"
                and target == "/api/v10/webhooks/100/tok-en_2/messages/@original"
            ):
                followed.put_nowait(json.loads(body))
                answer(writer, {"id": "95", "channel_id": "6"})
            elif method == "GET" and target == "/api/v10/channels/6/messages/50":
                say(f"discord: {method} {target}")
                answer(writer, LOGGED)
            elif method == "POST" and target in ("/api/v10/channels/6/messages", "/api/v10/channels/7/messages"):
                by = "Tracer" if headers.get("authorization") == "Bot " + TRACER_TOKEN else "ReiWimsy"
                posted.put_nowait({"by": by, "body": json.loads(body)})
                answer(writer, {"id": str(900 + posted.qsize())})
            elif "/emojis" in target:
                answer(writer, {"items": []})
            else:
                answer(writer, [] if method == "GET" else {"id": "1"})
            await writer.drain()
    except (asyncio.IncompleteReadError, ConnectionError, ssl.SSLError):
        pass
    finally:
        writer.close()


async def main():
    tls = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH)
    tls.load_cert_chain(CERT, KEY)
    tls.set_alpn_protocols(["http/1.1"])
    server = await asyncio.start_server(serve, "127.0.0.1", 443, ssl=tls)
    say("listening on 127.0.0.1:443")
    async with server:
        await server.serve_forever()


asyncio.run(main())
