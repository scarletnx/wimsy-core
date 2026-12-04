#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# A bot built with Concord, its gateway dying under it: ReiWimsy with its rounds held inside a GitHub request, Tracer
# once it has answered two replies that mention it and bring no file (the first makes a report of the message they
# reply to, with that message's log; the second is told that it is that report already). Each has to end with status
# 1, which daemon(8) starts it again from, saying that Concord's GET gateway/bot failed and what Discord answers it
# now. zombie (ReiWimsy) and tracer-zombie: a heartbeat a second, the first connection stalled in the middle of a frame
# and its heartbeats unanswered, the next ones ACKing 0.3 s after each heartbeat (fake_discord.py's zombie): the bot
# leaves the first as a zombie, identifies on the second and keeps it until the drop, two ACKs on. unready (ReiWimsy)
# and tracer-unready: a heartbeat a second, the first connection's unanswered, each later one closed with no CLOSE
# frame once the bot identifies: its session never ready again, the bot has to end with 1 on its own, saying so, three
# heartbeat intervals on. stalled (ReiWimsy) the same, its GET gateway/bot held with no answer once the first
# connection is left. nightly: reiwimsy's first round on a nightly channel as cards of one per nightly left it, its
# state keeping one of them (fake_discord.py's nightly): it has to leave the newest nightly's card, then main's, and
# someone's message, deleting the old cards, the one its state keeps among them, and a webhook's. Tracer answers only in its channel 6
# there, and a mention in channel 7 goes unanswered; tracer-all is the same with TRACER_CHANNELS=all, which answers
# that one too. both: reiwimsy with TRACER_TOKEN, two bots in one process (fake_discord.py's both): each answers with
# its own token, Tracer "@Tracer delete #12" and ReiWimsy "see #12", and ReiWimsy leaves the first to Tracer; with
# TRACER_AUTO=6, ReiWimsy's gateway hands Tracer a log sent with no mention, which becomes report #1, and a file that
# is no log, which Tracer downloads and answers nothing; the gateways then close under both, and the program ends with
# 1. tracer-agents: Tracer registers /tracer in the server READY names, adds bot 300 as an agent when the server's
# owner asks (fake_discord.py's agents), defers anyone's /tracer tests pr 1 and writes its answer in, then makes bot
# 300's log a run of main, and answers bot 301's, which is no agent, nothing.
#
#   sh rei/tests/test_gateway.sh PROGRAM BINARY
#
# PROGRAM: reiwimsy, tracer, tracer-all, zombie, tracer-zombie, unready, tracer-unready, stalled, nightly, both or
# tracer-agents.
#
# Linux, no network: the bot runs in a mount and network namespace of its own, and in a user namespace too when not run
# by root (a machine that keeps those from users runs the test as root), whose /etc/hosts sends Discord and GitHub to
# fake_discord.py on 127.0.0.1 (the CDN too) and whose CA bundle (libcurl's, curl-config --ca) holds only the CA this
# script makes. Needs unshare and ip (util-linux, iproute2), python3, openssl and curl-config.
set -eu
program=${1:-} binary=${2:-}
case "$program" in
reiwimsy) drop_after=github bot=reiwimsy ;;
tracer | tracer-all) drop_after=replies bot=tracer ;;
zombie) drop_after=zombie bot=reiwimsy ;;
tracer-zombie) drop_after=zombie bot=tracer ;;
unready) drop_after=unready bot=reiwimsy ;;
stalled) drop_after=stalled bot=reiwimsy ;;
tracer-unready) drop_after=unready bot=tracer ;;
nightly) drop_after=nightly bot=reiwimsy ;;
both) drop_after=both bot='\(reiwimsy\|tracer\)' ;;
tracer-agents) drop_after=agents bot=tracer ;;
*)
	echo "usage: sh test_gateway.sh PROGRAM BINARY, PROGRAM one of reiwimsy, tracer, tracer-all, zombie," \
		"tracer-zombie, unready, tracer-unready, stalled, nightly, both, tracer-agents (program \"$program\")" >&2
	exit 2
	;;
esac
[ -x "$binary" ] || { echo "test_gateway.sh: $binary is not a program to run" >&2; exit 2; }
for tool in unshare ip python3 openssl curl-config; do
	command -v "$tool" > /dev/null || { echo "test_gateway.sh: $tool is not installed" >&2; exit 2; }
done
ca=$(curl-config --ca)
[ -n "$ca" ] && [ -f "$ca" ] ||
	{ echo "test_gateway.sh: curl-config --ca names \"$ca\", not libcurl's CA bundle file" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
binary=$(cd "$(dirname "$binary")" && pwd)/$(basename "$binary")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=fake-ca -keyout "$tmp/ca.key" -out "$tmp/ca.pem" \
	2> /dev/null
openssl req -newkey rsa:2048 -nodes -subj /CN=fake -keyout "$tmp/leaf.key" -out "$tmp/leaf.csr" 2> /dev/null
printf 'subjectAltName=DNS:discord.com,DNS:gateway.discord.gg,DNS:cdn.discordapp.com,DNS:api.github.com\n' \
	> "$tmp/san.ext"
openssl x509 -req -in "$tmp/leaf.csr" -CA "$tmp/ca.pem" -CAkey "$tmp/ca.key" -CAcreateserial -days 2 \
	-extfile "$tmp/san.ext" -out "$tmp/leaf.pem" 2> /dev/null
printf '127.0.0.1 localhost discord.com gateway.discord.gg cdn.discordapp.com api.github.com\n' > "$tmp/hosts"
# a token of Discord's form, which Concord checks before anything; Tracer's beside ReiWimsy's (fake_discord.py's)
token=FakeFakeFakeFakeFakeFake.Fake00.FakeFakeFakeFakeFakeFakeFake
tracer_token=TracerTracerTracerTracer.Trace0.TracerTracerTracerTracerTr
mkdir "$tmp/site"
if [ "$program" = reiwimsy ]; then
	set -- REIWIMSY_TOKEN=$token REIWIMSY_REPO=owner/repo GITHUB_TOKEN=fake REIWIMSY_CARDS_NIGHTLY=1 \
		REIWIMSY_STATE="$tmp/state.json"
elif [ "$program" = zombie ] || [ "$program" = unready ] || [ "$program" = stalled ]; then
	set -- REIWIMSY_TOKEN=$token REIWIMSY_REPO=owner/repo REIWIMSY_STATE="$tmp/state.json"
elif [ "$program" = nightly ]; then
	# a state from before the channel's two cards: one card per nightly, this one's message fake_discord.py's
	printf '{"cards":{"cards":[{"key":"nightly-%s","message":"1500000000000000200","drawn":"x","dirty":false}]}}\n' \
		cccccccccccccccccccccccccccccccccccccccc > "$tmp/state.json"
	set -- REIWIMSY_TOKEN=$token REIWIMSY_REPO=owner/repo GITHUB_TOKEN=fake REIWIMSY_CARDS_NIGHTLY=5 \
		REIWIMSY_STATE="$tmp/state.json"
elif [ "$program" = both ]; then
	set -- REIWIMSY_TOKEN=$token REIWIMSY_REPO=owner/repo REIWIMSY_STATE="$tmp/state.json" \
		TRACER_TOKEN=$tracer_token TRACER_URL=http://127.0.0.1:8 TRACER_DB="$tmp/tracer.db" TRACER_SITE="$tmp/site" \
		TRACER_ASSETS="$top/tracer/site" TRACER_CHANNELS=6 TRACER_AUTO=6
else
	set -- TRACER_TOKEN=$token TRACER_URL=http://127.0.0.1:8 TRACER_DB="$tmp/tracer.db" TRACER_SITE="$tmp/site" \
		TRACER_ASSETS="$top/tracer/site" TRACER_CHANNELS=$([ "$program" = tracer-all ] && echo all || echo 6)
fi

# root keeps the real one: in a user namespace of its own, its root would lose its rights over the files of the
# checkout's owner (the namespace maps no other user)
if [ "$(id -u)" = 0 ]; then namespaces=-nm; else namespaces=-rnm; fi
unshare $namespaces sh -c '
	tmp=$1 ca=$2 here=$3 drop_after=$4 binary=$5
	shift 5
	ip link set lo up
	mount --bind "$tmp/hosts" /etc/hosts
	mount --bind "$tmp/ca.pem" "$ca"
	python3 -I "$here/fake_discord.py" "$tmp/leaf.pem" "$tmp/leaf.key" "$drop_after" 2>> "$tmp/fake.log" &
	fake=$!
	tries=0
	until grep -qs listening "$tmp/fake.log"; do
		tries=$((tries + 1))
		if [ $tries -gt 100 ] || ! kill -0 $fake 2> /dev/null; then
			echo "test_gateway.sh: fake_discord.py did not start:" >&2
			cat "$tmp/fake.log" >&2
			exit 2
		fi
		sleep 0.1
	done
	set +e
	env -i PATH=/usr/bin:/bin "$@" timeout 60 "$binary" 2> "$tmp/bot.log"
	echo $? > "$tmp/status"
	kill $fake
' sh "$tmp" "$ca" "$here" "$drop_after" "$binary" "$@"

status=$(cat "$tmp/status")
# the line Concord's failed GET gateway/bot ends with, Discord asked again: the fake closes the connection unanswered
said="^$bot: the gateway stopped: Concord's GET gateway/bot failed, .*; asked again, Discord answers 0: GET "
said="${said}https://discord.com/api/v10/gateway/bot: "
# unready's and stalled's: the watch's line, the session not ready for three of the fake's heartbeat intervals, a
# second each
watched="^$bot: the gateway stopped: its session was last seen ready [0-9.]* s ago, longer than the 3.0 s (3 heartbeat "
watched="${watched}intervals of 1.00 s) a connection may take to bring READY or RESUMED$"
failed=
if [ "$drop_after" = zombie ]; then
	if ! grep -q '^gateway: connection 1: heartbeat, unanswered$' "$tmp/fake.log"; then
		failed="it sent no heartbeat on its first connection"
	elif ! grep -q '^gateway: connection 2$' "$tmp/fake.log"; then
		failed="it never left its first connection, stalled in the middle of a frame with its heartbeats unanswered"
	elif ! grep -q '^gateway: connection 2: READY$' "$tmp/fake.log"; then
		failed="it never identified on its second connection: the HELLO after the frame the first one left unfinished \
went unread"
	elif grep -q '^gateway: connection 3$' "$tmp/fake.log"; then
		failed="it left its second connection right after READY, before the ACK of the heartbeat READY sent could come"
	fi
elif [ "$drop_after" = unready ]; then
	if ! grep -q '^gateway: connection 2: IDENTIFY, closed with no CLOSE frame$' "$tmp/fake.log"; then
		failed="it never identified on a second connection"
	elif [ "$status" = 1 ] && ! grep -q "$watched" "$tmp/bot.log"; then
		failed="it ended without saying its session had not been ready for 3 heartbeat intervals"
	fi
elif [ "$drop_after" = stalled ]; then
	if ! grep -q '^discord: GET /gateway/bot 2, held with no answer$' "$tmp/fake.log"; then
		failed="it never asked GET gateway/bot again after leaving its first connection"
	elif [ "$status" = 1 ] && ! grep -q "$watched" "$tmp/bot.log"; then
		failed="it ended without saying its session had not been ready for 3 heartbeat intervals"
	fi
fi
if [ -n "$failed" ]; then
	:
elif [ "$status" != 1 ]; then
	case "$status" in
	124) failed="it was still running after 60 s" ;;
	13[0-9] | 14[0-9]) failed="it ended on signal $((status - 128)), not with 1" ;;
	*) failed="it ended with $status, not 1" ;;
	esac
elif [ "$drop_after" = unready ] || [ "$drop_after" = stalled ]; then
	:
elif ! grep -q 'gateway: closed with 1001' "$tmp/fake.log"; then
	failed="the fake gateway never closed under it"
elif ! grep -q "$said" "$tmp/bot.log"; then
	failed="it never said its GET gateway/bot failed and what Discord answers it now"
elif [ "$drop_after" = nightly ]; then
	left="nightly channel, oldest first: someone: nice | FakeBot: Nightly (recommended) | FakeBot: Latest development"
	left="$left build (main): newer, may be less stable"
	if grep -q 'no answer here' "$tmp/fake.log"; then
		failed="it asked GitHub for what the fake has no answer to"
	elif ! grep -qxF "$left" "$tmp/fake.log"; then
		failed="the nightly channel was not left holding someone's message, then the nightly's card, then main's"
	elif ! grep -q '^reiwimsy: 1 card of a state from before, one per nightly: .*; their 1 message is deleted' "$tmp/bot.log" ||
		! grep -q '^reiwimsy: channel 5: 1 message of the cards of a state from before deleted$' "$tmp/bot.log"; then
		failed="it did not say it deletes the card its state kept, nor that it did"
	elif ! grep -q '^reiwimsy: channel 5: 2 old cards deleted of the 5 newest messages, 0 not deleted$' "$tmp/bot.log"; then
		failed="it did not delete the forgotten card and the webhook's, of the 5 messages then"
	fi
elif [ "$drop_after" = both ]; then
	told="a mention would have been told"
	if ! grep -q '^reiwimsy: Tracer: beside ReiWimsy, with its own token; .* (user 200)' "$tmp/bot.log"; then
		failed="it never said Tracer runs beside ReiWimsy as user 200"
	elif ! grep -q '^gateway: READY as user 100$' "$tmp/fake.log" ||
		! grep -q '^gateway: READY as user 200$' "$tmp/fake.log"; then
		failed="the two gateways did not identify with the two tokens"
	elif ! grep -q '^discord: answered as Tracer to 80: .*There is no report #12' "$tmp/fake.log"; then
		failed="Tracer did not answer \"@Tracer delete #12\" with its own token"
	elif ! grep -q '^discord: answered as ReiWimsy to 81: .*An issue' "$tmp/fake.log"; then
		failed="ReiWimsy did not answer \"see #12\" with its own token"
	elif grep -q '^discord: answered as ReiWimsy to 80' "$tmp/fake.log"; then
		failed="ReiWimsy answered the message that mentions Tracer"
	elif grep -q '^discord: answered as Tracer to 81' "$tmp/fake.log"; then
		failed="Tracer answered the message that does not mention it"
	elif ! grep -q '^tracer: auto: 6, their threads too: ' "$tmp/bot.log"; then
		failed="Tracer's start did not say TRACER_AUTO's channel"
	elif ! grep -q '^discord: answered as Tracer to 82: .*Report #1: Fake Game.*Made from your log with no mention' \
		"$tmp/fake.log"; then
		failed="Tracer did not answer the log sent with no mention with report #1, its footer saying so"
	elif grep -q '^discord: answered as ReiWimsy to 8[23]' "$tmp/fake.log" ||
		grep -q '^discord: answered as Tracer to 83' "$tmp/fake.log"; then
		failed="a message with no mention and no number got an answer it should not"
	elif ! grep -q "^tracer: message 83 in channel 6, with no mention: no report and no reply; $told: No ScarletNX log \
here, so no report: mods.txt: not a ScarletNX log, nor a run of Amberlith\$" "$tmp/bot.log"; then
		failed="Tracer's log did not say why the file that is no log made no report"
	elif [ "$(grep -c 'cdn: GET /attachments/6/82/game.log' "$tmp/fake.log")" != 1 ]; then
		failed="the log sent with no mention was not downloaded once"
	elif ! grep -qs 'loading ~/save.bin' "$tmp/site/r/1/1.log"; then
		failed="report #1's log is not in the site, its home folder as ~"
	fi
elif [ "$drop_after" = agents ]; then
	if ! grep -q '^discord: PUT the commands of application 100 in server 5: tracer$' "$tmp/fake.log" ||
		! grep -q '^tracer: commands: /tracer in server 5$' "$tmp/bot.log"; then
		failed="Tracer did not register /tracer in the server READY names, and say so"
	elif ! grep -q '^discord: interaction 9000 answered: <@300> is an agent now, added by <@8>' "$tmp/fake.log"; then
		failed="Tracer did not make bot 300 an agent when the server's owner asked"
	elif ! grep -q '^tracer: agents: bot 300 made an agent by 8 in guild 5$' "$tmp/bot.log"; then
		failed="Tracer's log did not say bot 300 became an agent, and by whom"
	elif ! grep -q '^discord: interaction 9001 answered with type 5, flags 64$' "$tmp/fake.log"; then
		failed="Tracer did not defer /tracer tests pr 1, to its user alone"
	elif ! grep -q "^discord: interaction 9001's answer written in: Pull request #1: its runs: No agent has sent a run" \
		"$tmp/fake.log"; then
		failed="Tracer did not write /tracer tests pr 1's answer in after its deferral"
	elif ! grep -q '^discord: answered to 90: .*Report #1: Fake Game.*An agent.s run of.*main at 1234abc' \
		"$tmp/fake.log"; then
		failed="Tracer did not make bot 300's log report #1, a run of main at 1234abc"
	elif grep -q '^discord: answered to 91' "$tmp/fake.log"; then
		failed="Tracer answered bot 301, which is no agent"
	elif ! grep -q "^tracer: message 91 in channel 6: a bot's (user 301), which is no agent" "$tmp/bot.log"; then
		failed="Tracer's log did not say why bot 301's message got nothing"
	elif [ "$(grep -c 'cdn: GET /attachments/6/91/game.log' "$tmp/fake.log")" != 0 ]; then
		failed="Tracer downloaded the log of bot 301, which is no agent"
	fi
elif [ "$drop_after" = replies ]; then
	# the first reply: a report of message 50, its log downloaded and kept with its home folder as ~; the second: told
	# that message is that report already. The mention in channel 7: its help, with all; nothing, with channel 6 alone
	if [ "$program" = tracer-all ] &&
		! grep -q 'discord: answered {"embeds": \[{"title": "Tracer".*"message_reference": {"message_id": "70"' "$tmp/fake.log"; then
		failed="TRACER_CHANNELS=all, and the mention in channel 7 got no help"
	elif [ "$program" = tracer ] && grep -q '"message_reference": {"message_id": "70"' "$tmp/fake.log"; then
		failed="TRACER_CHANNELS=6, and the mention in channel 7 was answered"
	elif ! grep -q 'discord: answered {"embeds": \[{"title": "Report #1: Fake Game".*/r/1/' "$tmp/fake.log"; then
		failed="its answer to the first reply was not report #1 of the message it replies to"
	elif ! grep -q "discord: answered .*The message you replied to is report #1's already" "$tmp/fake.log"; then
		failed="its answer to the second reply did not say that message is report #1 already"
	elif ! grep -qs 'loading ~/save.bin' "$tmp/site/r/1/1.log"; then
		failed="the report's log is not in the site, its home folder as ~"
	elif [ "$(grep -c 'cdn: GET /attachments/6/51/game.log' "$tmp/fake.log")" != 1 ]; then
		failed="the log was not downloaded once"
	fi
fi
if [ -n "$failed" ]; then
	echo "test_gateway.sh: $program, its gateway closed: $failed (status $status). The fake's steps, then the end of" \
		"its log:" >&2
	cat "$tmp/fake.log" >&2
	tail -n 15 "$tmp/bot.log" >&2
	exit 1
fi
[ "$drop_after" = replies ] &&
	echo "$program: a reply alone made report #1 of the message it replies to, and a second was told so"
[ "$program" = tracer ] && echo "tracer: the mention in channel 7, which TRACER_CHANNELS=6 leaves out, went unanswered"
[ "$program" = tracer-all ] && echo "tracer-all: TRACER_CHANNELS=all answered the mention in channel 7 with its help"
[ "$drop_after" = zombie ] && echo "$program: left the connection stalled mid-frame, identified on the next, kept it"
[ "$program" = tracer-agents ] && echo "tracer-agents: /tracer registered, bot 300 made an agent by the server's owner," \
	"/tracer tests pr 1 deferred and written in, bot 300's log report #1 as a run of main at 1234abc; bot 301, no" \
	"agent, got nothing"
[ "$program" = both ] && echo "both: Tracer answered \"@Tracer delete #12\" and ReiWimsy \"see #12\", each as itself;" \
	"the log sent with no mention became report #1, the other file got no answer"
{ [ "$drop_after" = unready ] || [ "$drop_after" = stalled ]; } && said=$watched
echo "$program: ended with 1 when its gateway stopped: $(grep "$said" "$tmp/bot.log")"
