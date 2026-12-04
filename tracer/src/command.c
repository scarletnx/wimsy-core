/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include "command.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EPHEMERAL (1 << 6) /* a message's flag: shown to the one who used the command alone */

/* a snowflake, a string of digits; 0 for anything else */
static u64 id_of(const cJSON* o, const char* key) {
    const char* s = jstr(o, key);
    char* end;
    u64 v;
    if (!s || *s < '0' || *s > '9') return 0;
    v = strtoull(s, &end, 10);
    return *end ? 0 : v;
}

/* ---- the commands ---- */

static cJSON* option(int type, const char* name, const char* description) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "type", type);
    jset(o, "name", name);
    jset(o, "description", description);
    return o;
}
/* a subcommand (type 1); with its one required option of type kind (4 an integer, 6 a user, 8 a role) when name is
   given */
static cJSON* sub(const char* verb, const char* description, int kind, const char* name, const char* what) {
    cJSON* o = option(1, verb, description);
    if (name) {
        cJSON* arg = option(kind, name, what);
        cJSON_AddBoolToObject(arg, "required", 1);
        cJSON_AddItemToArray(cJSON_AddArrayToObject(o, "options"), arg);
    }
    return o;
}

cJSON* tr_slash_commands(void) {
    cJSON *all = cJSON_CreateArray(),
          *tracer = option(1, "tracer", "Tracer's agents, the roles that change them, and where the runs stand"),
          *groups = cJSON_AddArrayToObject(tracer, "options"),
          *agents = option(2, "agents", "The people and bots whose logs are runs of a build"),
          *roles = option(2, "roles", "The roles whose members add and remove agents"),
          *tests = option(2, "tests", "Where the agents' runs of a pull request, or of main, stand"), *list, *pr;
    list = cJSON_AddArrayToObject(agents, "options");
    cJSON_AddItemToArray(list, sub("add", "Make someone an agent", 6, "user", "The bot or the person"));
    cJSON_AddItemToArray(list, sub("remove", "Make an agent no agent", 6, "user", "The agent"));
    cJSON_AddItemToArray(list, sub("list", "List the agents", 0, NULL, NULL));
    list = cJSON_AddArrayToObject(roles, "options");
    cJSON_AddItemToArray(list, sub("add", "Let a role's members add and remove agents", 8, "role", "The role"));
    cJSON_AddItemToArray(list, sub("remove", "Take that from a role", 8, "role", "The role"));
    cJSON_AddItemToArray(list, sub("list", "List the roles that add and remove agents", 0, NULL, NULL));
    list = cJSON_AddArrayToObject(tests, "options");
    pr = sub("pr", "A pull request's runs, machine by machine, against its head", 4, "number", "The pull request");
    cJSON_AddNumberToObject(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(pr, "options"), 0), "min_value", 1);
    cJSON_AddItemToArray(list, pr);
    cJSON_AddItemToArray(list, sub("main", "Main's newest runs, machine by machine, against its head", 0, NULL, NULL));
    cJSON_AddItemToArray(groups, agents);
    cJSON_AddItemToArray(groups, roles);
    cJSON_AddItemToArray(groups, tests);
    cJSON_AddItemToArray(all, tracer);
    return all;
}

/* ---- what the gateway brings ---- */

int tr_slash_of(const char* json, size_t len, TrSlash* s) {
    cJSON* d = cJSON_ParseWithLength(json, len);
    const cJSON *group = cJSON_GetArrayItem(jpath(d, "data.options"), 0), *verb, *arg, *each;
    const char* token = jstr(d, "token");
    Buf asked = {0};
    memset(s, 0, sizeof *s);
    s->id = id_of(d, "id");
    s->guild = id_of(d, "guild_id");
    s->channel = id_of(d, "channel_id");
    s->user = id_of(jpath(d, "member.user"), "id");
    if (!s->user) s->user = id_of(cJSON_GetObjectItemCaseSensitive(d, "user"), "id"); /* a direct message's */
    if (jnum(d, "type") != 2 || !jstr(jpath(d, "data"), "name") || strcmp(jstr(jpath(d, "data"), "name"), "tracer") ||
        !s->id || !token || !*token || !s->user) {
        memset(s, 0, sizeof *s);
        cJSON_Delete(d);
        return 0;
    }
    s->token = rei_strdup(token);
    cJSON_ArrayForEach(each, jpath(d, "member.roles")) {
        u64 role = cJSON_IsString(each) ? strtoull(each->valuestring, NULL, 10) : 0;
        if (role && s->nroles < TR_ROLES) s->roles[s->nroles++] = role;
    }
    verb = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(group, "options"), 0);
    arg = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(verb, "options"), 0);
    buf_printf(&asked, "%s %s", jstr(group, "name") ? jstr(group, "name") : "",
               jstr(verb, "name") ? jstr(verb, "name") : "");
    s->asked = buf_take(&asked);
    s->group = !strcmp(s->asked, "agents add") || !strcmp(s->asked, "agents remove") || !strcmp(s->asked, "agents list")
                   ? TR_SLASH_AGENTS
               : !strcmp(s->asked, "roles add") || !strcmp(s->asked, "roles remove") || !strcmp(s->asked, "roles list")
                   ? TR_SLASH_ROLES
               : !strcmp(s->asked, "tests pr") || !strcmp(s->asked, "tests main") ? TR_SLASH_TESTS
                                                                                  : TR_SLASH_UNKNOWN;
    s->verb = jstr(verb, "name") && !strcmp(jstr(verb, "name"), "add")      ? TR_SLASH_ADD
              : jstr(verb, "name") && !strcmp(jstr(verb, "name"), "remove") ? TR_SLASH_REMOVE
              : jstr(verb, "name") && !strcmp(jstr(verb, "name"), "pr")     ? TR_SLASH_PR
              : jstr(verb, "name") && !strcmp(jstr(verb, "name"), "main")   ? TR_SLASH_MAIN
                                                                            : TR_SLASH_LIST;
    if (s->group == TR_SLASH_TESTS) { /* an integer's value is a number, not a snowflake's string */
        double v = cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(arg, "value")) ? jnum(arg, "value") : 0;
        s->pr = s->verb == TR_SLASH_PR && v >= 1 && v <= 1e9 && v == (double)(long)v ? (long)v : 0;
        if (s->verb == TR_SLASH_PR && !s->pr) s->group = TR_SLASH_UNKNOWN;
    } else
        s->target = id_of(arg, "value");
    if ((s->group == TR_SLASH_AGENTS || s->group == TR_SLASH_ROLES) && s->verb != TR_SLASH_LIST && !s->target)
        s->group = TR_SLASH_UNKNOWN;
    if (s->target) {
        char path[48];
        const cJSON* users = jpath(d, "data.resolved.users");
        snprintf(path, sizeof path, "%llu", (unsigned long long)s->target);
        s->bot = jbool(cJSON_GetObjectItemCaseSensitive(users, path), "bot");
    }
    cJSON_Delete(d);
    return 1;
}

void tr_slash_free(TrSlash* s) {
    free(s->token);
    free(s->asked);
    memset(s, 0, sizeof *s);
}

int tr_ready_guilds(const char* json, size_t len, u64* application, u64* guilds, int max) {
    cJSON* d = cJSON_ParseWithLength(json, len);
    const cJSON* each;
    int n = 0;
    *application = id_of(cJSON_GetObjectItemCaseSensitive(d, "application"), "id");
    cJSON_ArrayForEach(each, cJSON_GetObjectItemCaseSensitive(d, "guilds")) {
        u64 id = id_of(each, "id");
        if (id && n < max) guilds[n++] = id;
    }
    cJSON_Delete(d);
    return n;
}

/* ---- the answers ---- */

/* the interaction's message of text, shown to its user alone when alone is 1, pinging no one */
static cJSON* message(const char* text, int alone) {
    cJSON *o = cJSON_CreateObject(), *data = cJSON_AddObjectToObject(o, "data");
    cJSON_AddNumberToObject(o, "type", 4); /* CHANNEL_MESSAGE_WITH_SOURCE */
    jset(data, "content", text);
    if (alone) cJSON_AddNumberToObject(data, "flags", EPHEMERAL);
    cJSON_AddArrayToObject(cJSON_AddObjectToObject(data, "allowed_mentions"), "parse");
    return o;
}
static cJSON* said(char* text, int alone) {
    cJSON* o = message(text, alone);
    free(text);
    return o;
}
/* when as a day, YYYY-MM-DD, UTC */
static void day_of(double when, char out[16]) {
    time_t t = (time_t)when;
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 16, "%Y-%m-%d", &tm);
}
/* the users (role 0) or roles (role 1) of list, each "<@id> (by <@who>, day)", joined by ", " */
static void named(Buf* b, const StAgent* list, int n, int role) {
    int i;
    char day[16];
    for (i = 0; i < n; ++i) {
        day_of(list[i].added, day);
        buf_printf(b, "%s<@%s%llu> (by <@%llu>, %s)", i ? ", " : "", role ? "&" : "", (unsigned long long)list[i].user,
                   (unsigned long long)list[i].by, day);
    }
}
static int listed(const u64* ids, int n, u64 id) {
    int i;
    for (i = 0; i < n; ++i)
        if (ids[i] == id) return 1;
    return 0;
}
static cJSON* broken(void) {
    return message("Tracer's database could not be read or written, so nothing changed: tell an administrator, please.",
                   1);
}

static cJSON* agents_answer(Store* st, const TrSlash* s, int may, const StAgent* roles, int nroles, double when) {
    StAgent* agents;
    StAgent had;
    Buf b = {0};
    int n, done;
    if (s->verb == TR_SLASH_LIST) {
        if (st_agents(st, &agents, &n)) return broken();
        if (!n) return message("There are no agents: a bot's message is taken from none.", 1);
        buf_printf(&b, "The agents (%d): ", n);
        named(&b, agents, n, 0);
        free(agents);
        return said(buf_take(&b), 1);
    }
    if (!may) {
        if (!nroles)
            return message("Only the server's owner and Tracer's administrators (TRACER_ADMINS) add and remove agents "
                           "here, as no role does yet (`/tracer roles add`).",
                           1);
        buf_add(&b, "Only the server's owner, Tracer's administrators (TRACER_ADMINS) and members with one of these "
                    "roles add and remove agents here: ");
        named(&b, roles, nroles, 1);
        buf_add(&b, ". You have none of them.");
        return said(buf_take(&b), 1);
    }
    if (st_agent_get(st, s->target, &had) < 0) return broken();
    if (s->verb == TR_SLASH_ADD) {
        char day[16];
        if (had.user) {
            day_of(had.added, day);
            return said(rei_format("<@%llu> is an agent already, added by <@%llu> on %s: nothing changed.",
                                   (unsigned long long)s->target, (unsigned long long)had.by, day),
                        0);
        }
        if ((done = st_agent_add(st, s->target, when, s->user)) < 0) return broken();
        rei_log("agents: %s %llu made an agent by %llu in guild %llu", s->bot ? "bot" : "user",
                (unsigned long long)s->target, (unsigned long long)s->user, (unsigned long long)s->guild);
        return said(rei_format("<@%llu> is an agent now, added by <@%llu>: a log it sends is a run of the build its "
                               "words name first, `main` or `PR #N`.",
                               (unsigned long long)s->target, (unsigned long long)s->user),
                    0);
    }
    if (!had.user) {
        if (st_agents(st, &agents, &n)) return broken();
        buf_printf(&b, "<@%llu> is no agent, so nothing was removed. ", (unsigned long long)s->target);
        if (n) {
            buf_printf(&b, "The agents (%d): ", n);
            named(&b, agents, n, 0);
        } else
            buf_add(&b, "There are no agents.");
        free(agents);
        return said(buf_take(&b), 0);
    }
    if (st_agent_remove(st, s->target) < 0) return broken();
    rei_log("agents: %llu no agent now, removed by %llu in guild %llu", (unsigned long long)s->target,
            (unsigned long long)s->user, (unsigned long long)s->guild);
    return said(
        rei_format("<@%llu> is no agent now, removed by <@%llu>; the reports it sent stay runs of their builds.",
                   (unsigned long long)s->target, (unsigned long long)s->user),
        0);
}

static cJSON* roles_answer(Store* st, const TrSlash* s, int may, const StAgent* roles, int nroles, double when) {
    Buf b = {0};
    int i;
    const StAgent* had = NULL;
    if (s->verb == TR_SLASH_LIST) {
        if (!nroles)
            return message("No role: only the server's owner and Tracer's administrators (TRACER_ADMINS) add and "
                           "remove agents here.",
                           1);
        buf_printf(&b,
                   "The roles whose members add and remove agents here (%d), beside the server's owner and "
                   "Tracer's administrators (TRACER_ADMINS): ",
                   nroles);
        named(&b, roles, nroles, 1);
        return said(buf_take(&b), 1);
    }
    if (!may)
        return message("Only the server's owner and Tracer's administrators (TRACER_ADMINS) choose the roles that add "
                       "and remove agents.",
                       1);
    for (i = 0; i < nroles; ++i)
        if (roles[i].user == s->target) had = &roles[i];
    if (s->verb == TR_SLASH_ADD) {
        char day[16];
        if (had) {
            day_of(had->added, day);
            return said(rei_format("Members with <@&%llu> add and remove agents already, as <@%llu> set on %s: "
                                   "nothing changed.",
                                   (unsigned long long)s->target, (unsigned long long)had->by, day),
                        0);
        }
        if (st_role_add(st, s->guild, s->target, when, s->user) < 0) return broken();
        rei_log("agents: role %llu of guild %llu adds and removes agents, as %llu set", (unsigned long long)s->target,
                (unsigned long long)s->guild, (unsigned long long)s->user);
        return said(rei_format("Members with <@&%llu> add and remove agents now, as <@%llu> set.",
                               (unsigned long long)s->target, (unsigned long long)s->user),
                    0);
    }
    if (!had) {
        buf_printf(&b, "<@&%llu> is not a role that adds and removes agents, so nothing was removed. ",
                   (unsigned long long)s->target);
        if (nroles) {
            buf_printf(&b, "Those roles (%d): ", nroles);
            named(&b, roles, nroles, 1);
        } else
            buf_add(&b, "No role is one: the server's owner and Tracer's administrators (TRACER_ADMINS) alone are.");
        return said(buf_take(&b), 0);
    }
    if (st_role_remove(st, s->guild, s->target) < 0) return broken();
    rei_log("agents: role %llu of guild %llu adds and removes agents no more, as %llu set",
            (unsigned long long)s->target, (unsigned long long)s->guild, (unsigned long long)s->user);
    return said(rei_format("Members with <@&%llu> add and remove agents no more, as <@%llu> set.",
                           (unsigned long long)s->target, (unsigned long long)s->user),
                0);
}

cJSON* tr_slash_answer(Store* st, const TrSlash* s, int owner, const u64* admins, int nadmins, double when) {
    StAgent* roles;
    int nroles, i, may;
    cJSON* e;
    if (s->group == TR_SLASH_UNKNOWN)
        return said(rei_format("Tracer has no `/tracer %s`: it has `/tracer agents add`, `remove` and `list`, "
                               "`/tracer roles add`, `remove` and `list`, and `/tracer tests pr <number>` and "
                               "`/tracer tests main`.",
                               s->asked ? s->asked : ""),
                    1);
    if (!s->guild) return message("Tracer's commands answer in a server, not in a direct message.", 1);
    if (s->group == TR_SLASH_TESTS) { /* DEFERRED_CHANNEL_MESSAGE_WITH_SOURCE: GitHub may take longer than 3 s */
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "type", 5);
        cJSON_AddNumberToObject(cJSON_AddObjectToObject(o, "data"), "flags", EPHEMERAL);
        return o;
    }
    if (st_roles(st, s->guild, &roles, &nroles)) return broken();
    may = owner || listed(admins, nadmins, s->user);
    if (s->group == TR_SLASH_AGENTS)
        for (i = 0; i < nroles && !may; ++i) may = listed(s->roles, s->nroles, roles[i].user);
    e = s->group == TR_SLASH_AGENTS ? agents_answer(st, s, may, roles, nroles, when)
                                    : roles_answer(st, s, may, roles, nroles, when);
    free(roles);
    return e;
}
