/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include "message.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* a snowflake, a string of digits; 0 for anything else */
static u64 id_of(const cJSON* o, const char* key) {
    const char* s = jstr(o, key);
    char* end;
    u64 v;
    if (!s || *s < '0' || *s > '9') return 0;
    v = strtoull(s, &end, 10);
    return *end ? 0 : v;
}

/* the message in json into *m, people's and bots' alike (m->bot), *webhook 1 for a webhook's: 1, or 0 with nothing
   owned for no message */
static int parsed(const char* json, size_t len, u64 self, TrMessage* m, int* webhook) {
    cJSON* d = cJSON_ParseWithLength(json, len);
    const cJSON *author = cJSON_GetObjectItemCaseSensitive(d, "author"), *each;
    const char* content = jstr(d, "content");
    int ok;
    memset(m, 0, sizeof *m);
    m->id = id_of(d, "id");
    m->channel = id_of(d, "channel_id");
    m->guild = id_of(d, "guild_id");
    m->author = id_of(author, "id");
    m->reply_to = id_of(cJSON_GetObjectItemCaseSensitive(d, "message_reference"), "message_id");
    m->reply_channel = id_of(cJSON_GetObjectItemCaseSensitive(d, "message_reference"), "channel_id");
    m->reply_guild = id_of(cJSON_GetObjectItemCaseSensitive(d, "message_reference"), "guild_id");
    { /* a reply to the bot's answer: Discord sends that message with it, its embed linking the report */
        const cJSON* to = cJSON_GetObjectItemCaseSensitive(d, "referenced_message");
        const char* url = jstr(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(to, "embeds"), 0), "url");
        const char* at = url ? strstr(url, "/r/") : NULL;
        char* end;
        long v = at && isdigit((unsigned char)at[3]) ? strtol(at + 3, &end, 10) : 0;
        if (self && id_of(cJSON_GetObjectItemCaseSensitive(to, "author"), "id") == self && v > 0 && !strcmp(end, "/"))
            m->reply_report = v;
    }
    ok = cJSON_IsObject(author) && m->id && m->channel && m->author;
    *webhook = jstr(d, "webhook_id") != NULL;
    m->bot = jbool(author, "bot") || *webhook;
    if (!ok) {
        memset(m, 0, sizeof *m);
        cJSON_Delete(d);
        return 0;
    }
    cJSON_ArrayForEach(each, cJSON_GetObjectItemCaseSensitive(d, "mentions")) m->mentioned |=
        self && id_of(each, "id") == self;
    m->content = rei_strdup(content ? content : "");
    cJSON_ArrayForEach(each, jpath(d, "member.roles")) {
        u64 role = cJSON_IsString(each) ? strtoull(each->valuestring, NULL, 10) : 0;
        if (role && m->nroles < TR_ROLES) m->roles[m->nroles++] = role;
    }
    cJSON_ArrayForEach(each, cJSON_GetObjectItemCaseSensitive(d, "attachments")) {
        TrAttachment* a = &m->files[m->nfiles];
        const char *name = jstr(each, "filename"), *url = jstr(each, "url"), *type = jstr(each, "content_type");
        if (m->nfiles == TR_FILES) break;
        if (!name || !url) continue;
        a->name = rei_strdup(name);
        a->url = rei_strdup(url);
        a->type = rei_strdup(type ? type : "");
        a->size = jnum(each, "size");
        ++m->nfiles;
    }
    cJSON_Delete(d);
    return 1;
}

int tr_message(const char* json, size_t len, u64 self, TrMessage* m) {
    int webhook;
    if (!parsed(json, len, self, m, &webhook)) return 0;
    if (!webhook && !(self && m->author == self)) return 1;
    tr_message_free(m);
    return 0;
}

int tr_message_of(const char* json, size_t len, TrMessage* m) {
    int webhook;
    return parsed(json, len, 0, m, &webhook);
}

void tr_message_free(TrMessage* m) {
    int i;
    for (i = 0; i < m->nfiles; ++i) {
        free(m->files[i].name);
        free(m->files[i].url);
        free(m->files[i].type);
    }
    free(m->content);
    memset(m, 0, sizeof *m);
}

int tr_reaction(const char* json, size_t len, u64 self, TrReaction* r) {
    cJSON* d = cJSON_ParseWithLength(json, len);
    const cJSON* each;
    const char* emoji =
        jpath(d, "emoji.name") && cJSON_IsString(jpath(d, "emoji.name")) ? jpath(d, "emoji.name")->valuestring : NULL;
    memset(r, 0, sizeof *r);
    r->user = id_of(d, "user_id");
    r->channel = id_of(d, "channel_id");
    r->message = id_of(d, "message_id");
    r->guild = id_of(d, "guild_id");
    if (!r->user || r->user == self || !r->channel || !r->message || !emoji || jbool(jpath(d, "member.user"), "bot")) {
        memset(r, 0, sizeof *r);
        cJSON_Delete(d);
        return 0;
    }
    cJSON_ArrayForEach(each, jpath(d, "member.roles")) {
        u64 role = cJSON_IsString(each) ? strtoull(each->valuestring, NULL, 10) : 0;
        if (role && r->nroles < TR_ROLES) r->roles[r->nroles++] = role;
    }
    r->emoji = rei_strdup(emoji);
    cJSON_Delete(d);
    return 1;
}

void tr_reaction_free(TrReaction* r) {
    free(r->emoji);
    memset(r, 0, sizeof *r);
}

u64 tr_deleted(const char* json, size_t len) {
    cJSON* d = cJSON_ParseWithLength(json, len);
    u64 id = id_of(d, "id");
    cJSON_Delete(d);
    return id;
}

u64 tr_ready(const char* json, size_t len, char** name) {
    cJSON* d = cJSON_ParseWithLength(json, len);
    const cJSON* user = cJSON_GetObjectItemCaseSensitive(d, "user");
    u64 id = id_of(user, "id");
    if (name) *name = jstr(user, "username") ? rei_strdup(jstr(user, "username")) : NULL;
    cJSON_Delete(d);
    return id;
}

/* the length of a mention at s ("<@1>", "<@!1>", "<@&1>", "<#1>"), its id in *id; 0 when s starts none */
static size_t mention(const char* s, u64* id) {
    size_t i = 1;
    if (s[0] != '<') return 0;
    if (s[i] == '@') {
        ++i;
        if (s[i] == '!' || s[i] == '&') ++i;
    } else if (s[i] == '#')
        ++i;
    else
        return 0;
    if (!isdigit((unsigned char)s[i])) return 0;
    *id = strtoull(s + i, NULL, 10);
    while (isdigit((unsigned char)s[i])) ++i;
    return s[i] == '>' ? i + 1 : 0;
}

/* content's words, its mentions left out, its lines and spaces made one space each; owned */
static char* plain_words(const char* content) {
    Buf text = {0};
    const char* s;
    int space = 0;
    for (s = content; *s;) {
        u64 id;
        size_t n;
        if ((n = mention(s, &id))) {
            s += n;
            space = 1;
        } else if (isspace((unsigned char)*s)) {
            ++s;
            space = 1;
        } else {
            if (space && text.len) buf_add(&text, " ");
            space = 0;
            buf_addn(&text, s++, 1);
        }
    }
    return buf_take(&text);
}
/* t cut to TR_NOTE bytes where no UTF-8 sequence is split */
static char* cut_note(char* t) {
    size_t n = strlen(t);
    if (n > TR_NOTE) {
        n = TR_NOTE;
        while (n && ((unsigned char)t[n] & 0xc0) == 0x80) --n;
        t[n] = 0;
    }
    return t;
}

char* tr_words(const char* content) { return cut_note(plain_words(content ? content : "")); }

/* a number at *at, with or without a "#" before it, then a space or the end: its value, *at past it; 0 for none */
static long number_at(const char** at) {
    const char* s = *at + (**at == '#');
    char* end;
    long v = isdigit((unsigned char)*s) ? strtol(s, &end, 10) : 0;
    if (v <= 0 || (*end && *end != ' ')) return 0;
    *at = end + (*end == ' ');
    return v;
}

/* the length of word at s, matched without case, when a space, ",", ":", ";", "." or the end follows it; else 0 */
static size_t word_at(const char* s, const char* word) {
    size_t n = strlen(word);
    return !strncasecmp(s, word, n) && (!s[n] || strchr(" ,:;.", s[n])) ? n : 0;
}

int tr_build_of(const char* words, long* pr, char** rest) {
    const char* s = words ? words : "";
    size_t n;
    *pr = 0;
    *rest = NULL;
    if ((n = word_at(s, "main")))
        s += n;
    else {
        const char *at = s, *digits;
        char* end;
        long v;
        if (!strncasecmp(at, "pr", 2) && (at[2] == ' ' || at[2] == '#')) at += 2 + (at[2] == ' ');
        if (*at == '#')
            ++at;
        else if (at == s)
            return 0; /* a bare number is no build */
        digits = at;
        while (isdigit((unsigned char)*at)) ++at;
        if (at == digits || at - digits > 9 || (*at && !strchr(" ,:;.", *at))) return 0;
        v = strtol(digits, &end, 10);
        if (v <= 0) return 0;
        *pr = v;
        s = at;
    }
    while (*s && strchr(" ,:;.", *s)) ++s;
    *rest = rei_strdup(s);
    return 1;
}

TrVerb tr_link(const char* content, long* report, long* issue) {
    char* t = plain_words(content);
    const char* at;
    TrVerb verb = TR_REPORT;
    long first, second;
    *report = *issue = 0;
    if (!strncasecmp(t, "link ", 5)) {
        at = t + 5;
        first = number_at(&at);
        second = first && *at ? number_at(&at) : 0;
        if (first && !*at) {
            verb = TR_LINK;
            *report = second ? first : 0;
            *issue = second ? second : first;
        }
    } else if (!strcasecmp(t, "unlink"))
        verb = TR_UNLINK;
    else if (!strncasecmp(t, "unlink ", 7)) {
        at = t + 7;
        first = number_at(&at);
        if (first && !*at) {
            verb = TR_UNLINK;
            *report = first;
        }
    }
    free(t);
    return verb;
}

TrVerb tr_command(const char* content, char** note, long* number) {
    char *t = plain_words(content), *end;
    TrVerb verb = TR_REPORT;
    *note = NULL;
    *number = 0;
    if (!strcasecmp(t, "help")) {
        free(t);
        return TR_HELP;
    }
    if (!strcasecmp(t, "delete")) {
        free(t);
        return TR_DELETE;
    }
    if (!strncasecmp(t, "delete ", 7)) {
        const char* at = t + 7 + (t[7] == '#');
        long v = isdigit((unsigned char)*at) ? strtol(at, &end, 10) : 0;
        if (v > 0 && !*end) {
            free(t);
            *number = v;
            return TR_DELETE;
        }
    }
    if (!strncasecmp(t, "add ", 4)) { /* add 12, and the note after it */
        const char* at = t + 4 + (t[4] == '#');
        long v = isdigit((unsigned char)*at) ? strtol(at, &end, 10) : 0;
        if (v > 0 && (!*end || *end == ' ')) {
            const char* rest = end + (*end == ' ');
            memmove(t, rest, strlen(rest) + 1);
            *number = v;
            verb = TR_ADD;
        }
    }
    *note = cut_note(t);
    return verb;
}
