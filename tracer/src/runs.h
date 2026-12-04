/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The agents' reports in recomp-run/1, the open run format RecompReady takes (its docs/format/README.md): each a
   run of one build on one machine, of Amberlith or of a game, and the index that lists them, recomp-runs-index/1,
   which RecompReady reads */
#ifndef TR_RUNS_H
#define TR_RUNS_H
#include "store.h"

#define TR_RUNS_PROJECT "scarletnx"                              /* the project's slug on RecompReady */
#define TR_RUNS_REPO    "https://github.com/scarletnx/ScarletNX" /* where its commits and pull requests are */

/* agent report r's run, recomp-run/1: owned, or NULL with why (owned) when it cannot be one (no commit, no "run:
   started" line). files are r's (its first log, files[0], is log, n bytes, read back from the site); p its run of
   Amberlith, NULL for a game's; samples its first samples file (ns bytes; NULL for none), whose t column and its
   cpu_pct (or process_pct), thread:<name> and rss_mib columns become the run's cpu and memory; url the site's
   address */
char* tr_run_json(const StReport* r, const StFile* files, int nfiles, const Probe* p, const char* log, size_t n,
                  const char* samples, size_t ns, const char* url, char** why);

typedef struct {
    long report;
    double sent;
    char sha256[65];
} TrRunListed;
/* the index of the runs, recomp-runs-index/1, each at url's api/runs/tracer-<report>.json: owned */
char* tr_runs_index(const TrRunListed* runs, int n, const char* url);
/* data's SHA-256 as 64 hex digits: 0, or -1 */
int tr_sha256(const char* data, size_t n, char hex[65]);
#endif
