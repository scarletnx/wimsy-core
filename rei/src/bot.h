/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* ReiWimsy's bot, for the program that runs it (main.c): its settings (the REIWIMSY_ keys and GITHUB_TOKEN of the
   environment, the env file), its replies and cards, its Concord client and its threads */
#ifndef REI_BOT_H
#define REI_BOT_H
#include <discord.h> /* Concord's */

#include "rei.h"

/* the settings read, the program stopped through end (with why on stderr) on one the bot refuses */
void rb_settings(void (*end)(void));
/* the bot made: its clients, what it kept (REIWIMSY_STATE) and its Concord client, which the caller runs
   (discord_run); end on what fails */
struct discord* rb_start(void);
/* user, another bot this program runs (Tracer): a message that mentions it is that bot's, and gets no reply here, as
   its commands may hold a #N that is no issue. Before discord_run */
void rb_leave_to(u64 user);
/* hand, that other bot's intake of the messages it is not shown (Tracer's tb_auto): each message ev_hands_files gives
   to it is handed over as the gateway sent it, its JSON, whatever this bot answers. Called on this bot's gateway
   thread, so it must only queue. After rb_leave_to, before discord_run */
void rb_hand_files(void (*hand)(const char* json, size_t len));
/* the line that says why its gateway stopped: discord_run's code */
void rb_stopped(struct discord* client, CCORDcode code);
#endif
