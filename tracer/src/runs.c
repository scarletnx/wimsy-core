/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include "runs.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openssl/evp.h>

int tr_sha256(const char* data, size_t n, char hex[65]) {
    static const char digits[] = "0123456789abcdef";
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0, i;
    if (!EVP_Digest(data, n, digest, &len, EVP_sha256(), NULL) || len != 32) return -1;
    for (i = 0; i < len; ++i) {
        hex[2 * i] = digits[digest[i] >> 4];
        hex[2 * i + 1] = digits[digest[i] & 15];
    }
    hex[64] = 0;
    return 0;
}

static void utc_of(double when, char out[24]) {
    time_t t = (time_t)when;
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, 24, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ---- what the log says ---- */

/* each line of log, past a "[  12.34] " stamp when it has one, given to each with its length; stops when each says 1 */
typedef int (*Line)(void* ctx, const char* s, size_t n);
static void each_line(const char* log, size_t n, Line each, void* ctx) {
    const char *at = log, *end = log + n;
    while (at < end) {
        const char *nl = memchr(at, '\n', (size_t)(end - at)), *stop = nl ? nl : end, *s = at;
        if (s < stop && *s == '[') {
            const char* close = memchr(s, ']', (size_t)(stop - s));
            if (close && close + 1 < stop && close[1] == ' ') s = close + 2;
        }
        if (each(ctx, s, (size_t)(stop - s))) return;
        at = stop + 1;
    }
}
static int starts(const char* s, size_t n, const char* with) {
    size_t k = strlen(with);
    return n >= k && !memcmp(s, with, k);
}

/* "run: started YYYY-MM-DD HH:MM:SS UTC" as YYYY-MM-DDTHH:MM:SSZ */
static int started_line(void* ctx, const char* s, size_t n) {
    char* out = ctx;
    if (!starts(s, n, "run: started ") || n < 13 + 23 || memcmp(s + 13 + 19, " UTC", 4)) return 0;
    memcpy(out, s + 13, 10);
    out[10] = 'T';
    memcpy(out + 11, s + 13 + 11, 8);
    out[19] = 'Z';
    out[20] = 0;
    return 1;
}

typedef struct {
    cJSON* fps;
    double window;
} Perf;
/* "perf: 59.8 frames a second over 5.0 s (...)": the value, and the first window's seconds */
static int perf_line(void* ctx, const char* s, size_t n) {
    Perf* p = ctx;
    char line[160], *end;
    double fps, window;
    const char* over;
    if (!starts(s, n, "perf: ") || n >= sizeof line) return 0;
    memcpy(line, s, n);
    line[n] = 0;
    fps = strtod(line + 6, &end);
    if (end == line + 6 || strncmp(end, " frames a second over ", 22)) return 0;
    over = end + 22;
    window = strtod(over, &end);
    if (end == over || window <= 0 || fps < 0) return 0;
    if (!p->window) p->window = window;
    cJSON_AddItemToArray(p->fps, cJSON_CreateNumber(fps));
    return 0;
}

/* ---- the machine ---- */

/* the system line, "'Some Linux' (Linux 6.1.0), Some CPU 9000, 12 threads, 32 GB RAM", into machine m */
static void system_of(cJSON* m, const char* system) {
    const char *open = system ? strchr(system, '(') : NULL, *close = open ? strstr(open, "), ") : NULL;
    const char *os = "other", *kind = "pc";
    char kernel[64] = "", cpu[128] = "";
    long threads = 0, ram = 0;
    if (open && close) {
        const char* space = memchr(open + 1, ' ', (size_t)(close - open - 1));
        size_t name = space ? (size_t)(space - open - 1) : (size_t)(close - open - 1);
        if (name == 5 && !strncmp(open + 1, "Linux", 5)) os = "linux";
        if (name == 7 && !strncmp(open + 1, "Windows", 7)) os = "windows";
        if (name == 7 && !strncmp(open + 1, "FreeBSD", 7)) os = "freebsd";
        if ((name == 6 && !strncmp(open + 1, "Darwin", 6)) || (name == 5 && !strncmp(open + 1, "macOS", 5)))
            os = "macos";
        if (space && (size_t)(close - space - 1) < sizeof kernel)
            snprintf(kernel, sizeof kernel, "%.*s", (int)(close - space - 1), space + 1);
        {
            const char *rest = close + 3, *comma = strstr(rest, ", ");
            const char* tail = comma;
            while (comma) { /* the processor is the text up to ", <n> threads" */
                char* end;
                long v = strtol(comma + 2, &end, 10);
                if (v > 0 && !strncmp(end, " threads", 8)) {
                    threads = v;
                    tail = comma;
                    if (!strncmp(end + 8, ", ", 2)) ram = strtol(end + 10, &end, 10);
                    if (ram > 0 && strncmp(end, " GB RAM", 7)) ram = 0;
                    break;
                }
                comma = strstr(comma + 2, ", ");
            }
            snprintf(cpu, sizeof cpu, "%.*s", (int)((tail ? tail : rest + strlen(rest)) - rest), rest);
        }
    }
    if (system && strstr(system, "Android")) {
        os = "android";
        kind = "handheld";
    }
    jset(m, "kind", kind);
    jset(m, "os", os);
    if (*kernel) jset(m, "os_version", kernel);
    jset(m, "cpu", *cpu ? cpu : system && *system ? system : "unknown");
    if (threads) cJSON_AddNumberToObject(m, "threads", (double)threads);
    if (ram) cJSON_AddNumberToObject(m, "ram_gb", (double)ram);
}

/* s cut to most bytes, on a whole UTF-8 sequence; owned */
static char* cut(const char* s, size_t most) {
    size_t n = strlen(s);
    if (n > most) {
        n = most;
        while (n && ((unsigned char)s[n] & 0xc0) == 0x80) --n;
    }
    return rei_format("%.*s", (int)n, s);
}
static void jcut(cJSON* o, const char* key, const char* s, size_t most) {
    char* c;
    if (!s || !*s) return;
    c = cut(s, most);
    jset(o, key, c);
    free(c);
}
static int hex_commit(const char* s) {
    size_t n = s ? strlen(s) : 0, i;
    if (n < 7 || n > 64) return 0;
    for (i = 0; i < n; ++i)
        if (!isdigit((unsigned char)s[i]) && (s[i] < 'a' || s[i] > 'f')) return 0;
    return 1;
}

/* ---- the samples: a CSV by time, named in its first line ---- */

typedef struct {
    char name[72];
    cJSON* values; /* owned: the column's numbers, NULL once a field of it is empty (the column left out) */
} Column;

/* the samples' columns into the run's cpu and memory, each a series by its interval (the median step of t) */
static void samples_into(cJSON* o, const char* text, size_t n) {
    Column cols[64];
    int ncols = 0, row = 0, i, t = -1;
    const char *at = text, *end = text + n;
    memset(cols, 0, sizeof cols);
    while (at < end) {
        const char *nl = memchr(at, '\n', (size_t)(end - at)), *stop = nl ? nl : end;
        int field = 0;
        if (stop > at && stop[-1] == '\r') --stop;
        if (stop == at) {
            at = (nl ? nl : end) + 1;
            continue;
        }
        while (field < 64) {
            const char* comma = memchr(at, ',', (size_t)(stop - at));
            const char* cell_end = comma ? comma : stop;
            size_t len = (size_t)(cell_end - at);
            if (!row) {
                if (len < sizeof cols[field].name) {
                    memcpy(cols[field].name, at, len);
                    cols[field].values = cJSON_CreateArray();
                }
                ++ncols;
            } else if (field < ncols && cols[field].values) {
                char cell[64];
                if (!len || len >= sizeof cell) { /* an empty field: the column is no series */
                    cJSON_Delete(cols[field].values);
                    cols[field].values = NULL;
                } else {
                    memcpy(cell, at, len);
                    cell[len] = 0;
                    cJSON_AddItemToArray(cols[field].values, cJSON_CreateNumber(strtod(cell, NULL)));
                }
            }
            ++field;
            if (!comma) break;
            at = comma + 1;
        }
        ++row;
        at = (nl ? nl : end) + 1;
    }
    for (i = 0; i < ncols; ++i)
        if (!strcmp(cols[i].name, "t")) t = i;
    if (t >= 0 && cols[t].values && cJSON_GetArraySize(cols[t].values) >= 2) {
        int k, m = cJSON_GetArraySize(cols[t].values) - 1, process = -1, rss = -1;
        double *steps = malloc(sizeof *steps * (size_t)m), step;
        for (k = 0; k < m; ++k)
            steps[k] = cJSON_GetArrayItem(cols[t].values, k + 1)->valuedouble -
                       cJSON_GetArrayItem(cols[t].values, k)->valuedouble;
        for (k = 1; k < m; ++k) { /* insertion sort: a median of the steps */
            double v = steps[k];
            int j = k - 1;
            while (j >= 0 && steps[j] > v) {
                steps[j + 1] = steps[j];
                --j;
            }
            steps[j + 1] = v;
        }
        step = steps[m / 2];
        free(steps);
        for (i = 0; i < ncols; ++i) {
            if (!cols[i].values) continue;
            if (!strcmp(cols[i].name, "cpu_pct") || !strcmp(cols[i].name, "process_pct")) process = i;
            if (!strcmp(cols[i].name, "rss_mib")) rss = i;
        }
        if (step > 0 && process >= 0) {
            cJSON *cpu = cJSON_AddObjectToObject(o, "cpu"), *threads = NULL;
            cJSON_AddNumberToObject(cpu, "interval_s", step);
            cJSON_AddItemToObject(cpu, "process_pct", cols[process].values);
            cols[process].values = NULL;
            for (i = 0; i < ncols; ++i)
                if (cols[i].values && !strncmp(cols[i].name, "thread:", 7) && cols[i].name[7]) {
                    if (!threads) threads = cJSON_AddObjectToObject(cpu, "threads");
                    cJSON_AddItemToObject(threads, cols[i].name + 7, cols[i].values);
                    cols[i].values = NULL;
                }
        }
        if (step > 0 && rss >= 0) {
            cJSON* memory = cJSON_AddObjectToObject(o, "memory");
            cJSON_AddNumberToObject(memory, "interval_s", step);
            cJSON_AddItemToObject(memory, "rss_mib", cols[rss].values);
            cols[rss].values = NULL;
        }
    }
    for (i = 0; i < ncols; ++i) cJSON_Delete(cols[i].values);
}

char* tr_run_json(const StReport* r, const StFile* files, int nfiles, const Probe* p, const char* log, size_t n,
                  const char* samples, size_t ns, const char* url, char** why) {
    cJSON *o, *build, *machine, *source;
    cJSON* summary = nfiles && files[0].summary ? cJSON_Parse(files[0].summary) : NULL;
    char started[24] = "", digest[65] = "", *text, *id;
    const cJSON* seconds = cJSON_GetObjectItemCaseSensitive(summary, "seconds");
    int failed = cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(summary, "failure"));
    *why = NULL;
    if (!r->agent)
        *why = rei_strdup("it is a person's report, not an agent's run of a build");
    else if (!hex_commit(r->commit))
        *why = rei_format("its commit, %s, is no commit hash of 7 to 64 lower-case hex digits",
                          r->commit ? r->commit : "none");
    else if (each_line(log, n, started_line, started), !*started)
        *why = rei_strdup("its log has no \"run: started\" line, so when it ran is not known");
    else if (!p && tr_sha256(r->key, strlen(r->key), digest)) /* the game's opaque key, below */
        *why = rei_strdup("its game's key could not be hashed (SHA-256 failed)");
    if (*why) {
        cJSON_Delete(summary);
        return NULL;
    }
    o = cJSON_CreateObject();
    id = rei_format("tracer-%ld", r->id);
    jset(o, "format", "recomp-run/1");
    jset(o, "id", id);
    jset(o, "project", TR_RUNS_PROJECT);
    jset(o, "kind", p ? "suite" : "game");
    build = cJSON_AddObjectToObject(o, "build");
    jset(build, "kind", r->pr ? "pr" : "main");
    if (r->pr) cJSON_AddNumberToObject(build, "pr", (double)r->pr);
    jset(build, "commit", r->commit);
    if (p && p->built > 0) {
        char day[24];
        utc_of(p->built, day);
        day[10] = 0;
        jset(build, "committed", day);
    }
    jcut(build, "branch", r->branch, 120);
    jset(build, "repo", TR_RUNS_REPO);
    machine = cJSON_AddObjectToObject(o, "machine");
    system_of(machine, p && p->system ? p->system : r->system);
    if (p && p->gpu)
        jcut(machine, "gpu", p->gpu, 120);
    else
        jcut(machine, "gpu", r->gpu, 120);
    if (p) {
        jcut(machine, "driver", p->driver_name, 60);
        jcut(machine, "driver_version", p->driver_info ? p->driver_info : p->driver_text, 60);
    } else
        jcut(machine, "driver_version", r->driver, 60);
    jset(o, "ran_at", started);
    if (cJSON_IsNumber(seconds) && seconds->valuedouble >= 0) /* a log with no stamps says none */
        cJSON_AddNumberToObject(o, "seconds", seconds->valuedouble);
    jset(o, "outcome", failed ? "crashed" : "finished");
    if (failed) {
        char* said = r->signature ? rei_format("%s: %s", r->outcome ? r->outcome : "crash", r->signature)
                                  : rei_strdup(r->outcome ? r->outcome : "crash");
        jcut(o, "failure", said, 300);
        free(said);
    }
    if (p) {
        cJSON *suite = cJSON_AddObjectToObject(o, "suite"), *cases;
        char* name = rei_strdup(probe_program(p));
        int i;
        for (i = 0; name[i]; ++i) name[i] = (char)tolower((unsigned char)name[i]);
        jset(suite, "name", name);
        free(name);
        jcut(suite, "version", p->version, 80);
        jcut(suite, "mode", p->words, 200);
        cases = cJSON_AddArrayToObject(suite, "cases");
        for (i = 0; i < p->ncases; ++i) {
            const ProbeCase* c = &p->cases[i];
            cJSON* each = cJSON_CreateObject();
            jcut(each, "suite", c->suite, 80);
            jcut(each, "name", c->name, 300);
            jset(each, "result",
                 !strcmp(c->reason, "crashed") ? "crash"
                 : !strcmp(c->result, "pass")  ? "pass"
                 : !strcmp(c->result, "fail")  ? "fail"
                                               : "skip");
            if (c->us >= 0) cJSON_AddNumberToObject(each, "ms", c->us / 1000);
            cJSON_AddItemToArray(cases, each);
        }
    } else {
        cJSON* game = cJSON_AddObjectToObject(o, "game");
        Perf perf = {cJSON_CreateArray(), 0};
        /* the format's game is an opaque key, never a title ID: 12 hex digits of the SHA-256 of Tracer's key */
        char* key = rei_format("tracer-%.12s", digest);
        jset(game, "key", key);
        free(key);
        jcut(game, "title", r->named ? r->title : NULL, 200);
        jcut(game, "version", r->version, 40);
        jcut(game, "platform", r->console, 40);
        each_line(log, n, perf_line, &perf);
        if (cJSON_GetArraySize(perf.fps)) {
            cJSON* frames = cJSON_AddObjectToObject(game, "frames");
            cJSON_AddNumberToObject(frames, "window_s", perf.window);
            cJSON_AddItemToObject(frames, "fps", perf.fps);
        } else
            cJSON_Delete(perf.fps);
    }
    if (samples) samples_into(o, samples, ns);
    source = cJSON_AddObjectToObject(o, "source");
    {
        char* page = rei_format("%s/r/%ld/", url, r->id);
        jset(source, "url", page);
        free(page);
        page = rei_format("%s/r/%ld/%s", url, r->id, files[0].path);
        jset(source, "log", page);
        free(page);
    }
    text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    cJSON_Delete(summary);
    free(id);
    return text;
}

char* tr_runs_index(const TrRunListed* runs, int n, const char* url) {
    cJSON *o = cJSON_CreateObject(), *list;
    char* text;
    int i;
    jset(o, "format", "recomp-runs-index/1");
    jset(o, "project", TR_RUNS_PROJECT);
    list = cJSON_AddArrayToObject(o, "runs");
    for (i = 0; i < n; ++i) {
        cJSON* each = cJSON_CreateObject();
        char *id = rei_format("tracer-%ld", runs[i].report), *at = rei_format("%s/api/runs/%s.json", url, id);
        char sent[24];
        utc_of(runs[i].sent, sent);
        jset(each, "id", id);
        jset(each, "url", at);
        jset(each, "sha256", runs[i].sha256);
        jset(each, "sent", sent);
        cJSON_AddItemToArray(list, each);
        free(id);
        free(at);
    }
    text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return text;
}
