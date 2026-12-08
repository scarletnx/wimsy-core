#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# update.sh against a fake jail and a local Fluxcord of three commits: the pin, a newer one our patch applies to, and
# one whose change our patch's hunk does not fit:
#
#   sh dist/fluxcord/test-update.sh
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
cat > "$t/bin/jexec" <<'FAKE'
#!/bin/sh
jail=$1
shift
echo "$jail: $*" >> "$FAKE/log"
case "$*" in
"service fluxcord status") [ -e "$FAKE/running/$jail" ] ;;
"service fluxcord_link status") false ;;
*"pnpm install"*) [ -z "${FAIL_PNPM:-}" ] ;;
"pw usershow fluxcord" | "pw groupshow fluxcord") [ -e "$FAKE/users/$jail" ] ;;
"pw useradd"*) mkdir -p "$FAKE/users" && touch "$FAKE/users/$jail" ;;
esac
FAKE
chmod +x "$t/bin/jls" "$t/bin/jexec"

g() { git -C "$t/fluxcord" -c user.name=t -c user.email=t@t "$@"; }
git init -q "$t/fluxcord"
echo 'console.log("index")' > "$t/fluxcord/index.js"
echo '{}' > "$t/fluxcord/package.json"
g add index.js package.json && g commit -q -m "the pinned one"
pin=$(g rev-parse HEAD)
echo 'console.log("other")' > "$t/fluxcord/other.js"
g add other.js && g commit -q -m "a newer one, our patch fits"
fits=$(g rev-parse HEAD)
echo 'console.log("changed")' > "$t/fluxcord/index.js"
g commit -q -am "one our patch does not fit"
clash=$(g rev-parse HEAD)

copy() {
	rm -rf "$t/dist"
	mkdir -p "$t/dist/link" "$t/dist/patches"
	cp "$here/config.js" "$here/fluxcord.rc" "$here/fluxcord-link.rc" "$here/fluxcord.env.sample" "$here/test-patches.mjs" \
		"$here/update.sh" "$t/dist/"
	cp "$here/link/links.mjs" "$here/link/commands.mjs" "$here/link/service.mjs" "$here/link/test-links.mjs" \
		"$here/link/test-commands.mjs" "$t/dist/link/"
	sed -e "s|^FLUXCORD_URL=.*|FLUXCORD_URL=$t/fluxcord|" -e "s|^FLUXCORD_COMMIT=.*|FLUXCORD_COMMIT=$pin|" \
		"$here/install.sh" > "$t/dist/install.sh"
	printf -- '--- a/index.js\n+++ b/index.js\n@@ -1 +1 @@\n-console.log("index")\n+console.log("patched")\n' \
		> "$t/dist/patches/0001-ours.patch"
}
fails=0
check() {
	if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi
}
run() {
	set +e
	PATH="$t/bin:$PATH" sh "$t/dist/update.sh" "$@" > "$t/out" 2>&1
	status=$?
	set -e
}
pinned() { grep -q "^FLUXCORD_COMMIT=$1\$" "$t/dist/install.sh"; }
r=$t/root/bridge
mkdir -p "$r/usr/local/etc"

copy
run "$fits"
check "a look at a newer commit: its commits and that the patch applies, nothing changed" '[ $status = 0 ] && grep -q "a newer one, our patch fits" "$t/out" && grep -q "patches/0001-ours.patch applies" "$t/out" && pinned "$pin" && [ ! -e "$r/usr/local/fluxcord" ]'

run "$clash"
check "a commit the patch does not fit is refused, the patch and its hunk named" '[ $status = 1 ] && grep -q "patches/0001-ours.patch does not apply to $clash; the pin stays $pin" "$t/out" && grep -q "index.js:1" "$t/out" && pinned "$pin"'

run --install bridge "$clash"
check "nor installed: the jail untouched" '[ $status = 1 ] && pinned "$pin" && [ ! -e "$r/usr/local/fluxcord" ]'

run --install bridge "$fits"
check "installed, patched, and only then the pin moved" '[ $status = 0 ] && grep -q patched "$r/usr/local/fluxcord/index.js" && [ "$(cat "$r/usr/local/fluxcord/.commit")" = "$fits" ] && pinned "$fits" && grep -q "the pin moved from $pin to $fits" "$t/out"'

run "$fits"
check "the pinned commit again: nothing to do" '[ $status = 0 ] && grep -q "pinned at $fits already" "$t/out"'

copy
mv "$r/usr/local/fluxcord" "$t/installed"
export FAIL_PNPM=1
run --install bridge "$fits"
unset FAIL_PNPM
check "an install that fails keeps the pin" '[ $status = 1 ] && grep -q "the pin stays $pin" "$t/out" && pinned "$pin"'

run --install bridge
check "the newest of main by default" 'grep -q "one our patch does not fit" "$t/out" && [ $status = 1 ]'

[ "$fails" = 0 ] || { echo "test-update.sh: $fails failed"; exit 1; }
