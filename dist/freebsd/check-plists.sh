#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
#
# Each package's plist (dist/freebsd/*.plist): a folder it makes (@dir) is made under @mode 755, since one left under a
# file's @mode 644 is a folder only root can enter, and its program's user cannot read the env file in it:
#
#   sh dist/freebsd/check-plists.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
fails=0
for f in "$here"/*.plist; do
	awk -v name="dist/freebsd/$(basename "$f")" '
		/^@mode / { mode = $2 }
		/^@dir / && mode != "755" {
			shown = mode
			if (shown == "") shown = "none"
			printf "%s:%d: %s is made under @mode %s: a folder needs 755\n", name, NR, $0, shown
			bad = 1
		}
		END { exit bad }' "$f" || fails=$((fails + 1))
done
[ "$fails" = 0 ] || { echo "check-plists.sh: $fails plists to fix" >&2; exit 1; }
echo "check-plists.sh: every folder a package makes is made 755"
