<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Testing

## Index

* [ReiWimsy](#reiwimsy)
* [AccordWimsy](#accordwimsy)
* [Tracer](#tracer)
* [chatbackup](#chatbackup)
* [Fluxcord](#fluxcord)
* [The docs](#the-docs)
* [The install script](#the-install-script)
* [The bots against a fake Discord](#the-bots-against-a-fake-discord)
* [The themes](#the-themes)
* [The status page](#the-status-page)
* [Before a package](#before-a-package)

What CI runs on each pull request and each push to main (`.github/workflows/test.yml`), with no network and no
Discord:

    make -C rei test && make -C chatbackup test && make -C accordwimsy test && make -C tracer test &&
        sh dist/fluxcord/test-install.sh && sh dist/fluxcord/test-update.sh && node dist/fluxcord/test-config.mjs &&
        node dist/fluxcord/link/test-links.mjs && node dist/fluxcord/link/test-commands.mjs &&
        node dist/fluxcord/link/test-roles.mjs &&
        python3 dist/fluxcord/test-mirror-guild.py && sh dist/freebsd/check-plists.sh &&
        python3 scripts/test-mutants.py &&
        sh scripts/test-install.sh && python3 scripts/test-check-docs.py && python3 scripts/check-docs.py &&
        sh scripts/test-check-theme.sh && sh scripts/check-theme.sh

On FreeBSD, `make -C tracer test CXXRT=-lc++` ([Build](./BUILD.md#tracer)). The libraries each needs:
[Build](./BUILD.md).

## ReiWimsy

`rei/tests/test_rei.c`, no Concord: the parsing (a Tracer report's number no issue), the gateway's events (read from
their JSON: Concord decodes none of them, as its decoder crashes on messages of 2 to 3 KB; which go to Tracer for
their files, a bot's among them, and which never do: one that mentions it, one with no file, a direct message, a
webhook's, one that calls itself a bot too, no other bot; who gets an answer: people where the replies answer, a bot
only in a bot channel and never ReiWimsy itself, Tracer, or anyone while READY named no id) and the messages waiting for
an answer, the replies and their edits, GitHub's ETags and pages, Discord's waits and answers, and the state file. The
cards: drawn, posted, edited, moved to the end at their activity, deleted a day after they close, posted again when
deleted by hand; the nightly channel from a state of one card per nightly (two cards left, the nightly's then main's,
the old ones and a webhook's deleted, a person's kept), main's newer build edited where it is, a newer nightly posted
with main's again under it, main's newest build failing with no package, a post that fails, a nightly missing from a
listing, the nightly's card deleted by hand, an old message deleted by a later round; `!nightly` with the nightly being
built.

## AccordWimsy

`accordwimsy/tests/test_aw.c`, against a fake GitHub and a fake Forgejo and git on bare repositories: the env file and
its refusals, the release rules among them; a file's SHA-256 against the known vectors; the first pass (repositories,
branches and tags, labels, every number, a missing one, a pull request); a pass with nothing new (GitHub asked from
where the last stopped, the Forgejo written to only for its Releases tab, a label left as it is though the Forgejo
answers its colour with no `#` and in lower case); edits and new ones (an issue, a comment, a
branch deleted); the releases (those the rules pick made with their files, nothing written again, an edit, a file
replaced and one removed, one the rules pick no more, a file whose SHA-256 is not GitHub's, one waiting for its tag,
one GitHub deleted kept the grace, a `state.json` lost); RFC 3339 times; a repository made again by a migration (the
bot's copy moved aside, the copy adopted: its numbers, pull requests and the branches they are made from, its comments
matched by issue, author and time; the next pass writing only what the migration missed, a fork's branch kept past
the grace and moved with its head, GitHub's texts alone on an edit, a fork's closed pull request left closed; a second
migration and an adoption refused); a Forgejo whose numbers differ; and the program's lock and usage.

`accordwimsy/tests/test_http.c`, against a server of its own on 127.0.0.1: a release's file uploaded through libcurl
under the name it is given, not the name of the file on disk (`release.part`).

## Tracer

`tracer/tests/test_tracer.c`, no Concord and no libcurl, through a fake download into a database and a site in a
temporary folder:

- the events and what a message asks; which files are logs, screenshots and videos; the logs unpacked from a `.gz` and
  a `.zip` (never one of its pictures, nor a Mac's fork; a name flagged UTF-8 read in the C locale, one that is no
  UTF-8 passed by), and the name each downloads as from the site (a log's, never the archive's); a zip's screenshots
  walked by name, without their folders, each read within its size; the screenshots' metadata taken out (PNG, JPEG,
  WebP, GIF) and broken ones refused; an MP4's place and camera blanked; text made valid UTF-8; the paths outside a home
  cut to `~` and a file's name (report 58's two lines, a drive, Android's storage, two paths on a line, a JSON string,
  the mounts' own names, and what stays: the system's folders, a home, a folder named `mnt` inside a path);
- the game a log names (and the older builds' titles, a garbled one, a name in another script); the crash report's
  dumps left out of a log as the log summary leaves them out; the games' names from the list (an update's and an
  add-on's ID, a report named at once, one named at the next start, a log's name first, a GBA game by its code, a
  name with é or in Japanese kept to the reply, the pages and the JSON, one the launcher wrote as `?` taken from the
  list and one kept so named again); each
  console's report; what the runtime missed counted beside the outcome;
- whole reports: kept with their home folders as `~`, drawn with everything escaped, the same message again, refusals,
  updates (by a reply or `add N`, refused to others, within the limits, taken back with their message, a later log
  naming the game), deletion by the sender and the guild's administrators and by no one else; a reply alone that makes
  a report of the message it replies to (its files, its author, its words, the hourly limit of the one who asked) and
  its refusals (another channel or server, a bot's message, one gone or kept from the bot, one without files as the
  Message Content intent shows it, one that is a report already); a log with no mention in `TRACER_AUTO`'s channels
  (a report, its footer, its words without their mentions, the same message again, taken back with it) and every end
  that says nothing on Discord, its log line checked word for word (a file that is no log, two such files, a log naming
  no game and one its words name, files not read, the disk's floor, the hourly limit shared with the mentions, a reply
  to a report's message, its answer's or an answer not kept), what never waits for one (screenshots alone, a mention, a
  direct message; `message.txt` and plain text taken), and `TRACER_AUTO` read against `TRACER_CHANNELS`;
  a Share Log zip's screenshots kept beside its log
  (by their names, a PPM as a PNG, their metadata out, a broken one and a Mac's fork named or left), twelve of them
  past the room of eight, an update with no room left, a picture attached as a log taken as a screenshot, a zip that
  brings screenshots to a report full of logs, one too large said with its size, one whose bytes fail the zip's check;
  the issue's screenshots as the site's pictures;
- the agents: the list (each once, who added it and when, taken off), a bot that is no agent answered nothing and said
  in the log, an agent's bot and an agent's person with a mention and without, the build its words name first (main,
  a pull request in each spelling, and what names none) on the reply, the page and the JSON, a person's words that
  name a build marking nothing, each refusal said to the agent (no build in its words, a first log that names none, a
  `report.jsonl` first, a `-dirty` build), an agent's run of Amberlith, an agent taken off the list, and an agent's
  hourly limit of a hundred; `/tracer`: its definition, an interaction read (and what is none), each answer word for
  word (the owner, `TRACER_ADMINS`, a member with a role and one without, a change that changes nothing, a remove of
  one that is none, the lists), each pinging no one, another server's role changing nothing, an unknown command and a
  direct message; the agents' runs in recomp-run/1 (a game's build, machine, start, length and frames a second under
  an opaque key, never its title ID; a run of Amberlith's cases, a timed one in ms and a crash; none for a person's
  report nor for a log with no `run: started`, said in the log; the index with each file's SHA-256, the oldest first;
  a run deleted gone from both), an agent's samples (kept as the run's, through the worker too, on its page, its CPU
  by thread and its memory in the run; a bad one and a person's `.csv` named with why), and SHA-256 against its known
  vector;
- a database of the first schema upgraded, a deleted message, a report's number never reused, the hourly limit, the
  site's disk kept free (a report and an update refused under `TRACER_MIN_FREE` before any download, with the MiB
  said, one that fits taken, a disk that cannot be read, no floor), the JSON with no Discord id, the channels it
  answers in (a list, `all`, none, and other words refused);
- what an issue may hold of a report's text (a title ID as `<game>`, a value naming a game's file cut whole, an
  extension alone and a commit kept);
- a report linked to an issue that exists (`link`, `unlink`), through a fake GitHub: by an administrator only, in a
  reply or by number, the comment that links back, a pull request, an issue that is none, a refused comment said, the
  approval opening none for a linked report;
- the issues followed (`TRACER_NOTIFY` and its refusals), through a fake GitHub: an issue and a pull request open,
  then closed by a merged pull request whose commit no nightly has yet and merged with it in one (the sender told
  once, pinged, by a reply to the report's message), the next nightly having the first, GitHub failing, a reopened
  issue losing its fix, one fixed with no one told asked no more, a report linked to another issue forgetting the
  first's;
- two reports of one failure: each named in the other's reply, page and JSON, the second's approval linking it to the
  first's issue with a comment and opening none, the first gone from the second's page with its message;
- the issues an approval files, through a fake GitHub: an administrator's reaction files one, a second files none,
  anyone else's reaction or another emoji nothing, a refusal said and tried again, the settings and their refusals;
- how old a report's build is, through a fake GitHub: behind main, the plurals, a commit asked once an hour, `-dirty`
  and a commit the repository lacks, no line at main or the newest nightly, GitHub silent or refusing, no token, no git;
- the worker, the test program run as one: a report through it, its environment without either bot's settings and
  tokens, one that crashes, one that never answers, one gone before it reads, one that names a host file, one shut in
  its folder that tries the site, the database and /etc/passwd, one that answers without having shut itself in, one that
  reads the bot's environment before the bot keeps it from its user's debuggers and not after, the bot's descriptors
  closed in it, no worker for a message without files, a Share Log zip whose names are flagged UTF-8 and have accents,
  read once shut in;
- the MCP server over that site: its handshake and protocol versions, notifications, broken and unknown requests, each
  tool's filters, limits and errors, and a query's 16 words at most;
- runs of Amberlith (edenprobe before its 1.0.0): its families and which lose their detail, the drivers by the ban
  table's names and by their own, each driver's version numbering both ways, the system's family; the cut of a log
  (the service, net, pad, libc and unknown suites' details and the net notes, every other byte as it was), Amberlith
  1.0.0's new suites in their families; ScarletNX's log,
  Eden's, rEden's and a report.jsonl read, a run that Amberlith 1.0.0's note opens and a name that only begins like
  it, two copies of a run, a run cut short, a launch that went on after a crash, lines Amberlith does not write; a run
  through JSON and the answers refused (another emulator, another program or none, a detail the cut takes out, a case
  that is none); the run in a Share Log zip, a run begun, none; whole runs as reports (the reply's counts and what was
  left out, the database and the kept log without the player, no game's list, the same run again from one person and
  from another, Eden's and the console's, deleted with their message, a resumed launch kept as a log, a run of
  Amberlith named so in the reply, the title and the page, one kept before the database knew the program's name read
  as edenprobe's, one through the worker), and a report kept before made the run's at the next start;
- the rules over the runs ([What the runs say together](./TRACER.md#what-the-runs-say-together)), on fixtures that sit
  on each threshold: a candidate and its draft line, and none with one person, two failing reports, one other driver,
  two passing reports, a passing build eight days before or after (seven count), a failure Eden's or of another mode;
  a mixed end, no end, a range a passing version splits, another system's runs apart, the extensions every failing
  run has; ScarletNX's own failure on three drivers of five (no candidate then) and on both of two, and none on one or
  with a driver that passes; a regression, and none when the newest build passes once, the build before fails once,
  or a published build after passes, a `-dirty` one left out;
- the Probe pages over those runs: the matrix by machine, a case's page with its failures, a driver's, a run's report
  page and JSON without the player; a ban candidate made of seven whole reports on three drivers, drawn with its draft
  line on the candidates page and the driver's, given by the MCP server's `ban_candidates`, `probe_matrix` (by driver,
  words, suite, failing or not) and `probe_case` (by key, by words, several, none, a key that is none), and gone with
  its reports; a case no run names any more losing its page.

`python3 scripts/test-mutants.py` then changes Tracer's code one way at a time in a copy of the tree, and expects its
tests to fail on each: `tracer/src/rules.c` (a threshold one off, a comparison that lets one more in, a condition left
out: 19 mutants, `test_tracer --rules`); what a report keeps of its files, in `files.c`, `report.c` and `issues.c` (a
zip's screenshots, a picture never read as a log, the paths outside a home, the limits said with their values, what an
issue may hold of the game: 33 mutants, `test_tracer --files`); what a log holds of a run, in `probe.c` (Amberlith's
starting note, a name that only begins like it, libc's detail kept, a worker's answer naming another program: 4 mutants,
`test_tracer --probe`); and the worker's locale for a zip's names, made before it shuts itself in, who links a report to
an issue, and when a report's sender is told its fix is out, an approval of a failure an issue has, and a worker's
environment (7 mutants, the whole suite). A mutant they pass, or one whose text its file no longer has once, fails it.
About 30 s.

`make -C tracer bench [RUNS=1000] [FOLDER=/tmp/tracer-bench]` (`tracer/tests/bench_probe.c`, built by `make test`,
run by hand) keeps RUNS runs like edenprobe 0.9.0's graphics run (1069 cases) on fifteen machines in a new database in
FOLDER and, at 1, 10, 100, 250, 500, 1000 runs and on, says the database's size, the Probe pages' and their JSON's, and
the time the rules and every Probe page take, in the processor's seconds and, in brackets, the clock's (which a busy
disk lengthens): what the runs cost where Tracer runs.

## chatbackup

`chatbackup/tests/test_chatbackup.py`, against a fake Discord and a fake Fluxer served on 127.0.0.1 (HTTP/1.1, kept
connections), each with a server's channels, threads, messages, pins, reactions and files: the first pass (the layout,
each month's file in id order, the files and their SHA-256, who reacted, pins, an archived thread, a channel refused and
its private threads refused, each said by name); a pass that is not full (only what came, appended, the months before
not written again; more than a page forward); a full pass (an edit kept, a deletion marked and the message kept, a
month whose files' addresses were only signed again not written; a month all deleted, a channel emptied; a read cut
short marking nothing missing; a reaction added later); a full pass when one is due; threads (one archived and read
not read again, one gone marked only by a full pass, a refused listing marking none); the platform's limits (a 429's
`retry_after`, `X-RateLimit-Remaining` 0, a 500 tried again, one that keeps failing named); files (one that is no image
and whose bytes are not the platform's size not kept and tried again next pass, once a pass; one cut short; one gone;
images whose size Discord misstates, converted or of the same type, kept with both sizes; a Fluxer file expired);
connections the server closed; the lock; `status`; the env file's refusals and defaults; and the token in no output.

## Fluxcord

`dist/fluxcord/test-install.sh` runs `install.sh` against a fake jail (`jls` and `jexec` on `PATH`) and a local
repository whose commit a copy of it pins: a jail not running refused; a first install (the commit's files and its
id, `config.js`, the rc script, the env file from its sample at 600 and the user its owner, the packages, pnpm at its
pin and the lockfile alone against node's headers, no service started); an upgrade (the one before kept beside it, the
env file filled in kept, a running service restarted, the links service not running left so); a patch applied to what
is installed, one that does not apply stopping it, named, with nothing installed; our tests run on the new tree before
it takes the place; a pnpm that fails leaving the installed one in place and its
attempt, which the next install refuses to start over; and a commit the repository lacks installing nothing.

`dist/fluxcord/test-config.mjs` loads `config.js` with env files made for it: every value and the ports off, the data
folder from the service, a needed key empty, a key it does not know, an id that is not digits and a line with no `=`,
each stopping it, named, with no token in what it says.

`dist/fluxcord/test-update.sh` runs `update.sh` against a fake jail and a local Fluxcord of three commits: a look at
a newer commit (its commits, the patch applying, nothing changed), a commit the patch does not fit (refused, the patch
and its hunk named; not installed), one installed (patched, and only then the pin moved), the pinned one again, an
install that fails keeping the pin, and main's newest by default.

`dist/fluxcord/link/test-links.mjs`: a code given on one side and sent back on the other, one expired, wrong (and too
many wrong), reused and sent back on its own side, a new code replacing the earlier one; links kept in a 600 file,
replaced and taken away, a file of another version refused; the lookup the patched parser makes, following the file,
and a broken file meaning names, said. `dist/fluxcord/link/test-commands.mjs`: the commands' forms (a mention of the bot, `aw!`, a direct message, a
channel's talk that is none), `@AccordWimsy link` in a channel sending the code and the next step by direct message
and one line in the channel, direct messages closed said there with no code, the bridge's copy of a command and the
bot's own answer starting nothing, a code coming back on the other side linking the two, the role sync run on the pair
it links (its failure said, the link kept), and whois, unlink and help. `dist/fluxcord/link/test-roles.mjs`: a linked
person's twinned Discord roles given on Fluxer and taken back, a Fluxer role with no twin, a bot's role and `@everyone`
left alone, someone on one side only left as they are and said, a state file missing, broken and fixed (said once per
change, read again), and a full pass going on past a pair that fails.
`dist/fluxcord/test-patches.mjs SRC` runs Fluxcord's own mention parser, patched,
with stand-ins for its libraries: a Discord message's and a Fluxer message's mentions of a linked account become the
other side's account, an unlinked one keeps its name; and its renderIdentity: a copy's name carries the account's tag
(a borrowed display name shows whose account wrote it), cut before the tag within 80 characters. CI runs it on Fluxcord at the pin, `install.sh` in the jail on the
tree it is about to install.

`dist/fluxcord/test-mirror-guild.py` plans a server and a community given as data and applies the plan to a fake
Fluxer: roles made or edited by name, a managed role left out and said, the everyone role keeping Fluxer's own bits,
channels made or edited, a private channel's deny carried while a bot role's and a member's overwrites are left out and
said, a channel type Fluxer lacks, a bitrate clamped; `--fresh` matching nothing by name and `--delete` sparing the bot's
role and the everyone role; the state following a rename; voice channels after the others; and apply's calls: every
create before any delete, overwrites and categories by their new ids, the order by preceding sibling, the role order.

## The docs

`scripts/check-docs.py` holds `README.md` and `docs/` to the checkout, each failure a line naming its file and line:

- no date in the text (a doc says what is; when it came to be goes in the commit message);
- every relative link names a file that is there, and its anchor a heading of it, as GitHub makes one;
- a document over 100 lines with 3 or more sections has an `## Index` of them, and every index lists its sections as
  they are (`python3 scripts/check-docs.py --index` writes them);
- `docs/README.md` links every document of `docs/`;
- each key a program reads has a row in its document's `| Key | Default |` table, with the default the code gives it,
  and each variable of its rc script a row in a `| Variable | Default |` table, with the script's default; no row names
  a key or a variable that is not there, and an env file's sample names only keys its program reads;
- each script of `scripts/` and `dist/` is named by its path in a document.

`scripts/test-check-docs.py` runs it on documents and sources made in a temporary folder, each rule failing where it
should and passing where it should.

## The install script

`sh scripts/test-install.sh` runs `scripts/install.sh` against fake jails (`jls`, `jexec` and `pkg` on `PATH`, a
package a text file of its name, dependencies and files): the services of a package restarted where they were running
and nowhere else (`tracer_mcp` in the site's jail, where `tracer` does not run; both where both run), a package with
none, and a jail that is not running. No FreeBSD needed.

## The bots against a fake Discord

In a job of its own, on each pull request and each push to main, the bots built with Concord as
`dist/freebsd/build.sh` pins it, against a fake Discord (`rei/tests/test_gateway.sh` and `rei/tests/fake_discord.py`):

    make -C rei test-gateway CONCORD="$HOME/concord"
    make -C tracer test-gateway CONCORD="$HOME/concord"

- ReiWimsy comes up, its rounds wait inside a GitHub request held open, then the gateway closes and Discord's
  `GET /gateway/bot` gets no answer: Concord's `discord_run` returns, and the bot has to end with status 1 (daemon(8)
  starts it again), not on a signal, saying that Concord's `GET gateway/bot` failed and what Discord answers it now.
- Tracer the same, its gateway closed once it has answered two replies that mention it and bring no file: the first
  makes report #1 of the message they reply to (Discord's REST API gives it, the fake CDN its log, which the site
  keeps with its home folder as `~`), the second is told that message is report #1 already. A mention asking for help
  in channel 7 goes unanswered with `TRACER_CHANNELS=6`, and is answered with `TRACER_CHANNELS=all` (`tracer-all`).
- `zombie` (ReiWimsy) and `tracer-zombie`: a heartbeat a second; the first connection sends READY and the first
  kilobyte of a 60000-byte frame, then nothing, its heartbeats unanswered. The bot has to leave it as a zombie, identify
  on the next connection (a Concord that reads that one's HELLO as the dead frame's tail waits forever) and keep it
  until the gateway closes, though its ACKs come 0.3 s after each heartbeat (a Concord whose heartbeat timer still
  fires every millisecond from the zombie leaves it a millisecond after READY).
- `unready` (ReiWimsy) and `tracer-unready`: a heartbeat a second, the first connection's unanswered, and each later
  one closed with no CLOSE frame once the bot sends IDENTIFY, its session never ready again, which Concord waits out
  forever: the bot has to end with status 1 on its own, saying its session was last seen ready longer ago than three
  heartbeat intervals. `stalled` (ReiWimsy) the same, once the first connection is left each `GET /gateway/bot` held
  with no answer, which Concord also waits on forever.
- `both`: `reiwimsy` with `TRACER_TOKEN`, Tracer beside ReiWimsy in one process. The fake knows two tokens, each its
  own user in `users/@me` and in its gateway's READY; once both are ready, each gateway brings `<@200> delete #12`,
  which mentions Tracer, `see #12`, and with no mention a file that is no log and a ScarletNX log, Tracer's gateway
  given the text and files of the mention alone, as Discord gives a bot without the Message Content intent. With
  `TRACER_AUTO=6`, Tracer has to answer the first and ReiWimsy the second, each with its own token, and ReiWimsy never
  the first; the log, handed over by ReiWimsy's gateway, has to become report #1, answered by Tracer with its footer,
  downloaded once and in the site with its home folder as `~`; the other file has to get no answer and its log line;
  then the gateways close under both and the program ends with status 1.
- `tracer-agents`: Tracer's READY names a server, whose owner the fake's `GET guilds/5` names: Tracer has to register
  `/tracer` there and say so, make bot 300 an agent when the owner uses `/tracer agents add` (its answer, through the
  interaction's callback, and its log line naming both), then answer bot 300's log, sent with a mention and `main` as
  its first word, with report #1 as a run of main at the log's commit, and bot 301's, which is no agent, with nothing,
  its log line saying whose it was, its log never downloaded.
- `nightly`: `reiwimsy`'s first round on a nightly channel as cards of one per nightly left it, its state keeping one of
  them: the channel has to hold someone's message, then the newest nightly's card, then main's, the old cards (the one
  its state keeps among them) and a webhook's deleted.

Linux only, with no network: the bot runs in a mount and network namespace of its own, and a user namespace when the
test is not run by root (as root where the system keeps user namespaces from users, as CI does), whose `/etc/hosts`
sends Discord, its CDN and GitHub to the fake and whose CA bundle, libcurl's (`curl-config --ca`), holds only the CA
the test makes. It needs util-linux, iproute2, python3, openssl and libcurl's headers. One by hand:

    sh rei/tests/test_gateway.sh PROGRAM BINARY    # one of reiwimsy, tracer, tracer-all, zombie, tracer-zombie,
                                                   # unready, tracer-unready, stalled, nightly, both, tracer-agents

## The themes

`scripts/check-theme.sh` checks the theme files wimsy-dist's `themes/theme.py` makes (Tracer's stylesheet and its
blocks, Forgejo's themes, Gatus's colour lines and custom.css in each theme), that the rules around them take every
colour from a theme's role, and that every picker and nginx map names the same themes ([Themes](./THEMES.md));
`scripts/test-check-theme.sh` breaks a copy of each and expects the check to fail.

## The status page

    sh dist/status/check.sh

checks the status page without Gatus and ends with `ok`: its theme's colour lines, `gatus.yaml`, `push.sh`, `nginx.conf`
and each theme's custom.css rendered from their templates, the YAML Gatus reads, a bot with an icon for each pushed
endpoint and the reverse, and each endpoint's answer now (this one goes to the network). It needs python3 with PyYAML,
and runs shellcheck on `push.sh` where it is installed. CI does not run it.

## Before a package

`dist/freebsd/build.sh` runs each program's tests, and Concord's `unit-gateway-lifecycle`, before it packages them
([Build](./BUILD.md#the-freebsd-packages)).
