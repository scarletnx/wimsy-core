/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Tracer's limits, beside ReiWimsy's common pieces (rei.h: strings that grow, cJSON's lookups, the log, the clock) */
#ifndef TRACER_H
#define TRACER_H
#include "rei.h"

#define TR_FILES     10                 /* the attachments a message has at most, Discord's own limit */
#define TR_LOGS      3                  /* the logs one report keeps */
#define TR_IMAGES    8                  /* the screenshots one report keeps */
#define TR_VIDEOS    2                  /* the videos one report keeps */
#define TR_LOG_MAX   ((size_t)64 << 20) /* a log's bytes at most, downloaded and unpacked alike */
#define TR_IMAGE_MAX ((size_t)25 << 20) /* a screenshot's */
#define TR_VIDEO_MAX ((size_t)100 << 20) /* a video's */
#define TR_SAMPLE_FILES 2                   /* the samples files (a run's .csv) one agent's report keeps */
#define TR_SAMPLES_MAX  ((size_t)8 << 20)   /* a samples file's bytes at most */
#define TR_SAMPLE_ROWS  100000              /* its rows at most, as RecompReady's format takes a series */
#define TR_NOTE      200                /* the bytes kept of what the message said */
#define TR_HOURLY    10                 /* the reports one person sends in an hour */
#define TR_HOURLY_AGENT 100 /* an agent's: one round of a run on each machine, for main and a PR, is many */
#define TR_ROLES     256                /* the roles of a member that a message names, at most */
#define TR_KEY       72                 /* a game's key: its title ID, or n- and its name's letters and digits */
#define TR_SAME      5                  /* the other reports of a failure a report's reply and page name, at most */
/* the bot's settings, its env file's keys; tracer-mcp knows them too, so that both may be given one env file */
#define TR_KEYS                                                                                                        \
    "TRACER_TOKEN", "TRACER_URL", "TRACER_CHANNELS", "TRACER_ADMINS", "TRACER_DB", "TRACER_SITE", "TRACER_ASSETS",     \
        "TRACER_TITLES", "TRACER_ISSUES_REPO", "TRACER_ISSUES_TOKEN", "TRACER_ISSUES_EMOJI", "TRACER_ISSUES_LABELS",   \
        "TRACER_UPSTREAM_REPO", "TRACER_MIN_FREE", "TRACER_NOTIFY", "TRACER_AUTO"
#define TR_MIN_FREE 1024 /* the MiB the site's file system keeps free when TRACER_MIN_FREE does not say */

/* a download: url's body into out (cleared first), max bytes at most. 0, or -1 with why (owned) */
typedef int (*TrGet)(void* ctx, const char* url, size_t max, Buf* out, char** why);
#endif
