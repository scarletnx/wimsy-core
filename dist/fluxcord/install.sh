#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# Installs or upgrades Fluxcord (https://git.gay/Fluxcord/core, MIT), the Discord and Fluxer bridge, into a Bastille
# jail, from the host it runs on (as root), at the commit FLUXCORD_COMMIT pins (docs/FLUXCORD.md):
#
#   sh dist/fluxcord/install.sh JAIL
#
# The commit is cloned on the host and checked by its id, patches/ applied over it in order (one that does not apply
# stops it, named), and its files made ready in the jail's /usr/local/fluxcord.new with this folder's config.js and the
# account links (link/, in wimsy/): node, pnpm at PNPM_VERSION and the dependencies by the lockfile's checksums (never
# resolved again), their native modules built in the jail against node's and libuv's headers, then our tests run there
# on the result. Only then does it take /usr/local/fluxcord's place, the one there before moved to
# /usr/local/fluxcord.<its commit>. The user fluxcord, the rc scripts, and the env file from its sample when there is
# none (the user's, 600), and the bridged-message lookup's secret (600) when there is none. A running service is restarted on the new one; a service is never turned on here: its env
# file is filled in first.
set -eu

FLUXCORD_URL=https://git.gay/Fluxcord/core.git
FLUXCORD_COMMIT=d9a4d323705a4c60372e7dc216a92f351b550b45
# the pnpm Fluxcord's own image installs: the next one's node-gyp breaks native builds (its Dockerfile says)
PNPM_VERSION=12.24.0
NODE_PKG=node24

[ $# -eq 1 ] || { echo "usage: sh install.sh JAIL" >&2; exit 2; }
jail=$1
here=$(cd "$(dirname "$0")" && pwd)
if ! jls -j "$jail" jid > /dev/null 2>&1; then
	echo "$jail is not running: start it (bastille start $jail), or make it (docs/INSTALL.md)" >&2
	exit 1
fi
root=$(jls -j "$jail" path)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

GIT_TERMINAL_PROMPT=0 git clone -q --no-checkout "$FLUXCORD_URL" "$work/src"
if ! git -C "$work/src" -c advice.detachedHead=false checkout -q "$FLUXCORD_COMMIT" 2> /dev/null; then
	echo "$FLUXCORD_URL has no commit $FLUXCORD_COMMIT: nothing installed" >&2
	exit 1
fi
got=$(git -C "$work/src" rev-parse HEAD)
[ "$got" = "$FLUXCORD_COMMIT" ] || { echo "the clone is at $got, not $FLUXCORD_COMMIT: nothing installed" >&2; exit 1; }
for patch in "$here"/patches/*.patch; do
	[ -e "$patch" ] || continue
	if ! why=$(git -C "$work/src" apply "$patch" 2>&1); then
		echo "patches/$(basename "$patch") does not apply to $FLUXCORD_COMMIT: nothing installed" >&2
		printf '%s\n' "$why" >&2
		exit 1
	fi
done

# ffmpeg converts stickers; python3, gmake and base's compiler build the native modules; a jail just made has only
# pkg's bootstrapper, which asks before it installs pkg unless told yes
jexec "$jail" env ASSUME_ALWAYS_YES=yes pkg install -y "$NODE_PKG" "npm-$NODE_PKG" python3 gmake ffmpeg
jexec "$jail" pw groupshow fluxcord > /dev/null 2>&1 || jexec "$jail" pw groupadd fluxcord
jexec "$jail" pw usershow fluxcord > /dev/null 2>&1 ||
	jexec "$jail" pw useradd fluxcord -g fluxcord -c "Fluxcord" -d /var/db/fluxcord -s /usr/sbin/nologin

new=$root/usr/local/fluxcord.new
if [ -e "$new" ]; then
	echo "$new is there from an install that did not end: move it aside first" >&2
	exit 1
fi
mkdir -p "$new"
# the work tree, which holds the patches; git archive would take the commit as it was
tar -c -f - -C "$work/src" --exclude ./.git . | tar -x -f - -C "$new"
echo "$FLUXCORD_COMMIT" > "$new/.commit"
install -m 644 "$here/config.js" "$new/config.js"
install -d "$new/wimsy"
install -m 644 "$here/link/links.mjs" "$here/link/commands.mjs" "$here/link/service.mjs" "$here/link/bridged.mjs" \
	"$here/link/roles.mjs" "$here/link/list.mjs" "$here/link/channels.mjs" "$here/link/test-channels.mjs" "$here/link/test-list.mjs" "$here/link/test-links.mjs" "$here/link/test-commands.mjs" "$here/link/test-bridged.mjs" \
	"$here/link/test-roles.mjs" "$here/test-patches.mjs" \
	"$new/wimsy/"
jexec "$jail" npm install -g "pnpm@$PNPM_VERSION"
# FreeBSD's node is built on the system's libuv, whose uv.h is in /usr/local/include, not among node's headers
if ! jexec "$jail" env npm_config_nodedir=/usr/local CFLAGS=-I/usr/local/include CXXFLAGS=-I/usr/local/include sh -c \
	'cd /usr/local/fluxcord.new && pnpm install --prod --frozen-lockfile'; then
	echo "pnpm install failed in $jail: /usr/local/fluxcord is as it was, /usr/local/fluxcord.new holds the attempt" >&2
	exit 1
fi
if ! jexec "$jail" sh -c \
	'cd /usr/local/fluxcord.new && node wimsy/test-links.mjs && node wimsy/test-commands.mjs && node wimsy/test-bridged.mjs && node wimsy/test-roles.mjs && node wimsy/test-list.mjs && node wimsy/test-channels.mjs && node wimsy/test-patches.mjs .'; then
	echo "our tests failed on the new Fluxcord in $jail: /usr/local/fluxcord is as it was, /usr/local/fluxcord.new holds it" >&2
	exit 1
fi

dest=$root/usr/local/fluxcord
if [ -d "$dest" ]; then
	old=$(cat "$dest/.commit" 2> /dev/null || echo unknown)
	aside=$dest.$old
	[ ! -e "$aside" ] || aside=$aside.$(date -u +%Y%m%dT%H%M%SZ)
	mv "$dest" "$aside"
	echo "$jail: the Fluxcord before, $old, kept in ${aside#"$root"}"
fi
mv "$new" "$dest"

install -d "$root/usr/local/etc/rc.d"
install -m 555 "$here/fluxcord.rc" "$root/usr/local/etc/rc.d/fluxcord"
install -m 555 "$here/fluxcord-link.rc" "$root/usr/local/etc/rc.d/fluxcord_link"
install -m 644 "$here/fluxcord.env.sample" "$root/usr/local/etc/fluxcord.env.sample"
if [ ! -e "$root/usr/local/etc/fluxcord.env" ]; then
	install -m 600 "$here/fluxcord.env.sample" "$root/usr/local/etc/fluxcord.env"
	jexec "$jail" chown fluxcord:fluxcord /usr/local/etc/fluxcord.env
	echo "$jail: fill in /usr/local/etc/fluxcord.env, then sysrc fluxcord_enable=YES and service fluxcord start"
fi
# the secret the bridged-message lookup signs with (docs/FLUXCORD.md, "Who wrote a bridged message"), made once
if [ ! -e "$root/usr/local/etc/fluxcord-link.secret" ]; then
	(umask 077 && openssl rand -hex 32 > "$root/usr/local/etc/fluxcord-link.secret")
	jexec "$jail" chown fluxcord:fluxcord /usr/local/etc/fluxcord-link.secret
fi
for service in fluxcord fluxcord_link; do
	if jexec "$jail" service "$service" status > /dev/null 2>&1; then
		jexec "$jail" service "$service" restart
	fi
done
echo "$jail: Fluxcord $FLUXCORD_COMMIT installed"
