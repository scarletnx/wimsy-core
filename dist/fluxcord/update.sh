#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# A newer Fluxcord, tried before it is pinned (docs/FLUXCORD.md):
#
#   sh dist/fluxcord/update.sh [COMMIT]                  what changed since the pin, and whether patches/ apply to it
#   sh dist/fluxcord/update.sh --install JAIL [COMMIT]   then install it into JAIL and move the pin
#
# COMMIT defaults to the newest of FLUXCORD_URL's main. A patch that does not apply stops it, naming the patch and the
# hunk git refuses, and the pin and the jail stay as they are. --install runs install.sh pinned to COMMIT, which runs
# our tests on the new tree in the jail before it takes the place of the one installed (kept aside); only when that
# ends well is FLUXCORD_COMMIT in install.sh moved to COMMIT, for a commit of this repository.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
jail=
if [ "${1:-}" = --install ]; then
	[ $# -ge 2 ] || { echo "usage: sh update.sh [--install JAIL] [COMMIT]" >&2; exit 2; }
	jail=$2
	shift 2
fi
[ $# -le 1 ] || { echo "usage: sh update.sh [--install JAIL] [COMMIT]" >&2; exit 2; }
eval "$(grep -E '^(FLUXCORD_URL|FLUXCORD_COMMIT)=' "$here/install.sh")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

GIT_TERMINAL_PROMPT=0 git clone -q "$FLUXCORD_URL" "$work/src"
target=$(git -C "$work/src" rev-parse --verify -q "${1:-HEAD}^{commit}") || {
	echo "$FLUXCORD_URL has no commit ${1:-HEAD}: nothing changed" >&2
	exit 1
}
if [ "$target" = "$FLUXCORD_COMMIT" ]; then
	echo "Fluxcord is pinned at $target already: nothing to do"
	exit 0
fi
if git -C "$work/src" merge-base --is-ancestor "$FLUXCORD_COMMIT" "$target" 2> /dev/null; then
	echo "Fluxcord's commits from the pin $FLUXCORD_COMMIT to $target (read them before installing):"
	git -C "$work/src" log --format='  %h %as %s' "$FLUXCORD_COMMIT..$target"
	git -C "$work/src" diff --stat "$FLUXCORD_COMMIT" "$target" | tail -n 1
else
	echo "$target does not descend from the pin $FLUXCORD_COMMIT: read what differs before installing"
fi
git -C "$work/src" -c advice.detachedHead=false checkout -q "$target"
for patch in "$here"/patches/*.patch; do
	[ -e "$patch" ] || continue
	if ! why=$(git -C "$work/src" apply --check "$patch" 2>&1); then
		echo "patches/$(basename "$patch") does not apply to $target; the pin stays $FLUXCORD_COMMIT:" >&2
		printf '%s\n' "$why" >&2
		exit 1
	fi
	git -C "$work/src" apply "$patch"
	echo "patches/$(basename "$patch") applies"
done
[ -n "$jail" ] || exit 0

mkdir "$work/dist"
cp -R "$here/." "$work/dist/"
sed "s|^FLUXCORD_COMMIT=.*|FLUXCORD_COMMIT=$target|" "$here/install.sh" > "$work/dist/install.sh"
if ! sh "$work/dist/install.sh" "$jail"; then
	echo "the install of $target into $jail failed: the pin stays $FLUXCORD_COMMIT, and $jail keeps what it had" >&2
	exit 1
fi
sed "s|^FLUXCORD_COMMIT=.*|FLUXCORD_COMMIT=$target|" "$here/install.sh" > "$work/install.sh.new"
cat "$work/install.sh.new" > "$here/install.sh"
echo "the pin moved from $FLUXCORD_COMMIT to $target in dist/fluxcord/install.sh: commit it"
