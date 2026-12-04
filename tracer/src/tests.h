/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* /tracer tests pr <N> and /tracer tests main (command.h): where a pull request's runs stand, or main's, machine by
   machine, from the agents' reports (st_runs): each subject that ran there (a game, Amberlith), its runs, the newest
   one's report and when it came, and its build against the head GitHub names, the pull request's or main's, with the
   link to RecompReady's comparison. GitHub's REST API is asked without a token (rei's github.h: every GET kept with
   its ETag and asked again with If-None-Match), so a failure (its 60 an hour gone) is said in the answer, the runs
   listed all the same */
#ifndef TR_TESTS_H
#define TR_TESTS_H
#include "github.h"
#include "store.h"

#define TR_TESTS_RUNS  500  /* the newest agent reports of a pull request, or of main, read */
#define TR_TESTS_LINES 20   /* subjects said in one answer; the rest are counted */
#define TR_TESTS_SAID  4000 /* the answer's most bytes, under Discord's 4096 characters an embed holds */
#define TR_RECOMPREADY "https://recompready.scarletnx.dev" /* where RecompReady sets a pull request's runs by main's */

/* the answer to /tracer tests for pull request pr (0: main), a message (content and one embed, pinging no one) for
   PATCH webhooks/<application>/<token>/messages/@original: owned. g asks GitHub of repo (OWNER/NAME), NULL for not
   at all (said); site is Tracer's address, for each run's report page; now the time the ages are counted from */
cJSON* tr_tests_answer(Store* st, Rg* g, const char* repo, long pr, const char* site, double now);
#endif
