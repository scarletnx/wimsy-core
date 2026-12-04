#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""The theme picker's way back (dist/freebsd/tracer-nginx.conf, map $http_referer $sws_back): a pick made from a page
of one of our sites returns the reader to that page, any other Referer to the Tracer site's first page.

    python3 scripts/test-sws-back.py

Exit 0 every case as expected, 1 a case not (named, with the address and where it went), 2 the map not found."""

import pathlib
import re
import sys

CONF = pathlib.Path("dist/freebsd/tracer-nginx.conf")

CASES = [
    ("https://issues.scarletnx.dev/r/42", True),
    ("https://git.scarletnx.dev/scarletnx/ScarletNX/pulls", True),
    ("https://status.scarletnx.dev/", True),
    ("https://recompready.scarletnx.dev/pr/scarletnx/3197", True),
    ("https://recompready.scarletnx.dev", True),
    ("http://recompready.scarletnx.dev/pr", False),
    ("https://recompready.scarletnx.dev.example.com/pr", False),
    ("https://example.com/https://recompready.scarletnx.dev/", False),
    ("https://scarletnx.dev/", False),
    ('https://issues.scarletnx.dev/"><script>', False),
]


def main():
    block = re.search(
        r"map \$http_referer \$sws_back \{(.*?)\n\}", CONF.read_text(), re.S
    )
    if not block:
        print(f"{CONF}: no map $http_referer $sws_back", file=sys.stderr)
        return 2
    patterns = [
        m.group(1).replace('\\"', '"')
        for m in re.finditer(r'^\s*"~(.*)" \$http_referer;$', block.group(1), re.M)
    ]
    if not patterns:
        print(
            f"{CONF}: the map $sws_back has no ~ line that returns $http_referer",
            file=sys.stderr,
        )
        return 2
    failed = 0
    for referer, back in CASES:
        got = any(re.search(p, referer) for p in patterns)
        if got != back:
            failed += 1
            print(
                f"FAIL {referer}: sent to {'it' if got else '/'}, expected {'it' if back else '/'}"
            )
    print(f"{len(CASES) - failed}/{len(CASES)} Referers go where they should")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
