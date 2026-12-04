/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Tracer's slash command, /tracer: its agents (agents add, remove, list), whose reports are runs of a build
   (report.h), the roles whose members add and remove them in a server (roles add, remove, list), and where a pull
   request's runs or main's stand (tests pr <number>, tests main: tests.h). A change is said in the channel, naming who
   was added or removed and by whom, pinging no one; a list, the tests and a refusal are said to the one who asked
   alone */
#ifndef TR_COMMAND_H
#define TR_COMMAND_H
#include "store.h"

typedef enum { TR_SLASH_UNKNOWN, TR_SLASH_AGENTS, TR_SLASH_ROLES, TR_SLASH_TESTS } TrSlashGroup;
typedef enum { TR_SLASH_LIST, TR_SLASH_ADD, TR_SLASH_REMOVE, TR_SLASH_PR, TR_SLASH_MAIN } TrSlashVerb;

typedef struct {
    u64 id, guild, channel, user; /* the interaction, its server (0 in a direct message), its channel, who used it */
    char* token;                  /* owned: the interaction's, for its answer */
    u64 roles[TR_ROLES];          /* the user's roles in the server, as the interaction's member says */
    int nroles;
    TrSlashGroup group;
    TrSlashVerb verb;
    char* asked; /* owned: the command as Discord named it ("agents add"), for an unknown one's answer */
    u64 target;  /* the user or the role added or removed; 0 for a list */
    int bot;     /* the user added or removed is a bot, as the interaction's resolved users say */
    long pr;     /* tests pr's number */
} TrSlash;

/* the commands, for PUT applications/<application>/guilds/<guild>/commands; owned */
cJSON* tr_slash_commands(void);
/* INTERACTION_CREATE's interaction into *s: 1 when it is a use of /tracer (s->token owned), 0 with nothing owned for
   any other (another command, a button, one with no id, token or user) */
int tr_slash_of(const char* json, size_t len, TrSlash* s);
void tr_slash_free(TrSlash* s);
/* READY's application id into *application and the servers the bot is in into guilds (max at most): their count */
int tr_ready_guilds(const char* json, size_t len, u64* application, u64* guilds, int max);

/* the answer to s, for POST interactions/<id>/<token>/callback (a message, pinging no one): owned. A change, by its
   server's owner (owner 1) or one of admins (TRACER_ADMINS), or for the agents by a member with one of the server's
   roles of st_roles, is made in st and said in the channel and the log; a list, a refusal (naming who may) and a
   failure are said to s->user alone. when is the time a change is kept with. For the tests, anyone's, the answer is
   the deferral (shown to s->user alone) that tr_tests_answer's message then replaces */
cJSON* tr_slash_answer(Store* st, const TrSlash* s, int owner, const u64* admins, int nadmins, double when);
#endif
