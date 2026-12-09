/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* AccordWimsy's gate test: a fake GitHub (its answers by URL) and a fake Forgejo (a little of its API, with the state
   a real one keeps: repositories, the issues' numbers, labels, comments, pull requests and what it refuses of them),
   git for real on bare repositories in a temporary folder. No network. */
#include "aw.h"
#include "config.h"
#include "git.h"
#include "sync.h"
#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(x)) {                                                                                                    \
            ++failures;                                                                                                \
            fprintf(stderr, "test_aw.c:%d: %s\n", __LINE__, #x);                                                      \
        }                                                                                                              \
    } while (0)

static char root[256];
#define GH_API "https://gh.test"
#define FJ     "file://%s/fj"

/* ---- the fake GitHub: an answer by path, the paging taken off (page 2 on, nothing) ---- */
static struct {
    char* path;
    char* body;
} gh[128];
static int ngh;
static char* gh_asked[512];
static int ngh_asked;
static void github(const char* path, const char* body) {
    int i;
    for (i = 0; i < ngh && strcmp(gh[i].path, path); ++i) continue;
    if (i == ngh) gh[ngh++].path = aw_strdup(path);
    else free(gh[i].body);
    gh[i].body = aw_strdup(body);
}
/* what the fake GitHub answers at path, or NULL */
static const char* github_body(const char* path) {
    int i;
    for (i = 0; i < ngh; ++i)
        if (!strcmp(gh[i].path, path)) return gh[i].body;
    return NULL;
}
static int github_asked(const char* part) {
    int i, n = 0;
    for (i = 0; i < ngh_asked; ++i) n += strstr(gh_asked[i], part) != NULL;
    return n;
}

/* a git command's status, what it prints dropped */
static int quiet(const char* fmt, ...) {
    char command[2048];
    va_list a;
    int n;
    va_start(a, fmt);
    n = vsnprintf(command, sizeof command, fmt, a);
    va_end(a);
    snprintf(command + n, sizeof command - (size_t)n, " >/dev/null 2>&1");
    return system(command);
}
/* the commit side's ("gh" or "fj") repository name has at ref, or "" */
static char* rev(const char* side, const char* name, const char* ref) {
    char *command = aw_format("git --git-dir=%s/%s/org/%s.git rev-parse --verify --quiet %s 2>/dev/null", root, side,
                              name, ref),
         line[64] = "";
    FILE* p = popen(command, "r");
    if (p) {
        if (!fgets(line, sizeof line, p)) line[0] = 0;
        pclose(p);
    }
    line[strcspn(line, "\n")] = 0;
    free(command);
    return aw_strdup(line);
}

static char* slurp(const char* path);

/* ---- the fake Forgejo ---- */
typedef struct {
    int number;
    char *title, *body, *state;
    int labels[8], nlabels;
    int pull, merged; /* a pull request: from head into base; merged by merge */
    char head[64], base[64], merge[48];
    int gone, author_id; /* gone: a number a migration had not; author: GitHub's, a migration's */
    char author[32];
} Issue;
typedef struct {
    int id, issue, author_id; /* author: GitHub's, a migration's */
    char* body;
    char author[32], created[40];
} Comment;
typedef struct {
    int id;
    char name[64];
    char* data; /* its bytes, text in these tests */
} File;
typedef struct {
    int id, prerelease;
    char tag[32], name[64];
    char* body;
    File files[8];
    int nfiles;
} Release;
typedef struct {
    char name[64], branch[64], description[128];
    int private_, releases, pulls, manual; /* manual: a pull request can be marked merged by a commit */
    Release rels[8];
    int nrels;
    int migrated, archived; /* migrated: made by a migration, its original_url GitHub's */
    Issue issues[32];
    int nissues;
    struct {
        int id;
        char name[64], color[16], description[64];
    } labels[8];
    int nlabels;
    Comment comments[32];
    int ncomments;
} Repo;
static Repo repos[8];
/* a label's colour as a Forgejo keeps and answers it: the hex digits in lower case, with no '#' */
static void forgejo_color(char* to, const char* color) {
    int i = 0;
    if (color && *color == '#') ++color;
    for (; color && color[i] && i < 15; ++i) to[i] = (char)tolower((unsigned char)color[i]);
    to[i] = 0;
}
static int nrepos, next_id = 1000, writes[4], skew; /* POST PATCH PUT DELETE; skew: a number the Forgejo gets wrong */
static int merge_fails; /* the next merges failing, as a Forgejo that answers 500 */
static Repo* repo_of(const char* name) {
    int i;
    for (i = 0; i < nrepos; ++i)
        if (!strcmp(repos[i].name, name)) return &repos[i];
    return NULL;
}
static Issue* issue_of(Repo* r, int number) {
    return number >= 1 && number <= r->nissues && !r->issues[number - 1].gone ? &r->issues[number - 1] : NULL;
}
static int has_branch(const Repo* r, const char* branch) {
    return !quiet("git --git-dir=%s/fj/org/%s.git rev-parse --verify --quiet refs/heads/%s", root, r->name, branch);
}
/* the next number, an issue or a pull request: open, whatever it was asked to be */
static Issue* new_issue(Repo* r, const cJSON* in) {
    Issue* is = &r->issues[r->nissues++];
    const cJSON* l;
    memset(is, 0, sizeof *is);
    is->number = r->nissues + skew;
    is->title = aw_strdup(jstr(in, "title"));
    is->body = aw_strdup(jstr(in, "body"));
    is->state = aw_strdup("open"); /* as a Forgejo may take "closed" no further: the program closes it after */
    for (l = cJSON_GetObjectItemCaseSensitive(in, "labels") ? cJSON_GetObjectItemCaseSensitive(in, "labels")->child : NULL;
         l && is->nlabels < 8; l = l->next)
        is->labels[is->nlabels++] = (int)l->valuedouble;
    return is;
}
/* a release as the Forgejo answers it, its files with it */
static char* release_json(const Release* rel) {
    cJSON *o = cJSON_CreateObject(), *files = cJSON_CreateArray();
    char* text;
    int i;
    cJSON_AddNumberToObject(o, "id", rel->id);
    cJSON_AddStringToObject(o, "tag_name", rel->tag);
    cJSON_AddStringToObject(o, "name", rel->name);
    cJSON_AddStringToObject(o, "body", rel->body ? rel->body : "");
    cJSON_AddBoolToObject(o, "draft", 0);
    cJSON_AddBoolToObject(o, "prerelease", rel->prerelease);
    for (i = 0; i < rel->nfiles; ++i) {
        cJSON* f = cJSON_CreateObject();
        cJSON_AddNumberToObject(f, "id", rel->files[i].id);
        cJSON_AddStringToObject(f, "name", rel->files[i].name);
        cJSON_AddNumberToObject(f, "size", (double)strlen(rel->files[i].data));
        cJSON_AddItemToArray(files, f);
    }
    cJSON_AddItemToObject(o, "assets", files);
    text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return text;
}
static Release* release_of(Repo* r, int id) {
    int i;
    for (i = 0; i < r->nrels; ++i)
        if (r->rels[i].id == id) return &r->rels[i];
    return NULL;
}
static Release* release_tagged(Repo* r, const char* tag) {
    int i;
    for (i = 0; r && i < r->nrels; ++i)
        if (!strcmp(r->rels[i].tag, tag)) return &r->rels[i];
    return NULL;
}
static File* file_named(Release* rel, const char* name) {
    int i;
    for (i = 0; rel && i < rel->nfiles; ++i)
        if (!strcmp(rel->files[i].name, name)) return &rel->files[i];
    return NULL;
}
static void set(char** field, const cJSON* o, const char* key) {
    if (!jstr(o, key)) return;
    free(*field);
    *field = aw_strdup(jstr(o, key));
}
/* GitHub's time as the Forgejo writes it, three hours west (2026-10-01T11:00:00Z: 2026-10-01T08:00:00-03:00) */
static void west(const char* stamp, char out[40]) {
    time_t at = (time_t)(aw_epoch(stamp) - 3 * 3600);
    struct tm tm;
    gmtime_r(&at, &tm);
    strftime(out, 40, "%Y-%m-%dT%H:%M:%S-03:00", &tm);
}
/* POST repos/migrate: the repository made from the fake GitHub's, as a Forgejo's migration makes it. Its git cloned,
   every pull request's head as refs/pull/<n>/head; each number GitHub has with its title, text, state and GitHub
   author, one it has not as a gap; a pull request into its base from its own branch, or, a fork's open one, from the
   branch <owner>/<ref> the fork's head is fetched into; merged as GitHub's; each comment with its GitHub author and
   time. Refused (422) when asked for anything but issues, pull requests, labels and milestones from GitHub, once */
static void migrate(const cJSON* in, AwAnswer* out) {
    const char *name = jstr(in, "repo_name"), *from = jstr(in, "clone_addr");
    char *path, *fj;
    cJSON *list, *pull;
    const cJSON* i;
    Repo* r;
    int top = 0, n;
    out->status = 422;
    if (!name || !from || !jstr(in, "service") || strcmp(jstr(in, "service"), "github") || !jstr(in, "auth_token") ||
        strcmp(jstr(in, "auth_token"), "gh-token") || !jstr(in, "repo_owner") ||
        strcmp(jstr(in, "repo_owner"), "org") ||
        jbool(in, "mirror") || jbool(in, "releases") || jbool(in, "wiki") || !jbool(in, "issues") ||
        !jbool(in, "pull_requests") || !jbool(in, "labels") || !jbool(in, "milestones"))
        return;
    out->status = 409;
    if (repo_of(name)) return;
    r = &repos[nrepos++];
    memset(r, 0, sizeof *r);
    snprintf(r->name, sizeof r->name, "%s", name);
    r->migrated = r->pulls = r->releases = 1;
    fj = aw_format("%s/fj/org/%s.git", root, name);
    if (quiet("git clone --bare --quiet %s %s && "
              "git --git-dir=%s fetch --quiet %s '+refs/pull/*/head:refs/pull/*/head'",
              from, fj, fj, from))
        fprintf(stderr, "test_aw: the migration's clone of %s failed\n", from);
    path = aw_format("repos/org/%s/issues?state=all&sort=updated&direction=asc", name);
    list = cJSON_Parse(github_body(path) ? github_body(path) : "[]");
    free(path);
    for (i = list->child; i; i = i->next)
        if ((int)jnum(i, "number") > top) top = (int)jnum(i, "number");
    for (n = 1; n <= top; ++n) {
        Issue* is = &r->issues[r->nissues++];
        const cJSON *e, *who;
        memset(is, 0, sizeof *is);
        is->number = n;
        for (e = list->child; e && (int)jnum(e, "number") != n; e = e->next) continue;
        if (!e) {
            is->gone = 1;
            is->title = aw_strdup("");
            is->body = aw_strdup("");
            is->state = aw_strdup("closed");
            continue;
        }
        who = cJSON_GetObjectItemCaseSensitive(e, "user");
        is->title = aw_strdup(jstr(e, "title"));
        is->body = aw_strdup(jstr(e, "body"));
        is->state = aw_strdup(jstr(e, "state"));
        snprintf(is->author, sizeof is->author, "%s", jstr(who, "login") ? jstr(who, "login") : "");
        is->author_id = (int)jnum(who, "id");
        if (!cJSON_GetObjectItemCaseSensitive(e, "pull_request")) continue;
        path = aw_format("repos/org/%s/pulls/%d", name, n);
        pull = cJSON_Parse(github_body(path) ? github_body(path) : "{}");
        free(path);
        {
            const cJSON *head = cJSON_GetObjectItemCaseSensitive(pull, "head"),
                        *base = cJSON_GetObjectItemCaseSensitive(pull, "base");
            const char *owner = jstr(cJSON_GetObjectItemCaseSensitive(head, "repo"), "full_name"),
                       *ref = jstr(head, "ref");
            char* mine = aw_format("org/%s", name);
            is->pull = 1;
            snprintf(is->base, sizeof is->base, "%s", jstr(base, "ref") ? jstr(base, "ref") : "");
            if (owner && strcmp(owner, mine) && !strcmp(is->state, "open")) {
                snprintf(is->head, sizeof is->head, "%.*s/%s", (int)strcspn(owner, "/"), owner, ref);
                quiet("git --git-dir=%s update-ref refs/heads/%s refs/pull/%d/head", fj, is->head, n);
            } else
                snprintf(is->head, sizeof is->head, "%s", ref ? ref : "");
            if (jstr(cJSON_GetObjectItemCaseSensitive(e, "pull_request"), "merged_at")) {
                is->merged = 1;
                snprintf(is->merge, sizeof is->merge, "%s", jstr(pull, "merge_commit_sha"));
            }
            free(mine);
        }
        cJSON_Delete(pull);
    }
    cJSON_Delete(list);
    path = aw_format("repos/org/%s/issues/comments?sort=updated&direction=asc", name);
    list = cJSON_Parse(github_body(path) ? github_body(path) : "[]");
    free(path);
    for (;;) { /* the oldest made left, as GitHub's downloader reads them: not the list's order, by when edited */
        const cJSON* oldest = NULL;
        Comment* c;
        const cJSON* who;
        const char* slash;
        for (i = list->child; i; i = i->next)
            if (!jbool(i, "taken") && (!oldest || strcmp(jstr(i, "created_at"), jstr(oldest, "created_at")) < 0))
                oldest = i;
        if (!(i = oldest)) break;
        cJSON_AddBoolToObject((cJSON*)i, "taken", 1);
        c = &r->comments[r->ncomments++];
        who = cJSON_GetObjectItemCaseSensitive(i, "user");
        slash = strrchr(jstr(i, "issue_url"), '/');
        memset(c, 0, sizeof *c);
        c->id = next_id++;
        c->issue = slash ? atoi(slash + 1) : 0;
        c->body = aw_strdup(jstr(i, "body"));
        snprintf(c->author, sizeof c->author, "%s", jstr(who, "login") ? jstr(who, "login") : "");
        c->author_id = (int)jnum(who, "id");
        west(jstr(i, "created_at"), c->created);
    }
    cJSON_Delete(list);
    free(fj);
    out->status = 201;
    out->body = aw_strdup("{}");
}
static void forgejo(const char* method, const char* path, const cJSON* in, AwAnswer* out) {
    char name[64] = "", rest[256] = "";
    int number = 0, id = 0;
    Repo* r;
    out->status = 404;
    if (!strcmp(method, "POST")) writes[0]++;
    if (!strcmp(method, "PATCH")) writes[1]++;
    if (!strcmp(method, "PUT")) writes[2]++;
    if (!strcmp(method, "DELETE")) writes[3]++;
    if (!strcmp(method, "POST") && !strcmp(path, "orgs/org/repos")) { /* a repository made */
        r = &repos[nrepos++];
        memset(r, 0, sizeof *r);
        snprintf(r->name, sizeof r->name, "%s", jstr(in, "name"));
        r->private_ = jbool(in, "private");
        r->releases = 1;
        {
            char* make = aw_format("git init --bare --quiet %s/fj/org/%s.git", root, r->name);
            if (system(make)) fprintf(stderr, "test_aw: %s failed\n", make);
            free(make);
        }
        out->status = 201;
        out->body = aw_strdup("{}");
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "repos/migrate")) {
        migrate(in, out);
        return;
    }
    if (sscanf(path, "repos/org/%63[^/?]%255s", name, rest) < 1 || !(r = repo_of(name))) return;
    if (!rest[0]) {
        if (!strcmp(method, "GET")) {
            out->status = 200;
            out->body = aw_format("{\"original_url\":\"%s\"}", r->migrated ? "https://github.com/org/x" : "");
        } else if (!strcmp(method, "PATCH") && jstr(in, "name")) { /* renamed, its git with it */
            char *was = aw_format("%s/fj/org/%s.git", root, r->name),
                 *now = aw_format("%s/fj/org/%s.git", root, jstr(in, "name"));
            if (rename(was, now)) fprintf(stderr, "test_aw: %s cannot be renamed\n", was);
            snprintf(r->name, sizeof r->name, "%s", jstr(in, "name"));
            r->archived = jbool(in, "archived");
            r->private_ = jbool(in, "private");
            free(was);
            free(now);
            out->status = 200;
            out->body = aw_strdup("{}");
        } else if (!strcmp(method, "PATCH")) {
            r->releases = jbool(in, "has_releases");
            r->private_ = jbool(in, "private");
            r->pulls = jbool(in, "has_pull_requests");
            r->manual = jbool(in, "allow_manual_merge");
            if (jstr(in, "default_branch")) snprintf(r->branch, sizeof r->branch, "%s", jstr(in, "default_branch"));
            snprintf(r->description, sizeof r->description, "%s", jstr(in, "description") ? jstr(in, "description") : "");
            out->status = 200;
            out->body = aw_strdup("{}");
        }
        return;
    }
    if (!strncmp(rest, "/releases", 9)) { /* releases: made only on a tag the repository has, one a tag */
        int rid = 0, fid = 0, i;
        Release* rel;
        if (sscanf(rest, "/releases/%d/assets/%d", &rid, &fid) == 2) {
            if (!(rel = release_of(r, rid)) || strcmp(method, "DELETE")) return;
            for (i = 0; i < rel->nfiles && rel->files[i].id != fid; ++i) continue;
            if (i == rel->nfiles) return;
            free(rel->files[i].data);
            memmove(&rel->files[i], &rel->files[i + 1], (size_t)(rel->nfiles - i - 1) * sizeof *rel->files);
            rel->nfiles--;
            out->status = 204;
        } else if (sscanf(rest, "/releases/%d", &rid) == 1) {
            if (!(rel = release_of(r, rid))) return;
            if (!strcmp(method, "PATCH")) {
                if (jstr(in, "name")) snprintf(rel->name, sizeof rel->name, "%s", jstr(in, "name"));
                set(&rel->body, in, "body");
                rel->prerelease = jbool(in, "prerelease");
                out->status = 200;
                out->body = release_json(rel);
            } else if (!strcmp(method, "DELETE")) {
                for (i = 0; i < rel->nfiles; ++i) free(rel->files[i].data);
                free(rel->body);
                i = (int)(rel - r->rels);
                memmove(&r->rels[i], &r->rels[i + 1], (size_t)(r->nrels - i - 1) * sizeof *r->rels);
                r->nrels--;
                out->status = 204;
            }
        } else if (!strcmp(method, "GET")) {
            Buf b = {0};
            buf_add(&b, "[");
            for (i = 0; strstr(rest, "page=1") && i < r->nrels; ++i) {
                char* one = release_json(&r->rels[i]);
                buf_printf(&b, "%s%s", i ? "," : "", one);
                free(one);
            }
            buf_add(&b, "]");
            out->status = 200;
            out->body = buf_take(&b);
        } else if (!strcmp(method, "POST")) {
            const char* tag = jstr(in, "tag_name");
            out->status = 422; /* a Forgejo would make the tag; here it is a fault of the program's */
            if (!tag || quiet("git --git-dir=%s/fj/org/%s.git rev-parse --verify --quiet refs/tags/%s", root, r->name,
                              tag))
                return;
            out->status = 409;
            if (release_tagged(r, tag)) return;
            rel = &r->rels[r->nrels++];
            memset(rel, 0, sizeof *rel);
            rel->id = next_id++;
            snprintf(rel->tag, sizeof rel->tag, "%s", tag);
            snprintf(rel->name, sizeof rel->name, "%s", jstr(in, "name") ? jstr(in, "name") : "");
            rel->body = aw_strdup(jstr(in, "body"));
            rel->prerelease = jbool(in, "prerelease");
            out->status = 201;
            out->body = release_json(rel);
        }
        return;
    }
    if (!strncmp(rest, "/labels", 7)) {
        int at = !strncmp(rest, "/labels/", 8) ? atoi(rest + 8) : 0;
        if (at && !strcmp(method, "PATCH")) {
            int i;
            for (i = 0; i < r->nlabels && r->labels[i].id != at; ++i) continue;
            if (i == r->nlabels) {
                out->status = 404;
                return;
            }
            snprintf(r->labels[i].name, 64, "%s", jstr(in, "name"));
            forgejo_color(r->labels[i].color, jstr(in, "color"));
            snprintf(r->labels[i].description, 64, "%s", jstr(in, "description"));
            out->status = 200;
            out->body = aw_format("{\"id\":%d}", at);
        } else if (!strcmp(method, "GET")) {
            Buf b = {0};
            int i;
            buf_add(&b, "[");
            for (i = 0; strstr(rest, "page=1") && i < r->nlabels; ++i)
                buf_printf(&b, "%s{\"id\":%d,\"name\":\"%s\",\"color\":\"%s\",\"description\":\"%s\"}", i ? "," : "",
                           r->labels[i].id, r->labels[i].name, r->labels[i].color, r->labels[i].description);
            buf_add(&b, "]");
            out->status = 200;
            out->body = buf_take(&b);
        } else if (!strcmp(method, "POST")) {
            int i = r->nlabels++;
            r->labels[i].id = next_id++;
            snprintf(r->labels[i].name, 64, "%s", jstr(in, "name"));
            forgejo_color(r->labels[i].color, jstr(in, "color"));
            snprintf(r->labels[i].description, 64, "%s", jstr(in, "description"));
            out->status = 201;
            out->body = aw_format("{\"id\":%d}", r->labels[i].id);
        }
        return;
    }
    if (!strcmp(rest, "/issues") && !strcmp(method, "POST")) {
        Issue* is = new_issue(r, in);
        out->status = 201;
        out->body = aw_format("{\"number\":%d,\"state\":\"open\"}", is->number);
        return;
    }
    if (!strncmp(rest, "/pulls?", 7) && !strcmp(method, "GET")) { /* the open pull requests, or all; all on page 1 */
        Buf b = {0};
        int i, n = 0, all = strstr(rest, "state=all") != NULL;
        buf_add(&b, "[");
        for (i = 0; strstr(rest, "page=1") && i < r->nissues; ++i)
            if (r->issues[i].pull && !r->issues[i].gone && (all || !strcmp(r->issues[i].state, "open")))
                buf_printf(&b, "%s{\"number\":%d,\"state\":\"%s\",\"merged\":%s,\"head\":{\"ref\":\"%s\"}}",
                           n++ ? "," : "", r->issues[i].number, r->issues[i].state,
                           r->issues[i].merged ? "true" : "false", r->issues[i].head);
        buf_add(&b, "]");
        out->status = 200;
        out->body = buf_take(&b);
        return;
    }
    if (!strncmp(rest, "/issues?", 8) && !strcmp(method, "GET")) { /* issues and pull requests, all on page 1 */
        Buf b = {0};
        int i, n = 0;
        buf_add(&b, "[");
        for (i = 0; strstr(rest, "page=1") && i < r->nissues; ++i)
            if (!r->issues[i].gone)
                buf_printf(&b, "%s{\"number\":%d,\"original_author\":\"%s\",\"original_author_id\":%d,"
                               "\"pull_request\":%s}",
                           n++ ? "," : "", r->issues[i].number, r->issues[i].author, r->issues[i].author_id,
                           !r->issues[i].pull    ? "null"
                           : r->issues[i].merged ? "{\"merged\":true}"
                                                 : "{\"merged\":false}");
        buf_add(&b, "]");
        out->status = 200;
        out->body = buf_take(&b);
        return;
    }
    if (!strncmp(rest, "/issues/comments?", 17) && !strcmp(method, "GET")) { /* every comment, all on page 1 */
        Buf b = {0};
        int i;
        buf_add(&b, "[");
        for (i = 0; strstr(rest, "page=1") && i < r->ncomments; ++i) {
            Issue* of = issue_of(r, r->comments[i].issue);
            buf_printf(&b, "%s{\"id\":%d,\"%s\":\"https://fj.test/org/%s/%s/%d\",\"original_author\":\"%s\","
                           "\"original_author_id\":%d,\"created_at\":\"%s\"}",
                       i ? "," : "", r->comments[i].id, of && of->pull ? "pull_request_url" : "issue_url", r->name,
                       of && of->pull ? "pulls" : "issues", r->comments[i].issue, r->comments[i].author,
                       r->comments[i].author_id, r->comments[i].created);
        }
        buf_add(&b, "]");
        out->status = 200;
        out->body = buf_take(&b);
        return;
    }
    if (!strcmp(rest, "/pulls") && !strcmp(method, "POST")) { /* both branches there, else 404; one, 422 */
        const char *head = jstr(in, "head"), *base = jstr(in, "base");
        Issue* is;
        int i;
        if (!r->pulls || !head || !base || !has_branch(r, head) || !has_branch(r, base)) return;
        out->status = 422;
        if (!strcmp(head, base)) return;
        out->status = 409; /* one open already, from that head into that base */
        for (i = 0; i < r->nissues; ++i)
            if (r->issues[i].pull && !strcmp(r->issues[i].state, "open") && !strcmp(r->issues[i].head, head) &&
                !strcmp(r->issues[i].base, base))
                return;
        is = new_issue(r, in);
        is->pull = 1;
        snprintf(is->head, sizeof is->head, "%s", head);
        snprintf(is->base, sizeof is->base, "%s", base);
        quiet("git --git-dir=%s/fj/org/%s.git update-ref refs/pull/%d/head refs/heads/%s", root, r->name, is->number,
              head);
        out->status = 201;
        out->body = aw_format("{\"number\":%d}", is->number);
        return;
    }
    if (sscanf(rest, "/pulls/%d", &number) == 1) {
        Issue* is = issue_of(r, number);
        const char* tail = strchr(rest + 7, '/');
        if (!is || !is->pull) return;
        if (!tail && !strcmp(method, "GET")) {
            out->status = 200;
            out->body = aw_format("{\"number\":%d,\"state\":\"%s\",\"merged\":%s}", is->number, is->state,
                                  is->merged ? "true" : "false");
        } else if (!tail && !strcmp(method, "PATCH")) {
            const char* base = jstr(in, "base");
            if (base && strcmp(base, is->base)) { /* a new base: a branch there, and not merged yet */
                if (is->merged || !has_branch(r, base)) return;
                snprintf(is->base, sizeof is->base, "%s", base);
            }
            set(&is->title, in, "title");
            set(&is->body, in, "body");
            out->status = 201;
            out->body = aw_strdup("{}");
        } else if (tail && !strcmp(tail, "/merge") && !strcmp(method, "POST")) {
            /* marked merged by a commit: open (a closed one is not found), the style allowed, the commit whole and
               in the base branch ("Wrong commit ID", 409) */
            const char* commit = jstr(in, "MergeCommitID");
            if (strcmp(is->state, "open")) return;
            out->status = 500;
            if (merge_fails && merge_fails--) return;
            out->status = 422;
            if (!jstr(in, "Do") || strcmp(jstr(in, "Do"), "manually-merged")) return;
            out->status = 405;
            if (is->merged || !r->manual) return;
            out->status = 409;
            if (!commit || strlen(commit) != 40 ||
                quiet("git --git-dir=%s/fj/org/%s.git merge-base --is-ancestor %s refs/heads/%s", root, r->name, commit,
                      is->base))
                return;
            is->merged = 1;
            snprintf(is->merge, sizeof is->merge, "%s", commit);
            free(is->state);
            is->state = aw_strdup("closed");
            out->status = 200;
        }
        return;
    }
    if (!strncmp(rest, "/branches/", 10) && !strcmp(method, "DELETE")) {
        if (has_branch(r, rest + 10) &&
            !quiet("git --git-dir=%s/fj/org/%s.git update-ref -d refs/heads/%s", root, r->name, rest + 10))
            out->status = 204;
        return;
    }
    if (sscanf(rest, "/issues/comments/%d", &id) == 1 && !strcmp(method, "PATCH")) {
        int i;
        for (i = 0; i < r->ncomments && r->comments[i].id != id; ++i) continue;
        if (i == r->ncomments) return;
        set(&r->comments[i].body, in, "body");
        out->status = 200;
        out->body = aw_strdup("{}");
        return;
    }
    if (sscanf(rest, "/issues/%d", &number) == 1) {
        Issue* is = issue_of(r, number);
        const char* tail = strchr(rest + 8, '/');
        if (!is) return;
        if (!tail && !strcmp(method, "PATCH")) {
            if (is->pull && jstr(in, "state") && strcmp(jstr(in, "state"), is->state)) {
                out->status = 412; /* a merged one keeps its state */
                if (is->merged) return;
                out->status = 409; /* reopened from its head, which must be there */
                if (!strcmp(jstr(in, "state"), "open") && !has_branch(r, is->head)) return;
            }
            set(&is->title, in, "title");
            set(&is->body, in, "body");
            set(&is->state, in, "state");
            out->status = 201;
            out->body = aw_strdup("{}");
        } else if (tail && !strcmp(tail, "/labels") && !strcmp(method, "PUT")) {
            const cJSON* l;
            is->nlabels = 0;
            for (l = cJSON_GetObjectItemCaseSensitive(in, "labels")->child; l && is->nlabels < 8; l = l->next)
                is->labels[is->nlabels++] = (int)l->valuedouble;
            out->status = 200;
            out->body = aw_strdup("[]");
        } else if (tail && !strcmp(tail, "/comments") && !strcmp(method, "POST")) {
            Comment* c = &r->comments[r->ncomments++];
            c->id = next_id++;
            c->issue = number;
            c->body = aw_strdup(jstr(in, "body"));
            out->status = 201;
            out->body = aw_format("{\"id\":%d}", c->id);
        }
    }
}
static void fake(void* ctx, const char* method, const char* url, const char* auth, const char* body, AwAnswer* out) {
    char fj[300];
    (void)ctx;
    memset(out, 0, sizeof *out);
    snprintf(fj, sizeof fj, FJ "/api/v1/", root);
    if (!strncmp(url, GH_API "/", strlen(GH_API) + 1)) {
        const char* path = url + strlen(GH_API) + 1;
        char* bare = aw_strdup(path);
        char* paging = strstr(bare, "per_page=100&page=");
        int i, page = paging ? atoi(paging + 18) : 1;
        if (ngh_asked < 512) gh_asked[ngh_asked++] = aw_strdup(path);
        if (!auth || strcmp(auth, "Bearer gh-token")) fprintf(stderr, "test_aw: GitHub asked without its token\n");
        if (paging) { /* what the program asked for, its paging taken off */
            *paging = 0;
            if (paging > bare && paging[-1] == '&') paging[-1] = 0;
        }
        for (i = 0; i < ngh && strcmp(gh[i].path, bare); ++i) continue;
        out->status = i < ngh ? 200 : 404;
        out->body = aw_strdup(i < ngh && page == 1 ? gh[i].body : i < ngh ? "[]" : "{\"message\":\"Not Found\"}");
        free(bare);
        return;
    }
    if (!strncmp(url, fj, strlen(fj))) {
        cJSON* in = body ? cJSON_Parse(body) : NULL;
        if (!auth || strcmp(auth, "token fj-token")) fprintf(stderr, "test_aw: the Forgejo asked without its token\n");
        forgejo(method, url + strlen(fj), in, out);
        cJSON_Delete(in);
        return;
    }
    out->error = aw_format("%s %s: no such host here", method, url);
}

/* ---- a release's files: GitHub's by their address, the Forgejo's sent to its release ---- */
static struct {
    char *url, *data;
} served[16];
static int nserved, downloads, uploads;
static void serve(const char* url, const char* data) {
    int i;
    for (i = 0; i < nserved && strcmp(served[i].url, url); ++i) continue;
    if (i == nserved) served[nserved++].url = aw_strdup(url);
    else free(served[i].data);
    served[i].data = aw_strdup(data);
}
static void fake_download(void* ctx, const char* url, const char* auth, const char* path, AwAnswer* out) {
    FILE* f;
    int i;
    (void)ctx;
    memset(out, 0, sizeof *out);
    if (!auth || strcmp(auth, "Bearer gh-token")) fprintf(stderr, "test_aw: GitHub asked without its token\n");
    for (i = 0; i < nserved && strcmp(served[i].url, url); ++i) continue;
    if (i == nserved) {
        out->status = 404;
        out->error = aw_format("GET %s: HTTP 404", url);
        return;
    }
    f = fopen(path, "wb");
    if (!f || fputs(served[i].data, f) == EOF) out->error = aw_format("GET %s: %s cannot be written", url, path);
    if (f) fclose(f);
    out->status = 200;
    downloads++;
}
static void fake_upload(void* ctx, const char* url, const char* auth, const char* path, const char* name,
                        AwAnswer* out) {
    char prefix[300], repo[64];
    int rid;
    Repo* r;
    Release* rel;
    (void)ctx;
    memset(out, 0, sizeof *out);
    out->status = 404;
    snprintf(prefix, sizeof prefix, FJ "/api/v1/repos/org/", root);
    if (!auth || strcmp(auth, "token fj-token")) fprintf(stderr, "test_aw: the Forgejo asked without its token\n");
    writes[0]++;
    uploads++;
    if (strncmp(url, prefix, strlen(prefix)) ||
        sscanf(url + strlen(prefix), "%63[^/]/releases/%d/assets", repo, &rid) != 2 || !(r = repo_of(repo)) ||
        !(rel = release_of(r, rid)) || !strstr(url, "/assets"))
        return;
    rel->files[rel->nfiles].id = next_id++;
    snprintf(rel->files[rel->nfiles].name, sizeof rel->files[0].name, "%s", name);
    rel->files[rel->nfiles].data = slurp(path);
    out->status = 201;
    out->body = aw_format("{\"id\":%d,\"name\":\"%s\",\"size\":%zu}", rel->files[rel->nfiles].id, name,
                          strlen(rel->files[rel->nfiles].data));
    rel->nfiles++;
}

/* ---- git on the fake GitHub's side ---- */
static int sh(const char* fmt, ...) {
    char command[2048];
    va_list a;
    int status;
    va_start(a, fmt);
    vsnprintf(command, sizeof command, fmt, a);
    va_end(a);
    status = system(command);
    if (status) fprintf(stderr, "test_aw: %s: status %d\n", command, status);
    return status;
}
/* side's refs of name, the pull requests' own left out (GitHub's refs/pull/, the Forgejo's and its AW_PULL_BRANCH) */
static char* refs(const char* side, const char* name) {
    char *command = aw_format("git --git-dir=%s/%s/org/%s.git for-each-ref --format='%%(refname) %%(objectname)'", root,
                              side, name);
    FILE* p = popen(command, "r");
    Buf b = {0};
    char line[256];
    while (p && fgets(line, sizeof line, p))
        if (strncmp(line, "refs/pull/", 10) && strncmp(line, "refs/heads/accordwimsy/", 23)) buf_add(&b, line);
    if (p) pclose(p);
    free(command);
    return buf_take(&b);
}

static const char* issues_v1 =
    "[{\"number\":4,\"title\":\"Crash on start\",\"state\":\"closed\",\"body\":\"It crashes.\","
    "\"html_url\":\"https://github.com/org/game/issues/4\",\"user\":{\"login\":\"ada\"},"
    "\"created_at\":\"2026-10-03T10:00:00Z\",\"updated_at\":\"2026-10-04T10:00:00Z\",\"labels\":[]},"
    "{\"number\":1,\"title\":\"Sound is off\",\"state\":\"open\",\"body\":\"No sound.\","
    "\"html_url\":\"https://github.com/org/game/issues/1\",\"user\":{\"login\":\"ada\"},"
    "\"created_at\":\"2026-10-01T10:00:00Z\",\"updated_at\":\"2026-10-05T10:00:00Z\",\"labels\":[{\"name\":\"bug\"}]},"
    "{\"number\":2,\"title\":\"Fix the sound\",\"state\":\"closed\",\"body\":\"Fixes #1.\","
    "\"html_url\":\"https://github.com/org/game/pull/2\",\"user\":{\"login\":\"bob\"},"
    "\"created_at\":\"2026-10-02T10:00:00Z\",\"updated_at\":\"2026-10-02T12:00:00Z\",\"labels\":[],"
    "\"pull_request\":{\"merged_at\":\"2026-10-02T12:00:00Z\"}}]";
static const char* comments_v1 =
    "[{\"id\":100,\"issue_url\":\"https://gh.test/repos/org/game/issues/1\",\"body\":\"Same here.\","
    "\"html_url\":\"https://github.com/org/game/issues/1#issuecomment-100\",\"user\":{\"login\":\"cy\"},"
    "\"created_at\":\"2026-10-01T11:00:00Z\",\"updated_at\":\"2026-10-01T11:00:00Z\"},"
    "{\"id\":101,\"issue_url\":\"https://gh.test/repos/org/game/issues/2\",\"body\":\"Looks right.\","
    "\"html_url\":\"https://github.com/org/game/pull/2#issuecomment-101\",\"user\":{\"login\":\"ada\"},"
    "\"created_at\":\"2026-10-02T11:00:00Z\",\"updated_at\":\"2026-10-02T11:00:00Z\"}]";

/* GitHub's pulls/<number> of game: its head's label, its base, its merge commit (NULL: not merged) */
static void github_pull(int number, const char* head, const char* base, const char* merge) {
    char *path = aw_format("repos/org/game/pulls/%d", number),
         *body = aw_format("{\"head\":{\"label\":\"%s\"},\"base\":{\"ref\":\"%s\"},\"merge_commit_sha\":%s%s%s}", head,
                           base, merge ? "\"" : "", merge ? merge : "null", merge ? "\"" : "");
    github(path, body);
    free(path);
    free(body);
}
/* pull request number by eve in GitHub's issues list (merged: when, or NULL) */
static char* pull_entry(int number, const char* title, const char* state, const char* merged, const char* updated,
                        const char* labels) {
    return aw_format("{\"number\":%d,\"title\":\"%s\",\"state\":\"%s\",\"body\":\"Pull %d.\",\"html_url\":"
                     "\"https://github.com/org/game/pull/%d\",\"user\":{\"login\":\"eve\"},\"created_at\":"
                     "\"2026-10-07T00:00:00Z\",\"updated_at\":\"%s\",\"labels\":%s,"
                     "\"pull_request\":{\"merged_at\":%s%s%s}}",
                     number, title, state, number, number, updated, labels, merged ? "\"" : "",
                     merged ? merged : "null", merged ? "\"" : "");
}
/* game's issues list since then: n entries, each owned */
static void issues_since(const char* since, int n, ...) {
    char *path = aw_format("repos/org/game/issues?state=all&sort=updated&direction=asc&since=%s", since), *list;
    Buf b = {0};
    va_list a;
    int i;
    buf_add(&b, "[");
    va_start(a, n);
    for (i = 0; i < n; ++i) {
        char* entry = va_arg(a, char*);
        buf_printf(&b, "%s%s", i ? "," : "", entry);
        free(entry);
    }
    va_end(a);
    buf_add(&b, "]");
    list = buf_take(&b);
    github(path, list);
    free(list);
    free(path);
}
/* the state game's pull request number was left in, from state.json */
static const char* pull_state_of(const cJSON* state, const char* number) {
    const cJSON* game = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game");
    return jstr(cJSON_GetObjectItemCaseSensitive(game, "pulls"), number);
}

/* game's next number, from state.json */
static int next_of(const cJSON* state) {
    const cJSON* game = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game");
    return (int)jnum(game, "next");
}

/* path's text (owned), "" when it cannot be read */
static char* slurp(const char* path) {
    FILE* f = fopen(path, "rb");
    Buf b = {0};
    char chunk[1024];
    size_t n;
    if (!f) return aw_strdup("");
    while ((n = fread(chunk, 1, sizeof chunk, f))) buf_addn(&b, chunk, n);
    fclose(f);
    return buf_take(&b);
}
/* game's "gone" in state.json */
static const cJSON* gone_of(const cJSON* state) {
    const cJSON* game = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game");
    return cJSON_GetObjectItemCaseSensitive(game, "gone");
}
/* the time each pass runs at, moved on by the cases that wait out a grace */
static long now_t = 1792800000;
static void stamp_of(long t, char out[32]) {
    time_t at = (time_t)t;
    struct tm tm;
    gmtime_r(&at, &tm);
    strftime(out, 32, "%Y%m%d-%H%M%S", &tm);
}

/* the SHA-256 of the contents these tests send: "abc", "" and the fox (FIPS 180-2's and the usual vectors) */
static const char* fox = "The quick brown fox jumps over the lazy dog";
static const char* digest_of(const char* data) {
    if (!strcmp(data, "abc")) return "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    if (!*data) return "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    if (strcmp(data, fox)) fprintf(stderr, "test_aw: no SHA-256 known of \"%s\"\n", data);
    return "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592";
}
/* a file of a release of tools on GitHub, served at its address: its JSON (owned), GitHub's SHA-256 of it digest, or
   (NULL) the one of data */
static char* gh_file(int id, const char* name, const char* data, const char* digest) {
    char *url = aw_format(GH_API "/repos/org/tools/releases/assets/%d", id),
         *json = aw_format("{\"id\":%d,\"name\":\"%s\",\"size\":%zu,\"state\":\"uploaded\",\"digest\":\"sha256:%s\","
                           "\"url\":\"%s\"}",
                           id, name, strlen(data), digest ? digest : digest_of(data), url);
    serve(url, data);
    free(url);
    return json;
}
/* a release of tools by ada on GitHub (published NULL: a draft; name NULL: none; body as JSON writes it), with n files'
   JSON, each owned: its JSON (owned) */
static char* gh_release(const char* tag, const char* name, const char* published, const char* updated, int prerelease,
                        const char* body, int n, ...) {
    Buf b = {0};
    va_list a;
    int i;
    buf_printf(&b,
               "{\"tag_name\":\"%s\",\"name\":%s%s%s,\"draft\":%s,\"prerelease\":%s,\"published_at\":%s%s%s,"
               "\"updated_at\":\"%s\",\"html_url\":\"https://github.com/org/tools/releases/tag/%s\","
               "\"author\":{\"login\":\"ada\"},\"body\":\"%s\",\"assets\":[",
               tag, name ? "\"" : "", name ? name : "null", name ? "\"" : "", published ? "false" : "true",
               prerelease ? "true" : "false", published ? "\"" : "", published ? published : "null",
               published ? "\"" : "", updated, tag, body);
    va_start(a, n);
    for (i = 0; i < n; ++i) {
        char* file = va_arg(a, char*);
        buf_printf(&b, "%s%s", i ? "," : "", file);
        free(file);
    }
    va_end(a);
    buf_add(&b, "]}");
    return buf_take(&b);
}
/* tools's releases on GitHub: n of gh_release's, each owned */
static void tools_releases(int n, ...) {
    Buf b = {0};
    va_list a;
    int i;
    char* list;
    buf_add(&b, "[");
    va_start(a, n);
    for (i = 0; i < n; ++i) {
        char* entry = va_arg(a, char*);
        buf_printf(&b, "%s%s", i ? "," : "", entry);
        free(entry);
    }
    va_end(a);
    buf_add(&b, "]");
    list = buf_take(&b);
    github("repos/org/tools/releases?", list);
    free(list);
}
/* the state tools's release tag is kept in, NULL when none */
static const cJSON* kept_release(const cJSON* state, const char* tag) {
    const cJSON* tools = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "tools");
    return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(tools, "releases"), tag);
}
/* an env file of root's like env, with ACCORDWIMSY_RELEASES=rules, read into c: 0, or why it was not */
static int with_rules(AwConfig* c, const char* env, const char* rules, char* why, size_t size) {
    char *text = slurp(env), *path = aw_format("%s/rules.env", root);
    FILE* f = fopen(path, "w");
    int rc;
    fprintf(f, "%sACCORDWIMSY_RELEASES=%s\n", text, rules);
    fclose(f);
    rc = aw_config_read(c, path, why, size);
    free(text);
    free(path);
    return rc;
}

static int pass(AwConfig* c, cJSON* state, long* written) {
    Aw a;
    int rc;
    memset(&a, 0, sizeof a);
    a.config = c;
    a.now = now_t;
    a.fetch = fake;
    a.download = fake_download;
    a.upload = fake_upload;
    a.state = state;
    a.state_path = aw_format("%s/state/state.json", root);
    rc = aw_sync(&a);
    if (written) *written = a.writes;
    free(a.state_path);
    return rc;
}
/* a pass as pass() runs it, what it said on standard error into *err (owned): what cron mails */
static int pass_err(AwConfig* c, cJSON* state, char** err) {
    char* path = aw_format("%s/stderr", root);
    int saved, fd, rc;
    fflush(stderr);
    saved = dup(2);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(fd, 2);
    close(fd);
    rc = pass(c, state, NULL);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    *err = slurp(path);
    free(path);
    return rc;
}
static int writes_total(void) { return writes[0] + writes[1] + writes[2] + writes[3]; }
/* aw_migrate or aw_adopt of name, as main runs it, what it said on standard error into *err (owned) */
static int act(AwConfig* c, cJSON* state, int (*what)(Aw*, const char*), const char* name, char** err) {
    Aw a;
    char* path = aw_format("%s/stderr", root);
    int saved, fd, rc;
    memset(&a, 0, sizeof a);
    a.config = c;
    a.now = now_t;
    a.fetch = fake;
    a.download = fake_download;
    a.upload = fake_upload;
    a.state = state;
    a.state_path = aw_format("%s/state/state.json", root);
    fflush(stderr);
    saved = dup(2);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(fd, 2);
    close(fd);
    rc = what(&a, name);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    *err = slurp(path);
    free(path);
    free(a.state_path);
    return rc;
}
/* port's state, from state.json */
static const cJSON* port_of(const cJSON* state) {
    return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "port");
}
/* a GitHub issue of port's by who (id), a pull request when merged is not NULL ("" for none): its JSON (owned) */
static char* port_entry(int number, const char* title, const char* state, const char* who, int id, const char* body,
                        const char* updated, const char* merged) {
    return aw_format("{\"number\":%d,\"title\":\"%s\",\"state\":\"%s\",\"body\":\"%s\",\"html_url\":"
                     "\"https://github.com/org/port/issues/%d\",\"user\":{\"login\":\"%s\",\"id\":%d},\"created_at\":"
                     "\"2026-10-01T10:00:00Z\",\"updated_at\":\"%s\",\"labels\":[]%s%s%s%s}",
                     number, title, state, body, number, who, id, updated,
                     merged ? ",\"pull_request\":{\"merged_at\":" : "", merged && *merged ? "\"" : "",
                     merged ? (*merged ? merged : "null") : "", merged ? (*merged ? "\"}" : "}") : "");
}
/* port's issues list (since: NULL for the whole of it): n entries, each owned */
static void port_issues(const char* since, int n, ...) {
    char *path = aw_format("repos/org/port/issues?state=all&sort=updated&direction=asc%s%s", since ? "&since=" : "",
                           since ? since : ""),
         *list;
    Buf b = {0};
    va_list a;
    int i;
    buf_add(&b, "[");
    va_start(a, n);
    for (i = 0; i < n; ++i) {
        char* entry = va_arg(a, char*);
        buf_printf(&b, "%s%s", i ? "," : "", entry);
        free(entry);
    }
    va_end(a);
    buf_add(&b, "]");
    list = buf_take(&b);
    github(path, list);
    free(list);
    free(path);
}
/* GitHub's pulls/<number> of port: its head (owner/repository it is from, its branch), its base, its merge commit */
static void port_pull(int number, const char* from, const char* ref, const char* merge) {
    char *path = aw_format("repos/org/port/pulls/%d", number),
         *body = aw_format("{\"head\":{\"label\":\"%.*s:%s\",\"ref\":\"%s\",\"repo\":{\"full_name\":\"%s\"}},"
                           "\"base\":{\"ref\":\"main\",\"repo\":{\"full_name\":\"org/port\"}},"
                           "\"merge_commit_sha\":%s%s%s}",
                           (int)strcspn(from, "/"), from, ref, ref, from, merge ? "\"" : "", merge ? merge : "null",
                           merge ? "\"" : "");
    github(path, body);
    free(path);
    free(body);
}
/* a comment of GitHub's on port's issue */
static char* port_comment(int id, int issue, const char* who, int uid, const char* body, const char* created,
                          const char* updated) {
    return aw_format("{\"id\":%d,\"issue_url\":\"https://gh.test/repos/org/port/issues/%d\",\"body\":\"%s\","
                     "\"html_url\":\"https://github.com/org/port/issues/%d#issuecomment-%d\",\"user\":{\"login\":"
                     "\"%s\",\"id\":%d},\"created_at\":\"%s\",\"updated_at\":\"%s\"}",
                     id, issue, body, issue, id, who, uid, created, updated);
}
/* port's comments list (since: NULL for the whole of it): n entries, each owned */
static void port_comments(const char* since, int n, ...) {
    char *path = aw_format("repos/org/port/issues/comments?sort=updated&direction=asc%s%s", since ? "&since=" : "",
                           since ? since : ""),
         *list;
    Buf b = {0};
    va_list a;
    int i;
    buf_add(&b, "[");
    va_start(a, n);
    for (i = 0; i < n; ++i) {
        char* entry = va_arg(a, char*);
        buf_printf(&b, "%s%s", i ? "," : "", entry);
        free(entry);
    }
    va_end(a);
    buf_add(&b, "]");
    list = buf_take(&b);
    github(path, list);
    free(list);
    free(path);
}

int main(void) {
    AwConfig c;
    char *env, why[512], *gh_refs, *fj_refs, *merged2;
    cJSON* state = cJSON_CreateObject();
    Repo* game;
    long written;
    int before;
    char template[] = "/tmp/accordwimsy-test.XXXXXX";
    CHECK(!strcmp(AW_AGENT, "accordwimsy (https://github.com/scarletnx/wimsy-core)"));
    if (!mkdtemp(template)) return 1;
    /* no repository of the one that runs the tests: from a git hook or `git rebase --exec`, GIT_DIR names the
       checkout, wins over each command's -C, and the fake repositories' commits, branches, tags and pushes would land
       in it (git rev-parse --local-env-vars) */
    {
        static const char* const repo_vars[] = {
            "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT",
            "GIT_OBJECT_DIRECTORY", "GIT_DIR", "GIT_WORK_TREE", "GIT_IMPLICIT_WORK_TREE", "GIT_GRAFT_FILE",
            "GIT_INDEX_FILE", "GIT_NO_REPLACE_OBJECTS", "GIT_REPLACE_REF_BASE", "GIT_PREFIX", "GIT_SHALLOW_FILE",
            "GIT_COMMON_DIR"};
        size_t i;
        for (i = 0; i < sizeof repo_vars / sizeof *repo_vars; ++i) unsetenv(repo_vars[i]);
    }
    /* no one's git settings: a commit signed through a pinentry, an insteadOf */
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
    setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
    setenv("GIT_AUTHOR_NAME", "T", 1);
    setenv("GIT_AUTHOR_EMAIL", "t@t", 1);
    setenv("GIT_COMMITTER_NAME", "T", 1);
    setenv("GIT_COMMITTER_EMAIL", "t@t", 1);
    snprintf(root, sizeof root, "%s", template);

    /* the env file: every key it knows, the defaults, and the refusals */
    env = aw_format("%s/aw.env", root);
    {
        FILE* f = fopen(env, "w");
        fprintf(f, "# a comment\n\nACCORDWIMSY_FORGEJO=" FJ "/\nACCORDWIMSY_FORGEJO_TOKEN=fj-token\nGITHUB_TOKEN=gh-token\n"
                   "ACCORDWIMSY_ORG=org\nACCORDWIMSY_GITHUB_API=" GH_API "\nACCORDWIMSY_GITHUB=file://%s/gh\n"
                   "ACCORDWIMSY_STATE=%s/state\nACCORDWIMSY_GIT=git\nACCORDWIMSY_FRESH=%s/fresh\n",
                root, root, root, root);
        fclose(f);
    }
    CHECK(!aw_config_read(&c, env, why, sizeof why));
    CHECK(!strcmp(c.forgejo_org, "org") && !strcmp(c.forgejo_user, "accordwimsy") && c.forgejo[strlen(c.forgejo) - 1] != '/');
    CHECK(c.grace == 7 * 86400L);
    {
        AwConfig bad;
        char* wrong = aw_format("%s/bad.env", root);
        FILE* f = fopen(wrong, "w");
        fprintf(f, "ACCORDWIMSY_FORGEJO=x\nACCORDWIMSY_FORGEJO_TOKEN=t\nGITHUB_TOKN=t\n");
        fclose(f);
        CHECK(aw_config_read(&bad, wrong, why, sizeof why) && strstr(why, "bad.env:3: GITHUB_TOKN is no key"));
        f = fopen(wrong, "w");
        fprintf(f, "ACCORDWIMSY_FORGEJO=x\nACCORDWIMSY_FORGEJO_TOKEN=t\nGITHUB_TOKEN=t\nACCORDWIMSY_GRACE_DAYS=7d\n");
        fclose(f);
        CHECK(aw_config_read(&bad, wrong, why, sizeof why) &&
              strstr(why, "ACCORDWIMSY_GRACE_DAYS is \"7d\", no number of days"));
        f = fopen(wrong, "w");
        fprintf(f, "ACCORDWIMSY_FORGEJO_TOKEN=t\nGITHUB_TOKEN=t\n");
        fclose(f);
        CHECK(aw_config_read(&bad, wrong, why, sizeof why) && strstr(why, "ACCORDWIMSY_FORGEJO is needed, and empty"));
        f = fopen(wrong, "w");
        fprintf(f, "ACCORDWIMSY_FORGEJO=x\nno equals here\n");
        fclose(f);
        CHECK(aw_config_read(&bad, wrong, why, sizeof why) && strstr(why, "bad.env:2: \"no equals here\" is no KEY=value"));
        /* ACCORDWIMSY_RELEASES: its rules read, a space or a tab between; each word that is no rule refused, named */
        f = fopen(wrong, "w");
        fprintf(f, "ACCORDWIMSY_FORGEJO=x\nACCORDWIMSY_FORGEJO_TOKEN=t\nGITHUB_TOKEN=t\n"
                   "ACCORDWIMSY_RELEASES= nightly:nightly-*:3\tedenprobe:*  \n");
        fclose(f);
        CHECK(!aw_config_read(&bad, wrong, why, sizeof why) && bad.rules == 2);
        CHECK(!strcmp(bad.rule[0].repo, "nightly") && !strcmp(bad.rule[0].pattern, "nightly-*") &&
              bad.rule[0].newest == 3);
        CHECK(!strcmp(bad.rule[1].repo, "edenprobe") && !strcmp(bad.rule[1].pattern, "*") && bad.rule[1].newest == 0);
        {
            static const char* const none[] = {"game", "game:", ":v*", "game:v*:", "game:v*:0", "game:v*:x",
                                               "game:v*:12345", "game:v*:3:4"};
            size_t i;
            for (i = 0; i < sizeof none / sizeof *none; ++i) {
                char* said = aw_format("ACCORDWIMSY_RELEASES: \"%s\" is no rule", none[i]);
                f = fopen(wrong, "w");
                fprintf(f, "ACCORDWIMSY_FORGEJO=x\nACCORDWIMSY_FORGEJO_TOKEN=t\nGITHUB_TOKEN=t\n"
                           "ACCORDWIMSY_RELEASES=edenprobe:* %s nightly:*\n",
                        none[i]);
                fclose(f);
                CHECK(aw_config_read(&bad, wrong, why, sizeof why) && strstr(why, said));
                free(said);
            }
            f = fopen(wrong, "w");
            fprintf(f, "ACCORDWIMSY_FORGEJO=x\nACCORDWIMSY_FORGEJO_TOKEN=t\nGITHUB_TOKEN=t\nACCORDWIMSY_RELEASES=");
            for (i = 0; i <= AW_RULES; ++i) fprintf(f, "r:* ");
            fprintf(f, "\n");
            fclose(f);
            CHECK(aw_config_read(&bad, wrong, why, sizeof why) && strstr(why, "has more than 16 rules"));
        }
        free(wrong);
    }
    CHECK(!strcmp(aw_base64("x-access-token:t"), "eC1hY2Nlc3MtdG9rZW46dA=="));
    CHECK(c.rules == 0); /* no ACCORDWIMSY_RELEASES: no rule, none needed */
    /* a file's SHA-256: the known vectors, a million a's over many reads, and a file that is not there */
    {
        char *file = aw_format("%s/sha", root), hex[65] = "";
        FILE* f = fopen(file, "wb");
        long i;
        fputs("abc", f);
        fclose(f);
        CHECK(!aw_sha256_file(file, hex) && !strcmp(hex, digest_of("abc")));
        f = fopen(file, "wb");
        fclose(f);
        CHECK(!aw_sha256_file(file, hex) && !strcmp(hex, digest_of("")));
        f = fopen(file, "wb");
        for (i = 0; i < 1000000; ++i) fputc('a', f);
        fclose(f);
        CHECK(!aw_sha256_file(file, hex) &&
              !strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
        unlink(file);
        CHECK(aw_sha256_file(file, hex) == -1);
        free(file);
    }

    /* GitHub: the repositories, a game with main, a branch and a tag, pull request #2 merged into main (its head kept
       as refs/pull/2/head, as GitHub keeps every one's), and an empty private one */
    mkdir(c.state, 0700);
    {
        char* mirrors = aw_format("%s/mirrors", c.state);
        mkdir(mirrors, 0700);
        free(mirrors);
    }
    CHECK(!sh("mkdir -p %s/gh/org %s/fj/org %s/work && git init --bare --quiet %s/gh/org/game.git && "
              "git init --bare --quiet %s/gh/org/empty.git",
              root, root, root, root, root));
    CHECK(!sh("cd %s/work && git init --quiet -b main && git -c user.name=T -c user.email=t@t commit --quiet "
              "--allow-empty -m one && git branch feature && git branch topic && git tag v1 && git tag old && "
              "git switch --quiet -c fix-sound && "
              "git commit --quiet --allow-empty -m fix && git switch --quiet main && "
              "git merge --quiet --no-ff -m 'Merge #2' fix-sound && git remote add origin %s/gh/org/game.git && "
              "git push --quiet origin main feature topic v1 old fix-sound:refs/pull/2/head",
              root, root));
    merged2 = rev("gh", "game", "refs/heads/main");
    github("orgs/org/repos?type=all&sort=full_name",
           "[{\"name\":\"empty\",\"private\":true,\"description\":\"\",\"default_branch\":\"main\"},"
           "{\"name\":\"game\",\"private\":false,\"description\":\"A game\",\"default_branch\":\"main\","
           "\"html_url\":\"https://github.com/org/game\"}]");
    github("repos/org/empty/labels?", "[]");
    github("repos/org/empty/issues?state=all&sort=updated&direction=asc", "[]");
    github("repos/org/empty/issues/comments?sort=updated&direction=asc", "[]");
    github("repos/org/game/labels?", "[{\"name\":\"bug\",\"color\":\"D73A4A\",\"description\":\"It is broken\"}]");
    github("repos/org/game/issues?state=all&sort=updated&direction=asc", issues_v1);
    github_pull(2, "bob:fix-sound", "main", merged2);
    github("repos/org/game/issues/comments?sort=updated&direction=asc", comments_v1);

    /* the first pass: both made, git the same, every number, the pull request as one, marked merged by GitHub's merge
       commit, its branch here gone with it. Its merge fails once (500): the repository stops with #2 made, and the
       next pass marks it merged rather than make it again */
    merge_fails = 1;
    CHECK(pass(&c, state, NULL) == 1);
    CHECK(next_of(state) == 3);
    CHECK(pass(&c, state, &written) == 0);
    game = repo_of("game");
    CHECK(repo_of("empty") && repo_of("empty")->private_ && !repo_of("empty")->releases && !repo_of("empty")->branch[0]);
    CHECK(game && !game->private_ && !game->releases && !strcmp(game->branch, "main") && game->pulls && game->manual);
    gh_refs = refs("gh", "game");
    fj_refs = refs("fj", "game");
    CHECK(strstr(gh_refs, "refs/heads/feature") && strstr(gh_refs, "refs/tags/v1") && !strcmp(gh_refs, fj_refs));
    free(gh_refs);
    free(fj_refs);
    CHECK(game && game->nissues == 4 && game->nlabels == 1 && !strcmp(game->labels[0].color, "d73a4a"));
    if (game && game->nissues == 4) {
        CHECK(!strcmp(game->issues[0].title, "Sound is off") && !strcmp(game->issues[0].state, "open"));
        CHECK(strstr(game->issues[0].body, "> From GitHub: [#1](https://github.com/org/game/issues/1), opened by "
                                           "**@ada** on 2026-10-01.\n\nNo sound."));
        CHECK(game->issues[0].nlabels == 1 && game->issues[0].labels[0] == game->labels[0].id);
        CHECK(strstr(game->issues[1].body, "pull request [#2](https://github.com/org/game/pull/2) by **@bob**, "
                                           "2026-10-02, from `bob:fix-sound` into `main`, merged.\n\nFixes #1."));
        CHECK(game->issues[1].pull && !strcmp(game->issues[1].head, "accordwimsy/pull/2") &&
              !strcmp(game->issues[1].base, "main"));
        CHECK(game->issues[1].merged && !strcmp(game->issues[1].merge, merged2) &&
              !strcmp(game->issues[1].state, "closed"));
        CHECK(!has_branch(game, "accordwimsy/pull/2") && pull_state_of(state, "2") &&
              !strcmp(pull_state_of(state, "2"), "merged"));
        CHECK(!strcmp(game->issues[2].title, "GitHub #3 (not there)") && !strcmp(game->issues[2].state, "closed"));
        CHECK(!strcmp(game->issues[3].state, "closed") && strstr(game->issues[3].body, "It crashes."));
    }
    CHECK(game && game->ncomments == 2 && game->comments[0].issue == 1 &&
          strstr(game->comments[0].body, "> From GitHub: **@cy** on 2026-10-01, [the comment](https://github.com/org/"
                                         "game/issues/1#issuecomment-100).\n\nSame here."));
    CHECK(jnum(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game"), "next") == 5);
    {
        char* saved = aw_format("%s/state/state.json", root);
        struct stat st;
        CHECK(!stat(saved, &st) && st.st_size > 0);
        free(saved);
    }

    /* the second pass, nothing changed: GitHub asked from where the first stopped, the Forgejo written to only for
       its Releases tab, turned off on every pass. The label stays as it is, though the Forgejo answers its colour
       with no '#' and in lower case, and GitHub in capitals */
    ngh_asked = 0;
    github("repos/org/game/issues?state=all&sort=updated&direction=asc&since=2026-10-05T10:00:00Z",
           "[{\"number\":1,\"title\":\"Sound is off\",\"state\":\"open\",\"body\":\"No sound.\","
           "\"html_url\":\"https://github.com/org/game/issues/1\",\"user\":{\"login\":\"ada\"},"
           "\"created_at\":\"2026-10-01T10:00:00Z\",\"updated_at\":\"2026-10-05T10:00:00Z\",\"labels\":[{\"name\":\"bug\"}]}]");
    github("repos/org/game/issues/comments?sort=updated&direction=asc&since=2026-10-02T11:00:00Z",
           "[{\"id\":101,\"issue_url\":\"https://gh.test/repos/org/game/issues/2\",\"body\":\"Looks right.\","
           "\"html_url\":\"https://github.com/org/game/pull/2#issuecomment-101\",\"user\":{\"login\":\"ada\"},"
           "\"created_at\":\"2026-10-02T11:00:00Z\",\"updated_at\":\"2026-10-02T11:00:00Z\"}]");
    before = writes_total();
    CHECK(pass(&c, state, &written) == 0);
    CHECK(writes_total() - before == 2 && written == 2);
    CHECK(github_asked("issues?state=all&sort=updated&direction=asc&since=2026-10-05T10:00:00Z") == 1);
    CHECK(github_asked("issues/comments?sort=updated&direction=asc&since=2026-10-02T11:00:00Z") == 1);

    /* edits and new ones: #1 retitled, #5 new, a comment edited, one new, a branch and a tag deleted on GitHub */
    github("repos/org/game/issues?state=all&sort=updated&direction=asc&since=2026-10-05T10:00:00Z",
           "[{\"number\":1,\"title\":\"Sound is off on the title screen\",\"state\":\"closed\",\"body\":\"No sound.\","
           "\"html_url\":\"https://github.com/org/game/issues/1\",\"user\":{\"login\":\"ada\"},"
           "\"created_at\":\"2026-10-01T10:00:00Z\",\"updated_at\":\"2026-10-06T10:00:00Z\",\"labels\":[]},"
           "{\"number\":5,\"title\":\"Faster loading\",\"state\":\"open\",\"body\":\"\","
           "\"html_url\":\"https://github.com/org/game/issues/5\",\"user\":{\"login\":\"cy\"},"
           "\"created_at\":\"2026-10-06T09:00:00Z\",\"updated_at\":\"2026-10-06T09:00:00Z\",\"labels\":[]}]");
    github("repos/org/game/issues/comments?sort=updated&direction=asc&since=2026-10-02T11:00:00Z",
           "[{\"id\":100,\"issue_url\":\"https://gh.test/repos/org/game/issues/1\",\"body\":\"Same here, on 2.0.\","
           "\"html_url\":\"https://github.com/org/game/issues/1#issuecomment-100\",\"user\":{\"login\":\"cy\"},"
           "\"created_at\":\"2026-10-01T11:00:00Z\",\"updated_at\":\"2026-10-06T11:00:00Z\"},"
           "{\"id\":102,\"issue_url\":\"https://gh.test/repos/org/game/issues/5\",\"body\":\"Yes please.\","
           "\"html_url\":\"https://github.com/org/game/issues/5#issuecomment-102\",\"user\":{\"login\":\"ada\"},"
           "\"created_at\":\"2026-10-06T12:00:00Z\",\"updated_at\":\"2026-10-06T12:00:00Z\"}]");
    CHECK(!sh("git --git-dir=%s/gh/org/game.git branch --quiet -D feature", root));
    CHECK(!sh("git --git-dir=%s/gh/org/game.git update-ref -d refs/tags/old", root));
    {
        /* a branch and a tag gone on GitHub are the log's, not standard error's (cron mails it); so is what git says
           on its own standard error, as the Forgejo's hint after each push was (a git that says it every time) */
        char *err, *chatty = aw_format("%s/chatty-git", root);
        FILE* f = fopen(chatty, "w");
        fprintf(f, "#!/bin/sh\ngit \"$@\"; s=$?\necho \"remote: Create a new pull request for 'x':\" >&2\nexit $s\n");
        fclose(f);
        chmod(chatty, 0755);
        snprintf(c.git, sizeof c.git, "%s", chatty);
        CHECK(pass_err(&c, state, &err) == 0);
        CHECK(!strcmp(err, ""));
        snprintf(c.git, sizeof c.git, "git");
        free(err);
        free(chatty);
    }
    if (game && game->nissues == 5) {
        CHECK(!strcmp(game->issues[0].title, "Sound is off on the title screen") &&
              !strcmp(game->issues[0].state, "closed") && game->issues[0].nlabels == 0);
        CHECK(!strcmp(game->issues[4].title, "Faster loading") && strstr(game->issues[4].body, "(no description)"));
    } else
        CHECK(!"#5 made");
    CHECK(game && game->ncomments == 3 && strstr(game->comments[0].body, "Same here, on 2.0.") &&
          game->comments[2].issue == 5);
    fj_refs = refs("fj", "game");
    CHECK(strstr(fj_refs, "refs/heads/feature") && strstr(fj_refs, "refs/heads/main") &&
          strstr(fj_refs, "refs/tags/v1") && strstr(fj_refs, "refs/tags/old"));
    free(fj_refs);
    /* what GitHub has no more stays its grace: the branch and the tag deleted there are still here, seen gone now */
    CHECK(jnum(gone_of(state), "refs/heads/feature") == now_t && jnum(gone_of(state), "refs/tags/old") == now_t);

    /* 3 days on: the tag back on GitHub, and topic rewritten there (a force-push). The tag stays, gone no more; topic
       is GitHub's here too, its old tip kept as a branch of its own; feature is still here */
    github("repos/org/game/issues/comments?sort=updated&direction=asc&since=2026-10-06T12:00:00Z", "[]");
    issues_since("2026-10-06T10:00:00Z", 0);
    {
        char *old_topic = rev("gh", "game", "refs/heads/topic"), *kept, *at, stamp[32], *ours, *theirs;
        now_t += 3 * 86400;
        stamp_of(now_t, stamp);
        kept = aw_format("accordwimsy/kept/branch/topic/%s", stamp);
        at = aw_format("refs/heads/%s", kept);
        CHECK(!sh("cd %s/work && git push --quiet origin old && git switch --quiet --orphan other && "
                  "git commit --quiet --allow-empty -m other && git push --quiet --force origin other:topic && "
                  "git switch --quiet main",
                  root));
        {
            char* err; /* a branch of a pull request rewritten is the log's too */
            CHECK(pass_err(&c, state, &err) == 0);
            CHECK(!strcmp(err, ""));
            free(err);
        }
        CHECK(!cJSON_GetObjectItemCaseSensitive(gone_of(state), "refs/tags/old") &&
              jnum(gone_of(state), "refs/heads/feature") == now_t - 3 * 86400 && jnum(gone_of(state), at) == now_t);
        ours = rev("fj", "game", "refs/heads/topic");
        theirs = rev("gh", "game", "refs/heads/topic");
        CHECK(theirs[0] && strcmp(theirs, old_topic) && !strcmp(ours, theirs));
        free(ours);
        ours = rev("fj", "game", at);
        CHECK(old_topic[0] && !strcmp(ours, old_topic));
        free(ours);
        ours = rev("fj", "game", "refs/tags/old");
        CHECK(ours[0] && game && has_branch(game, "feature"));
        free(ours);
        /* 10 days after feature went: deleted here, and the kept tip, 7 days old, too */
        now_t += 7 * 86400;
        {
            char* err; /* and their deletion once the grace is over */
            CHECK(pass_err(&c, state, &err) == 0);
            CHECK(!strcmp(err, ""));
            free(err);
        }
        CHECK(game && !has_branch(game, "feature") && !has_branch(game, kept) && has_branch(game, "topic"));
        CHECK(gone_of(state) && !gone_of(state)->child);
        free(theirs);
        free(at);
        free(kept);
        free(old_topic);
    }

    /* pull requests: #6 from a fork's branch, which GitHub has only as refs/pull/6/head, open, labelled; #7 closed; #8
       into a branch gone and #9 with no head kept, issues saying why; #10 merged by a commit main does not hold (pushed
       over since), closed here, said */
    CHECK(!sh("cd %s/work && git switch --quiet -c faster main && git commit --quiet --allow-empty -m faster && "
              "git switch --quiet -c try main && git commit --quiet --allow-empty -m try && "
              "git switch --quiet -c lost main && git commit --quiet --allow-empty -m lost && "
              "git switch --quiet main && "
              "git push --quiet origin faster:refs/pull/6/head try:refs/pull/7/head try:refs/pull/8/head "
              "lost:refs/pull/10/head",
              root));
    {
        char* lost = rev("gh", "game", "refs/pull/10/head");
        github_pull(6, "eve:faster", "main", NULL);
        github_pull(7, "eve:try", "main", NULL);
        github_pull(8, "eve:try", "old-release", NULL);
        github_pull(9, "eve:gone", "main", NULL);
        github_pull(10, "eve:lost", "main", lost);
        free(lost);
    }
    issues_since("2026-10-06T10:00:00Z", 5,
                 pull_entry(6, "Faster loading", "open", NULL, "2026-10-07T01:00:00Z", "[{\"name\":\"bug\"}]"),
                 pull_entry(7, "Try this", "closed", NULL, "2026-10-07T02:00:00Z", "[]"),
                 pull_entry(8, "Backport", "closed", NULL, "2026-10-07T03:00:00Z", "[]"),
                 pull_entry(9, "Gone", "open", NULL, "2026-10-07T04:00:00Z", "[]"),
                 pull_entry(10, "Lost", "closed", "2026-10-07T05:00:00Z", "2026-10-07T05:00:00Z", "[]"));
    github("repos/org/game/issues/comments?sort=updated&direction=asc&since=2026-10-06T12:00:00Z", "[]");
    {
        /* #6 opened while the pass goes, after its fetch: a git whose fetch leaves refs/pull/6/head out. The
           repository stops there, #6 not made, and the next pass makes it */
        char* late = aw_format("%s/late-git", root);
        FILE* f = fopen(late, "w");
        fprintf(f, "#!/bin/sh\ngit \"$@\" || exit\nd= f=\n"
                   "for a in \"$@\"; do case \"$a\" in --git-dir=*) d=$a ;; fetch) f=1 ;; esac; done\n"
                   "if [ -n \"$f\" ]; then git \"$d\" update-ref -d refs/pull/6/head; fi\n");
        fclose(f);
        chmod(late, 0755);
        snprintf(c.git, sizeof c.git, "%s", late);
        CHECK(pass(&c, state, NULL) == 1);
        CHECK(game && game->nissues == 5 &&
              next_of(state) == 6);
        snprintf(c.git, sizeof c.git, "git");
        free(late);
    }
    CHECK(pass(&c, state, NULL) == 0);
    if (game && game->nissues == 10) {
        Issue* is = game->issues;
        char *theirs = rev("gh", "game", "refs/pull/6/head"),
             *ours = rev("fj", "game", "refs/heads/accordwimsy/pull/6");
        CHECK(is[5].pull && !strcmp(is[5].state, "open") && !strcmp(is[5].head, "accordwimsy/pull/6") &&
              !strcmp(is[5].base, "main") && is[5].nlabels == 1 && is[5].labels[0] == game->labels[0].id);
        CHECK(theirs[0] && !strcmp(theirs, ours));
        CHECK(strstr(is[5].body, "from `eve:faster` into `main`, open.\n\nPull 6.") &&
              !strstr(is[5].body, "as an issue"));
        CHECK(is[6].pull && !is[6].merged && !strcmp(is[6].state, "closed") && !has_branch(game, "accordwimsy/pull/7"));
        CHECK(!is[7].pull && !strcmp(is[7].state, "closed") &&
              strstr(is[7].body, "into `old-release`, closed. Made here as an issue: the branch it went into, "
                                 "old-release, is not on GitHub any more. Its changes: "
                                 "https://github.com/org/game/pull/8/files\n\nPull 8."));
        CHECK(!is[8].pull && !strcmp(is[8].state, "open") &&
              strstr(is[8].body, "Made here as an issue: its head is not on GitHub."));
        CHECK(is[9].pull && !is[9].merged && !strcmp(is[9].state, "closed") &&
              !has_branch(game, "accordwimsy/pull/10"));
        free(theirs);
        free(ours);
    } else
        CHECK(!"#6 to #10 made");
    CHECK(pull_state_of(state, "6") && !strcmp(pull_state_of(state, "6"), "open"));
    CHECK(pull_state_of(state, "7") && !strcmp(pull_state_of(state, "7"), "closed"));
    CHECK(pull_state_of(state, "10") && !strcmp(pull_state_of(state, "10"), "closed"));
    CHECK(!pull_state_of(state, "8") && !pull_state_of(state, "9"));
    gh_refs = refs("gh", "game");
    fj_refs = refs("fj", "game");
    CHECK(!strcmp(gh_refs, fj_refs));
    free(gh_refs);
    free(fj_refs);

    /* #7 reopened on GitHub: reopened here from its head, pushed again; #6, not updated, keeps its branch through the
       pass's prune of the branches GitHub has not */
    issues_since("2026-10-07T05:00:00Z", 1, pull_entry(7, "Try this", "open", NULL, "2026-10-08T01:00:00Z", "[]"));
    CHECK(pass(&c, state, NULL) == 0);
    if (game && game->nissues == 10) {
        char *theirs = rev("gh", "game", "refs/pull/6/head"),
             *ours = rev("fj", "game", "refs/heads/accordwimsy/pull/6");
        CHECK(!strcmp(game->issues[6].state, "open") && has_branch(game, "accordwimsy/pull/7"));
        CHECK(theirs[0] && !strcmp(theirs, ours));
        free(theirs);
        free(ours);
    }
    CHECK(pull_state_of(state, "7") && !strcmp(pull_state_of(state, "7"), "open"));

    /* the Forgejo closes #7 under the sync, its branch deleted, and #6 stays open with its branch gone: the next
       pass, nothing new on GitHub, pushes both heads again and reopens #7 */
    CHECK(!quiet("git --git-dir=%s/fj/org/game.git update-ref -d refs/heads/accordwimsy/pull/7", root));
    CHECK(!quiet("git --git-dir=%s/fj/org/game.git update-ref -d refs/heads/accordwimsy/pull/6", root));
    if (game && game->nissues == 10) {
        free(game->issues[6].state);
        game->issues[6].state = aw_strdup("closed");
    }
    issues_since("2026-10-08T01:00:00Z", 0);
    CHECK(pass(&c, state, NULL) == 0);
    CHECK(game && game->nissues == 10 && !strcmp(game->issues[6].state, "open") &&
          has_branch(game, "accordwimsy/pull/7"));
    {
        char *theirs = rev("gh", "game", "refs/pull/6/head"),
             *ours = rev("fj", "game", "refs/heads/accordwimsy/pull/6");
        CHECK(game && !strcmp(game->issues[5].state, "open") && theirs[0] && !strcmp(theirs, ours));
        free(theirs);
        free(ours);
    }

    /* #6 pushed to and retitled, #7 closed again: the branch moved, the title too; #7's branch gone */
    CHECK(!sh("cd %s/work && git switch --quiet faster && git commit --quiet --allow-empty -m 'faster, again' && "
              "git switch --quiet main && git push --quiet origin faster:refs/pull/6/head",
              root));
    issues_since("2026-10-08T01:00:00Z", 2,
                 pull_entry(6, "Faster loading, all of it", "open", NULL, "2026-10-09T01:00:00Z", "[]"),
                 pull_entry(7, "Try this", "closed", NULL, "2026-10-09T02:00:00Z", "[]"));
    CHECK(pass(&c, state, NULL) == 0);
    if (game && game->nissues == 10) {
        char *theirs = rev("gh", "game", "refs/pull/6/head"),
             *ours = rev("fj", "game", "refs/heads/accordwimsy/pull/6");
        CHECK(!strcmp(game->issues[5].title, "Faster loading, all of it") && game->issues[5].nlabels == 0);
        CHECK(theirs[0] && !strcmp(theirs, ours));
        CHECK(!strcmp(game->issues[6].state, "closed") && !has_branch(game, "accordwimsy/pull/7"));
        free(theirs);
        free(ours);
    }

    /* #6 merged on GitHub: marked merged here by the merge commit main now holds, its branch gone */
    CHECK(!sh("cd %s/work && git merge --quiet --no-ff -m 'Merge #6' faster && git push --quiet origin main", root));
    {
        char* merged6 = rev("gh", "game", "refs/heads/main");
        github_pull(6, "eve:faster", "main", merged6);
        issues_since("2026-10-09T02:00:00Z", 1,
                     pull_entry(6, "Faster loading, all of it", "closed", "2026-10-10T01:00:00Z",
                                "2026-10-10T01:00:00Z", "[]"));
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(game && game->nissues == 10 && game->issues[5].merged && !strcmp(game->issues[5].merge, merged6) &&
              !strcmp(game->issues[5].state, "closed") && !has_branch(game, "accordwimsy/pull/6"));
        CHECK(pull_state_of(state, "6") && !strcmp(pull_state_of(state, "6"), "merged"));
        free(merged6);
    }

    /* state.json saying open where the Forgejo has #2 merged and #10 closed: #2 recorded merged, #10 reopened from its
       head */
    {
        cJSON* pulls = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game"), "pulls");
        cJSON_ReplaceItemInObjectCaseSensitive(pulls, "2", cJSON_CreateString("open"));
        cJSON_ReplaceItemInObjectCaseSensitive(pulls, "10", cJSON_CreateString("open"));
        issues_since("2026-10-10T01:00:00Z", 0);
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(pull_state_of(state, "2") && !strcmp(pull_state_of(state, "2"), "merged") && game &&
              game->issues[1].merged && !strcmp(game->issues[1].state, "closed"));
        CHECK(game && game->issues[9].pull && !strcmp(game->issues[9].state, "open") &&
              has_branch(game, "accordwimsy/pull/10"));
    }

    /* the freshness file: each repository GitHub lists, with its last good pass */
    {
        char *fresh = aw_format("%s/fresh", root), *text = slurp(fresh), *line = aw_format("game %ld\n", now_t);
        CHECK(strstr(text, line) && strstr(text, "empty "));
        free(line);
        free(text);
        /* GitHub lists empty no more: said once, its copy here left as it is, out of the freshness file; status
           says so, and game's last good pass */
        github("orgs/org/repos?type=all&sort=full_name",
               "[{\"name\":\"game\",\"private\":false,\"description\":\"A game\",\"default_branch\":\"main\","
               "\"html_url\":\"https://github.com/org/game\"}]");
        text = NULL;
        CHECK(pass_err(&c, state, &text) == 0);
        CHECK(strstr(text, "empty is not on GitHub any more") != NULL);
        free(text);
        CHECK(jnum(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "empty"),
                   "missing") == now_t);
        text = slurp(fresh);
        CHECK(strstr(text, "game ") && !strstr(text, "empty "));
        free(text);
        free(fresh);
        {
            char *command = aw_format("./accordwimsy status %s 2>&1", env), out[2048] = "", got[256];
            FILE* p = popen(command, "r");
            while (p && fgets(got, sizeof got, p)) strncat(out, got, sizeof out - strlen(out) - 1);
            CHECK(p && pclose(p) == 0);
            CHECK(strstr(out, "game: last good pass ") && strstr(out, "empty: not on GitHub since "));
            free(command);
        }
    }

    {
        /* GitHub lists game disabled (its access blocked, as by a takedown notice; its git answers 403): said once,
           left out of the pass and of the freshness file, its copy here as it is; listed enabled again, it is
           mirrored again */
        const char* game_json = "{\"name\":\"game\",\"private\":false,\"description\":\"A game\","
                                "\"default_branch\":\"main\",\"html_url\":\"https://github.com/org/game\"";
        char *fresh = aw_format("%s/fresh", root), *text = NULL;
        char* listing = aw_format("[%s,\"disabled\":true}]", game_json);
        github("orgs/org/repos?type=all&sort=full_name", listing);
        now_t += 600;
        CHECK(pass_err(&c, state, &text) == 0);
        CHECK(strstr(text, "game is disabled on GitHub (its access blocked, as by a takedown notice)") != NULL);
        free(text);
        CHECK(jnum(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game"),
                   "blocked") == now_t);
        text = slurp(fresh);
        CHECK(!strstr(text, "game "));
        free(text);
        text = NULL;
        now_t += 600;
        CHECK(pass_err(&c, state, &text) == 0);
        CHECK(!strstr(text ? text : "", "is disabled on GitHub"));
        free(text);
        {
            char *command = aw_format("./accordwimsy status %s 2>&1", env), out[2048] = "", got[256];
            FILE* p = popen(command, "r");
            while (p && fgets(got, sizeof got, p)) strncat(out, got, sizeof out - strlen(out) - 1);
            CHECK(p && pclose(p) == 0);
            CHECK(strstr(out, "game: disabled on GitHub since ") != NULL);
            free(command);
        }
        free(listing);
        listing = aw_format("[%s,\"disabled\":false}]", game_json);
        github("orgs/org/repos?type=all&sort=full_name", listing);
        now_t += 600;
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(!cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "game"), "blocked")));
        text = slurp(fresh);
        {
            char* line = aw_format("game %ld\n", now_t);
            CHECK(strstr(text, line) != NULL);
            free(line);
        }
        free(text);
        free(listing);
        free(fresh);
    }

    {
        /* the default branch rewritten on GitHub: for someone to see, on standard error, its old tip kept; then three
           of its four branches and tags gone in one pass, as someone deleting everything would */
        char* err;
        CHECK(!sh("cd %s/work && git switch --quiet --orphan rewritten && "
                  "git commit --quiet --allow-empty -m rewritten && git push --quiet --force origin rewritten:main && "
                  "git switch --quiet main",
                  root));
        now_t += 600;
        CHECK(pass_err(&c, state, &err) == 0);
        CHECK(strstr(err, "game: the default branch main was rewritten on GitHub (a force-push): its old tip "));
        free(err);
        CHECK(!sh("git --git-dir=%s/gh/org/game.git update-ref -d refs/heads/topic && git --git-dir=%s/gh/org/game.git "
                  "update-ref -d refs/tags/v1 && git --git-dir=%s/gh/org/game.git update-ref -d refs/tags/old",
                  root, root, root));
        now_t += 600;
        CHECK(pass_err(&c, state, &err) == 0);
        CHECK(strstr(err, "game: 3 branches and tags gone from GitHub in one pass, 1 left there: each stays here "));
        free(err);
    }

    /* releases. tools on GitHub: tags v1 to v4 and pr-5; releases v1, v2 (named, its text with a CRLF), v3 (a
       pre-release, two files), a draft and pr-5. The rules: tools's 2 newest v*, and a repository GitHub does not
       list. game, which no rule names, keeps its Releases tab off */
    {
        AwConfig rc_;
        char *err, *part = aw_format("%s/release.part", c.state);
        Repo* tools;
        Release* rel;
        struct stat st;
        int w0, d0, u0;
        CHECK(!sh("git init --bare --quiet %s/gh/org/tools.git && cd %s/work && git tag v2 && git tag v3 && "
                  "git tag v4 && git tag pr-5 && git push --quiet %s/gh/org/tools.git main v1 v2 v3 v4 pr-5",
                  root, root, root));
        github("orgs/org/repos?type=all&sort=full_name",
               "[{\"name\":\"game\",\"private\":false,\"description\":\"A game\",\"default_branch\":\"main\","
               "\"html_url\":\"https://github.com/org/game\"},{\"name\":\"tools\",\"private\":false,"
               "\"description\":\"Tools\",\"default_branch\":\"main\",\"html_url\":\"https://github.com/org/tools\"}]");
        github("repos/org/tools/labels?", "[]");
        github("repos/org/tools/issues?state=all&sort=updated&direction=asc", "[]");
        github("repos/org/tools/issues/comments?sort=updated&direction=asc", "[]");
        tools_releases(5, gh_release("v1", "One", "2026-10-01T10:00:00Z", "2026-10-01T10:00:00Z", 0, "", 1,
                                  gh_file(501, "a.txt", "abc", NULL)),
                       gh_release("v2", "Two", "2026-10-02T10:00:00Z", "2026-10-02T10:00:00Z", 0, "Notes\\r\\n2", 1,
                                  gh_file(502, "b.txt", "abc", NULL)),
                       gh_release("v3", NULL, "2026-10-03T10:00:00Z", "2026-10-03T10:00:00Z", 1, "", 2,
                                  gh_file(503, "c.txt", fox, NULL), gh_file(504, "d.txt", "", NULL)),
                       gh_release("beta-1", "Beta", NULL, "2026-10-03T11:00:00Z", 0, "", 0),
                       gh_release("pr-5", "Five", "2026-10-04T10:00:00Z", "2026-10-04T10:00:00Z", 0, "", 1,
                                  gh_file(505, "e.txt", "abc", NULL)));

        /* the first pass: v2 and v3 made here, oldest first, with their files, each fetched once and checked; the
           repository GitHub does not list said on stderr; the file fetched gone after */
        CHECK(!with_rules(&rc_, env, "tools:v*:2 nosuch:*", why, sizeof why) && rc_.rules == 2);
        CHECK(pass_err(&rc_, state, &err) == 0);
        CHECK(strstr(err,
                     "ACCORDWIMSY_RELEASES names nosuch, which GitHub does not list in org: its rule brings nothing"));
        free(err);
        tools = repo_of("tools");
        CHECK(tools && tools->releases && game && !game->releases);
        CHECK(tools && tools->nrels == 2 && !strcmp(tools->rels[0].tag, "v2") && !strcmp(tools->rels[1].tag, "v3"));
        CHECK(!release_tagged(tools, "v1") && !release_tagged(tools, "pr-5") && !release_tagged(tools, "beta-1"));
        rel = release_tagged(tools, "v2");
        CHECK(rel && !strcmp(rel->name, "Two") && !rel->prerelease &&
              !strcmp(rel->body, "> From GitHub: [v2](https://github.com/org/tools/releases/tag/v2), published by "
                                 "**@ada** on 2026-10-02.\n\nNotes\r\n2"));
        CHECK(rel && rel->nfiles == 1 && file_named(rel, "b.txt") && !strcmp(file_named(rel, "b.txt")->data, "abc"));
        rel = release_tagged(tools, "v3");
        CHECK(rel && !strcmp(rel->name, "v3") && rel->prerelease &&
              !strcmp(rel->body, "> From GitHub: [v3](https://github.com/org/tools/releases/tag/v3), published by "
                                 "**@ada** on 2026-10-03."));
        CHECK(rel && rel->nfiles == 2 && file_named(rel, "c.txt") && !strcmp(file_named(rel, "c.txt")->data, fox) &&
              file_named(rel, "d.txt") && !strcmp(file_named(rel, "d.txt")->data, ""));
        CHECK(downloads == 3 && uploads == 3 && stat(part, &st) != 0);
        CHECK(kept_release(state, "v2") && kept_release(state, "v3") && !kept_release(state, "v1"));

        /* nothing changed: nothing written for the releases, nothing fetched */
        CHECK(!with_rules(&rc_, env, "tools:v*:2", why, sizeof why));
        w0 = writes_total();
        d0 = downloads;
        CHECK(pass_err(&rc_, state, &err) == 0 && !strcmp(err, ""));
        free(err);
        CHECK(writes_total() - w0 == 2 && downloads == d0); /* each repository's PATCH, as every pass */

        /* v4 published, v3 edited and its c.txt another file now, a file of v3's here GitHub has not: v4 made, v2
           deleted as the rules pick it no more, v3 edited, its c.txt sent again and the stray file deleted; d.txt,
           the same, not fetched again */
        CHECK(!sh("cd %s/work && git push --quiet %s/gh/org/tools.git v4", root, root));
        rel = release_tagged(tools, "v3");
        rel->files[rel->nfiles].id = next_id++;
        snprintf(rel->files[rel->nfiles].name, sizeof rel->files[0].name, "x.txt");
        rel->files[rel->nfiles++].data = aw_strdup("stray");
        tools_releases(4, gh_release("v1", "One", "2026-10-01T10:00:00Z", "2026-10-01T10:00:00Z", 0, "", 1,
                                  gh_file(501, "a.txt", "abc", NULL)),
                       gh_release("v2", "Two", "2026-10-02T10:00:00Z", "2026-10-02T10:00:00Z", 0, "Notes\\r\\n2", 1,
                                  gh_file(502, "b.txt", "abc", NULL)),
                       gh_release("v3", NULL, "2026-10-03T10:00:00Z", "2026-10-06T10:00:00Z", 1, "Fixed", 2,
                                  gh_file(506, "c.txt", "abc", NULL), gh_file(504, "d.txt", "", NULL)),
                       gh_release("v4", "Four", "2026-10-05T10:00:00Z", "2026-10-05T10:00:00Z", 0, "", 1,
                                  gh_file(507, "f.txt", "abc", NULL)));
        d0 = downloads;
        CHECK(pass(&rc_, state, NULL) == 0);
        CHECK(!release_tagged(tools, "v2") && !kept_release(state, "v2") && release_tagged(tools, "v4"));
        rel = release_tagged(tools, "v4");
        CHECK(rel && rel->nfiles == 1 && file_named(rel, "f.txt") && !strcmp(file_named(rel, "f.txt")->data, "abc"));
        rel = release_tagged(tools, "v3");
        CHECK(rel && strstr(rel->body, "on 2026-10-03.\n\nFixed") && rel->nfiles == 2 && !file_named(rel, "x.txt"));
        CHECK(rel && file_named(rel, "c.txt") && !strcmp(file_named(rel, "c.txt")->data, "abc") &&
              file_named(rel, "d.txt"));
        CHECK(downloads - d0 == 2);

        /* a file whose SHA-256 is not GitHub's: not sent, said on stderr, the repository stopped; sent once it is */
        tools_releases(4, gh_release("v1", "One", "2026-10-01T10:00:00Z", "2026-10-01T10:00:00Z", 0, "", 1,
                                  gh_file(501, "a.txt", "abc", NULL)),
                       gh_release("v2", "Two", "2026-10-02T10:00:00Z", "2026-10-02T10:00:00Z", 0, "Notes\\r\\n2", 1,
                                  gh_file(502, "b.txt", "abc", NULL)),
                       gh_release("v3", NULL, "2026-10-03T10:00:00Z", "2026-10-06T10:00:00Z", 1, "Fixed", 2,
                                  gh_file(506, "c.txt", "abc", NULL), gh_file(504, "d.txt", "", NULL)),
                       gh_release("v4", "Four", "2026-10-05T10:00:00Z", "2026-10-05T10:00:00Z", 0, "", 2,
                                  gh_file(507, "f.txt", "abc", NULL), gh_file(508, "g.txt", "abc", digest_of(fox))));
        CHECK(pass_err(&rc_, state, &err) == 1);
        CHECK(strstr(err, "tools: release v4: g.txt came with a SHA-256 that is not GitHub's (d7a8fbb3"));
        free(err);
        CHECK(!file_named(release_tagged(tools, "v4"), "g.txt") && stat(part, &st) != 0);
        tools_releases(4, gh_release("v1", "One", "2026-10-01T10:00:00Z", "2026-10-01T10:00:00Z", 0, "", 1,
                                  gh_file(501, "a.txt", "abc", NULL)),
                       gh_release("v2", "Two", "2026-10-02T10:00:00Z", "2026-10-02T10:00:00Z", 0, "Notes\\r\\n2", 1,
                                  gh_file(502, "b.txt", "abc", NULL)),
                       gh_release("v3", NULL, "2026-10-03T10:00:00Z", "2026-10-06T10:00:00Z", 1, "Fixed", 2,
                                  gh_file(506, "c.txt", "abc", NULL), gh_file(504, "d.txt", "", NULL)),
                       gh_release("v4", "Four", "2026-10-05T10:00:00Z", "2026-10-05T10:00:00Z", 0, "", 2,
                                  gh_file(507, "f.txt", "abc", NULL), gh_file(508, "g.txt", "abc", NULL)));
        CHECK(pass(&rc_, state, NULL) == 0);
        CHECK(file_named(release_tagged(tools, "v4"), "g.txt"));

        /* v5 published, its tag not fetched yet: it waits for the next pass, and v3, which it pushes out of the 2
           newest, stays until v5 is here */
        tools_releases(5, gh_release("v1", "One", "2026-10-01T10:00:00Z", "2026-10-01T10:00:00Z", 0, "", 1,
                                  gh_file(501, "a.txt", "abc", NULL)),
                       gh_release("v2", "Two", "2026-10-02T10:00:00Z", "2026-10-02T10:00:00Z", 0, "Notes\\r\\n2", 1,
                                  gh_file(502, "b.txt", "abc", NULL)),
                       gh_release("v3", NULL, "2026-10-03T10:00:00Z", "2026-10-06T10:00:00Z", 1, "Fixed", 2,
                                  gh_file(506, "c.txt", "abc", NULL), gh_file(504, "d.txt", "", NULL)),
                       gh_release("v4", "Four", "2026-10-05T10:00:00Z", "2026-10-05T10:00:00Z", 0, "", 2,
                                  gh_file(507, "f.txt", "abc", NULL), gh_file(508, "g.txt", "abc", NULL)),
                       gh_release("v5", "Five", "2026-10-07T10:00:00Z", "2026-10-07T10:00:00Z", 0, "", 1,
                                  gh_file(509, "h.txt", fox, NULL)));
        CHECK(pass(&rc_, state, NULL) == 0);
        CHECK(!release_tagged(tools, "v5") && release_tagged(tools, "v3") && release_tagged(tools, "v4"));
        CHECK(!sh("cd %s/work && git tag v5 && git push --quiet %s/gh/org/tools.git v5", root, root));
        CHECK(pass(&rc_, state, NULL) == 0);
        CHECK(release_tagged(tools, "v5") && !release_tagged(tools, "v3") && release_tagged(tools, "v4"));

        /* v5 deleted on GitHub, its tag left: v3 is among the 2 newest again, made again with its files; v5 stays
           the grace, said by status, and is deleted after it */
        tools_releases(4, gh_release("v1", "One", "2026-10-01T10:00:00Z", "2026-10-01T10:00:00Z", 0, "", 1,
                                  gh_file(501, "a.txt", "abc", NULL)),
                       gh_release("v2", "Two", "2026-10-02T10:00:00Z", "2026-10-02T10:00:00Z", 0, "Notes\\r\\n2", 1,
                                  gh_file(502, "b.txt", "abc", NULL)),
                       gh_release("v3", NULL, "2026-10-03T10:00:00Z", "2026-10-06T10:00:00Z", 1, "Fixed", 2,
                                  gh_file(506, "c.txt", "abc", NULL), gh_file(504, "d.txt", "", NULL)),
                       gh_release("v4", "Four", "2026-10-05T10:00:00Z", "2026-10-05T10:00:00Z", 0, "", 2,
                                  gh_file(507, "f.txt", "abc", NULL), gh_file(508, "g.txt", "abc", NULL)));
        now_t += 600;
        CHECK(pass(&rc_, state, NULL) == 0);
        rel = release_tagged(tools, "v3");
        CHECK(rel && rel->nfiles == 2 && release_tagged(tools, "v5") && release_tagged(tools, "v4"));
        CHECK(jnum(kept_release(state, "v5"), "gone") == now_t);
        {
            char *command = aw_format("./accordwimsy status %s/rules.env 2>&1", root), out[4096] = "", got[256];
            FILE* p = popen(command, "r");
            while (p && fgets(got, sizeof got, p)) strncat(out, got, sizeof out - strlen(out) - 1);
            CHECK(p && pclose(p) == 0);
            CHECK(strstr(out, "  release v5: gone from GitHub since ") != NULL);
            free(command);
        }
        now_t += 7 * 86400L;
        CHECK(pass(&rc_, state, NULL) == 0);
        CHECK(!release_tagged(tools, "v5") && !kept_release(state, "v5") && release_tagged(tools, "v3"));

        /* state.json's releases lost: each release here taken back, its files by their size, nothing fetched or sent */
        cJSON_DeleteItemFromObjectCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(state, "repos"), "tools"), "releases");
        d0 = downloads;
        u0 = uploads;
        w0 = writes_total();
        CHECK(pass(&rc_, state, NULL) == 0);
        CHECK(downloads == d0 && uploads == u0 && writes_total() - w0 == 4 && tools->nrels == 2);
        CHECK(jnum(cJSON_GetObjectItemCaseSensitive(kept_release(state, "v4"), "assets"), "g.txt") == 508);

        /* v4 deleted on the Forgejo and made again by hand, its g.txt another file: taken back, g.txt by its size,
           sent again; f.txt, of GitHub's size, kept */
        rel = release_tagged(tools, "v4");
        rel->id = next_id++;
        free(file_named(rel, "g.txt")->data);
        file_named(rel, "g.txt")->data = aw_strdup("not g");
        u0 = uploads;
        CHECK(pass(&rc_, state, NULL) == 0);
        rel = release_tagged(tools, "v4");
        CHECK(rel && rel->nfiles == 2 && !strcmp(file_named(rel, "g.txt")->data, "abc") && uploads - u0 == 1);
        CHECK(jnum(kept_release(state, "v4"), "id") == rel->id);
        free(part);
    }

    /* RFC 3339 times: a zone, an offset, a fraction; what is none */
    CHECK(aw_epoch("1970-01-01T00:00:00Z") == 0 && aw_epoch("2000-03-01T00:00:00Z") == 951868800L);
    CHECK(aw_epoch("2026-10-01T08:00:00.123-03:00") == aw_epoch("2026-10-01T11:00:00Z") &&
          aw_epoch("2026-10-01T13:30:00+02:30") == aw_epoch("2026-10-01T11:00:00Z"));
    CHECK(aw_epoch("2026-10-01") == -1 && aw_epoch("2026-10-01T11:00:00") == -1 &&
          aw_epoch("2026-13-01T00:00:00Z") == -1 && aw_epoch("2026-10-01T11:00:00Zx") == -1 && aw_epoch(NULL) == -1);

    /* a repository made again by the Forgejo's migration, then adopted. port on GitHub: #1 an issue, #2 merged from
       its own branch, #3 deleted there, #4 open from eve's fork, #5 open from its own branch, #6 a fork's closed; three
       comments, two of them cy's on #1, the first edited after the second (GitHub lists them by when edited, the
       migration makes them by when made). The copy the program made first is moved aside */
    {
        char *err, *merge, stamp[32], *aside;
        const cJSON *st, *pulls, *heads, *kept;
        Repo* port;
        int w0;
        CHECK(!sh("git init --bare --quiet %s/gh/org/port.git && git init --quiet -b main %s/wp && cd %s/wp && "
                  "git commit --quiet --allow-empty -m base && git switch --quiet -c fix && "
                  "git commit --quiet --allow-empty -m fix && git switch --quiet main && "
                  "git merge --quiet --no-ff -m 'Merge #2' fix && git switch --quiet -c topic2 && "
                  "git commit --quiet --allow-empty -m t2 && git switch --quiet -c feat main && "
                  "git commit --quiet --allow-empty -m e1 && git switch --quiet -c patch main && "
                  "git commit --quiet --allow-empty -m p1 && git switch --quiet main && "
                  "git push --quiet %s/gh/org/port.git main fix topic2 fix:refs/pull/2/head feat:refs/pull/4/head "
                  "topic2:refs/pull/5/head patch:refs/pull/6/head",
                  root, root, root, root));
        merge = rev("gh", "port", "refs/heads/main");
        github("orgs/org/repos?type=all&sort=full_name",
               "[{\"name\":\"game\",\"private\":false,\"description\":\"A game\",\"default_branch\":\"main\","
               "\"html_url\":\"https://github.com/org/game\"},{\"name\":\"tools\",\"private\":false,"
               "\"description\":\"Tools\",\"default_branch\":\"main\",\"html_url\":\"https://github.com/org/tools\"},"
               "{\"name\":\"port\",\"private\":false,\"description\":\"A port\",\"default_branch\":\"main\","
               "\"html_url\":\"https://github.com/org/port\"}]");
        github("repos/org/port", "{\"name\":\"port\",\"private\":false,\"description\":\"A port\"}");
        github("repos/org/port/labels?", "[]");
        port_issues(NULL, 5, port_entry(1, "First", "open", "ada", 1001, "First.", "2026-10-01T10:00:00Z", NULL),
                    port_entry(2, "Fix", "closed", "bob", 1002, "Fixes it.", "2026-10-02T10:00:00Z",
                               "2026-10-02T10:00:00Z"),
                    port_entry(4, "Feature", "open", "eve", 1005, "A feature.", "2026-10-04T10:00:00Z", ""),
                    port_entry(5, "Topic two", "open", "ada", 1001, "Two.", "2026-10-05T10:00:00Z", ""),
                    port_entry(6, "Patch", "closed", "eve", 1005, "A patch.", "2026-10-06T10:00:00Z", ""));
        port_pull(2, "org/port", "fix", merge);
        port_pull(4, "eve/port", "feat", NULL);
        port_pull(5, "org/port", "topic2", NULL);
        port_pull(6, "eve/port", "patch-1", NULL);
        github("repos/org/port/pulls?state=all",
               "[{\"number\":2,\"head\":{\"repo\":{\"full_name\":\"org/port\"}},"
               "\"base\":{\"repo\":{\"full_name\":\"org/port\"}}},"
               "{\"number\":4,\"head\":{\"repo\":{\"full_name\":\"eve/port\"}},"
               "\"base\":{\"repo\":{\"full_name\":\"org/port\"}}},"
               "{\"number\":5,\"head\":{\"repo\":{\"full_name\":\"org/port\"}},"
               "\"base\":{\"repo\":{\"full_name\":\"org/port\"}}},"
               "{\"number\":6,\"head\":{\"repo\":{\"full_name\":\"eve/port\"}},"
               "\"base\":{\"repo\":{\"full_name\":\"org/port\"}}}]");
        port_comments(NULL, 3,
                      port_comment(2002, 1, "cy", 1003, "Still.", "2026-10-01T12:00:00Z", "2026-10-01T12:00:00Z"),
                      port_comment(2001, 1, "cy", 1003, "Same here.", "2026-10-01T11:00:00Z", "2026-10-01T13:00:00Z"),
                      port_comment(2003, 4, "ada", 1001, "Nice.", "2026-10-04T11:00:00Z", "2026-10-04T11:00:00Z"));
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(repo_of("port") && !repo_of("port")->migrated && repo_of("port")->nissues == 6);

        /* migrated: the bot's copy aside, archived and private; the Forgejo's migration in its place, adopted */
        stamp_of(now_t, stamp);
        aside = aw_format("port-bot-%s", stamp);
        CHECK(act(&c, state, aw_migrate, "port", &err) == 0 && !strcmp(err, ""));
        free(err);
        CHECK(repo_of(aside) && repo_of(aside)->archived && repo_of(aside)->private_ && !repo_of(aside)->migrated);
        port = repo_of("port");
        CHECK(port && port->migrated && port->nissues == 6 && port->issues[2].gone && port->ncomments == 3);
        st = port_of(state);
        pulls = cJSON_GetObjectItemCaseSensitive(st, "pulls");
        heads = cJSON_GetObjectItemCaseSensitive(st, "heads");
        kept = cJSON_GetObjectItemCaseSensitive(st, "comments");
        CHECK(jnum(st, "next") == 7 && jnum(st, "native") == 6 && !jstr(st, "issues_since") &&
              !jstr(st, "comments_since"));
        CHECK(!strcmp(jstr(pulls, "2"), "merged") && !strcmp(jstr(pulls, "4"), "open") &&
              !strcmp(jstr(pulls, "5"), "open") && !strcmp(jstr(pulls, "6"), "closed") &&
              cJSON_GetArraySize(pulls) == 4);
        CHECK(!strcmp(jstr(heads, "2"), "fix") && !strcmp(jstr(heads, "4"), "eve/feat") &&
              !strcmp(jstr(heads, "5"), "topic2") && !strcmp(jstr(heads, "6"), ""));
        CHECK(port && jnum(cJSON_GetObjectItemCaseSensitive(kept, "2001"), "id") == port->comments[0].id &&
              jnum(cJSON_GetObjectItemCaseSensitive(kept, "2002"), "id") == port->comments[1].id &&
              jnum(cJSON_GetObjectItemCaseSensitive(kept, "2003"), "id") == port->comments[2].id &&
              jbool(cJSON_GetObjectItemCaseSensitive(kept, "2003"), "native"));
        CHECK(!strcmp(jstr(cJSON_GetObjectItemCaseSensitive(st, "seen"), "6"), "2026-10-06T10:00:00Z") &&
              !jstr(cJSON_GetObjectItemCaseSensitive(st, "seen"), "3"));

        /* refused: a migration's made again; a copy no migration made adopted */
        CHECK(act(&c, state, aw_migrate, "port", &err) == 1 &&
              strstr(err, "port: the Forgejo's was made by a migration already"));
        free(err);
        CHECK(act(&c, state, aw_adopt, "game", &err) == 1 &&
              strstr(err, "game: the Forgejo's was not made by a migration"));
        free(err);

        /* the next pass reads all of GitHub's once: nothing written but the comment the migration had not, made by
           the bot; and the branch the migration fetched eve's head into is no branch GitHub has gone, kept past the
           grace */
        port_comments(NULL, 4,
                      port_comment(2002, 1, "cy", 1003, "Still.", "2026-10-01T12:00:00Z", "2026-10-01T12:00:00Z"),
                      port_comment(2001, 1, "cy", 1003, "Same here.", "2026-10-01T11:00:00Z", "2026-10-01T13:00:00Z"),
                      port_comment(2003, 4, "ada", 1001, "Nice.", "2026-10-04T11:00:00Z", "2026-10-04T11:00:00Z"),
                      port_comment(2004, 5, "bob", 1002, "Late.", "2026-10-07T09:00:00Z", "2026-10-07T09:00:00Z"));
        w0 = writes_total();
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(writes_total() - w0 == 4); /* each repository's PATCH, and the comment */
        CHECK(port->ncomments == 4 && port->comments[3].issue == 5 &&
              !strncmp(port->comments[3].body, "> From GitHub: **@bob** on 2026-10-07", 37));
        CHECK(!strcmp(jstr(port_of(state), "issues_since"), "2026-10-06T10:00:00Z") &&
              !strcmp(jstr(port_of(state), "comments_since"), "2026-10-07T09:00:00Z"));
        /* the branches the migration's open pull requests are made from are no branches GitHub has gone */
        CHECK(!cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(port_of(state), "gone"),
                                                "refs/heads/eve/feat"));
        port_issues("2026-10-06T10:00:00Z", 1,
                    port_entry(6, "Patch", "closed", "eve", 1005, "A patch.", "2026-10-06T10:00:00Z", ""));
        port_comments("2026-10-07T09:00:00Z", 1,
                      port_comment(2004, 5, "bob", 1002, "Late.", "2026-10-07T09:00:00Z", "2026-10-07T09:00:00Z"));
        now_t += 8 * 86400L;
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(has_branch(port, "eve/feat") && has_branch(port, "topic2"));

        /* #4 pushed to and retitled, cy's first comment edited: the branch the migration made moved, the texts
           GitHub's alone, as the Forgejo shows their GitHub authors */
        CHECK(!sh("cd %s/wp && git switch --quiet feat && git commit --quiet --allow-empty -m e2 && "
                  "git switch --quiet main && git push --quiet --force %s/gh/org/port.git feat:refs/pull/4/head",
                  root, root));
        port_issues("2026-10-06T10:00:00Z", 2,
                    port_entry(6, "Patch", "closed", "eve", 1005, "A patch.", "2026-10-06T10:00:00Z", ""),
                    port_entry(4, "Feature, better", "open", "eve", 1005, "A feature.", "2026-10-08T10:00:00Z", ""));
        port_comments("2026-10-07T09:00:00Z", 2,
                      port_comment(2004, 5, "bob", 1002, "Late.", "2026-10-07T09:00:00Z", "2026-10-07T09:00:00Z"),
                      port_comment(2001, 1, "cy", 1003, "Same here, twice.", "2026-10-01T11:00:00Z",
                                   "2026-10-08T11:00:00Z"));
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(issue_of(port, 4) && !strcmp(issue_of(port, 4)->title, "Feature, better") &&
              !strcmp(issue_of(port, 4)->body, "A feature."));
        {
            char *here = rev("fj", "port", "refs/heads/eve/feat"), *there = rev("gh", "port", "refs/pull/4/head");
            CHECK(*here && !strcmp(here, there));
            free(here);
            free(there);
        }
        CHECK(!strcmp(port->comments[0].body, "Same here, twice."));

        /* #4 closed, #6 (a fork's, closed when it came) reopened, #1 edited: #4 closed here, its branch gone; #6 stays
           closed, said; #1's text GitHub's alone */
        port_issues("2026-10-08T10:00:00Z", 3,
                    port_entry(4, "Feature, better", "closed", "eve", 1005, "A feature.", "2026-10-09T10:00:00Z", ""),
                    port_entry(6, "Patch", "open", "eve", 1005, "A patch.", "2026-10-09T11:00:00Z", ""),
                    port_entry(1, "First", "open", "ada", 1001, "First, edited.", "2026-10-09T12:00:00Z", NULL));
        port_comments("2026-10-08T11:00:00Z", 0);
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(!strcmp(issue_of(port, 4)->state, "closed") && !has_branch(port, "eve/feat") &&
              !strcmp(jstr(cJSON_GetObjectItemCaseSensitive(port_of(state), "pulls"), "4"), "closed"));
        CHECK(!strcmp(issue_of(port, 6)->state, "closed") &&
              !strcmp(jstr(cJSON_GetObjectItemCaseSensitive(port_of(state), "pulls"), "6"), "closed"));
        CHECK(!strcmp(issue_of(port, 1)->body, "First, edited."));

        /* a new one on GitHub: made by the bot, saying its GitHub author */
        port_issues("2026-10-09T12:00:00Z", 1,
                    port_entry(7, "Seventh", "open", "cy", 1003, "Seven.", "2026-10-10T10:00:00Z", NULL));
        CHECK(pass(&c, state, NULL) == 0);
        CHECK(issue_of(port, 7) &&
              strstr(issue_of(port, 7)->body,
                     "> From GitHub: [#7](https://github.com/org/port/issues/7), opened by **@cy**"));

        /* adopted again, the Forgejo missing GitHub's #5 and #7 the bot's: refused, said, the state as it was */
        port->issues[4].gone = 1;
        CHECK(act(&c, state, aw_adopt, "port", &err) == 1 && strstr(err, "#7 has no GitHub author") &&
              strstr(err, "GitHub's #5 is not here") && strstr(err, "nothing adopted"));
        free(err);
        port->issues[4].gone = 0;
        /* the numbers right, but the comments not: the bot's has no GitHub author, and one of the migration's whose
           time is not GitHub's matches none; refused, as the next pass would make GitHub's again beside them */
        port->issues[6].author_id = 1003;
        snprintf(port->issues[6].author, sizeof port->issues[6].author, "cy");
        snprintf(port->comments[1].created, sizeof port->comments[1].created, "2026-10-01T09:00:01-03:00");
        CHECK(act(&c, state, aw_adopt, "port", &err) == 1 &&
              strstr(err, "port: 2 of the Forgejo's comments match none of GitHub's (") &&
              strstr(err, "the comment 2002 of #5 has no GitHub author") == NULL &&
              strstr(err, " of #5 has no GitHub author") &&
              strstr(err, " of #1, @cy's at 2026-10-01T09:00:01-03:00, is none of GitHub's"));
        free(err);
        port->issues[6].author_id = 0;
        port->issues[6].author[0] = 0;
        CHECK(jnum(port_of(state), "next") == 8 && jnum(port_of(state), "native") == 6);
        free(aside);
        free(merge);
    }

    /* a Forgejo whose next number is not GitHub's: said, the repository stopped, the state where it was */
    github("repos/org/game/issues?state=all&sort=updated&direction=asc&since=2026-10-10T01:00:00Z",
           "[{\"number\":11,\"title\":\"Eleven\",\"state\":\"open\",\"body\":\"11\","
           "\"html_url\":\"https://github.com/org/game/issues/11\",\"user\":{\"login\":\"ada\"},"
           "\"created_at\":\"2026-10-11T09:00:00Z\",\"updated_at\":\"2026-10-11T09:00:00Z\",\"labels\":[]}]");
    {
        char* err;
        skew = 1;
        CHECK(pass_err(&c, state, &err) == 1);
        CHECK(next_of(state) == 11 && strstr(err, "game: the Forgejo's issue numbers no longer match GitHub's"));
        free(err);
        CHECK(pass_err(&c, state, &err) == 1); /* said once: the next pass stops there again, quietly */
        CHECK(next_of(state) == 11 && !strcmp(err, ""));
        free(err);
        skew = 0;
    }

    /* the program itself, while another pass holds the lock: it says so and does nothing */
    {
        char *lock = aw_format("%s/lock", c.state), *command = aw_format("./accordwimsy sync %s 2>&1", env), line[256] = "";
        int fd = open(lock, O_RDWR | O_CREAT, 0600);
        struct flock whole;
        FILE* p;
        memset(&whole, 0, sizeof whole);
        whole.l_type = F_WRLCK;
        whole.l_whence = SEEK_SET;
        CHECK(fd >= 0 && !fcntl(fd, F_SETLK, &whole));
        p = popen(command, "r");
        CHECK(p && fgets(line, sizeof line, p) && strstr(line, "a pass is going already"));
        CHECK(p && pclose(p) == 0);
        close(fd);
        free(lock);
        free(command);
    }
    /* the usage, all of it read before the pipe closes: no command, an unknown one, a repository missing or no
       name, one too many */
    {
        static const char* const wrong[] = {"", " sink", " migrate", " adopt 'a/b'", " sync a b"};
        size_t i;
        for (i = 0; i < sizeof wrong / sizeof *wrong; ++i) {
            char *command = aw_format("./accordwimsy%s 2>&1", wrong[i]), out[1024] = "", got[256];
            FILE* p = popen(command, "r");
            while (p && fgets(got, sizeof got, p)) strncat(out, got, sizeof out - strlen(out) - 1);
            CHECK(strstr(out, "usage: accordwimsy sync|status [ENV FILE]\n") &&
                  strstr(out, "accordwimsy migrate|adopt REPOSITORY [ENV FILE]"));
            CHECK(p && WEXITSTATUS(pclose(p)) == 2);
            free(command);
        }
    }
    /* migrate while a pass holds the lock: said, not done, exit 1 */
    {
        char *lock = aw_format("%s/lock", c.state), *command = aw_format("./accordwimsy migrate port %s 2>&1", env),
             out[1024] = "", got[256];
        int fd = open(lock, O_RDWR | O_CREAT, 0600);
        struct flock whole;
        FILE* p;
        memset(&whole, 0, sizeof whole);
        whole.l_type = F_WRLCK;
        whole.l_whence = SEEK_SET;
        CHECK(fd >= 0 && !fcntl(fd, F_SETLK, &whole));
        p = popen(command, "r");
        while (p && fgets(got, sizeof got, p)) strncat(out, got, sizeof out - strlen(out) - 1);
        CHECK(strstr(out, "a pass is going already") != NULL);
        CHECK(p && WEXITSTATUS(pclose(p)) == 1);
        close(fd);
        free(lock);
        free(command);
    }

    sh("rm -rf %s", root);
    cJSON_Delete(state);
    free(merged2);
    free(env);
    printf("test_aw: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
