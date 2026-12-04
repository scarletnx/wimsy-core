/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include "tests.h"
#include "runs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* a subject (a game, Amberlith) that ran on a machine: the reports are the newest first, so its first is its newest */
typedef struct {
    char* machine;          /* owned: the machine as its log names it */
    const StReport* newest; /* its newest run there */
    int runs;               /* its runs there */
    int rounds;             /* those of the newest one's build */
} Seen;

/* the head the runs are set against: a pull request's, or main's */
typedef struct {
    char sha[41]; /* "" when GitHub did not say */
    char* title;  /* owned: the pull request's, NULL for main */
    char* state;  /* owned: "open", "closed" or "merged"; NULL for main */
    char* date;   /* owned: its commit's day as GitHub gives it (2026-12-03T22:07:16Z), NULL when not said */
    int status;   /* GitHub's answer: its HTTP status, 0 for none */
} Head;

static int same(const char* a, const char* b) { return a == b || (a && b && !strcmp(a, b)); }

/* the machine a report's log names: "'Some Linux' (Linux 6.1.0), Some CPU 9000, Some GPU 3000 (driver 1.2)"; owned */
static char* machine_of(const StReport* r) {
    Buf b = {0};
    if (r->system) buf_add(&b, r->system);
    if (r->gpu) buf_printf(&b, "%s%s", b.len ? ", " : "", r->gpu);
    if (r->driver) buf_printf(&b, " (%s)", r->driver);
    if (!b.len) buf_add(&b, "a machine its log does not name");
    return buf_take(&b);
}

/* how long ago: "5 min", "3 h", "2 days" */
static char* ago(double seconds) {
    long s = seconds < 0 ? 0 : (long)seconds;
    if (s < 3600) return rei_format("%ld min", s / 60);
    if (s < 2 * 86400) return rei_format("%ld h", s / 3600);
    return rei_format("%ld days", s / 86400);
}

/* a commit as a log gives it, a short hash of 7 to 40 hex digits (no "-dirty") */
static int hash(const char* c) {
    size_t n = c ? strspn(c, "0123456789abcdef") : 0;
    return n >= 7 && n <= 40 && !c[n];
}

/* a day of GitHub's (2026-12-03T22:07:16Z) as days since 1970: 0, or -1 for none */
static int day_of(const char* when, long* day) {
    int y, m, d;
    long a, yy, mm;
    if (!when || sscanf(when, "%4d-%2d-%2d", &y, &m, &d) != 3) return -1;
    a = (14 - m) / 12; /* the days from the civil date, as the proleptic Gregorian calendar counts them */
    yy = y + 4800 - a;
    mm = m + 12 * a - 3;
    *day = d + (153 * mm + 2) / 5 + 365 * yy + yy / 4 - yy / 100 + yy / 400 - 32045 - 2440588;
    return 0;
}

static void head_free(Head* h) {
    free(h->title);
    free(h->state);
    free(h->date);
    memset(h, 0, sizeof *h);
}

/* the pull request's head (pr) or main's (pr 0) asked of GitHub into *h; h->sha "" when it did not say */
static void head_of(Rg* g, const char* repo, long pr, Head* h) {
    char* path = pr ? rei_format("repos/%s/pulls/%ld", repo, pr) : rei_format("repos/%s/commits/main", repo);
    cJSON* got = g ? rg_get(g, path, &h->status) : NULL;
    const char* sha = pr ? jstr(jpath(got, "head"), "sha") : jstr(got, "sha");
    if (sha && strlen(sha) == 40 && hash(sha)) {
        memcpy(h->sha, sha, 41);
        if (pr) {
            h->title = jstr(got, "title") ? rei_strdup(jstr(got, "title")) : NULL;
            h->state = rei_strdup(jstr(got, "merged_at") ? "merged" : jstr(got, "state") ? jstr(got, "state") : "open");
        } else if (jstr(jpath(got, "commit.committer"), "date"))
            h->date = rei_strdup(jstr(jpath(got, "commit.committer"), "date"));
    }
    cJSON_Delete(got);
    free(path);
}

/* commit, a run's build, against the head: "the head", "3 commits behind the head"...; owned. days says main's
   distance in days too */
static char* against(Rg* g, const char* repo, const char* commit, const Head* h, int days) {
    char *path, *said;
    cJSON* got;
    const char* status;
    int code = 0;
    long ahead, behind, commit_day, head_day;
    if (!commit) return rei_strdup("no build named in its log");
    if (strstr(commit, "-dirty")) return rei_format("`%.48s`, with local changes: not set against the head", commit);
    if (!hash(commit)) return rei_format("`%.40s`, no commit's hash: not set against the head", commit);
    if (!h->sha[0]) return rei_format("`%.7s`", commit);
    if (!strncmp(h->sha, commit, strlen(commit))) return rei_format("`%.7s`, the head", commit);
    path = rei_format("repos/%s/compare/%s...%s", repo, commit, h->sha);
    got = rg_get(g, path, &code);
    free(path);
    status = jstr(got, "status");
    ahead = (long)jnum(got, "ahead_by");
    behind = (long)jnum(got, "behind_by");
    if (!got || !status) {
        cJSON_Delete(got);
        return code == 404 ? rei_format("`%.7s`, a commit %s does not have", commit, repo)
               : code      ? rei_format("`%.7s`, not set against the head: GitHub answered %d", commit, code)
                           : rei_format("`%.7s`, not set against the head: GitHub did not answer", commit);
    }
    if (!strcmp(status, "identical"))
        said = rei_format("`%.7s`, the head", commit);
    else if (!strcmp(status, "behind"))
        said = rei_format("`%.7s`, %ld commit%s past the head", commit, behind, behind == 1 ? "" : "s");
    else if (days && !day_of(jstr(jpath(got, "base_commit.commit.committer"), "date"), &commit_day) &&
             !day_of(h->date, &head_day))
        said = rei_format("`%.7s`, %ld commit%s and %ld day%s behind the head%s", commit, ahead, ahead == 1 ? "" : "s",
                          head_day - commit_day, head_day - commit_day == 1 ? "" : "s",
                          !strcmp(status, "diverged") ? ", off its line" : "");
    else
        said = rei_format("`%.7s`, %ld commit%s behind the head%s", commit, ahead, ahead == 1 ? "" : "s",
                          !strcmp(status, "diverged") ? ", off its line" : "");
    cJSON_Delete(got);
    return said;
}

/* a subject's line: its runs, its newest report and its build against the head */
static void said_run(Buf* text, Rg* g, const char* repo, const Seen* s, const Head* head, long pr, const char* site,
                     double now) {
    char *when = ago(now - s->newest->when), *build = against(g, repo, s->newest->commit, head, !pr);
    buf_printf(text, "\n- %s: %d run%s, %d of its newest build; the newest [#%ld](%s/r/%ld/) %s ago, build %s",
               s->newest->title, s->runs, s->runs == 1 ? "" : "s", s->rounds, s->newest->id, site, s->newest->id, when,
               build);
    free(when);
    free(build);
}

cJSON* tr_tests_answer(Store* st, Rg* g, const char* repo, long pr, const char* site, double now) {
    StReport* runs = NULL;
    Seen* seen = NULL;
    int n = 0, nseen = 0, i, j, listed = 0;
    Head head = {{0}, NULL, NULL, NULL, 0};
    Buf text = {0};
    cJSON *answer = cJSON_CreateObject(), *embed;
    char* done = NULL;
    char *title = pr ? rei_format("Pull request #%ld: its runs", pr) : rei_strdup("main: its newest runs"),
         *url = pr ? rei_format(TR_RECOMPREADY "/pr/" TR_RUNS_PROJECT "/%ld", pr) : rei_strdup(TR_RECOMPREADY "/pr");
    if (st_runs(st, pr, TR_TESTS_RUNS, &runs, &n)) {
        buf_add(&text, "The runs could not be read from Tracer's database (said in its log).");
        n = 0;
    }
    for (i = 0; i < n; ++i) { /* each machine's subjects, the newest run first */
        char* m = machine_of(&runs[i]);
        for (j = 0; j < nseen && !(same(seen[j].machine, m) && same(seen[j].newest->key, runs[i].key)); ++j) {}
        if (j == nseen) {
            seen = realloc(seen, (size_t)(nseen + 1) * sizeof *seen);
            seen[nseen].machine = m;
            seen[nseen].newest = &runs[i];
            seen[nseen].runs = seen[nseen].rounds = 0;
            m = NULL;
            ++nseen;
        }
        ++seen[j].runs;
        if (same(runs[i].commit, seen[j].newest->commit)) ++seen[j].rounds;
        free(m);
    }
    if (n) head_of(g, repo, pr, &head);
    if (!n)
        buf_printf(&text, "%sNo agent has sent a run of %s yet: an agent's log whose message says `%s` is one.",
                   text.len ? "\n" : "", pr ? "this pull request" : "main", pr ? "PR #<number>" : "main");
    else if (head.sha[0] && pr)
        buf_printf(&text,
                   "Its head is `%.7s`%s%s%s (%s). Each machine, each subject's newest run against it:", head.sha,
                   head.title ? ", \"" : "", head.title ? head.title : "", head.title ? "\"" : "", head.state);
    else if (head.sha[0])
        buf_printf(&text, "main's head is `%.7s`. Each machine, each subject's newest run against it:", head.sha);
    else {
        char why[32];
        snprintf(why, sizeof why, "it answered %d", head.status);
        buf_printf(&text, "GitHub did not say %s's head (%s): the runs are not set against it.",
                   pr ? "the pull request" : "main", head.status ? why : "no answer");
    }
    done = calloc((size_t)nseen + 1, 1);
    for (i = 0; i < nseen && listed < TR_TESTS_LINES; ++i) { /* a machine's subjects together, as it first came */
        if (done[i]) continue;
        buf_printf(&text, "\n**%s**", seen[i].machine);
        for (j = i; j < nseen && listed < TR_TESTS_LINES; ++j)
            if (!done[j] && same(seen[j].machine, seen[i].machine)) {
                done[j] = 1;
                said_run(&text, g, repo, &seen[j], &head, pr, site, now);
                ++listed;
            }
    }
    if (listed < nseen) buf_printf(&text, "\n%d more not listed.", nseen - listed);
    embed = cJSON_CreateObject();
    jset(embed, "title", title);
    jset(embed, "url", url);
    if (text.len > TR_TESTS_SAID) { /* Discord takes 4096 characters: the lines past it go, counted */
        size_t at = TR_TESTS_SAID - 80, kept;
        long lines = 0;
        const char* c;
        while (at && text.text[at] != '\n') --at;
        for (c = text.text + at; *c; ++c) lines += *c == '\n';
        kept = at;
        text.text[kept] = 0;
        text.len = kept;
        buf_printf(&text, "\n%ld more line%s cut: a message holds %d bytes here.", lines, lines == 1 ? "" : "s",
                   TR_TESTS_SAID);
    }
    jset(embed, "description", text.text);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(answer, "embeds"), embed);
    cJSON_AddArrayToObject(cJSON_AddObjectToObject(answer, "allowed_mentions"), "parse");
    for (i = 0; i < nseen; ++i) free(seen[i].machine);
    free(seen);
    free(done);
    st_reports_free(runs, n);
    head_free(&head);
    buf_free(&text);
    free(title);
    free(url);
    return answer;
}
