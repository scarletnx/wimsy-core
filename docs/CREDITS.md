<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Licenses and credits

wimsy-core is [GPL-3.0-or-later](../LICENSE).

| Component | Where | License |
| --- | --- | --- |
| [cJSON](https://github.com/DaveGamble/cJSON) 1.7.19 | `rei/third_party/cjson`, in every program | MIT (`rei/third_party/cjson/LICENSE`) |
| [Concord](https://github.com/Cogmasters/concord) 3.0.1 | linked into ReiWimsy and Tracer, from its repository at build time | MIT |
| [reflect-c](https://github.com/lcsmuller/reflect-c) | Concord's submodule | MIT |
| [libcurl](https://curl.se/libcurl/) | linked by the programs, the system's | curl |
| [SQLite](https://sqlite.org) | Tracer's database, the system's | public domain |
| [Python](https://www.python.org) 3 and its standard library | runs chatbackup, the system's | PSF-2.0 |
| [Fluxcord](https://git.gay/Fluxcord/core) | the Discord and Fluxer bridge, installed into its jail by `dist/fluxcord/install.sh` (not in this repository) | MIT |
| [Node.js](https://nodejs.org) | runs Fluxcord, the jail's package | MIT |
| [titledb](https://github.com/blawar/titledb) | the Switch games' names by title ID, read by `scripts/make-titles.py` where the bot runs (not in this repository) | MIT |
| [libretro-database](https://github.com/libretro/libretro-database) (No-Intro's list) | the GBA games' names by game code, read by `scripts/make-titles.py` (not in this repository) | CC-BY-SA-4.0 |
| [libmicrohttpd](https://www.gnu.org/software/libmicrohttpd/) | the HTTP of `tracer-mcp`, the system's | LGPL-2.1-or-later |
| [zlib](https://zlib.net) | Tracer's PNG of a PPM screenshot, the system's (FreeBSD's base) | zlib |
| [libarchive](https://libarchive.org) | Tracer's `.gz` and `.zip` logs, FreeBSD's base | BSD-2-Clause |
| ScarletNX's log summary (`logscan.c`, `demangle.c`, `ascii.h`) | `tracer/third_party/logscan`, its commit in `COMMIT` | GPL-3.0-or-later |
| [Gatus](https://github.com/TwiN/gatus) | runs the status page, `dist/status` its config | Apache-2.0 |
| [Forgejo](https://forgejo.org) | runs the forge, `dist/forge` its start page | GPL-3.0-or-later |
| [cloudflared](https://github.com/cloudflare/cloudflared) | the tunnels | Apache-2.0 |
| [Bastille](https://github.com/BastilleBSD/bastille) and [noirjail.sh](https://accord.dravee.dev/DraVee/noirjail.sh) | the jails | BSD-3-Clause, Apache-2.0 |
| Wimsy, ScarletNX's mascot, drawn by Liz | `dist/forge/public/assets/img`, `dist/status` and the bots' avatars | GPL-3.0-or-later (ScarletNX's `dist/wimsy.svg`) |
| Wimsy with short tails and glowing circuits, by AO55 after Liz's Wimsy | `tracer/site/tracer.svg`, Tracer's icon and avatar | GPL-3.0-or-later (ScarletNX's splash, `dist/splash/`) |
