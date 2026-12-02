/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* What a message asks for: the #N it names, or a command of its own */
#ifndef REI_REFS_H
#define REI_REFS_H

#define REI_MOST  5        /* the numbers a reply links, at most */
#define REI_KEY   10000000 /* a reference's key: its repository's index times REI_KEY, plus its number */
#define REI_REPOS 16       /* the repositories a reply links, the main one and 15 more of its owner's */

/* the numbers text names as #160 (issue #160, PR #160 too), in order, each once, at most REI_MOST: not inside a word, a
   path or a link, nor in code (`...` or ```...```), nor after "report", "reports" or "Tracer" (Tracer's report
   numbers: "report #74", "Tracer #12"); a bare 160 is talk. Also as NAME#160 or OWNER/NAME#160, in any case, for
   names[k] of the nnames given (names[0] the main repository's, whose NAME#160 is #160) and owner theirs: key
   k * REI_KEY + 160; another NAME#160 is talk. Their count */
int rei_references(const char* text, const char* owner, const char* const* names, int nnames,
                   int numbers[REI_MOST]);

/* the whole message as a command: !nightly, !release, or !release #N (*number); any case, spaces around */
enum { REI_NO_COMMAND, REI_NIGHTLY, REI_RELEASE, REI_RELEASE_PR };
int rei_command(const char* text, int* number);
#endif
