#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# install.sh against a fake jail: jls and jexec are scripts of this test on PATH, the jail's root a folder, what
# install.sh asks of the jail logged, and Fluxcord a local git repository whose commit a copy of install.sh pins:
#
#   sh dist/fluxcord/test-install.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir "$t/bin"
export FAKE=$t

cat > "$t/bin/jls" <<'FAKE'
#!/bin/sh
[ -d "$FAKE/root/$2" ] || exit 1
[ "$3" = path ] && echo "$FAKE/root/$2"
exit 0
FAKE
# jexec JAIL COMMAND...: logged; "service fluxcord status" succeeds when running/JAIL is there, a pnpm install fails
# when FAIL_PNPM is set, and pw finds the user once useradd ran
cat > "$t/bin/jexec" <<'FAKE'
#!/bin/sh
jail=$1
shift
echo "$jail: $*" >> "$FAKE/log"
case "$*" in
"service fluxcord status") [ -e "$FAKE/running/$jail" ] ;;
"service fluxcord_link status") [ -e "$FAKE/running-link/$jail" ] ;;
*"pnpm install"*) [ -z "${FAIL_PNPM:-}" ] ;;
"pw usershow fluxcord" | "pw groupshow fluxcord") [ -e "$FAKE/users/$jail" ] ;;
"pw useradd"*) mkdir -p "$FAKE/users" && touch "$FAKE/users/$jail" ;;
esac
FAKE
chmod +x "$t/bin/jls" "$t/bin/jexec"

# Fluxcord: a repository of two commits; the copy of install.sh pins the second, or a commit it lacks
git init -q "$t/fluxcord"
git -C "$t/fluxcord" -c user.name=t -c user.email=t@t commit -q --allow-empty -m one
echo 'console.log("index")' > "$t/fluxcord/index.js"
echo '{}' > "$t/fluxcord/package.json"
git -C "$t/fluxcord" add index.js package.json
git -C "$t/fluxcord" -c user.name=t -c user.email=t@t commit -q -m two
pin=$(git -C "$t/fluxcord" rev-parse HEAD)
# a patch that applies to the pin, and one whose hunk does not
printf -- '--- a/index.js\n+++ b/index.js\n@@ -1 +1 @@\n-console.log("index")\n+console.log("patched")\n' > "$t/0001-good.patch"
printf -- '--- a/index.js\n+++ b/index.js\n@@ -1 +1 @@\n-console.log("other")\n+console.log("patched")\n' > "$t/0002-bad.patch"
# a copy of install.sh pinning <commit>, with the patches <patch>... (none when not given)
copy() {
	rm -rf "$t/dist"
	mkdir -p "$t/dist/link" "$t/dist/patches"
	cp "$here/config.js" "$here/fluxcord.rc" "$here/fluxcord-link.rc" "$here/fluxcord.env.sample" "$here/test-patches.mjs" \
		"$t/dist/"
	cp "$here"/link/*.mjs "$t/dist/link/"
	sed -e "s|^FLUXCORD_URL=.*|FLUXCORD_URL=$t/fluxcord|" -e "s|^FLUXCORD_COMMIT=.*|FLUXCORD_COMMIT=$1|" \
		"$here/install.sh" > "$t/dist/install.sh"
	shift
	for p in "$@"; do cp "$t/$p" "$t/dist/patches/"; done
}
fails=0
check() {
	if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi
}
run() {
	set +e
	PATH="$t/bin:$PATH" sh "$t/dist/install.sh" "$@" > "$t/out" 2>&1
	status=$?
	set -e
}
r=$t/root/bridge

copy "$pin"
run bridge
check "a jail not running is refused" '[ $status = 1 ] && grep -q "bridge is not running" "$t/out"'

mkdir -p "$r/usr/local/etc"
rm -f "$t/log"
run bridge
check "a first install ends well" '[ $status = 0 ] && grep -q "bridge: Fluxcord $pin installed" "$t/out"'
check "its files, the pin and config.js" '[ -f "$r/usr/local/fluxcord/index.js" ] && [ "$(cat "$r/usr/local/fluxcord/.commit")" = "$pin" ] && cmp -s "$r/usr/local/fluxcord/config.js" "$here/config.js"'
check "no .new left" '[ ! -e "$r/usr/local/fluxcord.new" ]'
check "both rc scripts" '[ -x "$r/usr/local/etc/rc.d/fluxcord" ] && [ -x "$r/usr/local/etc/rc.d/fluxcord_link" ]'
check "the account links beside it" '[ -f "$r/usr/local/fluxcord/wimsy/links.mjs" ] && [ -f "$r/usr/local/fluxcord/wimsy/service.mjs" ] && [ -f "$r/usr/local/fluxcord/wimsy/bridged.mjs" ] && [ -f "$r/usr/local/fluxcord/wimsy/roles.mjs" ]'
check "our tests run on the new tree before it takes the place" 'grep -q "bridge: sh -c cd /usr/local/fluxcord.new && node wimsy/test-links.mjs && node wimsy/test-commands.mjs && node wimsy/test-bridged.mjs && node wimsy/test-roles.mjs && node wimsy/test-list.mjs && node wimsy/test-channels.mjs && node wimsy/test-patches.mjs ." "$t/log"'
check "the lookup's secret made, 64 hex digits, 600, the user its owner" 'grep -Eqx "[0-9a-f]{64}" "$r/usr/local/etc/fluxcord-link.secret" && [ "$(stat -c %a "$r/usr/local/etc/fluxcord-link.secret" 2> /dev/null || stat -f %Lp "$r/usr/local/etc/fluxcord-link.secret")" = 600 ] && grep -q "bridge: chown fluxcord:fluxcord /usr/local/etc/fluxcord-link.secret" "$t/log"'
secret=$(cat "$r/usr/local/etc/fluxcord-link.secret")
check "the env file from the sample, 600, the user its owner" '[ "$(stat -c %a "$r/usr/local/etc/fluxcord.env" 2> /dev/null || stat -f %Lp "$r/usr/local/etc/fluxcord.env")" = 600 ] && grep -q "bridge: chown fluxcord:fluxcord /usr/local/etc/fluxcord.env" "$t/log"'
check "node, npm, python3, gmake, ffmpeg, pkg bootstrapped unasked" 'grep -q "bridge: env ASSUME_ALWAYS_YES=yes pkg install -y node24 npm-node24 python3 gmake ffmpeg" "$t/log"'
check "pnpm at its pin, then the lockfile alone, against node's and libuv's headers" 'grep -q "bridge: npm install -g pnpm@12.24.0" "$t/log" && grep -q "bridge: env npm_config_nodedir=/usr/local CFLAGS=-I/usr/local/include CXXFLAGS=-I/usr/local/include sh -c cd /usr/local/fluxcord.new && pnpm install --prod --frozen-lockfile" "$t/log"'
check "the user made" 'grep -q "bridge: pw useradd fluxcord -g fluxcord" "$t/log"'
check "no service started" '! grep -q "service fluxcord restart" "$t/log" && ! grep -q "fluxcord_enable" "$t/log"'

echo "FLUXCORD_DISCORD_TOKEN=kept" > "$r/usr/local/etc/fluxcord.env"
mkdir -p "$t/running" && touch "$t/running/bridge"
rm -f "$t/log"
run bridge
check "an upgrade keeps the one before beside it" '[ $status = 0 ] && [ -f "$r/usr/local/fluxcord.$pin/index.js" ] && grep -q "kept in /usr/local/fluxcord.$pin" "$t/out"'
check "the env file filled in stays" '[ "$(cat "$r/usr/local/etc/fluxcord.env")" = FLUXCORD_DISCORD_TOKEN=kept ]'
check "the running service restarted" 'grep -q "bridge: service fluxcord restart" "$t/log"'
check "the links service, not running, left so" '! grep -q "service fluxcord_link restart" "$t/log"'
check "the user not made twice" '! grep -q "pw useradd" "$t/log"'
check "the lookup's secret stays as it was made" '[ "$(cat "$r/usr/local/etc/fluxcord-link.secret")" = "$secret" ] && ! grep -q "fluxcord-link.secret" "$t/log"'

run bridge
check "a third keeps both before, the second by its time" '[ $status = 0 ] && ls -d "$r/usr/local/fluxcord.$pin".* > /dev/null 2>&1'

before=$(ls "$r/usr/local")
# exported, not set before the function: FreeBSD's sh keeps an assignment before a function out of its children
export FAIL_PNPM=1
run bridge
unset FAIL_PNPM
check "a failed pnpm install leaves the one installed in place" '[ $status = 1 ] && grep -q "pnpm install failed in bridge" "$t/out" && [ -f "$r/usr/local/fluxcord/index.js" ] && [ -d "$r/usr/local/fluxcord.new" ]'
run bridge
check "an install that did not end stops the next, named" '[ $status = 1 ] && grep -q "fluxcord.new is there from an install that did not end" "$t/out"'
mv "$r/usr/local/fluxcord.new" "$t/attempt"

copy "$pin" 0001-good.patch
rm -f "$t/log"
run bridge
check "a patch applied to what is installed" '[ $status = 0 ] && grep -q patched "$r/usr/local/fluxcord/index.js" || { cat "$t/out"; false; }'

copy "$pin" 0001-good.patch 0002-bad.patch
before=$(ls "$r/usr/local")
rm -f "$t/log"
run bridge
check "a patch that does not apply stops it, named, nothing installed" '[ $status = 1 ] && grep -q "patches/0002-bad.patch does not apply to $pin: nothing installed" "$t/out" && grep -q "index.js" "$t/out" && [ ! -e "$t/log" ] && [ "$(ls "$r/usr/local")" = "$before" ]'

copy 0123456789012345678901234567890123456789
rm -f "$t/log"
run bridge
check "a commit the repository lacks installs nothing" '[ $status = 1 ] && grep -q "has no commit 0123456789012345678901234567890123456789" "$t/out" && [ ! -e "$t/log" ] && [ "$(ls "$r/usr/local")" = "$before" ]'

[ "$fails" = 0 ] || { echo "test-install.sh: $fails failed"; exit 1; }
