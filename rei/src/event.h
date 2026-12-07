/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* What the bot reads of the gateway's events, from their JSON as Discord sent it (the payload's "d"), and the messages
   waiting for an answer. Concord decodes none of them: its decoder of MESSAGE_CREATE crashed the bot on messages of 2
   to 3 KB, and leaves strings escaped */
#ifndef REI_EVENT_H
#define REI_EVENT_H
#include <pthread.h>

#include "rei.h"

#define EV_WAITING 64 /* the messages that wait for an answer, at most */

typedef struct {
    u64 id, channel, author;
    int bot;       /* its author is a bot's user */
    char* content; /* owned; "" for a message of files alone */
} EvMessage;

/* MESSAGE_CREATE's message, *m filled and 1 when a person or a bot wrote it; 0, nothing owned, for a webhook's (a card:
   anyone with its address posts as it, a bot's name included), and for one that is no JSON object with an author, an
   id and a channel id */
int ev_message(const char* json, size_t len, EvMessage* m);
void ev_message_free(EvMessage* m);
/* whether m gets an answer: a person's in one of the n channels (any channel when n is 0); a bot's only in one of the
   nbots channels, and never one of self's (the bot's own user, 0 while unknown: then no bot's) nor other's (another bot
   this program runs, Tracer) */
int ev_answered(const EvMessage* m, const u64* channels, int n, const u64* bots, int nbots, u64 self, u64 other);
/* whether MESSAGE_CREATE's message mentions user, as its mentions list the users it names (a reply that pings its
   author too); 0 for no user */
int ev_mentions(const char* json, size_t len, u64 user);
/* whether MESSAGE_CREATE's message goes to other, another bot this program runs (Tracer), for its files: a person's or
   a bot's (which bots' it takes is other's to say), never a webhook's, in a server, with an attachment, that does not
   mention other (one that does reaches it through its own gateway). Only this gateway, with the Message Content
   intent, is shown the files of a message that does not mention its bot */
int ev_hands_files(const char* json, size_t len, u64 other);
/* READY's user name, owned, or NULL */
char* ev_ready_user(const char* json, size_t len);
/* READY's user id, or 0 */
u64 ev_ready_id(const char* json, size_t len);

/* the messages taken off the gateway for an answer, oldest first, for one thread to push and another to pop */
typedef struct {
    EvMessage m[EV_WAITING];
    int first, n;
    pthread_mutex_t lock;
    pthread_cond_t more;
} EvQueue;
void ev_queue_init(EvQueue* q);
/* 1 and *m given to q (emptied); 0 when EV_WAITING wait already, *m as it was */
int ev_push(EvQueue* q, EvMessage* m);
/* the oldest message, waited for while there is none; owned */
void ev_pop(EvQueue* q, EvMessage* m);
#endif
