/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The channels Tracer takes reports in: those TRACER_CHANNELS lists, with their threads and forum posts, every channel
   it can read with TRACER_CHANNELS=all, and none when it is not set, so that a bot added to a server answers nowhere
   until it is told where */
#ifndef TR_CHANNELS_H
#define TR_CHANNELS_H
#include "tracer.h"

#define TR_PARENTS      256  /* the threads whose channel is remembered */
#define TR_CHANNELS_ALL (-1) /* the channels' count that stands for every channel, TRACER_CHANNELS=all */

/* the threads' channels asked once */
typedef struct {
    u64 known[TR_PARENTS];
    int answer[TR_PARENTS], next;
} TrParents;

/* key's value (TRACER_CHANNELS's, TRACER_AUTO's; NULL or "" when it is not set) into channels, max at most: their
   count, TR_CHANNELS_ALL for "all", 0 for none; -2 with why (owned, naming the key and the value) for anything else
   than "all" or ids joined by commas */
int tr_channels_of(const char* key, const char* value, u64* channels, int max, char** why);
/* TRACER_AUTO's value, the channels where a message with a log becomes a report with no mention, into autos (max at
   most), read as tr_channels_of reads it: their count, TR_CHANNELS_ALL for "all" (every channel Tracer answers in), 0
   for none. -2 with why (owned) for what tr_channels_of refuses, and for a channel Tracer does not answer in, where no
   mention could delete the report: one the n channels of TRACER_CHANNELS do not list (any is answered in when n is
   TR_CHANNELS_ALL; none when n is 0) */
int tr_auto_of(const char* value, const u64* channels, int n, u64* autos, int max, char** why);
/* the channels of TRACER_AUTO as the start's log says them; owned */
char* tr_auto_said(const u64* autos, int n);
/* whether a report is taken in channel: one of the n channels, or a thread or a forum post of one (its parent asked
   through parent, once, the answer kept in cache); any channel when n is TR_CHANNELS_ALL, none when n is 0 */
int tr_answers_in(const u64* channels, int n, TrParents* cache, u64 channel, u64 (*parent)(void* ctx, u64 channel),
                  void* ctx);
/* the channels as the start's log says them: "1,2", or that none is listed; owned */
char* tr_channels_said(const u64* channels, int n);
#endif
