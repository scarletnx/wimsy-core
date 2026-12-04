/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Tracer without Discord or the network: what a message asks, which files are logs and screenshots, the screenshots'
   metadata taken out, the logs unpacked, the game a log names, and whole reports kept, drawn, refused and deleted
   through a fake download into a database and a site of a temporary folder */
#if defined(__FreeBSD__) /* sys/procctl.h's structures are of BSD types (u_int), which _POSIX_C_SOURCE hides */
#undef _POSIX_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <locale.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#if defined(__FreeBSD__)
#include <sys/procctl.h>
#endif

#include "common/utilities/demangle.h"
#include "common/utilities/logscan.h"
#include "channels.h"
#include "age.h"
#include "files.h"
#include "follow.h"
#include "issues.h"
#include "mcp.h"
#include "message.h"
#include "probe.h"
#include "command.h"
#include "report.h"
#include "rules.h"
#include "runs.h"
#include "site.h"
#include "store.h"
#include "tests.h"
#include "titles.h"
#include "worker.h"

static int failures, checks;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(cond)) {                                                                                                 \
            ++failures;                                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                 \
        }                                                                                                              \
    } while (0)
#define SAME(a, b)                                                                                                     \
    do {                                                                                                               \
        const char *x_ = (a), *y_ = (b);                                                                               \
        ++checks;                                                                                                      \
        if (!x_ || !y_ || strcmp(x_, y_)) {                                                                            \
            ++failures;                                                                                                \
            fprintf(stderr, "%s:%d: %s\n  is: %s\n  not: %s\n", __FILE__, __LINE__, #a, x_ ? x_ : "(null)",            \
                    y_ ? y_ : "(null)");                                                                               \
        }                                                                                                              \
    } while (0)
#define HAS(text, part)   CHECK((text) && strstr((text), (part)))
#define LACKS(text, part) CHECK((text) && !strstr((text), (part)))

static double now_is = 1800000000;
static double clock_now(void) { return now_is; }

/* ---- a log in the runtime's format ---- */
static const char LOG[] =
    "[   0.00] ScarletNX - Some Game\n"
    "[   0.00] build: ScarletNX main 1234abc (clang 23.1.3, Linux x86_64)\n"
    "[   0.00] system: Some Linux 1.0 (Linux 6.1.0), Some CPU 9000, 12 threads, 32 GB RAM\n"
    "[   0.27] vulkan: Some GPU 3000, Vulkan 1.4.351, driver 99d38200, graphics queue family 0, compute 2\n"
    "[   0.30] game: 0100aaaabbbb0000, version 1.2.3\n"
    "[   1.00]   [undeclared] nn::audio::detail::IAudioDevice cmd 7 -> ok\n"
    "[   1.04] [game] loading /home/someone/save.bin <script>\n"
    "[   2.25]\n"
    "*** The game called svcBreak (reason 0, info 1300100df8, 4 bytes) ***\n"
    "[   2.25]   pc=164ab3c4 lr=163d4828 sp=1300100c30 fp=1300100c30 tls=0\n"
    "[   2.25]    #0 163d18d8 <_ZN2nn4diag6detail10VAbortImplEv+d8>\n"
    "[   2.25]    #1 1683a358 <_ZN2nn3hid18GetNpadJoyHoldTypeEv+38>\n";

/* ---- a fake network: each URL's bytes ---- */
typedef struct {
    const char* url;
    const char* data;
    size_t n;
} Served;
static Served served[64];
static int nserved, downloads;
static void serve(const char* url, const char* data, size_t n) {
    if (nserved == (int)(sizeof served / sizeof *served)) { /* room for more: a test past it wrote over what follows */
        fprintf(stderr, "%s: more than %d files served\n", url, nserved);
        exit(1);
    }
    served[nserved].url = url;
    served[nserved].data = data;
    served[nserved++].n = n;
}
static int fake_get(void* ctx, const char* url, size_t max, Buf* out, char** why) {
    int i;
    (void)ctx;
    buf_free(out);
    *why = NULL;
    ++downloads;
    for (i = 0; i < nserved; ++i)
        if (!strcmp(served[i].url, url)) {
            if (served[i].n > max) break;
            buf_addn(out, served[i].data, served[i].n);
            return 0;
        }
    *why = rei_format("%s: HTTP 404", url);
    return -1;
}

static char* read_file(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    Buf b = {0};
    char piece[4096];
    size_t got;
    if (!f) return NULL;
    while ((got = fread(piece, 1, sizeof piece, f))) buf_addn(&b, piece, got);
    fclose(f);
    if (n) *n = b.len;
    return buf_take(&b);
}
static int exists(const char* path) {
    struct stat st;
    return !stat(path, &st);
}

/* a .gz or a .zip of one file, written by libarchive */
static char* packed(int zip, const char* inner, const char* text, size_t* n) {
    static char out[1 << 16];
    struct archive* a = archive_write_new();
    struct archive_entry* e = archive_entry_new();
    size_t used = 0;
    if (zip)
        archive_write_set_format_zip(a);
    else {
        archive_write_add_filter_gzip(a);
        archive_write_set_format_raw(a);
    }
    archive_write_open_memory(a, out, sizeof out, &used);
    archive_entry_set_pathname(e, inner);
    archive_entry_set_size(e, (la_int64_t)strlen(text));
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_write_header(a, e);
    archive_write_data(a, text, strlen(text));
    archive_entry_free(e);
    archive_write_close(a);
    archive_write_free(a);
    *n = used;
    return out;
}

enum { ZIP_STORED = 1, ZIP_UTF8 = 2 };
static unsigned le16_at(const char* p) { return (unsigned char)p[0] | (unsigned)(unsigned char)p[1] << 8; }
static unsigned long le32_at(const char* p) { return le16_at(p) | (unsigned long)le16_at(p + 2) << 16; }
/* a zip of n entries, entry i data[i]'s sizes[i] bytes (strlen's when sizes is NULL or it is 0): deflated or, with
   ZIP_STORED, stored as they are (so that a test can find and break one's bytes); with ZIP_UTF8 each entry flagged as
   holding a UTF-8 name (general purpose bit 11, in its central directory's record and its local header), as miniz
   writes ScarletNX's Share Log, which libarchive writes in a UTF-8 locale alone. The names are written with C.UTF-8
   as this thread's locale: in the C locale a test runs in, FreeBSD's libarchive (3.8.7) writes captura_\xc3\xa9 as
   captura_? (glibc's writes its bytes as they are), and a test of reading the name would read the ?. Its length */
static size_t zip_bytes(char* out, size_t cap, const char* const* names, const char* const* data, const size_t* sizes,
                        int n, int how) {
    locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0), was = utf8 ? uselocale(utf8) : (locale_t)0;
    struct archive* a = archive_write_new();
    size_t used = 0, at;
    int i;
    archive_write_set_format_zip(a);
    if (how & ZIP_STORED) archive_write_set_format_option(a, "zip", "compression", "store");
    archive_write_open_memory(a, out, cap, &used);
    for (i = 0; i < n; ++i) {
        struct archive_entry* e = archive_entry_new();
        size_t len = sizes && sizes[i] ? sizes[i] : strlen(data[i]);
        archive_entry_set_pathname_utf8(e, names[i]);
        archive_entry_set_size(e, (la_int64_t)len);
        archive_entry_set_filetype(e, AE_IFREG);
        archive_entry_set_perm(e, 0644);
        archive_write_header(a, e);
        archive_write_data(a, data[i], len);
        archive_entry_free(e);
    }
    archive_write_close(a);
    archive_write_free(a);
    if (utf8) {
        uselocale(was);
        freelocale(utf8);
    }
    if ((how & ZIP_UTF8) && used >= 22 && !memcmp(out + used - 22, "PK\5\6", 4)) { /* no comment: the end's 22 bytes */
        at = le32_at(out + used - 22 + 16);                                        /* the central directory */
        for (i = 0; i < (int)le16_at(out + used - 22 + 10) && at + 46 <= used && !memcmp(out + at, "PK\1\2", 4); ++i) {
            size_t local = le32_at(out + at + 42);
            out[at + 9] |= 0x08;
            if (local + 30 <= used && !memcmp(out + local, "PK\3\4", 4)) out[local + 7] |= 0x08;
            at += 46 + le16_at(out + at + 28) + le16_at(out + at + 30) + le16_at(out + at + 32);
        }
    }
    return used;
}
static size_t chunk(char* to, const char* type, const char* data, size_t n);
/* a PNG whose text chunk says said (under 200 bytes), as a phone's or an editor's would: its length */
static size_t small_png(char* to, const char* said) {
    size_t n = 8;
    memcpy(to, "\x89PNG\r\n\x1a\n", 8);
    n += chunk(to + n, "IHDR", "0123456789abc", 13);
    n += chunk(to + n, "tEXt", said, strlen(said));
    n += chunk(to + n, "IDAT", "pixels", 6);
    n += chunk(to + n, "IEND", "", 0);
    return n;
}

static void test_message(void) {
    TrMessage m;
    const char* mention =
        "{\"id\":\"11\",\"channel_id\":\"22\",\"guild_id\":\"33\",\"author\":{\"id\":\"44\"},\"content\":\"<@99> "
        "crashes in the menu\",\"mentions\":[{\"id\":\"99\"}],\"attachments\":[{\"filename\":\"a.log\",\"url\":"
        "\"https://cdn.discordapp.com/a.log\",\"size\":10,\"content_type\":\"text/plain; charset=utf-8\"},{\"url\":"
        "\"https://cdn.discordapp.com/nameless\"}],\"member\":{\"roles\":[\"5\",\"6\"]}}";
    CHECK(tr_message(mention, strlen(mention), 99, &m));
    CHECK(m.id == 11 && m.channel == 22 && m.guild == 33 && m.author == 44 && m.mentioned);
    CHECK(m.nfiles == 1);
    CHECK(m.nroles == 2 && m.roles[0] == 5 && m.roles[1] == 6);
    CHECK(!m.reply_to);
    SAME(m.files[0].name, "a.log");
    CHECK(m.files[0].size == 10);
    tr_message_free(&m);
    {
        const char* reply = "{\"id\":\"12\",\"channel_id\":\"22\",\"guild_id\":\"33\",\"author\":{\"id\":\"44\"},"
                            "\"content\":\"<@99>\",\"mentions\":[{\"id\":\"99\"}],\"message_reference\":{"
                            "\"message_id\":\"555\",\"channel_id\":\"22\"}}";
        const char* answer = "{\"id\":\"13\",\"channel_id\":\"22\",\"guild_id\":\"33\",\"author\":{\"id\":\"44\"},"
                             "\"content\":\"<@99> more\",\"mentions\":[{\"id\":\"99\"}],\"message_reference\":{"
                             "\"message_id\":\"556\"},\"referenced_message\":{\"id\":\"556\",\"author\":{\"id\":"
                             "\"99\",\"bot\":true},\"embeds\":[{\"title\":\"Report #2\",\"url\":"
                             "\"https://reports.example/r/2/\"}]}}";
        CHECK(tr_message(reply, strlen(reply), 99, &m) && m.reply_to == 555 && !m.reply_report);
        CHECK(m.reply_channel == 22 && !m.reply_guild && !m.bot);
        tr_message_free(&m);
        CHECK(tr_message(answer, strlen(answer), 99, &m) && m.reply_to == 556 && m.reply_report == 2);
        tr_message_free(&m);
        CHECK(tr_message(answer, strlen(answer), 98, &m) && !m.reply_report); /* another bot's message */
    }
    tr_message_free(&m);
    CHECK(tr_message(mention, strlen(mention), 98, &m) && !m.mentioned);
    tr_message_free(&m);
    { /* a bot's: taken, said (whether it is answered is the agents' list's), but the bot's own; a webhook's never */
        const char
            *bot = "{\"id\":\"1\",\"channel_id\":\"2\",\"author\":{\"id\":\"3\",\"bot\":true}}",
            *own = "{\"id\":\"1\",\"channel_id\":\"2\",\"author\":{\"id\":\"99\",\"bot\":true}}",
            *hook = "{\"id\":\"1\",\"channel_id\":\"2\",\"webhook_id\":\"5\",\"author\":{\"id\":\"3\"}}",
            *bot_hook =
                "{\"id\":\"1\",\"channel_id\":\"2\",\"webhook_id\":\"5\",\"author\":{\"id\":\"3\",\"bot\":true}}";
        CHECK(tr_message(bot, strlen(bot), 99, &m) && m.bot && m.author == 3);
        tr_message_free(&m);
        CHECK(!tr_message(own, strlen(own), 99, &m));
        CHECK(tr_message(own, strlen(own), 0, &m) && m.bot); /* ReiWimsy's gateway, which does not know Tracer's user */
        tr_message_free(&m);
        CHECK(!tr_message(hook, strlen(hook), 99, &m));
        CHECK(!tr_message(bot_hook, strlen(bot_hook), 99, &m));
    }
    CHECK(!tr_message("not json", 8, 99, &m));
    { /* a message as the REST API gives it: a bot's too, said */
        const char* got =
            "{\"id\":\"1\",\"channel_id\":\"2\",\"author\":{\"id\":\"3\",\"bot\":true},\"content\":"
            "\"<@99> hi\",\"attachments\":[{\"filename\":\"a.log\",\"url\":\"https://cdn.discordapp.com/a\"}]}";
        CHECK(tr_message_of(got, strlen(got), &m) && m.bot && m.nfiles == 1 && m.author == 3 && !m.guild);
        tr_message_free(&m);
        CHECK(tr_message_of("{\"id\":\"1\",\"channel_id\":\"2\",\"webhook_id\":\"5\",\"author\":{\"id\":\"3\"}}", 64,
                            &m) &&
              m.bot);
        tr_message_free(&m);
        CHECK(!tr_message_of("[]", 2, &m));
    }
    CHECK(tr_deleted("{\"id\":\"77\",\"channel_id\":\"2\"}", 29) == 77);
    {
        char* name;
        CHECK(tr_ready("{\"user\":{\"id\":\"99\",\"username\":\"Tracer\"}}", 41, &name) == 99);
        SAME(name, "Tracer");
        free(name);
    }
}

static void test_command(void) {
    char* note;
    long n;
    char longer[400];
    CHECK(tr_command("<@99> help", &note, &n) == TR_HELP && !note);
    CHECK(tr_command("<@!99>   HELP  ", &note, &n) == TR_HELP);
    CHECK(tr_command("<@99> delete 12", &note, &n) == TR_DELETE && n == 12);
    CHECK(tr_command("<@99> delete #7", &note, &n) == TR_DELETE && n == 7);
    CHECK(tr_command("<@99> delete", &note, &n) == TR_DELETE && n == 0 && !note);
    CHECK(tr_command("<@99> add #12 it crashes after the boss", &note, &n) == TR_ADD && n == 12);
    SAME(note, "it crashes after the boss");
    free(note);
    CHECK(tr_command("<@99> add 3", &note, &n) == TR_ADD && n == 3);
    SAME(note, "");
    free(note);
    CHECK(tr_command("<@99> add more", &note, &n) == TR_REPORT);
    free(note);
    CHECK(tr_command("<@99> delete it", &note, &n) == TR_REPORT);
    SAME(note, "delete it");
    free(note);
    CHECK(tr_command("<@99>\n  Some   Game\n<@&5> crashes <#6>", &note, &n) == TR_REPORT);
    SAME(note, "Some Game crashes");
    free(note);
    CHECK(tr_command("<@99>", &note, &n) == TR_REPORT);
    SAME(note, "");
    free(note);
    note = tr_words("<@99>\n  Some   Game <#6>");
    SAME(note, "Some Game");
    free(note);
    memset(longer, 'a', sizeof longer);
    memcpy(longer + TR_NOTE - 1, "\xc3\xa9", 2); /* an é across the cut */
    longer[sizeof longer - 1] = 0;
    tr_command(longer, &note, &n);
    CHECK(strlen(note) == TR_NOTE - 1);
    free(note);
}

/* the build an agent's words say first, and the note after it */
static void build_is(const char* words, long pr, const char* rest) {
    long got = -1;
    char* after;
    int ok = tr_build_of(words, &got, &after);
    CHECK(ok && got == pr);
    if (!ok) fprintf(stderr, "  \"%s\" names no build\n", words);
    SAME(after, rest);
    free(after);
}
static void test_build_of(void) {
    static const char* const none[] = {
        "",       "mainline", "maine 3",        "3197",   "PR",         "PR #",   "#",     "#0",
        "PR #-3", "#3197x",   "PR #1234567890", "pr3197", "a main run", "# 3197", "PRs #3"};
    size_t i;
    build_is("main", 0, "");
    build_is("MAIN, 3 rounds on devola", 0, "3 rounds on devola");
    build_is("main: radv", 0, "radv");
    build_is("main.", 0, "");
    build_is("#3197", 3197, "");
    build_is("PR #3197 RX 9070 XT", 3197, "RX 9070 XT");
    build_is("pr 3197; round 2", 3197, "round 2");
    build_is("Pr#12:x", 12, "x");
    build_is("PR #123456789", 123456789, "");
    for (i = 0; i < sizeof none / sizeof *none; ++i) {
        long pr = -1;
        char* rest = (char*)1;
        CHECK(!tr_build_of(none[i], &pr, &rest) && pr == 0 && !rest);
        if (rest) fprintf(stderr, "  \"%s\" named a build\n", none[i]);
    }
    {
        long pr;
        char* rest;
        CHECK(!tr_build_of(NULL, &pr, &rest) && !rest);
    }
}

static void test_kind_and_text(void) {
    char* t;
    CHECK(tr_kind("mem.csv", "") == TR_SAMPLES && tr_kind("samples", "text/csv") == TR_SAMPLES); /* an agent's */
    CHECK(tr_kind("game.LOG", "") == TR_LOG);
    CHECK(tr_kind("game.log.gz", "") == TR_LOG);
    CHECK(tr_kind("logs.zip", "application/zip") == TR_LOG);
    CHECK(tr_kind("shot.JPEG", "") == TR_IMAGE);
    CHECK(tr_kind("message", "text/plain; charset=utf-8") == TR_LOG);
    CHECK(tr_kind("shot", "image/png") == TR_IMAGE);
    CHECK(tr_kind("frame-0-01.PPM", "") == TR_IMAGE);
    CHECK(tr_kind("clip.MP4", "") == TR_VIDEO && tr_kind("clip.webm", "") == TR_VIDEO);
    CHECK(tr_kind("clip", "video/quicktime") == TR_VIDEO);
    CHECK(tr_kind("game.exe", "application/octet-stream") == TR_OTHER);
    t = tr_utf8("a\xf7"
                "b\xc3\xa9"
                "c\0d\xe0\x80\x80"
                "e\xf0\x9f\x98\x80",
                16);
    SAME(t, "a\xef\xbf\xbd"
            "b\xc3\xa9"
            "cd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
            "e\xf0\x9f\x98\x80");
    free(t);
    t = tr_utf8("cut \xe2\x82", 6);
    SAME(t, "cut \xef\xbf\xbd\xef\xbf\xbd");
    free(t);
}

/* whether part is in the n bytes at data */
static int found(const char* data, size_t n, const char* part) {
    size_t k = strlen(part), i;
    for (i = 0; i + k <= n; ++i)
        if (!memcmp(data + i, part, k)) return 1;
    return 0;
}
/* a PNG's chunk: its length, type and data (the CRC is not checked here) */
static size_t chunk(char* to, const char* type, const char* data, size_t n) {
    to[0] = 0, to[1] = 0, to[2] = 0, to[3] = (char)n;
    memcpy(to + 4, type, 4);
    memcpy(to + 8, data, n);
    memset(to + 8 + n, 0, 4);
    return 12 + n;
}
/* an MP4 box's header at to: its size (n, its header's 8 bytes with it) and type */
static void box_head(char* to, const char* type, size_t n) {
    to[0] = (char)(n >> 24), to[1] = (char)(n >> 16), to[2] = (char)(n >> 8), to[3] = (char)n;
    memcpy(to + 4, type, 4);
}
/* an MP4 box of n bytes of data at to: its length */
static size_t mp4_box(char* to, const char* type, const char* data, size_t n) {
    box_head(to, type, 8 + n);
    memcpy(to + 8, data, n);
    return 8 + n;
}
/* an MP4 of a phone: its ftyp, a moov with udta's place (©xyz) and meta's make (©mak), then its media */
static size_t mp4(char* to, size_t room) {
    static const unsigned char box[] = {
        0,   0,   0,   16,  'f',  't', 'y', 'p', 'i', 's', 'o', 'm', 0,   0,   2,   0,         /* ftyp, 16 */
        0,   0,   0,   74,  'm',  'o', 'o', 'v',                                               /* moov, 8 + 30 + 36 */
        0,   0,   0,   30,  'u',  'd', 't', 'a',                                               /* udta, 8 + 22 */
        0,   0,   0,   22,  0xa9, 'x', 'y', 'z', '+', '4', '0', '.', '7', '1', '2', '8',       /* ©xyz, 8 + 14 */
        '-', '0', '7', '4', '.',  '0', 0,   0,   0,   36,  'm', 'e', 't', 'a', 0,   0,   0, 0, /* meta, 12 + 24 */
        0,   0,   0,   24,  'i',  'l', 's', 't',                                               /* ilst, 8 + 16 */
        0,   0,   0,   16,  0xa9, 'm', 'a', 'k', 'S', 'o', 'm', 'e', 'P', 'h', 'o', 'n',       /* ©mak, 8 + 8 */
        0,   0,   0,   16,  'm',  'd', 'a', 't', 'f', 'r', 'a', 'm', 'e', 's', '!', '!'};      /* mdat, 16 */
    if (room < sizeof box) return 0;
    memcpy(to, box, sizeof box);
    return sizeof box;
}

static void test_images(void) {
    char png[256] = {0}, jpg[64] = {0}, webp[128] = {0};
    size_t n = 8, m;
    /* PNG: its text and time go, its header and data stay */
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    n += chunk(png + n, "IHDR", "0123456789abc", 13);
    n += chunk(png + n, "tEXt", "Author\0someone", 14);
    n += chunk(png + n, "eXIf", "MM\0*gps", 7);
    n += chunk(png + n, "IDAT", "pixels", 6);
    n += chunk(png + n, "IEND", "", 0);
    SAME(tr_image_ext(png, n), "png");
    m = tr_strip_image(png, n);
    CHECK(m == n - 26 - 19);
    CHECK(!found(png, m, "someone") && !found(png, m, "gps") && found(png, m, "pixels"));
    CHECK(!tr_strip_image(png, 20)); /* cut short */
    /* JPEG: APP1 (EXIF) and a comment go, JFIF's APP0 and the scan stay */
    memcpy(jpg,
           "\xff\xd8"
           "\xff\xe0\x00\x04JF"
           "\xff\xe1\x00\x07"
           "Exif!"
           "\xff\xfe\x00\x04hi"
           "\xff\xda\x00\x02scan\xff\xd9",
           33);
    m = tr_strip_image(jpg, 33);
    CHECK(m == 33 - 9 - 6);
    CHECK(!found(jpg, m, "Exif") && found(jpg, m, "JF") && found(jpg, m, "scan"));
    CHECK(!tr_strip_image("\xff\xd8\xff\xd9", 4)); /* no scan */
    { /* what follows its end goes (a motion photo's video); stuffed bytes, restarts and tables stay, APP1 goes */
        static const char shown[] = "\xff\xd8"
                                    "\xff\xda\x00\x02"
                                    "ab\xff\x00"
                                    "c\xff\xd0"
                                    "d\xff\xff\xc4\x00\x03h"
                                    "\xff\xda\x00\x02"
                                    "ef"
                                    "\xff\xd9";
        static const char two[] = "\xff\xd8\xff\xda\x00\x02"
                                  "ab"
                                  "\xff\xe1\x00\x05"
                                  "gps" /* an APP1 between two scans */
                                  "\xff\xda\x00\x02"
                                  "ef"
                                  "\xff\xd9";
        char trailed[96];
        size_t k = sizeof shown - 1;
        memcpy(trailed, shown, k);
        memcpy(trailed + k, "ftypmp42 moov gps 52.1N", 23);
        m = tr_strip_image(trailed, k + 23);
        CHECK(m == k && !memcmp(trailed, shown, k));
        CHECK(!found(trailed, m, "gps"));
        memcpy(trailed, two, sizeof two - 1);
        m = tr_strip_image(trailed, sizeof two - 1);
        CHECK(m == 16 && !found(trailed, m, "gps") && found(trailed, m, "ef\xff\xd9"));
        memcpy(trailed, two, sizeof two - 1);
        CHECK(tr_strip_image(trailed, 20) == 13); /* cut in its second scan: as far as it goes, its APP1 out */
    }
    /* WebP: EXIF and XMP go, VP8X's flags for them are cleared, RIFF's size follows */
    memcpy(webp, "RIFF\x2c\x00\x00\x00WEBP", 12);
    memcpy(webp + 12, "VP8X\x02\x00\x00\x00\x0c\x00", 10);
    memcpy(webp + 22, "VP8L\x03\x00\x00\x00px!\x00", 12);
    memcpy(webp + 34, "EXIF\x02\x00\x00\x00gp", 10);
    m = tr_strip_image(webp, 44);
    CHECK(!m); /* RIFF says 0x2c + 8 = 52 bytes, and the file has 44 */
    webp[4] = 0x24;
    m = tr_strip_image(webp, 44);
    CHECK(m == 34 && webp[4] == 26 && !webp[20]);
    CHECK(!found(webp, m, "EXIF") && found(webp, m, "px!"));
    SAME(tr_image_ext("GIF89a...", 9), "gif");
    SAME(tr_image_ext("P6\n2 1\n255\n", 11), "ppm");
    {
        /* an MP4's place and make blanked where they are, its length and media as they were */
        char clip[256];
        size_t len = mp4(clip, sizeof clip);
        SAME(tr_video_ext(clip, len), "mp4");
        CHECK(tr_strip_video(clip, len) == len);
        CHECK(!found(clip, len, "\xa9xyz") && !found(clip, len, "+40.71") && !found(clip, len, "SomePhon"));
        CHECK(found(clip, len, "frames!!") && !found(clip, len, "udta") && !found(clip, len, "ilst"));
        { /* a phone's place as its maker keeps it: meta's keys and ilst, and XMP's uuid box; its media as it was */
            static const char xmp_id[] = "\xbe\x7a\xcf\xcb\x97\xa9\x42\xe8\x9c\x71\x99\x94\x91\xe3\xaf\xac";
            char phone[512];
            size_t at = 0, moov, meta, trak;
            at += mp4_box(phone + at, "ftyp", "qt  \0\0\0\0", 8);
            moov = at;
            at += 8;
            meta = at;
            at += 8;
            at += mp4_box(phone + at, "hdlr", "\0\0\0\0\0\0\0\0mdta", 12);
            at += mp4_box(phone + at, "keys",
                          "\0\0\0\0\0\0\0\1\0\0\0\x2d"
                          "mdtacom.apple.quicktime.location.ISO6709",
                          8 + 45);
            at += mp4_box(phone + at, "ilst",
                          "\0\0\0\x1a\0\0\0\1\0\0\0\x12"
                          "data+52.1000+004.3000/",
                          26);
            box_head(phone + meta, "meta", at - meta);
            trak = at;
            at += 8;
            at += mp4_box(phone + at, "udta", "\0\0\0\x0e\xa9xyz+52.1/", 14);
            box_head(phone + trak, "trak", at - trak);
            memcpy(phone + at + 8, xmp_id, 16);
            memcpy(phone + at + 24, "<exif:GPSLatitude>52,6</exif:GPSLatitude>", 41);
            box_head(phone + at, "uuid", 8 + 16 + 41);
            at += 8 + 16 + 41;
            box_head(phone + moov, "moov", at - moov);
            at += mp4_box(phone + at, "mdat", "frames!!", 8);
            CHECK(tr_strip_video(phone, at) == at);
            CHECK(!found(phone, at, "ISO6709") && !found(phone, at, "+52.1") && !found(phone, at, "GPSLatitude"));
            CHECK(found(phone, at, "frames!!") && found(phone, at, "moov") && found(phone, at, "trak"));
        }
        len = mp4(clip, sizeof clip);
        clip[19] = 100; /* moov's size past the file */
        CHECK(!tr_strip_video(clip, len));
        SAME(tr_video_ext("\x1a\x45\xdf\xa3\x9f\x42\x82\x84webm", 12), "webm");
        CHECK(!tr_video_ext("\x1a\x45\xdf\xa3\x9f\x42\x82\x88matroska", 16)); /* Matroska, not WebM */
        CHECK(!tr_video_ext("RIFF....AVI ", 12));
    }
    {
        /* a PPM with a comment, as a PNG: its header, and its pixels after each row's filter byte */
        static const char ppm[] = "P6\n# a frame\n2 1\n255\nRGBrgb";
        unsigned char rows[16];
        uLongf rows_n = sizeof rows;
        Buf out = {0};
        const unsigned char* p;
        CHECK(!tr_ppm_png(ppm, sizeof ppm - 1, &out));
        p = (const unsigned char*)out.text;
        CHECK(out.len > 45 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8) && !memcmp(p + 12, "IHDR", 4));
        CHECK(p[19] == 2 && p[23] == 1 && p[24] == 8 && p[25] == 2); /* 2x1, 8 bits, RGB */
        CHECK(crc32(0, p + 12, 17) == ((uLong)p[29] << 24 | (uLong)p[30] << 16 | (uLong)p[31] << 8 | p[32]));
        CHECK(!memcmp(p + 37, "IDAT", 4));
        CHECK(uncompress(rows, &rows_n, p + 41, (uLong)(p[33] << 24 | p[34] << 16 | p[35] << 8 | p[36])) == Z_OK);
        CHECK(rows_n == 7 && !memcmp(rows, "\0RGBrgb", 7));
        CHECK(!memcmp(p + out.len - 8, "IEND", 4));
        CHECK(tr_ppm_png("P6\n2 1\n255\nRGB", 15, &out));      /* not whole */
        CHECK(tr_ppm_png("P6\n1 1\n65535\n123456", 20, &out)); /* 16 bits a channel */
        CHECK(tr_ppm_png("GIF89a...", 9, &out));
        buf_free(&out);
    }
    { /* a GIF keeps its picture and its loop, not a comment, an editor's XMP or what follows its end */
        static const char head[] = "GIF89a\1\0\1\0\x80\0\0" /* 1x1, a global table of 2 colours */
                                   "\0\0\0\xff\xff\xff";
        static const char loop[] = "\x21\xff\x0bNETSCAPE2.0\x03\x01\0\0\0";
        static const char note[] = "\x21\xfe\x05where\0";
        static const char xmp[] = "\x21\xff\x0bXMP DataXMP\x04GPS!\0";
        static const char frame[] = "\x21\xf9\x04\0\0\0\0\0"                    /* its control */
                                    "\x2c\0\0\0\0\1\0\1\0\0\x02\x02\x44\x01\0"; /* the image */
        char gif[256], want[256];
        size_t gn = 0, gw = 0;
#define PUT(to, at, part)                                                                                              \
    do {                                                                                                               \
        memcpy(to + at, part, sizeof part - 1);                                                                        \
        at += sizeof part - 1;                                                                                         \
    } while (0)
        PUT(gif, gn, head);
        PUT(gif, gn, loop);
        PUT(gif, gn, note);
        PUT(gif, gn, xmp);
        PUT(gif, gn, frame);
        PUT(gif, gn,
            "\x3b"
            "MOTION");
        PUT(want, gw, head);
        PUT(want, gw, loop);
        PUT(want, gw, frame);
        PUT(want, gw, "\x3b");
#undef PUT
        CHECK(tr_strip_image(gif, gn) == gw && !memcmp(gif, want, gw));
        CHECK(!found(gif, gw, "where") && !found(gif, gw, "GPS") && !found(gif, gw, "MOTION"));
        CHECK(!tr_strip_image("GIF89a...", 9)); /* its screen cut short */
        memcpy(gif, want, gw);
        CHECK(tr_strip_image(gif, gw - 1) == gw - 1 && !memcmp(gif, want, gw - 1)); /* no trailer: as it is */
        memcpy(gif, want, gw - 1);
        memcpy(gif + gw - 1, "\x21\xfe\x05wh", 5); /* a comment cut short after the image: what came before */
        CHECK(tr_strip_image(gif, gw + 4) == gw && !memcmp(gif, want, gw));
        memcpy(gif, want, gw);
        CHECK(!tr_strip_image(gif, gw - 3)); /* its only image cut short */
        memcpy(gif, want, gw);
        CHECK(!tr_strip_image(gif, sizeof head - 1 + sizeof loop - 3)); /* a block cut short before any image */
        memcpy(gif, want, gw);
        gif[sizeof head - 1] = 0x42; /* no block of a GIF's */
        CHECK(!tr_strip_image(gif, gw));
    }
    CHECK(!tr_image_ext("<svg>", 5));
}

static void test_unpack(void) {
    Buf out = {0};
    char *why, *data;
    size_t n;
    data = packed(0, "data", LOG, &n);
    CHECK(!tr_unpack("game.log.gz", data, n, TR_LOG_MAX, &out, &why));
    CHECK(out.len == strlen(LOG) && !memcmp(out.text, LOG, out.len));
    CHECK(tr_unpack("game.log.gz", data, n, 100, &out, &why) && strstr(why, "over"));
    free(why);
    data = packed(1, "logs/game.log", LOG, &n);
    CHECK(!tr_unpack("logs.ZIP", data, n, TR_LOG_MAX, &out, &why));
    CHECK(out.len == strlen(LOG));
    CHECK(tr_unpack("bad.zip", "PK\3\4 nothing", 13, TR_LOG_MAX, &out, &why));
    free(why);
    CHECK(!tr_unpack("plain.txt", "text", 4, TR_LOG_MAX, &out, &why) && out.len == 4);
    CHECK(tr_unpack("plain.txt", "text", 4, 3, &out, &why));
    free(why);
    { /* a zip's log is none of its pictures, whatever else it holds, nor a Mac's resource fork */
        static char zip[1 << 16];
        char png[128];
        size_t npng = small_png(png, "x");
        const char* names[] = {"shot.png", "clip.mp4", "__MACOSX/._notes.dat", "notes.dat"};
        const char* bytes[] = {png, "a video", "\0\5\26\7fork", "some notes\n"};
        const size_t sizes[] = {npng, 0, 8, 0};
        const char* forked[] = {"__MACOSX/._game.log", "game.log"};
        const char* texts[] = {"the fork's bytes\n", LOG};
        n = zip_bytes(zip, sizeof zip, names, bytes, sizes, 4, 0);
        CHECK(!tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
        SAME(out.text, "some notes\n");
        n = zip_bytes(zip, sizeof zip, names, bytes, sizes, 3, 0);
        CHECK(tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
        SAME(why, "logs.zip holds no log, only pictures or videos");
        free(why);
        n = zip_bytes(zip, sizeof zip, names + 2, bytes + 2, sizes + 2, 1, 0);
        CHECK(tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
        SAME(why, "logs.zip holds no file");
        free(why);
        n = zip_bytes(zip, sizeof zip, forked, texts, NULL, 2, 0);
        CHECK(!tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
        CHECK(out.len == strlen(LOG) && !memcmp(out.text, LOG, out.len));
    }
    { /* a Share Log zip as ScarletNX writes it, each name flagged UTF-8, a game's folder named with an accent before its
         log: read through, in the C locale this test runs in as a worker does */
        static char zip[1 << 16];
        const char* names[] = {"games/Some G\xc3\xa1me [0100AAAABBBB0000]/old.dat",
                               "games/Some G\xc3\xa1me [0100AAAABBBB0000]/2026-11-07_21-45-11.log"};
        const char* texts[] = {"older bytes\n", LOG};
        size_t k;
        n = zip_bytes(zip, sizeof zip, names, texts, NULL, 2, ZIP_UTF8);
        CHECK(!tr_unpack("scarletnx-logs-2026-11-07_21-46-12.zip", zip, n, TR_LOG_MAX, &out, &why));
        CHECK(out.len == strlen(LOG) && !memcmp(out.text, LOG, out.len));
        /* and one flagged UTF-8 whose name is none (a byte 0xff), which libarchive gives with ARCHIVE_WARN: passed by */
        names[0] = "games/oldXname.dat";
        n = zip_bytes(zip, sizeof zip, names, texts, NULL, 2, ZIP_UTF8);
        for (k = 0; k + 18 <= n; ++k)
            if (!memcmp(zip + k, "games/oldXname.dat", 18)) zip[k + 9] = (char)0xff;
        CHECK(!tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
        CHECK(out.len == strlen(LOG) && !memcmp(out.text, LOG, out.len));
    }
    buf_free(&out);
    /* the name the unpacked text is saved as: never an archive's, as it is no archive any more */
    {
        static const char* const names[][2] = {
            {"logs.zip", "logs.log"},
            {"scarletnx-logs-2026-11-07.ZIP", "scarletnx-logs-2026-11-07.log"},
            {"game.log.gz", "game.log"},
            {"notes.TXT.gz", "notes.TXT"},
            {"run.gz", "run.log"},
            {"backup.tar.gz", "backup.tar.log"},
            {"scarletnx.log", "scarletnx.log"},
            {"plain.txt", "plain.txt"},
            {".zip", ".zip"} /* no name before it: tr_unpack takes it as text, not a zip */};
        size_t i;
        for (i = 0; i < sizeof names / sizeof *names; ++i) {
            char* got = tr_unpacked_name(names[i][0]);
            SAME(got, names[i][1]);
            free(got);
        }
    }
}

/* a zip's screenshots: by their names, in its order, without their folders, a Mac's forks and other files left out,
   each read within the bytes it may have */
static void test_zip_images(void) {
    static char zip[1 << 16];
    char png[128];
    size_t npng = small_png(png, "x"), n, cut;
    const char* names[] = {"summary.txt",
                           "captures/screenshot_1.png",
                           "__MACOSX/captures/._screenshot_1.png",
                           "frame.PPM",
                           "clip.mp4",
                           "captura_\xc3\xa9.JPG",
                           "old/notes.log",
                           "deep/er/back.gif"};
    const char* data[] = {"text\n",  png,     "fork", "P6\n1 1\n255\nRGB", "a video", "\xff\xd8\xff jpeg",
                          "a log\n", "GIF89a"};
    const size_t sizes[] = {0, npng, 0, 0, 0, 0, 0, 0};
    TrZipImages z;
    Buf out = {0};
    n = zip_bytes(zip, sizeof zip, names, data, sizes, 8, ZIP_UTF8);
    CHECK(!tr_zip_images(&z, zip, n));
    CHECK(tr_zip_next(&z) == 1);
    SAME(z.name, "screenshot_1.png");
    CHECK(z.size == (double)npng);
    CHECK(!tr_zip_read(&z, TR_IMAGE_MAX, &out) && out.len == npng && !memcmp(out.text, png, npng));
    CHECK(tr_zip_next(&z) == 1);
    SAME(z.name, "frame.PPM");
    CHECK(tr_zip_read(&z, 13, &out) == 1 && !out.len); /* 14 bytes, one past its max: none of them */
    CHECK(tr_zip_next(&z) == 1);
    SAME(z.name, "captura_\xc3\xa9.JPG"); /* its UTF-8 name, in the C locale a worker runs in */
    CHECK(tr_zip_next(&z) == 1);          /* the one before not read: passed by */
    SAME(z.name, "back.gif");
    CHECK(!tr_zip_read(&z, 6, &out) && out.len == 6); /* its max exactly */
    CHECK(!tr_zip_next(&z) && !z.name && !z.broken);
    tr_zip_done(&z);
    CHECK(tr_zip_images(&z, "not a zip at all", 16) == -1);
    /* a zip cut short in its second picture: the first whole, the second unread, the end said */
    {
        const char* two[] = {"a.png", "b.png"};
        const char* pngs[] = {png, png};
        const size_t both[] = {npng, npng};
        n = zip_bytes(zip, sizeof zip, two, pngs, both, 2, ZIP_STORED);
        for (cut = 30; cut < n && memcmp(zip + cut, "b.png", 5); ++cut) continue; /* b.png's local header's name */
        CHECK(cut < n);
        CHECK(!tr_zip_images(&z, zip, cut + 5 + 20));
        CHECK(tr_zip_next(&z) == 1 && !tr_zip_read(&z, TR_IMAGE_MAX, &out) && out.len == npng);
        if (tr_zip_next(&z) == 1) CHECK(tr_zip_read(&z, TR_IMAGE_MAX, &out) == -1);
        CHECK(!tr_zip_next(&z) && z.broken);
        tr_zip_done(&z);
    }
    buf_free(&out);
}

/* the log's summary as the bot makes it, owned */
static char* summarized(const char* text, size_t n) {
    SnxLogScan* s = calloc(1, sizeof *s);
    char* json = NULL;
    if (s && !snx_logscan(s, text, n)) json = snx_logscan_json(s, snx_demangle);
    snx_logscan_free(s);
    free(s);
    return json;
}

/* the crash report's code and memory dumps and registers stay off the site, as they stay out of the summary */
static void test_public_log(void) {
    static const char crash[] = "[   0.00] ScarletNX - Some Game\n"
                                "[   2.25]\n"
                                "*** The game crashed: signal 11 at 1300100df8 ***\n"
                                "[   2.25]   pc=164ab3c4 lr=163d4828 sp=1300100c30\n"
                                "[   2.25]   x0= 0  x1= 1300100c30  x2= 5  x3= 0\n"
                                "[   2.25]   r3 = 12\n"
                                "[   2.25]   code 164ab380: d10083ff  a9017bfd [b9400000] d65f03c0\n"
                                "[   2,25]   mem x1 1300100c30: 00000000 0000002a\n"
                                "  code at lr 163d4800: 94000010 f9400260\n"
                                "[   2.25]   info+00: 0000000000000001\n"
                                "[   2.25]    #0 163d18d8 <_ZN2nn4diag6detail10VAbortImplEv+d8>\n"
                                "[   2.25]   pc <main+10>  lr <main+4>\n"
                                "[   2.25] code that the game wrote\n"
                                "[   2.25] xenon=1 is a setting\n"
                                "the last line, no newline";
    size_t n, i;
    char *shown = tr_public_log(crash, sizeof crash - 1, &n), *before, *after, *source, *where;
    CHECK(n == strlen(shown));
    LACKS(shown, "pc=164ab3c4");
    LACKS(shown, "x1= 1300100c30");
    LACKS(shown, "r3 = 12");
    LACKS(shown, "d10083ff");
    LACKS(shown, "0000002a");
    LACKS(shown, "94000010");
    LACKS(shown, "info+00");
    HAS(shown, "*** The game crashed: signal 11 at 1300100df8 ***\n");
    HAS(shown, "#0 163d18d8 <_ZN2nn4diag6detail10VAbortImplEv+d8>\n");
    HAS(shown, "[   2.25]   pc <main+10>  lr <main+4>\n"); /* the symbols' line is no dump */
    HAS(shown, "[   2.25] code that the game wrote\n");    /* not indented: the game's own words */
    HAS(shown, "[   2.25] xenon=1 is a setting\n");
    HAS(shown, "the last line, no newline");
    /* the summary reads the log shown as it read the whole one */
    before = summarized(crash, sizeof crash - 1);
    after = summarized(shown, n);
    SAME(after, before);
    free(before);
    free(after);
    free(shown);
    shown = tr_public_log("", 0, &n);
    CHECK(shown && !*shown && !n);
    free(shown);
    { /* the players' addresses: IPv4 but the loopback's, 0.0.0.0 and masks, and e-mail; versions stay */
        static const char net[] = "ldn: this console is 192.168.1.23/255.255.255.0, the game's sockets bind there\n"
                                  "ldn: Bob joined as node 1 from 203.0.113.5, 2 of 8 nodes\n"
                                  "room: joined relay.example.org:24872 as JohnS, at 10.13.0.2:5000, 3 members\n"
                                  "net: 127.0.0.2 and 0.0.0.0 stay\n"
                                  "vulkan: 1.3.250.0.1, Windows 10.0.26100.1 and 300.1.1.1 stay\n"
                                  "room: Alice says: write to alice.b+x@mail.example.com.\n"
                                  "memcpy@GLIBC_2.14 and vkGet@1.3 stay";
        shown = tr_public_log(net, sizeof net - 1, &n);
        SAME(shown, "ldn: this console is [ip]/255.255.255.0, the game's sockets bind there\n"
                    "ldn: Bob joined as node 1 from [ip], 2 of 8 nodes\n"
                    "room: joined relay.example.org:24872 as JohnS, at [ip]:5000, 3 members\n"
                    "net: 127.0.0.2 and 0.0.0.0 stay\n"
                    "vulkan: 1.3.250.0.1, Windows 10.0.26100.1 and 300.1.1.1 stay\n"
                    "room: Alice says: write to [email].\n"
                    "memcpy@GLIBC_2.14 and vkGet@1.3 stay");
        CHECK(n == strlen(shown));
        free(shown);
    }
    { /* a home folder's name goes whole, spaces and all, as take_log puts ~ in a log for the site: with the summary of
         before ScarletNX #986 (7bde830fb), C:\Users\John Smith\x reached a public report as ~ Smith\x */
        static const char homes[] = "[   1.04] saved in C:\\Users\\John Smith\\AppData\\x.sav\n"
                                    "[   1.05] loading /home/Ana Maria/games/x.nsp\n"
                                    "[   1.06] saved in C:\\Users\\John Smith\n";
        char* tilded = snx_logscan_tilde(homes, sizeof homes - 1, &n);
        SAME(tilded, "[   1.04] saved in ~\\AppData\\x.sav\n"
                     "[   1.05] loading ~/games/x.nsp\n"
                     "[   1.06] saved in ~\n");
        LACKS(tilded, "Smith");
        LACKS(tilded, "Maria");
        CHECK(tilded && n == strlen(tilded));
        free(tilded);
    }
    { /* an absolute path outside a home: ~ and its file's name. Report 58's two lines first (a Linux player's games on a
         disk under /mnt), then the shapes the players' logs show: a Windows drive, Android's shared storage, two paths
         on a line, a JSON string's doubled backslash, and the mounts' own names, which never stay */
        static const char paths[] =
            "[   0,07] log: written to /mnt/Files/Games/NSW/.local/state/scarletnx/recompiled/0100AAAABBBB0000/"
            "0100AAAABBBB0000.log\n"
            "[   0,08] fs: ExeFS and RomFS read from the dump /mnt/Files/Games/NSW/ROMS/Some Game/Some Game "
            "[0100AAAABBBB0000] [v1376256] (1G+1U).nsp (11509,5 MB mapped)\n"
            "dump C:\\ScarletNX-windows-x86_64\\Switch\\Some Game [0100aaaabbbb0000][v0][Base].nsp (1005.2 MB mapped)\n"
            "shaders from F:\\Jogos\\ScarletNX\\0100AAAABBBB0000\\shader_cache\\0100AAAABBBB0000.vkshaders in 73 ms\n"
            "-r /storage/emulated/0/Download/Switch/Some Game.nsp --data /data/data/org.scarletnx/files/.scarletnx/\n"
            "on /run/media/someone/Disk/x.png, /Volumes/Some Disk/Games/x.nsp and D:/Games/x.xci\n"
            "WSL: /mnt/c/Games/x.nsp file:///mnt/d/x.png '/sdcard/x.nsp'\n"
            "mounts: /mnt/Arquivos, /media/john.doe and /Volumes/John's Disk   \n"
            "{\"path\":\"E:\\\\Games\\\\x.nsp\",\"other\":\"E:\\\\Saves\"}\n"
            "stay: C:\\Windows\\System32\\vulkan-1.dll, C:\\Program Files (x86)\\Steam\\x.dll, /dev/input/event16\n"
            "stay: /home/someone/mnt/x, https://example.org/mnt/x.png, /srv/mnt/x, under /mnt/ and D:\\\n"
            "stay: C:\\Users\\Some One\\x.sav and /mnt/c/users/someone/x.sav, for the homes' ~";
        char* tilded;
        shown = tr_public_log(paths, sizeof paths - 1, &n);
        SAME(shown,
             "[   0,07] log: written to ~/0100AAAABBBB0000.log\n"
             "[   0,08] fs: ExeFS and RomFS read from the dump ~/Some Game [0100AAAABBBB0000] [v1376256] "
             "(1G+1U).nsp (11509,5 MB mapped)\n"
             "dump ~\\Some Game [0100aaaabbbb0000][v0][Base].nsp (1005.2 MB mapped)\n"
             "shaders from ~\\0100AAAABBBB0000.vkshaders in 73 ms\n"
             "-r ~/Some Game.nsp --data /data/data/org.scarletnx/files/.scarletnx/\n"
             "on ~/x.png, ~/x.nsp and ~/x.xci\n"
             "WSL: ~/x.nsp file://~/x.png '~/x.nsp'\n"
             "mounts: ~ ~ ~   \n"
             "{\"path\":\"~\\\\x.nsp\",\"other\":\"~\"}\n"
             "stay: C:\\Windows\\System32\\vulkan-1.dll, C:\\Program Files (x86)\\Steam\\x.dll, /dev/input/event16\n"
             "stay: /home/someone/mnt/x, https://example.org/mnt/x.png, /srv/mnt/x, under /mnt/ and D:\\\n"
             "stay: C:\\Users\\Some One\\x.sav and /mnt/c/users/someone/x.sav, for the homes' ~");
        CHECK(n == strlen(shown));
        LACKS(shown, "Files/Games");
        LACKS(shown, "john");
        /* then the homes' ~, as take_log does: a desktop's /media/<user> mount loses its folders too, which the homes'
           ~ alone would keep */
        tilded = snx_logscan_tilde(shown, n, &n);
        HAS(tilded, "stay: ~\\x.sav and ~/x.sav, for the homes' ~");
        free(tilded);
        free(shown);
        shown = tr_public_log("at /media/someone/Disk/Games/x.nsp\n", 36, &n);
        tilded = snx_logscan_tilde(shown, n, &n);
        SAME(tilded, "at ~/x.nsp\n");
        free(tilded);
        free(shown);
        tilded = snx_logscan_tilde("at /media/someone/Disk/Games/x.nsp\n", 36, &n);
        SAME(tilded, "at ~/Disk/Games/x.nsp\n");
        free(tilded);
    }
    /* each prefix the log summary's dump() leaves out is left out here: a prefix added there fails this until it is */
    source = read_file("third_party/logscan/common/utilities/logscan.c", NULL);
    where = source ? strstr(source, "static int dump(Span line)") : NULL;
    where = where ? strstr(where, "prefixes[] = {") : NULL;
    CHECK(where != NULL);
    for (i = 0; where && *where != '}'; ++where)
        if (*where == '"') {
            size_t len = strcspn(where + 1, "\"");
            char* line = rei_format("[   2.25]   %.*s 1234: 00\n", (int)len, where + 1);
            char* left = tr_public_log(line, strlen(line), &n);
            CHECK(n == 0);
            if (n) fprintf(stderr, "  a dump line is shown: %s", line);
            free(left);
            free(line);
            where += len + 1;
            ++i;
        }
    CHECK(i == 9);
    free(source);
}

static void game(const char* summary, const char* note, int ok, const char* key, const char* title, const char* tid,
                 int named) {
    cJSON* s = cJSON_Parse(summary);
    char *k, *t, *id;
    int n;
    CHECK(tr_game(s, note, &k, &t, &id, &n) == (ok ? 0 : -1));
    if (ok) {
        SAME(k, key);
        SAME(t, title);
        CHECK(tid ? id && !strcmp(id, tid) : !id);
        CHECK(n == named);
    }
    free(k);
    free(t);
    free(id);
    cJSON_Delete(s);
}
static void test_game(void) {
    game("{\"title\":\"Some Game\",\"title_id\":\"0100aaaabbbb0000\"}", "", 1, "0100AAAABBBB0000", "Some Game",
         "0100AAAABBBB0000", 1);
    game("{\"title\":\"SUPER GAME (0100ABAB00010000/0100ABAB00010000)\",\"title_id\":null}", "", 1, "0100ABAB00010000",
         "SUPER GAME", "0100ABAB00010000", 1);
    game("{\"title\":\"0100F00D12340000\"}", "it stutters", 1, "0100F00D12340000", "0100F00D12340000",
         "0100F00D12340000", 0);
    game("{\"title\":\"E\xef\xbf\xbdJ\x01G\",\"title_id\":\"0100BEEF0000A000\"}", "", 1, "0100BEEF0000A000",
         "0100BEEF0000A000", "0100BEEF0000A000", 0);
    game("{\"title\":\"0100F00D12340000\"}", "", 1, "0100F00D12340000", "0100F00D12340000", "0100F00D12340000", 0);
    game("{\"title\":\"Tale: Of a Made Up Game\"}", "", 1, "n-tale-of-a-made-up-game", "Tale: Of a Made Up Game", NULL,
         1);
    game("{\"build\":\"ScarletNX main 1\"}", "My Game!", 1, "n-my-game", "My Game!", NULL, 0);
    game("{\"build\":\"ScarletNX main 1\"}", "\xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0", 1, "n-0adc07b2",
         "\xe3\x82\xb2\xe3\x83\xbc\xe3\x83\xa0", NULL, 0);
    game("{\"build\":\"ScarletNX main 1\"}", "", 0, NULL, NULL, NULL, 0);
}

/* ---- whole reports ---- */
static char site[64];
static Tracer tracer;
/* user 88 administers guild 33 through role 5, and guild 34 through role 6 */
static int fake_administers(void* ctx, u64 guild, u64 user, const u64* roles, int nroles) {
    (void)ctx;
    (void)user;
    return nroles == 1 && ((guild == 33 && roles[0] == 5) || (guild == 34 && roles[0] == 6));
}

static TrMessage message(u64 id, u64 author, const char* content) {
    TrMessage m;
    memset(&m, 0, sizeof m);
    m.id = id;
    m.channel = 22;
    m.guild = 33;
    m.author = author;
    m.mentioned = 1;
    m.content = rei_strdup(content);
    return m;
}
static void attach(TrMessage* m, const char* name, const char* url, double size) {
    TrAttachment* a = &m->files[m->nfiles++];
    a->name = rei_strdup(name);
    a->url = rei_strdup(url);
    a->type = rei_strdup("");
    a->size = size;
}
/* the bot's answer to m, its reply linked to its report as main.c does; the reply's id in last_reply */
static u64 last_reply = 900000;
static cJSON* respond(const TrMessage* m) {
    long report;
    cJSON* e = tr_answer(&tracer, m, &report);
    if (e) tr_replied(&tracer, report, ++last_reply);
    return e;
}
static char* at(const char* rel) { return rei_format("%s/%s", site, rel); }
static char* page(const char* rel) {
    char *path = at(rel), *text = read_file(path, NULL);
    free(path);
    return text;
}
static char* answer_text(cJSON* e) {
    char* t = cJSON_PrintUnformatted(e);
    cJSON_Delete(e);
    return t;
}

static void test_reports(void) {
    static char png[128];
    size_t npng = 8;
    TrMessage m;
    char *t, *p, *path;
    StReport r;
    StFile* files;
    int nfiles, i;
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    npng += chunk(png + npng, "IHDR", "0123456789abc", 13);
    npng += chunk(png + npng, "tEXt", "GPS here", 8);
    npng += chunk(png + npng, "IEND", "", 0);
    serve("https://cdn.discordapp.com/1/game.log", LOG, strlen(LOG));
    serve("https://cdn.discordapp.com/1/shot.png", png, npng);
    serve("https://cdn.discordapp.com/1/notes.txt", "just some notes\n", 16);

    /* a report: the log and the screenshot kept, the other file named */
    m = message(1001, 44, "<@99> crashes at the <b>title</b> screen");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", (double)strlen(LOG));
    attach(&m, "shot.png", "https://cdn.discordapp.com/1/shot.png", (double)npng);
    attach(&m, "setup.exe", "https://cdn.discordapp.com/1/setup.exe", 5);
    t = answer_text(respond(&m));
    HAS(t, "Report #1: Some Game");
    HAS(t, "https://reports.example/r/1/");
    HAS(t, "svcBreak");
    HAS(t, "1 log, 1 screenshot");
    HAS(t, "Missed: 1 service command"); /* the log's undeclared command */
    HAS(t, "setup.exe: not a log or a screenshot");
    HAS(t, "@Tracer delete 1");
    free(t);
    CHECK(downloads == 2);
    CHECK(st_get(tracer.store, 1, &r, &files, &nfiles) == 1);
    SAME(r.key, "0100AAAABBBB0000");
    SAME(r.outcome, "svcBreak");
    SAME(r.commit, "1234abc");
    SAME(r.note, "crashes at the <b>title</b> screen");
    CHECK(r.poster == 44 && r.message == 1001 && r.named);
    CHECK(nfiles == 2);
    SAME(files[0].path, "1.log");
    SAME(files[1].path, "2.png");
    HAS(files[0].summary, "\"outcome\"");
    st_report_free(&r);
    st_files_free(files, nfiles);
    /* the log keeps no home folder, the screenshot no text */
    path = at("r/1/1.log");
    p = read_file(path, NULL);
    HAS(p, "loading ~/save.bin");
    LACKS(p, "someone");
    LACKS(p, "pc=164ab3c4"); /* the registers' line stays off the site */
    HAS(p, "#1 1683a358 <_ZN2nn3hid18GetNpadJoyHoldTypeEv+38>");
    free(p);
    free(path);
    path = at("r/1/2.png");
    p = read_file(path, NULL);
    CHECK(p && !strstr(p + 8, "GPS"));
    free(p);
    free(path);
    /* the pages: everything the log and the message said escaped */
    p = page("r/1/index.html");
    HAS(p, "<h1>Report #1</h1>");
    /* the theme picker on every page, its links from the site's root however deep the page: the nginx answers them */
    HAS(p, "<body>\n<nav class=\"sws\" aria-label=\"Theme\">");
    HAS(p,
        "<a href=\"/sws/fuddles\" referrerpolicy=\"same-origin\"><img src=\"/sws/logo-fuddles.svg\" alt=\"\">Fuddles</a>");
    HAS(p, "<a href=\"/sws/dark\" referrerpolicy=\"same-origin\">Dark</a></nav>\n<header class=\"top\">");
    HAS(p, "<span class=\"badge missed\" title=\"Missed: 1 service command\">something missed</span>");
    HAS(p, "<dt>Missed</dt><dd>1 service command</dd>");
    HAS(p, "crashes at the &lt;b&gt;title&lt;/b&gt; screen");
    LACKS(p, "<b>title</b>");
    HAS(p, "~/save.bin &lt;script&gt;");
    HAS(p, "nn::hid::GetNpadJoyHoldType()");
    HAS(p, "https://github.com/scarletnx/ScarletNX/commit/1234abc");
    HAS(p, "<img src=\"2.png\"");
    HAS(p, "href=\"1.log\" download=\"game.log\"");
    HAS(p, "href=\"../../g/0100AAAABBBB0000.html\"");
    free(p);
    p = page("g/0100AAAABBBB0000.html");
    HAS(p, "<h1>Some Game</h1>");
    HAS(p, "href=\"../r/1/\"");
    free(p);
    p = page("index.html");
    HAS(p, "href=\"g/0100AAAABBBB0000.html\"");
    HAS(p, "<b>1</b> game, <b>1</b> report");
    free(p);
    p = page("all.html");
    HAS(p, "href=\"r/1/\"");
    HAS(p, "data-missed=\"something missed\"");
    HAS(p, "<select data-key=\"missed\"");
    HAS(p,
        "<select data-key=\"console\" data-fixed aria-label=\"Console\"><option value=\"\">Console: all</option><option "
        "value=\"Switch\">Switch</option><option value=\"3DS\">3DS</option>"); /* every console, never hidden */
    free(p);
    /* the JSON: the report, its files and summaries, and no Discord id */
    p = page("api/r/1.json");
    HAS(p, "\"game\":\"0100AAAABBBB0000\"");
    HAS(p, "\"path\":\"r/1/1.log\"");
    HAS(p, "\"missed\":\"1 service command\"");
    HAS(p, "\"summary\":{");
    HAS(p, "\"note\":\"crashes at the <b>title</b> screen\"");
    LACKS(p, "1001");
    LACKS(p, "\"44\"");
    free(p);
    p = page("api/games.json");
    HAS(p, "\"reports\":1");
    free(p);
    p = page("api/reports.json");
    HAS(p, "\"id\":1,");
    free(p);

    /* the same message again (the gateway after a resume): no reply, no second report */
    CHECK(!respond(&m));
    tr_message_free(&m);

    /* no log, a file that is no ScarletNX log, a broken download, a log without a game */
    m = message(1002, 44, "<@99> look");
    attach(&m, "shot.png", "https://cdn.discordapp.com/1/shot.png", (double)npng);
    t = answer_text(respond(&m));
    HAS(t, "Attach the game's ScarletNX log");
    free(t);
    tr_message_free(&m);
    m = message(1003, 44, "<@99>");
    attach(&m, "notes.txt", "https://cdn.discordapp.com/1/notes.txt", 16);
    attach(&m, "gone.log", "https://cdn.discordapp.com/1/gone.log", 16);
    attach(&m, "elsewhere.log", "https://example.com/x.log", 16);
    attach(&m, "huge.log", "https://cdn.discordapp.com/1/huge.log", 1e9);
    t = answer_text(respond(&m));
    HAS(t, "No ScarletNX log here");
    HAS(t, "notes.txt: not a ScarletNX log");
    HAS(t, "gone.log: the download failed");
    HAS(t, "elsewhere.log: not a file on Discord");
    HAS(t, "huge.log: it is 953.7 MiB, over the 64 MiB a log may be");
    free(t);
    tr_message_free(&m);

    /* deletion: someone else's refused, an admin's or the poster's done, a message deleted on Discord */
    m = message(1004, 55, "<@99> delete 1");
    t = answer_text(respond(&m));
    HAS(t, "is not yours");
    free(t);
    tr_message_free(&m);
    m = message(1010, 88, "<@99> delete 1");
    m.roles[m.nroles++] = 6;
    t = answer_text(respond(&m));
    HAS(t, "is not yours");
    free(t);
    tr_message_free(&m);
    path = at("r/1/1.log");
    CHECK(exists(path));
    m = message(1005, 88, "<@99> delete #1");
    m.roles[m.nroles++] = 5; /* an administrator */
    t = answer_text(respond(&m));
    HAS(t, "Report #1 is deleted");
    free(t);
    tr_message_free(&m);
    CHECK(!exists(path));
    free(path);
    path = at("api/r/1.json");
    CHECK(!exists(path));
    free(path);
    path = at("g/0100AAAABBBB0000.html");
    CHECK(!exists(path));
    free(path);
    p = page("index.html");
    HAS(p, "No reports yet");
    free(p);
    m = message(1006, 44, "<@99> delete 1");
    t = answer_text(respond(&m));
    HAS(t, "There is no report #1");
    free(t);
    tr_message_free(&m);

    /* a log that names its game but not its title ID goes with the reports that know the ID */
    {
        static char named[sizeof LOG];
        char* cut;
        strcpy(named, LOG);
        cut = strstr(named, "[   0.30] game:");
        memmove(cut, strchr(cut, '\n') + 1, strlen(strchr(cut, '\n') + 1) + 1);
        serve("https://cdn.discordapp.com/2/named.log", named, strlen(named));
    }
    m = message(1007, 66, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    m = message(1008, 66, "<@99>");
    attach(&m, "named.log", "https://cdn.discordapp.com/2/named.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    CHECK(st_get(tracer.store, 3, &r, NULL, NULL) == 1);
    SAME(r.key, "0100AAAABBBB0000");
    CHECK(!r.title_id);
    st_report_free(&r);
    CHECK(tr_forget(&tracer, 1008));
    CHECK(!tr_forget(&tracer, 1008));
    CHECK(st_get(tracer.store, 3, &r, NULL, NULL) == 0);
    /* a log with the title ID alone takes the name other reports gave the game */
    {
        static char bare[sizeof LOG + 16];
        char* name = strstr(strcpy(bare, LOG), "Some Game");
        memmove(name + 16, name + 9, strlen(name + 9) + 1);
        memcpy(name, "0100AAAABBBB0000", 16);
        serve("https://cdn.discordapp.com/2/bare.log", bare, strlen(bare));
    }
    m = message(1009, 66, "<@99> it stutters");
    attach(&m, "bare.log", "https://cdn.discordapp.com/2/bare.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "Report #4: Some Game");
    free(t);
    tr_message_free(&m);
    CHECK(st_get(tracer.store, 4, &r, NULL, NULL) == 1);
    CHECK(!r.named);
    SAME(r.note, "it stutters");
    st_report_free(&r);
    CHECK(tr_forget(&tracer, 1009));

    /* ten reports in an hour, then a wait */
    for (i = 0; i < TR_HOURLY; ++i) {
        m = message(2000 + (u64)i, 77, "<@99>");
        attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
        t = answer_text(respond(&m));
        if (i == TR_HOURLY - 1) HAS(t, "Report #");
        free(t);
        tr_message_free(&m);
    }
    m = message(2100, 77, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "in the last hour");
    free(t);
    now_is += 3601;
    t = answer_text(respond(&m));
    HAS(t, "Report #");
    free(t);
    tr_message_free(&m);

    /* updates: by a reply or "add N", for the sender and administrators, within the limits, taken back with their
       message; a log that names a game the report did not */
    {
        static char other[sizeof LOG + 16], other_named[sizeof LOG + 16];
        char *name, *id;
        u64 answer;
        long report;
        strcpy(other, LOG);
        name = strstr(other, "Some Game");
        memmove(name + 16, name + 9, strlen(name + 9) + 1);
        memcpy(name, "0100CCCCDDDD0000", 16);
        id = strstr(other, "0100aaaabbbb0000");
        memcpy(id, "0100ccccdddd0000", 16);
        strcpy(other_named, LOG);
        memcpy(strstr(other_named, "Some Game"), "Next Game", 9);
        memcpy(strstr(other_named, "0100aaaabbbb0000"), "0100ccccdddd0000", 16);
        serve("https://cdn.discordapp.com/3/other.log", other, strlen(other));
        serve("https://cdn.discordapp.com/3/named.log", other_named, strlen(other_named));
        m = message(4000, 101, "<@99>");
        attach(&m, "other.log", "https://cdn.discordapp.com/3/other.log", 10);
        t = answer_text(respond(&m));
        HAS(t, "Report #16: 0100CCCCDDDD0000");
        free(t);
        tr_message_free(&m);
        answer = last_reply;
        /* a reply to an answer the bot did not keep (posted before it kept them): its embed names the report */
        m = message(3999, 101, "<@99> from an old answer");
        m.reply_to = 777777;
        m.reply_report = 16;
        t = answer_text(respond(&m));
        HAS(t, "0 logs, 0 screenshots, a note");
        free(t);
        tr_message_free(&m);
        CHECK(st_report_of(tracer.store, 777777) == 16);
        /* someone else's reply is refused */
        m = message(4001, 102, "<@99> same here");
        m.reply_to = answer;
        attach(&m, "shot.png", "https://cdn.discordapp.com/1/shot.png", (double)npng);
        t = answer_text(respond(&m));
        HAS(t, "Report #16 is not yours");
        free(t);
        tr_message_free(&m);
        /* the sender's reply to the answer adds a screenshot and a note */
        m = message(4002, 101, "<@99> after the boss <i>");
        m.reply_to = answer;
        attach(&m, "shot.png", "https://cdn.discordapp.com/1/shot.png", (double)npng);
        t = answer_text(respond(&m));
        HAS(t, "Report #16: 0100CCCCDDDD0000");
        HAS(t, "0 logs, 1 screenshot, a note");
        free(t);
        CHECK(!respond(&m)); /* the gateway's event again */
        tr_message_free(&m);
        p = page("r/16/index.html");
        HAS(p, "after the boss &lt;i&gt;");
        HAS(p, "<img src=\"2.png\"");
        free(p);
        /* an administrator's "add 16", a note alone; nothing at all is refused */
        m = message(4003, 88, "<@99> add 16 also in the menu");
        m.roles[m.nroles++] = 5;
        t = answer_text(respond(&m));
        HAS(t, "0 logs, 0 screenshots, a note");
        free(t);
        tr_message_free(&m);
        m = message(4004, 101, "<@99> add 16");
        t = answer_text(respond(&m));
        HAS(t, "Nothing to add");
        free(t);
        tr_message_free(&m);
        /* three logs at most: the report has one, two more are kept; the second names the game */
        m = message(4005, 101, "<@99>");
        m.reply_to = 4000; /* the report's own message */
        attach(&m, "named.log", "https://cdn.discordapp.com/3/named.log", 10);
        attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
        attach(&m, "third.log", "https://cdn.discordapp.com/1/game.log", 10);
        t = answer_text(respond(&m));
        HAS(t, "Report #16: Next Game");
        HAS(t, "named by its new log");
        HAS(t, "2 logs, 0 screenshots");
        HAS(t, "third.log: a report keeps 3 logs");
        free(t);
        tr_message_free(&m);
        CHECK(st_get(tracer.store, 16, &r, &files, &nfiles) == 1);
        SAME(r.title, "Next Game");
        SAME(r.key, "0100CCCCDDDD0000");
        CHECK(r.named && nfiles == 4);
        SAME(files[2].path, "3.log");
        SAME(files[3].path, "4.log");
        st_report_free(&r);
        st_files_free(files, nfiles);
        p = page("g/0100CCCCDDDD0000.html");
        HAS(p, "<h1>Next Game</h1>");
        free(p);
        p = page("api/r/16.json");
        HAS(p, "\"notes_added\":[{");
        HAS(p, "also in the menu");
        free(p);
        /* a reply to the update's answer reaches the report too; a PPM frame is kept as a PNG */
        {
            static const char frame[] = "P6\n2 2\n255\nRGBrgbRGBrgb";
            serve("https://cdn.discordapp.com/1/frame.ppm", frame, sizeof frame - 1);
        }
        m = message(4006, 101, "<@99> add #16");
        attach(&m, "shot.png", "https://cdn.discordapp.com/1/shot.png", (double)npng);
        attach(&m, "frame-0-01.ppm", "https://cdn.discordapp.com/1/frame.ppm", 22);
        {
            static char clip[256];
            serve("https://cdn.discordapp.com/1/clip.mp4", clip, mp4(clip, sizeof clip));
        }
        attach(&m, "clip.mp4", "https://cdn.discordapp.com/1/clip.mp4", 90);
        attach(&m, "again.mp4", "https://cdn.discordapp.com/1/clip.mp4", 90);
        attach(&m, "third.mp4", "https://cdn.discordapp.com/1/clip.mp4", 90);
        t = answer_text(respond(&m));
        HAS(t, "0 logs, 2 screenshots, 2 videos");
        HAS(t, "third.mp4: a report keeps 2 videos");
        free(t);
        tr_message_free(&m);
        p = page("r/16/index.html");
        HAS(p, "<img src=\"6.png\" alt=\"frame-0-01.ppm\"");
        HAS(p, "<video controls preload=\"metadata\" src=\"7.mp4\"></video>");
        free(p);
        path = at("r/16/6.png");
        p = read_file(path, NULL);
        CHECK(p && !memcmp(p, "\x89PNG", 4));
        free(p);
        free(path);
        m = message(4007, 101, "<@99> delete");
        t = answer_text(respond(&m));
        HAS(t, "Which report?");
        free(t);
        tr_message_free(&m);
        /* the update's message deleted: its screenshot and its note go, the report stays */
        CHECK(tr_forget(&tracer, 4002));
        path = at("r/16/2.png");
        CHECK(!exists(path));
        free(path);
        p = page("r/16/index.html");
        LACKS(p, "after the boss");
        HAS(p, "also in the menu");
        free(p);
        CHECK(!tr_forget(&tracer, 4002));
        /* a reply with "delete" deletes the report it answers */
        m = message(4008, 101, "<@99> delete");
        m.reply_to = answer;
        t = answer_text(respond(&m));
        HAS(t, "Report #16 is deleted");
        free(t);
        tr_message_free(&m);
        CHECK(st_get(tracer.store, 16, &r, NULL, NULL) == 0);
        CHECK(st_report_of(tracer.store, answer) == 0); /* its messages went with it */
        path = at("r/16/5.png");
        CHECK(!exists(path));
        free(path);
        (void)report;
    }

    /* the help */
    m = message(3000, 44, "<@99> help");
    t = answer_text(respond(&m));
    HAS(t, "delete 12");
    free(t);
    tr_message_free(&m);

    /* every page drawn again, as after an upgrade */
    CHECK(!site_rebuild(tracer.store, site));
    p = page("index.html");
    HAS(p, "<b>1</b> game, <b>12</b> reports");
    free(p);
}

/* one JSON-RPC message to the MCP server: its answer and HTTP status */
static char* ask(const Mcp* m, const char* body, int* status) { return mcp_handle(m, body, strlen(body), status); }
static char* call(const Mcp* m, const char* tool, const char* args) {
    int status;
    char *body = rei_format("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"%s\","
                            "\"arguments\":%s}}",
                            tool, args),
         *text = ask(m, body, &status);
    CHECK(status == 200);
    free(body);
    return text;
}

/* the MCP server over the site test_reports left: report 2 and reports 5 to 15 of one game, all svcBreak */
static void test_mcp(void) {
    Mcp m;
    int status;
    char* t;
    cJSON* o;
    TrMessage add = message(5000, 66, "<@99> add 2");
    attach(&add, "shot.png", "https://cdn.discordapp.com/1/shot.png", 10);
    free(answer_text(respond(&add))); /* report 2 message_gets a screenshot, 2.png */
    tr_message_free(&add);
    m.root = site;
    m.url = "https://reports.example";
    t = ask(&m,
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":"
            "\"2025-03-26\",\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}",
            &status);
    CHECK(status == 200);
    HAS(t, "\"protocolVersion\":\"2025-03-26\"");
    HAS(t, "\"name\":\"tracer\"");
    HAS(t, "\"tools\":{\"listChanged\":false}");
    HAS(t, "\"id\":1");
    free(t);
    t = ask(&m,
            "{\"jsonrpc\":\"2.0\",\"id\":\"a\",\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"1999\"}}",
            &status);
    HAS(t, "\"protocolVersion\":\"2025-06-18\"");
    HAS(t, "\"id\":\"a\"");
    free(t);
    CHECK(!ask(&m, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", &status) && status == 202);
    t = ask(&m, "{nope", &status);
    CHECK(status == 400);
    HAS(t, "-32700");
    free(t);
    t = ask(&m, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/list\"}", &status);
    HAS(t, "-32601");
    free(t);
    t = ask(&m, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}", &status);
    o = cJSON_Parse(t);
    CHECK(cJSON_GetArraySize(jpath(o, "result.tools")) == 9); /* the reports' six, the runs' three */
    cJSON_Delete(o);
    HAS(t, "\"read_log\"");
    free(t);

    t = call(&m, "list_games", "{\"query\":\"some GAME\"}");
    HAS(t, "\\\"count\\\":1");
    HAS(t, "https://reports.example/g/0100AAAABBBB0000.html");
    free(t);
    t = call(&m, "list_games", "{}");
    HAS(t, "\\\"count\\\":1");
    free(t);
    t = call(&m, "list_games", "{\"console\":\"switch\"}");
    HAS(t, "\\\"count\\\":1");
    free(t);
    t = call(&m, "search_reports", "{\"console\":\"3DS\"}");
    HAS(t, "\\\"matched\\\":0");
    free(t);
    t = call(&m, "list_games", "{\"query\":\"made up\"}");
    HAS(t, "\\\"count\\\":0");
    free(t);
    t = call(&m, "search_reports", "{\"game\":\"0100aaaabbbb0000\",\"outcome\":\"SVCBREAK\",\"limit\":2}");
    HAS(t, "\\\"matched\\\":12");
    HAS(t, "\\\"shown\\\":2");
    HAS(t, "https://reports.example/r/15/");
    LACKS(t, "r/13/");
    free(t);
    t = call(&m, "search_reports", "{\"signature\":\"GetNpadJoyHoldType\",\"gpu\":\"some gpu\",\"query\":\"#2\"}");
    HAS(t, "\\\"matched\\\":1");
    free(t);
    { /* a query's words: 16 at most, each found in time linear in a report's fields */
        Buf words = {0}, args = {0};
        int i;
        for (i = 0; i < MCP_WORDS; ++i) buf_add(&words, i % 2 ? " svcbreak" : " SOME");
        buf_printf(&args, "{\"query\":\"%s\"}", words.text);
        t = call(&m, "search_reports", args.text);
        HAS(t, "\\\"matched\\\":12");
        free(t);
        t = call(&m, "list_games", args.text);
        HAS(t, "\\\"count\\\":1");
        free(t);
        buf_add(&words, " game");
        buf_free(&args);
        buf_printf(&args, "{\"query\":\"%s\"}", words.text);
        t = call(&m, "search_reports", args.text);
        HAS(t, "query has 17 words: 16 at most");
        HAS(t, "\"isError\":true");
        free(t);
        t = call(&m, "list_games", args.text);
        HAS(t, "query has 17 words: 16 at most");
        free(t);
        buf_free(&args);
        buf_free(&words);
    }
    t = call(&m, "get_report", "{\"id\":2}");
    HAS(t, "https://reports.example/r/2/1.log");
    HAS(t, "\\\"summary\\\":{");
    LACKS(t, "isError");
    HAS(t, "\\\"symbolize\\\":{\\\"title_id\\\":\\\"0100AAAABBBB0000\\\",\\\"game_version\\\":\\\"1.2.3\\\","
           "\\\"addresses\\\":[\\\"163d18d8\\\",\\\"1683a358\\\"]");
    free(t);
    t = call(&m, "get_screenshot", "{\"id\":2}");
    HAS(t, "{\"type\":\"image\",\"data\":\"iVBORw0KGgo"); /* a PNG's first bytes, in base64 */
    HAS(t, "\"mimeType\":\"image/png\"");
    HAS(t, "screenshot 1 of 1: shot.png, https://reports.example/r/2/2.png");
    LACKS(t, "isError");
    free(t);
    t = call(&m, "get_screenshot", "{\"id\":2,\"n\":2}");
    HAS(t, "has 1 screenshot, not a screenshot 2");
    HAS(t, "\"isError\":true");
    free(t);
    t = call(&m, "get_report", "{\"id\":999}");
    HAS(t, "there is no report #999");
    HAS(t, "\"isError\":true");
    free(t);
    t = call(&m, "get_report", "{}");
    HAS(t, "\"isError\":true");
    free(t);
    t = call(&m, "read_log", "{\"id\":2,\"grep\":\"SVCBREAK\"}");
    HAS(t, "11 lines; 1 from line 1 on hold"); /* LOG's 12 without its registers' line */
    HAS(t, "9: *** The game called svcBreak");
    free(t);
    t = call(&m, "read_log", "{\"id\":2,\"start\":3,\"lines\":2}");
    HAS(t, "lines 3 to 4 shown; go on with start=5");
    HAS(t, "3: [   0.00] system:");
    LACKS(t, "5: ");
    free(t);
    t = call(&m, "read_log", "{\"id\":2,\"log\":2}");
    HAS(t, "has 1 log, not a log 2");
    free(t);
    t = call(&m, "signatures", "{}");
    HAS(t, "\\\"signature\\\":\\\"svcBreak in _ZN2nn3hid18GetNpadJoyHoldTypeEv\\\"");
    HAS(t, "\\\"reports\\\":12");
    HAS(t, "\\\"newest\\\":[15,14,13,12,11]");
    free(t);
    t = ask(&m, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{\"name\":\"rm\"}}", &status);
    HAS(t, "-32602");
    free(t);
}

/* a database of the first schema (no user_version) brought to the last: each report's message leads to it, each
   file knows its message, the notes' table is there */
static void test_upgrade(void) {
    char* path = rei_format("%s/old.db", site);
    sqlite3* db;
    Store* s;
    StFile* files;
    int nfiles;
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db,
                       "CREATE TABLE reports(id INTEGER PRIMARY KEY AUTOINCREMENT, created REAL NOT NULL, guild INTEGER"
                       " NOT NULL, channel INTEGER NOT NULL, message INTEGER NOT NULL UNIQUE, poster INTEGER NOT NULL,"
                       " game TEXT NOT NULL, title TEXT NOT NULL, named INTEGER NOT NULL, title_id TEXT, note TEXT,"
                       " version TEXT, build TEXT, commit_id TEXT, branch TEXT, system TEXT, gpu TEXT, driver TEXT,"
                       " outcome TEXT, signature TEXT);"
                       "CREATE TABLE files(report INTEGER NOT NULL REFERENCES reports(id) ON DELETE CASCADE, n INTEGER"
                       " NOT NULL, kind TEXT NOT NULL, name TEXT NOT NULL, path TEXT NOT NULL, bytes REAL NOT NULL,"
                       " summary TEXT, PRIMARY KEY(report, n));"
                       "INSERT INTO reports(created, guild, channel, message, poster, game, title, named) VALUES(1, 1,"
                       " 2, 7777, 3, 'K', 'T', 1);"
                       "INSERT INTO files VALUES(1, 1, 'log', 'a.log', '1.log', 10, NULL);",
                       NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    s = st_open(path);
    CHECK(s != NULL);
    if (s) {
        CHECK(st_report_of(s, 7777) == 1);
        CHECK(st_counts(s, 1, &nfiles, &nfiles, &nfiles) == 1);
        CHECK(!st_update(s, 1, 7778, 2, NULL, 0, "a note"));
        CHECK(st_take_back(s, 7778, &files, &nfiles) == 1 && nfiles == 0);
        st_files_free(files, nfiles);
        CHECK(st_take_back(s, 7777, &files, &nfiles) == 0); /* the report's own message is not an update */
        { /* a report from before the agents is a person's, and the list starts empty */
            StReport r;
            StAgent* agents;
            int n;
            CHECK(st_get(s, 1, &r, NULL, NULL) == 1 && !r.agent && !r.pr);
            st_report_free(&r);
            CHECK(st_agents(s, &agents, &n) == 0 && n == 0 && !agents);
            CHECK(st_agent(s, 3) == 0);
        }
        st_close(s);
        s = st_open(path); /* opened again: nothing left to upgrade */
        CHECK(s != NULL);
        st_close(s);
    }
    free(path);
}

/* the reports summarized again when the log summary changed, once: report 2's facts as its log says them */
static void test_rescan(void) {
    StReport r;
    CHECK(st_set_facts(tracer.store, &(StReport){.id = 2, .outcome = "stale"}) == 0);
    CHECK(st_get(tracer.store, 2, &r, NULL, NULL) == 1);
    SAME(r.outcome, "stale");
    st_report_free(&r);
    CHECK(tr_rescan(&tracer, "a") == 12);
    CHECK(st_get(tracer.store, 2, &r, NULL, NULL) == 1);
    SAME(r.outcome, "svcBreak");
    SAME(r.signature, "svcBreak in _ZN2nn3hid18GetNpadJoyHoldTypeEv");
    SAME(r.title, "Some Game"); /* the game stays as it was */
    SAME(r.missed, "1 service command");
    SAME(r.console, "Switch");
    st_report_free(&r);
    CHECK(tr_rescan(&tracer, "a") == 0); /* the same summary: nothing to do */
    /* a report filed under another game than its log names (an older summary's mistake) is filed again */
    CHECK(!st_set_game(tracer.store, 2, "0100DDDD00000000", "Wrong Game", "0100DDDD00000000", 1));
    CHECK(!site_update(tracer.store, site, 2, "0100DDDD00000000"));
    {
        char* path = at("g/0100DDDD00000000.html");
        CHECK(exists(path));
        free(path);
    }
    CHECK(tr_rescan(&tracer, "c") == 12);
    CHECK(st_get(tracer.store, 2, &r, NULL, NULL) == 1);
    SAME(r.key, "0100AAAABBBB0000");
    SAME(r.title, "Some Game");
    st_report_free(&r);
    {
        char* path = at("g/0100DDDD00000000.html");
        CHECK(!exists(path)); /* the wrong game's page went with its last report */
        free(path);
    }
    CHECK(tr_rescan(&tracer, "b") == 12);
    { /* a log kept before the site left its dumps out: written again without them, its size with it */
        char *path = at("r/2/1.log"), *text = read_file(path, NULL), *dumped;
        StFile* files;
        int nfiles;
        size_t n = 0;
        CHECK(text != NULL);
        dumped = rei_format("%s[   2.25]   code 164ab380: d10083ff  a9017bfd\n", text ? text : "");
        CHECK(!site_write(site, "r/2/1.log", dumped, strlen(dumped)));
        CHECK(tr_rescan(&tracer, "e") == 12);
        free(text);
        text = read_file(path, &n);
        LACKS(text, "d10083ff");
        HAS(text, "GetNpadJoyHoldType");
        CHECK(st_get(tracer.store, 2, &r, &files, &nfiles) == 1);
        CHECK(nfiles >= 1 && files[0].bytes == (double)n);
        st_report_free(&r);
        st_files_free(files, nfiles);
        free(dumped);
        /* and one kept before paths outside a home were cut (report 58's): its folders go at the next start */
        dumped = rei_format("%s[   3.00] fs: read from the dump /mnt/Files/Games/Some Game.nsp (9 MB)\n", text);
        CHECK(!site_write(site, "r/2/1.log", dumped, strlen(dumped)));
        CHECK(tr_rescan(&tracer, "f") == 12);
        free(text);
        text = read_file(path, &n);
        HAS(text, "fs: read from the dump ~/Some Game.nsp (9 MB)\n");
        LACKS(text, "Files/Games");
        free(dumped);
        free(text);
        free(path);
    }
}

/* the games' names from the list: an update's and an add-on's id find their game, a report its logs don't name is named
   by it at once, one made before the list at the next start, and a log's own name stays first */
/* what the runtime missed, counted: shaders by the shaders (compute ones too), the rest by the different ones */
/* names that are not ASCII: a log's own UTF-8 name kept through to the reply, the pages and the JSON; a name that
   ScarletNX's launcher's Share Log wrote as '?' a byte taken from the list instead, and one kept so repaired */
static char* named_log(const char* name, const char* id) {
    return rei_format("[   0.00] ScarletNX - %s\n[   0.00] build: ScarletNX main 1234abc (clang 23.1.3, Windows "
                      "x86_64)\n[   0.30] game: %s, version 1.0.0\n",
                      name, id);
}
static void test_names(void) {
    static const char list_text[] = "0100CAFE00000000\tCaf\xc3\xa9 Racer\n"
                                    "0100F00D00000000\t\xe6\x9c\x88\xe3\x81\xae\xe6\x97\x85 the 1st\n";
    char *good = named_log("Caf\xc3\xa9 Racer Deluxe", "0100c0de00000000"),
         *latin = named_log("Caf?? Racer", "0100cafe00000000"),
         *japanese = named_log("????????? the 1st", "0100f00d00000000");
    const Titles* was = tracer.titles;
    Titles list;
    char *path = at("names.tsv"), *t, *p, *key, *title, *tid;
    long a, b, c;
    int named;
    StReport r;
    TrMessage m;
    cJSON* summary = cJSON_Parse("{\"title\":\"Caf?? Racer\",\"title_id\":\"0100CAFE00000000\"}");
    CHECK(!tr_game(summary, "", &key, &title, &tid, &named) && !named); /* the launcher's '?', not a name */
    SAME(title, "Caf?? Racer");
    free(key);
    free(title);
    free(tid);
    cJSON_Delete(summary);
    serve("https://cdn.discordapp.com/9/good.log", good, strlen(good));
    serve("https://cdn.discordapp.com/9/latin.log", latin, strlen(latin));
    serve("https://cdn.discordapp.com/9/japanese.log", japanese, strlen(japanese));
    CHECK(!site_write(site, "names.tsv", list_text, sizeof list_text - 1));
    CHECK(!tr_titles_load(&list, path));
    /* the log's own name, é and all, to the card, the pages and the JSON */
    tracer.titles = &list;
    m = message(6500, 140, "<@99>");
    attach(&m, "good.log", "https://cdn.discordapp.com/9/good.log", 10);
    t = answer_text(respond(&m));
    c = st_by_message(tracer.store, 6500);
    HAS(t, ": Caf\xc3\xa9 Racer Deluxe\"");
    free(t);
    tr_message_free(&m);
    /* a Japanese name the launcher wrote as '?': the list's */
    m = message(6501, 140, "<@99>");
    attach(&m, "japanese.log", "https://cdn.discordapp.com/9/japanese.log", 10);
    t = answer_text(respond(&m));
    b = st_by_message(tracer.store, 6501);
    HAS(t, ": \xe6\x9c\x88\xe3\x81\xae\xe6\x97\x85 the 1st\"");
    LACKS(t, "??");
    free(t);
    tr_message_free(&m);
    {
        char *rel = rei_format("r/%ld/index.html", b), *json = rei_format("api/r/%ld.json", b);
        p = page(rel);
        HAS(p, "\xe6\x9c\x88\xe3\x81\xae\xe6\x97\x85 the 1st");
        free(p);
        p = page(json);
        HAS(p, "\"title\":\"\xe6\x9c\x88\xe3\x81\xae\xe6\x97\x85 the 1st\"");
        free(p);
        free(rel);
        free(json);
        rel = rei_format("r/%ld/index.html", c);
        p = page(rel);
        HAS(p, "Caf\xc3\xa9 Racer Deluxe");
        free(p);
        free(rel);
        p = page("index.html");
        HAS(p, "Caf\xc3\xa9 Racer Deluxe");
        free(p);
    }
    /* a report kept before this, named by the launcher's '?': named again from the list at the next start */
    tracer.titles = NULL;
    m = message(6502, 140, "<@99>");
    attach(&m, "latin.log", "https://cdn.discordapp.com/9/latin.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    a = st_by_message(tracer.store, 6502);
    CHECK(st_get(tracer.store, a, &r, NULL, NULL) == 1);
    SAME(r.title, "Caf?? Racer"); /* no list: what the log said, as a name of no weight */
    CHECK(!r.named);
    CHECK(!st_set_game(tracer.store, a, r.key, r.title, r.title_id, 1)); /* as the reports before this kept it */
    st_report_free(&r);
    tracer.titles = &list;
    CHECK(tr_rescan(&tracer, "names again") > 0);
    CHECK(st_get(tracer.store, a, &r, NULL, NULL) == 1);
    SAME(r.title, "Caf\xc3\xa9 Racer");
    st_report_free(&r);
    CHECK(!site_rebuild(tracer.store, site));
    p = page("index.html");
    HAS(p, ">Caf\xc3\xa9 Racer<");
    LACKS(p, "Caf??");
    free(p);
    tracer.titles = was;
    tr_titles_free(&list);
    free(path);
    free(good);
    free(latin);
    free(japanese);
}

static void test_missed(void) {
    cJSON* s = cJSON_Parse(
        "{\"missed\":[{\"kind\":\"shader\",\"what\":\"a jump table\",\"count\":763},{\"kind\":\"shader\","
        "\"what\":\"unknown opcode\",\"count\":352},{\"kind\":\"compute shader\",\"what\":\"x\",\"count\":1},"
        "{\"kind\":\"texture format\",\"what\":\"0\",\"count\":3},{\"kind\":\"macro\",\"what\":\"a\",\"count\":1},"
        "{\"kind\":\"macro compile\",\"what\":\"b\",\"count\":9}],\"ipc\":[{\"kind\":\"undeclared\"},"
        "{\"kind\":\"unknown\"}]}");
    char* t = tr_missed(s);
    SAME(t, "1116 shaders, 1 texture format, 2 macros, 2 service commands");
    free(t);
    cJSON_Delete(s);
    s = cJSON_Parse("{\"missed\":[],\"ipc\":[]}");
    CHECK(!tr_missed(s));
    cJSON_Delete(s);
    CHECK(!tr_missed(NULL));
}

static void test_titles(void) {
    static const char list_text[] =
        "# title ID, name\n0100EEEE00000000\tListed Game\nnot a line\n"
        "0100aaaabbbb0000\tSome Game From The List\nAGB-ZQXE\tMade Up Quest - Green Version\n";
    static char bare[sizeof LOG + 16];
    Titles list;
    char *path = at("titles.tsv"), *t, *name;
    StReport r;
    TrMessage m;
    long first, second;
    CHECK(!site_write(site, "titles.tsv", list_text, sizeof list_text - 1));
    CHECK(!tr_titles_load(&list, path));
    CHECK(list.n == 3 && strlen(list.version) == 16);
    SAME(tr_titles_name(&list, "GBA", "zqxe"), "Made Up Quest - Green Version");
    SAME(tr_titles_name(&list, "Switch", "0100EEEE00000000"), "Listed Game");
    CHECK(!tr_titles_name(&list, "3DS", "0100EEEE00000000")); /* the list has the Switch's and the GBA's */
    CHECK(!tr_titles_name(&list, "GBA", "BPEJ"));
    SAME(tr_titles_name(&list, NULL, "0100EEEE00000000"), "Listed Game");
    SAME(tr_titles_name(&list, NULL, "0100eeee00000800"), "Listed Game");
    SAME(tr_titles_name(&list, NULL, "0100EEEE00001001"), "Listed Game");
    CHECK(!tr_titles_name(&list, NULL, "0100FFFF00000000"));
    CHECK(!tr_titles_name(NULL, NULL, "0100EEEE00000000"));
    name = strstr(strcpy(bare, LOG), "Some Game");
    memmove(name + 16, name + 9, strlen(name + 9) + 1);
    memcpy(name, "0100EEEE00000000", 16);
    memcpy(strstr(bare, "0100aaaabbbb0000"), "0100eeee00000000", 16);
    serve("https://cdn.discordapp.com/6/bare.log", bare, strlen(bare));
    m = message(6000, 120, "<@99>");
    attach(&m, "bare.log", "https://cdn.discordapp.com/6/bare.log", 10);
    t = answer_text(respond(&m));
    HAS(t, ": 0100EEEE00000000\""); /* no list yet: its title ID */
    free(t);
    tr_message_free(&m);
    first = st_by_message(tracer.store, 6000);
    tracer.titles = &list;
    CHECK(tr_rescan(&tracer, "with the list") > 0);
    CHECK(st_get(tracer.store, first, &r, NULL, NULL) == 1);
    SAME(r.title, "Listed Game");
    CHECK(!r.named);
    st_report_free(&r);
    m = message(6001, 120, "<@99>");
    attach(&m, "bare.log", "https://cdn.discordapp.com/6/bare.log", 10);
    t = answer_text(respond(&m));
    HAS(t, ": Listed Game\"");
    free(t);
    tr_message_free(&m);
    second = st_by_message(tracer.store, 6001);
    CHECK(st_get(tracer.store, 2, &r, NULL, NULL) == 1);
    SAME(r.title, "Some Game"); /* its log named it */
    st_report_free(&r);
    {
        char* p = page("index.html");
        HAS(p, ">Listed Game<");
        free(p);
    }
    /* the other consoles: a 3DS game by its title ID, a Vita game by its name, a GBA game by its code and the list */
    {
        static const char three[] = "Game: Some 3DS Game (0004000000ABC400) - ScarletNX main d22bbab (clang 23.1.4, "
                                    "Linux x86_64)\nNo Vulkan device: no frames will be drawn, shown or saved\n";
        static const char vita[] = "Game: Some Vita Game - ScarletNX main 1234abc (clang 23.1.3, Linux x86_64)\n";
        static const char gba[] = "ScarletNX - MADEUP QUEST (GBA)\nbuild: ScarletNX main 1234abc (clang 23.1.3, Linux "
                                  "x86_64)\ncartridge: ZQXE\n";
        static const struct {
            const char *text, *url, *key, *title, *console, *reply;
        } cases[] = {{three, "https://cdn.discordapp.com/7/3ds.log", "0004000000ABC400", "Some 3DS Game", "3DS",
                      ": Some 3DS Game (3DS)\""},
                     {vita, "https://cdn.discordapp.com/7/vita.log", "n-vita-some-vita-game", "Some Vita Game", "Vita",
                      ": Some Vita Game (Vita)\""},
                     {gba, "https://cdn.discordapp.com/7/gba.log", "gba-ZQXE", "Made Up Quest - Green Version", "GBA",
                      ": Made Up Quest - Green Version (GBA)\""}};
        size_t c;
        for (c = 0; c < sizeof cases / sizeof *cases; ++c) {
            long id;
            serve(cases[c].url, cases[c].text, strlen(cases[c].text));
            m = message(6100 + (u64)c, 121, "<@99>");
            attach(&m, "last-run.log.txt", cases[c].url, 10);
            t = answer_text(respond(&m));
            HAS(t, cases[c].reply);
            free(t);
            tr_message_free(&m);
            id = st_by_message(tracer.store, 6100 + (u64)c);
            CHECK(st_get(tracer.store, id, &r, NULL, NULL) == 1);
            SAME(r.key, cases[c].key);
            SAME(r.title, cases[c].title);
            SAME(r.console, cases[c].console);
            st_report_free(&r);
        }
        {
            char* p = page("index.html");
            HAS(p, "data-console=\"GBA\"");
            HAS(p, "GBA · ZQXE");
            free(p);
        }
        for (c = 0; c < sizeof cases / sizeof *cases; ++c) CHECK(tr_forget(&tracer, 6100 + (u64)c));
    }
    CHECK(tr_forget(&tracer, 6000) && tr_forget(&tracer, 6001) && first && second);
    tracer.titles = NULL;
    tr_titles_free(&list);
    free(path);
}

/* the hourly limit counts what was asked: reports deleted since, files that were no log, and updates */
/* the workers a message got: tr_take here, counted */
static int takes;
static int counted_take(void* ctx, Tracer* t, const TrMessage* m, Taken* k, char** why) {
    (void)ctx;
    *why = NULL;
    ++takes;
    tr_take(t, k, m);
    return 0;
}
/* the site's disk as the tests set it: its free bytes, -1 for one that cannot be read */
static double disk_now;
static double disk_free(const char* path, char** why) {
    (void)path;
    *why = disk_now < 0 ? rei_strdup("statvfs: a fake failure") : NULL;
    return disk_now;
}

/* the floor of the site's disk: a message whose files would go under it refused before any download, with the values;
   one that fits taken; an update the same; no floor with 0 */
static void test_disk(void) {
    TrMessage m;
    char* t;
    long id;
    tracer.free_bytes = disk_free;
    tracer.min_free = 1024.0 * 1048576;
    now_is += 3601; /* a new hour for the person's limit */
    disk_now = 1030.0 * 1048576;
    downloads = 0;
    m = message(2700, 82, "<@99> it crashes");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10.0 * 1048576);
    t = answer_text(respond(&m));
    HAS(t, "Nothing was kept: the site's disk has 1030 MiB free, and Tracer keeps 1024 MiB of it free; these files "
           "(10.0 MiB) would go under that.");
    free(t);
    CHECK(downloads == 0 && !st_by_message(tracer.store, 2700));
    tr_message_free(&m);
    disk_now = 2048.0 * 1048576; /* room again: taken */
    m = message(2701, 82, "<@99> it crashes");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10.0 * 1048576);
    t = answer_text(respond(&m));
    HAS(t, "Report #");
    free(t);
    tr_message_free(&m);
    id = st_by_message(tracer.store, 2701);
    CHECK(id > 0 && downloads == 1);
    disk_now = 1025.0 * 1048576; /* an update of 2 MiB: refused too */
    m = message(2702, 82, "<@99> a screenshot");
    m.reply_to = 2701;
    attach(&m, "shot.png", "https://cdn.discordapp.com/1/shot.png", 2.0 * 1048576);
    t = answer_text(respond(&m));
    HAS(t, "these files (2.0 MiB) would go under that");
    free(t);
    tr_message_free(&m);
    CHECK(!st_report_of(tracer.store, 2702));
    disk_now = -1; /* a disk that cannot be read refuses, saying why */
    m = message(2703, 82, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "the free space of the site's disk could not be read (statvfs: a fake failure)");
    free(t);
    tr_message_free(&m);
    tracer.min_free = 0; /* no floor: no question */
    m = message(2704, 82, "<@99> again");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "Report #");
    free(t);
    tr_message_free(&m);
    CHECK(tr_forget(&tracer, 2701) && tr_forget(&tracer, 2704));
    tracer.free_bytes = NULL;
    { /* the real one: this machine's disk, read */
        char* why;
        CHECK(tr_free_bytes(site, &why) > 0 && !why);
        CHECK(tr_free_bytes("/nonesuch/folder", &why) < 0);
        HAS(why, "statvfs /nonesuch/folder: ");
        free(why);
    }
}

static void test_limits(void) {
    TrMessage m;
    char* t;
    int i;
    now_is += 3601;
    for (i = 0; i < TR_HOURLY; ++i) {
        m = message(2200 + (u64)i, 78, "<@99>");
        attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
        t = answer_text(respond(&m));
        HAS(t, "Report #");
        free(t);
        tr_message_free(&m);
        CHECK(tr_forget(&tracer, 2200 + (u64)i));
    }
    m = message(2300, 78, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "You sent 10 reports and updates in the last hour");
    free(t);
    tr_message_free(&m);
    downloads = 0;
    for (i = 0; i <= TR_HOURLY; ++i) {
        m = message(2400 + (u64)i, 79, "<@99>");
        attach(&m, "notes.txt", "https://cdn.discordapp.com/1/notes.txt", 10);
        t = answer_text(respond(&m));
        HAS(t, i < TR_HOURLY ? "No ScarletNX log here" : "in the last hour");
        free(t);
        tr_message_free(&m);
    }
    CHECK(downloads == TR_HOURLY);
    m = message(2500, 80, "<@99>"); /* no file: nothing to download, nothing counted, no worker */
    tracer.take = counted_take;
    takes = 0;
    t = answer_text(respond(&m));
    HAS(t, "Attach the game's ScarletNX log");
    free(t);
    tr_message_free(&m);
    CHECK(takes == 0);
    tracer.take = NULL;
    {
        long made;
        m = message(2501, 80, "<@99>");
        attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
        free(answer_text(respond(&m)));
        tr_message_free(&m);
        made = st_report_of(tracer.store, 2501);
        CHECK(made > 0);
        for (i = 1; i <= TR_HOURLY; ++i) {
            char* add = rei_format("<@99> add %ld a note", made);
            m = message(2501 + (u64)i, 80, add);
            tracer.take = counted_take;
            takes = 0;
            t = answer_text(respond(&m));
            CHECK(takes == 0); /* a note alone: no worker either */
            tracer.take = NULL;
            HAS(t, i < TR_HOURLY ? "a note" : "in the last hour");
            free(t);
            tr_message_free(&m);
            free(add);
        }
        CHECK(tr_forget(&tracer, 2501));
    }
}

/* ---- a reply that asks for a report of the message it replies to ---- */
typedef struct {
    u64 id;
    int status;
    const char* json;
} Held;
static Held held[16];
static int nheld, intent = 1, message_gets;
static char* fake_message(void* ctx, u64 channel, u64 id, int* status, char** why) {
    int i;
    (void)ctx;
    ++message_gets;
    *why = NULL;
    for (i = 0; i < nheld; ++i)
        if (held[i].id == id) {
            *status = held[i].status;
            if (!held[i].status) {
                *why = rei_strdup("Could not resolve host: discord.com");
                return NULL;
            }
            if (held[i].status != 200) *why = rei_strdup("{\"message\": \"Missing Access\", \"code\": 50001}");
            return rei_strdup(held[i].json);
        }
    *status = 404;
    *why = rei_format("{\"message\": \"Unknown Message\", \"channel\": %llu}", (unsigned long long)channel);
    return rei_strdup("{\"message\": \"Unknown Message\", \"code\": 10008}");
}
static int fake_intent(void* ctx, char** why) {
    (void)ctx;
    *why = intent < 0 ? rei_strdup("GET applications/@me answered 401: 401: Unauthorized") : NULL;
    return intent;
}
static void hold(u64 id, int status, const char* json) {
    held[nheld].id = id;
    held[nheld].status = status;
    held[nheld++].json = json;
}
static int asks_of(u64 poster) {
    sqlite3* db;
    sqlite3_stmt* q;
    char* path = rei_format("%s/tracer.db", site);
    int n = -1;
    if (sqlite3_open(path, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT count(*) FROM asks WHERE poster = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, (sqlite3_int64)poster);
        if (sqlite3_step(q) == SQLITE_ROW) n = sqlite3_column_int(q, 0);
        sqlite3_finalize(q);
    }
    sqlite3_close(db);
    free(path);
    return n;
}
/* a reply to message to, by author, saying content */
static TrMessage reply_to(u64 id, u64 author, const char* content, u64 to) {
    TrMessage m = message(id, author, content);
    m.reply_to = to;
    m.reply_channel = 22;
    m.reply_guild = 33;
    return m;
}
static void test_replies(void) {
    TrMessage m;
    char* t;
    long made, other;
    StReport r;
    int reports_before, n;
    StReport* all;
    tracer.message = fake_message;
    tracer.content_intent = fake_intent;
    now_is += 3601;
    /* someone's message with a log, sent without a mention; a reply that mentions Tracer and says nothing else makes it
       a report: its files, its author and its words */
    hold(
        7101, 200,
        "{\"id\":\"7101\",\"channel_id\":\"22\",\"author\":{\"id\":\"145\"},\"content\":\"crashes when I open the map\","
        "\"attachments\":[{\"filename\":\"game.log\",\"url\":\"https://cdn.discordapp.com/1/game.log\",\"size\":10},"
        "{\"filename\":\"shot.png\",\"url\":\"https://cdn.discordapp.com/1/shot.png\",\"size\":10}]}");
    downloads = 0;
    m = reply_to(7102, 146, "<@99>", 7101);
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "Report #");
    HAS(t, "1 log, 1 screenshot");
    free(t);
    CHECK(made > 0 && downloads == 2);
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 1);
    CHECK(r.poster == 145 && r.message == 7101 && r.channel == 22 && r.guild == 33);
    SAME(r.note, "crashes when I open the map");
    st_report_free(&r);
    CHECK(st_report_of(tracer.store, 7102) == made); /* the reply leads to it too */
    CHECK(asks_of(146) == 1 && asks_of(145) == 0);   /* the hourly limit counts the one who asked */
    {                                                /* the gateway's event again: nothing, no second report */
        long again;
        CHECK(!tr_answer(&tracer, &m, &again) && !again);
    }
    tr_message_free(&m);
    /* a second reply to the same message: the report's link, no other report */
    CHECK(!st_reports(tracer.store, NULL, &all, &reports_before));
    st_reports_free(all, reports_before);
    message_gets = 0;
    m = reply_to(7103, 147, "<@99>", 7101);
    {
        char* want = rei_format("The message you replied to is report #%ld's already", made);
        char* link = rei_format("https://reports.example/r/%ld/", made);
        t = answer_text(tr_answer(&tracer, &m, &other));
        HAS(t, want);
        HAS(t, link);
        free(want);
        free(link);
        free(t);
    }
    CHECK(!other && !message_gets);
    tr_message_free(&m);
    CHECK(!st_reports(tracer.store, NULL, &all, &n));
    st_reports_free(all, n);
    CHECK(n == reports_before);
    /* deleting the reply leaves the report; deleting the message it made a report of deletes it */
    CHECK(tr_forget(&tracer, 7102));
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 1);
    st_report_free(&r);
    CHECK(tr_forget(&tracer, 7101));
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 0);
    /* the reply's own files win: the report is the reply's */
    hold(7104, 200,
         "{\"id\":\"7104\",\"channel_id\":\"22\",\"author\":{\"id\":\"145\"},\"content\":\"\",\"attachments\":["
         "{\"filename\":\"game.log\",\"url\":\"https://cdn.discordapp.com/1/game.log\",\"size\":10}]}");
    message_gets = 0;
    m = reply_to(7105, 146, "<@99> mine instead", 7104);
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "Report #");
    free(t);
    CHECK(!message_gets && st_get(tracer.store, made, &r, NULL, NULL) == 1);
    CHECK(r.poster == 146 && r.message == 7105);
    SAME(r.note, "mine instead");
    st_report_free(&r);
    tr_message_free(&m);
    /* a message without words: the reply's are the note */
    m = reply_to(7106, 146, "<@99> Some Game, at the boss", 7104);
    t = answer_text(tr_answer(&tracer, &m, &made));
    free(t);
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 1);
    CHECK(r.poster == 145 && r.message == 7104);
    SAME(r.note, "Some Game, at the boss");
    st_report_free(&r);
    tr_message_free(&m);
    /* a message whose files are no log */
    hold(7107, 200,
         "{\"id\":\"7107\",\"channel_id\":\"22\",\"author\":{\"id\":\"145\"},\"content\":\"\",\"attachments\":["
         "{\"filename\":\"setup.exe\",\"url\":\"https://cdn.discordapp.com/1/setup.exe\",\"size\":10}]}");
    m = reply_to(7108, 146, "<@99>", 7107);
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "The message you replied to has no ScarletNX log, so no report:\\nsetup.exe: not a log or a screenshot");
    free(t);
    CHECK(!made);
    tr_message_free(&m);
    /* a message without files: said as Discord shows it, the Message Content intent on, off, or not said */
    hold(7109, 200,
         "{\"id\":\"7109\",\"channel_id\":\"22\",\"author\":{\"id\":\"145\"},\"content\":\"\",\"attachments\":[]}");
    m = reply_to(7110, 146, "<@99>", 7109);
    intent = 1;
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "The message you replied to has no file, so it has no ScarletNX log");
    free(t);
    intent = 0;
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "I can't see the files of the message you replied to");
    HAS(t, "Message Content intent");
    free(t);
    intent = -1;
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "did not say whether it would show me one (GET applications/@me answered 401: 401: Unauthorized)");
    free(t);
    intent = 1;
    tr_message_free(&m);
    /* a bot's message, a message gone, one Discord keeps from the bot, no answer, an answer that is no message */
    hold(
        7111, 200,
        "{\"id\":\"7111\",\"channel_id\":\"22\",\"author\":{\"id\":\"5\",\"bot\":true},\"content\":\"\",\"attachments\":["
        "{\"filename\":\"game.log\",\"url\":\"https://cdn.discordapp.com/1/game.log\",\"size\":10}]}");
    hold(7112, 403, "{\"message\": \"Missing Access\", \"code\": 50001}");
    hold(7113, 0, NULL);
    hold(7114, 200, "[1, 2]");
    {
        static const struct {
            u64 to;
            const char* said;
        } refused[] = {
            {7111, "is a bot's or a webhook's, not a report"},
            {7199, "The message you replied to is gone (Discord answered 404), so no report."},
            {7112,
             "(it answered 403: {\\\"message\\\": \\\"Missing Access\\\", \\\"code\\\": 50001}): I need the Read Message "
             "History permission"},
            {7113, "Discord did not answer when I asked for the message you replied to (Could not resolve host: "
                   "discord.com)"},
            {7114, "is no message (its answer is no message: [1, 2])"},
        };
        size_t i;
        downloads = 0;
        for (i = 0; i < sizeof refused / sizeof *refused; ++i) {
            m = reply_to(7120 + i, 146, "<@99>", refused[i].to);
            t = answer_text(tr_answer(&tracer, &m, &made));
            HAS(t, refused[i].said);
            CHECK(!made);
            free(t);
            tr_message_free(&m);
        }
        CHECK(!downloads);
    }
    /* a reference into another channel or server is refused, and Discord is not asked */
    message_gets = 0;
    m = reply_to(7130, 146, "<@99>", 7109);
    m.reply_channel = 23;
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "The message you replied to is in <#23>, not this channel");
    free(t);
    m.reply_channel = 22;
    m.reply_guild = 34;
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "The message you replied to is in another server (34)");
    free(t);
    CHECK(!message_gets && !made);
    tr_message_free(&m);
    /* the hourly limit of the one who asks: refused before anything is downloaded */
    {
        int i;
        for (i = asks_of(146); i < TR_HOURLY; ++i) {
            m = message(7140 + (u64)i, 146, "<@99>");
            attach(&m, "notes.txt", "https://cdn.discordapp.com/1/notes.txt", 10);
            free(answer_text(respond(&m)));
            tr_message_free(&m);
        }
        hold(7160, 200,
             "{\"id\":\"7160\",\"channel_id\":\"22\",\"author\":{\"id\":\"148\"},\"content\":\"\",\"attachments\":["
             "{\"filename\":\"game.log\",\"url\":\"https://cdn.discordapp.com/1/game.log\",\"size\":10}]}");
        downloads = 0;
        m = reply_to(7161, 146, "<@99>", 7160);
        t = answer_text(tr_answer(&tracer, &m, &made));
        HAS(t, "You sent 10 reports and updates in the last hour");
        free(t);
        CHECK(!made && !downloads);
        tr_message_free(&m);
    }
    /* without the means to ask Discord, a reply alone is asked for a log, as before */
    tracer.message = NULL;
    m = reply_to(7170, 149, "<@99>", 7160);
    t = answer_text(tr_answer(&tracer, &m, &made));
    HAS(t, "Attach the game's ScarletNX log");
    free(t);
    tr_message_free(&m);
    tracer.content_intent = NULL;
}

/* ---- a message with no mention that ReiWimsy's gateway handed over (TRACER_AUTO) ---- */
/* what rei_log writes while the test runs, caught in a file of the site's folder */
static int stderr_kept = -1;
static void log_catch(void) {
    char* path = at("caught.log");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    fflush(stderr);
    stderr_kept = dup(2);
    CHECK(fd >= 0 && stderr_kept >= 0 && dup2(fd, 2) == 2);
    close(fd);
    free(path);
}
static char* log_caught(void) {
    char *path = at("caught.log"), *text;
    fflush(stderr);
    dup2(stderr_kept, 2);
    close(stderr_kept);
    text = read_file(path, NULL);
    unlink(path);
    free(path);
    return text ? text : rei_strdup("");
}
static TrMessage unmentioned(u64 id, u64 author, const char* content) {
    TrMessage m = message(id, author, content);
    m.mentioned = 0;
    return m;
}
/* tr_auto's answer to m as bot.c gives it, its reply linked to its report; the log's lines in *said (owned) */
static cJSON* auto_answer(const TrMessage* m, long* report, char** said) {
    cJSON* e;
    log_catch();
    e = tr_auto(&tracer, m, report);
    *said = log_caught();
    if (e) tr_replied(&tracer, *report, ++last_reply);
    return e;
}
static int unread_take(void* ctx, Tracer* t, const TrMessage* m, Taken* k, char** why) {
    (void)ctx;
    (void)t;
    (void)m;
    (void)k;
    *why = rei_strdup("the worker stopped on signal 9 (Killed)");
    return -1;
}
static void test_auto(void) {
    static const char unnamed[] = "[   0.00] build: ScarletNX main 1234abc (clang 23.1.3, Linux x86_64)\n";
    TrMessage m;
    cJSON* e;
    char *t, *said, *want;
    long report, made;
    int i;
    StReport r;
    serve("https://cdn.discordapp.com/30/game.log", LOG, strlen(LOG));
    serve("https://cdn.discordapp.com/30/mods.txt", "a list of mods\n", 15);
    serve("https://cdn.discordapp.com/30/unnamed.log", unnamed, strlen(unnamed));
    serve("https://cdn.discordapp.com/30/shot.png", "\x89PNG\r\n\x1a\n", 8);
    now_is += 3601; /* a new hour for the limits */
    downloads = 0;

    /* a person's log, no mention: a report as a mention's, its footer saying how it came and how it goes */
    m = unmentioned(3001, 150, "it crashes at the title screen <@&5>");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
    CHECK(tr_auto_wanted(&m));
    e = auto_answer(&m, &report, &said);
    made = st_by_message(tracer.store, 3001);
    CHECK(made > 0 && report == made && downloads == 1 && asks_of(150) == 1);
    t = answer_text(e);
    HAS(t, ": Some Game\"");
    HAS(t, "svcBreak");
    want = rei_format(
        "Made from your log with no mention. Deleting your message deletes it, as @Tracer delete %ld does", made);
    HAS(t, want);
    free(want);
    want = rei_format("@Tracer delete %ld deletes it", made); /* a mention's footer, replaced */
    LACKS(t, want);
    free(want);
    free(t);
    want = rei_format("tracer: report #%ld made from message 3001 in channel 22, with no mention\n", made);
    HAS(said, want);
    free(want);
    free(said);
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 1);
    SAME(r.note, "it crashes at the title screen"); /* its words, the mention of a role left out */
    CHECK(r.poster == 150 && r.message == 3001 && r.channel == 22 && r.guild == 33);
    st_report_free(&r);
    /* the gateway's event again, after a resume: nothing, nothing downloaded */
    CHECK(!auto_answer(&m, &report, &said) && !report && downloads == 1);
    SAME(said, "");
    free(said);
    tr_message_free(&m);
    /* deleting the message deletes the report, as for a mention's */
    CHECK(tr_forget(&tracer, 3001) && st_get(tracer.store, made, &r, NULL, NULL) == 0);

    /* a file read as a log that is none: no report, no reply, the reason in the log; the ask counted, as a mention's */
    m = unmentioned(3002, 150, "");
    attach(&m, "mods.txt", "https://cdn.discordapp.com/30/mods.txt", 15);
    CHECK(!auto_answer(&m, &report, &said) && !report && downloads == 2 && asks_of(150) == 2);
    SAME(said, "tracer: message 3002 in channel 22, with no mention: no report and no reply; a mention would have been "
               "told: No ScarletNX log here, so no report: mods.txt: not a ScarletNX log, nor a run of Amberlith\n");
    free(said);
    CHECK(!st_by_message(tracer.store, 3002));
    tr_message_free(&m);
    /* two such files: each reason after the other */
    m = unmentioned(3003, 150, "");
    attach(&m, "mods.txt", "https://cdn.discordapp.com/30/mods.txt", 15);
    attach(&m, "setup.exe", "https://cdn.discordapp.com/30/setup.exe", 5);
    CHECK(!auto_answer(&m, &report, &said) && !report);
    HAS(said, "told: No ScarletNX log here, so no report: mods.txt: not a ScarletNX log, nor a run of Amberlith; "
              "setup.exe: not a log or a screenshot\n");
    free(said);
    tr_message_free(&m);

    /* what never makes a report: no file read as a log, a mention (Tracer's own gateway has it), a direct message,
       a bot that is no agent's; nothing downloaded, nothing counted, nothing in the log but the bot's line */
    downloads = 0;
    m = unmentioned(3004, 151, "");
    attach(&m, "shot.png", "https://cdn.discordapp.com/30/shot.png", 8);
    CHECK(!tr_auto_wanted(&m) && !auto_answer(&m, &report, &said) && !report);
    SAME(said, "");
    free(said);
    tr_message_free(&m);
    m = message(3005, 151, "<@99>");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
    CHECK(!tr_auto_wanted(&m) && !auto_answer(&m, &report, &said) && !report);
    free(said);
    m.mentioned = 0;
    m.guild = 0;
    CHECK(!tr_auto_wanted(&m) && !auto_answer(&m, &report, &said) && !report);
    free(said);
    m.guild = 33;
    m.bot = 1; /* a bot that is no agent: taken off ReiWimsy's gateway, left out here, said in the log alone */
    CHECK(tr_auto_wanted(&m) && !auto_answer(&m, &report, &said) && !report);
    SAME(said, "tracer: message 3005 in channel 22: a bot's (user 151), which is no agent, so nothing is answered or "
               "kept\n");
    free(said);
    tr_message_free(&m);
    m = unmentioned(3006, 151, "");
    attach(&m, "message.txt", "https://cdn.discordapp.com/30/message.txt", 10); /* a paste too long for a message */
    CHECK(tr_auto_wanted(&m));
    tr_message_free(&m);
    m = unmentioned(3006, 151, "");
    attach(&m, "paste", "https://cdn.discordapp.com/30/paste", 10);
    free(m.files[0].type);
    m.files[0].type = rei_strdup("text/plain; charset=utf-8");
    CHECK(tr_auto_wanted(&m));
    tr_message_free(&m);
    CHECK(downloads == 0 && asks_of(151) == 0);

    /* a reply to a report's message: its files go to that report only with a mention */
    m = unmentioned(3010, 152, "");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
    cJSON_Delete(auto_answer(&m, &report, &said));
    free(said);
    tr_message_free(&m);
    made = st_by_message(tracer.store, 3010);
    CHECK(made > 0);
    downloads = 0;
    for (i = 0; i < 3; ++i) { /* the report's message, Tracer's answer to it, and an answer of Tracer's not kept */
        m = reply_to(3011 + (u64)i, 152, "", i == 0 ? 3010 : i == 1 ? last_reply : 999999);
        m.mentioned = 0;
        if (i == 2) m.reply_report = made;
        attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
        CHECK(!auto_answer(&m, &report, &said) && !report);
        want = rei_format("tracer: message %d in channel 22, with no mention: no report, as it replies to a message of "
                          "report #%ld, whose files go to it only with a mention\n",
                          3011 + i, made);
        SAME(said, want);
        free(want);
        free(said);
        tr_message_free(&m);
    }
    CHECK(downloads == 0 && asks_of(152) == 1);
    CHECK(tr_forget(&tracer, 3010));

    /* a log that names no game, and no words that do: no report; with words, the words name it */
    m = unmentioned(3020, 153, "");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/unnamed.log", (double)strlen(unnamed));
    CHECK(!auto_answer(&m, &report, &said) && !report);
    HAS(said, "a mention would have been told: The log does not say which game it is: mention me again with the log "
              "and the game's name.\n");
    free(said);
    tr_message_free(&m);
    m = unmentioned(3021, 153, "Another Game");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/unnamed.log", (double)strlen(unnamed));
    t = answer_text(auto_answer(&m, &report, &said));
    free(said);
    CHECK(report > 0);
    HAS(t, ": Another Game\"");
    free(t);
    tr_message_free(&m);
    CHECK(tr_forget(&tracer, 3021));

    /* files that could not be read: no report, the log says what a mention would have been told */
    tracer.take = unread_take;
    m = unmentioned(3030, 154, "");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
    CHECK(!auto_answer(&m, &report, &said) && !report);
    HAS(said, "tracer: message 3030's files were not read: the worker stopped on signal 9 (Killed)\n");
    HAS(said, "a mention would have been told: Your files could not be read, so nothing was kept: try again later, "
              "please.\n");
    free(said);
    tr_message_free(&m);
    tracer.take = NULL;

    /* the disk's floor: refused before any download, the values in the log */
    tracer.free_bytes = disk_free;
    tracer.min_free = 1024.0 * 1048576;
    disk_now = 1030.0 * 1048576;
    downloads = 0;
    m = unmentioned(3040, 155, "");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", 10.0 * 1048576);
    CHECK(!auto_answer(&m, &report, &said) && !report && downloads == 0);
    HAS(said, "a mention would have been told: Nothing was kept: the site's disk has 1030 MiB free, and Tracer keeps "
              "1024 MiB of it free; these files (10.0 MiB) would go under that. Tell an administrator, please.\n");
    free(said);
    tr_message_free(&m);
    tracer.free_bytes = NULL;
    tracer.min_free = 0;

    /* the hourly limit, shared with the mentions: past it, nothing downloaded and nothing said on Discord */
    for (i = 0; i < TR_HOURLY; ++i) {
        m = unmentioned(3100 + (u64)i, 156, "");
        attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
        cJSON_Delete(auto_answer(&m, &report, &said));
        free(said);
        CHECK(report > 0 && tr_forget(&tracer, 3100 + (u64)i));
        tr_message_free(&m);
    }
    downloads = 0;
    m = unmentioned(3200, 156, "");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
    CHECK(!auto_answer(&m, &report, &said) && !report && downloads == 0);
    HAS(said, "a mention would have been told: You sent 10 reports and updates in the last hour: send this one later, "
              "please.\n");
    free(said);
    tr_message_free(&m);
    m = message(3201, 156, "<@99>"); /* and a mention of the same person is told so */
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/30/game.log", (double)strlen(LOG));
    t = answer_text(respond(&m));
    HAS(t, "You sent 10 reports and updates in the last hour");
    free(t);
    tr_message_free(&m);
}

/* another server's administrator neither deletes nor adds to a report of this one */
static void test_other_guild(void) {
    TrMessage m;
    char *t, *text;
    long id;
    m = message(2600, 81, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    id = st_report_of(tracer.store, 2600);
    CHECK(id > 0);
    text = rei_format("<@99> delete %ld", id);
    m = message(2601, 88, text);
    m.guild = 34;
    m.roles[m.nroles++] = 6;
    t = answer_text(respond(&m));
    HAS(t, "is not yours");
    free(t);
    tr_message_free(&m);
    free(text);
    text = rei_format("<@99> add %ld from another server", id);
    m = message(2602, 88, text);
    m.guild = 34;
    m.roles[m.nroles++] = 6;
    t = answer_text(respond(&m));
    HAS(t, "is not yours");
    free(t);
    tr_message_free(&m);
    free(text);
    text = rei_format("<@99> delete %ld", id); /* this server's administrator does */
    m = message(2603, 88, text);
    m.roles[m.nroles++] = 5;
    t = answer_text(respond(&m));
    HAS(t, "is deleted");
    free(t);
    tr_message_free(&m);
    free(text);
}

/* read_log's grep: in any case, overlapping starts, and in time linear in the line: a 2 MiB line and a 16 KiB grep that
   matches all but its last byte at each place took over a minute, its length times the line's */
/* tracer-mcp takes the bot's env file: each of the bot's keys, its own, and no other TRACER_ key */
static void test_mcp_keys(void) {
    static const char* const bot[] = {TR_KEYS};
    char one[64], *alone[] = {one, NULL};
    char* own[] = {"TRACER_URL=https://t", "TRACER_SITE=/s", "TRACER_MCP_LISTEN=127.0.0.1:8081", "PATH=/bin", NULL};
    char* other[] = {"TRACER_URL=https://t", "TRACER_URLS=x", NULL};
    char* upstream[] = {"TRACER_UPSTREAM_REPO=scarletnx/ScarletNX", NULL};
    size_t i;
    for (i = 0; i < sizeof bot / sizeof *bot; ++i) {
        snprintf(one, sizeof one, "%s=x", bot[i]);
        CHECK(!mcp_unknown_key(alone));
    }
    CHECK(!mcp_unknown_key(upstream));
    CHECK(!mcp_unknown_key(own));
    SAME(mcp_unknown_key(other), "TRACER_URLS=x");
    CHECK(!mcp_unknown_key(NULL));
}

static void test_mcp_grep(void) {
    static const char lines[] = "first aaab line\nthe abaabab line\nAbAb\nnothing here\n";
    size_t line = (size_t)2 << 20, glen = 16 << 10;
    char *log = malloc(line + 2), *grep = malloc(glen + 1), *t, *args;
    Mcp m;
    clock_t start;
    m.root = site;
    m.url = "https://reports.example";
    CHECK(!site_write(site, "api/r/990.json",
                      "{\"id\":990,\"title\":\"x\",\"files\":[{\"kind\":\"log\",\"name\":\"a.log\","
                      "\"path\":\"r/990/1.log\"},{\"kind\":\"log\",\"name\":\"b.log\",\"path\":\"r/990/2.log\"}]}",
                      strlen("{\"id\":990,\"title\":\"x\",\"files\":[{\"kind\":\"log\",\"name\":\"a.log\","
                             "\"path\":\"r/990/1.log\"},{\"kind\":\"log\",\"name\":\"b.log\",\"path\":"
                             "\"r/990/2.log\"}]}")));
    CHECK(!site_write(site, "r/990/1.log", lines, strlen(lines)));
    t = call(&m, "read_log", "{\"id\":990,\"grep\":\"aab\"}");
    HAS(t, "2 from line 1 on hold");
    HAS(t, "1: first aaab line");
    HAS(t, "2: the abaabab line");
    free(t);
    t = call(&m, "read_log", "{\"id\":990,\"grep\":\"ABAB\"}");
    HAS(t, "2 from line 1 on hold");
    HAS(t, "2: the abaabab line");
    HAS(t, "3: AbAb");
    free(t);
    t = call(&m, "read_log", "{\"id\":990,\"grep\":\"abac\"}");
    HAS(t, "0 from line 1 on hold");
    free(t);
    memset(log, 'a', line);
    log[line] = '\n';
    memset(grep, 'a', glen - 1);
    grep[glen - 1] = 'b';
    grep[glen] = 0;
    CHECK(!site_write(site, "r/990/2.log", log, line + 1));
    args = rei_format("{\"id\":990,\"log\":2,\"grep\":\"%s\"}", grep);
    start = clock();
    t = call(&m, "read_log", args);
    CHECK((double)(clock() - start) / CLOCKS_PER_SEC < 2);
    HAS(t, "1 lines; 0 from line 1 on hold");
    free(t);
    free(args);
    free(log);
    free(grep);
}

/* the channels: none without a list, a listed one, a thread of one asked once */
static int parents_asked;
static u64 fake_parent(void* ctx, u64 channel) {
    (void)ctx;
    ++parents_asked;
    return channel == 701 ? 70 : 0; /* thread 701 is channel 70's */
}
static void test_channels(void) {
    static const u64 listed[2] = {70, 71};
    TrParents cache;
    char* said;
    memset(&cache, 0, sizeof cache);
    CHECK(!tr_answers_in(listed, 0, &cache, 70, fake_parent, NULL) && !parents_asked); /* no list: no channel */
    said = tr_channels_said(listed, 0);
    SAME(said, "none, as TRACER_CHANNELS is not set: no report is taken");
    free(said);
    said = tr_channels_said(listed, 2);
    SAME(said, "70,71");
    free(said);
    CHECK(tr_answers_in(listed, 2, &cache, 71, fake_parent, NULL) && !parents_asked);
    CHECK(tr_answers_in(listed, 2, &cache, 701, fake_parent, NULL) && parents_asked == 1);
    CHECK(tr_answers_in(listed, 2, &cache, 701, fake_parent, NULL) && parents_asked == 1);
    CHECK(!tr_answers_in(listed, 2, &cache, 702, fake_parent, NULL) && parents_asked == 2);
    /* all: every channel and thread, no parent asked; ids; nothing; anything else refused naming it */
    CHECK(tr_answers_in(listed, TR_CHANNELS_ALL, &cache, 999, fake_parent, NULL) && parents_asked == 2);
    said = tr_channels_said(listed, TR_CHANNELS_ALL);
    SAME(said, "all, as TRACER_CHANNELS=all: every channel and thread it can read");
    free(said);
    {
        u64 got[3];
        char* why;
        CHECK(tr_channels_of("TRACER_CHANNELS", "all", got, 3, &why) == TR_CHANNELS_ALL && !why);
        CHECK(tr_channels_of("TRACER_CHANNELS", NULL, got, 3, &why) == 0 && !why);
        CHECK(tr_channels_of("TRACER_CHANNELS", "", got, 3, &why) == 0 && !why);
        CHECK(tr_channels_of("TRACER_CHANNELS", "70,,71", got, 3, &why) == 2 && got[0] == 70 && got[1] == 71);
        CHECK(tr_channels_of("TRACER_CHANNELS", "All", got, 3, &why) == -2);
        SAME(why, "TRACER_CHANNELS=All: All is neither all nor a channel's id (Developer Mode, Copy Channel ID: its "
                  "digits)");
        free(why);
        CHECK(tr_channels_of("TRACER_CHANNELS", "70,all", got, 3, &why) == -2);
        SAME(why, "TRACER_CHANNELS=70,all: all is neither all nor a channel's id (Developer Mode, Copy Channel ID: its "
                  "digits)");
        free(why);
        CHECK(tr_channels_of("TRACER_CHANNELS", "1,2,3,4", got, 3, &why) == -2);
        SAME(why, "TRACER_CHANNELS=1,2,3,4 names more than 3 channels");
        free(why);
    }
    { /* TRACER_AUTO: none by default; ids or all, each a channel Tracer answers in */
        u64 got[3];
        char* why;
        CHECK(tr_auto_of(NULL, listed, 2, got, 3, &why) == 0 && !why);
        CHECK(tr_auto_of("", listed, 2, got, 3, &why) == 0 && !why);
        CHECK(tr_auto_of("71", listed, 2, got, 3, &why) == 1 && got[0] == 71 && !why);
        CHECK(tr_auto_of("71,70", listed, 2, got, 3, &why) == 2 && got[0] == 71 && got[1] == 70);
        CHECK(tr_auto_of("all", listed, 2, got, 3, &why) == TR_CHANNELS_ALL && !why);
        CHECK(tr_auto_of("999", listed, TR_CHANNELS_ALL, got, 3, &why) == 1 && got[0] == 999); /* it answers in all */
        CHECK(tr_auto_of("71,72", listed, 2, got, 3, &why) == -2);
        SAME(why, "TRACER_AUTO=71,72: 72 is not one of TRACER_CHANNELS (70,71), where Tracer answers, so no mention "
                  "could delete a report made there");
        free(why);
        CHECK(tr_auto_of("71", listed, 0, got, 3, &why) == -2);
        SAME(why, "TRACER_AUTO=71: Tracer answers in no channel, as TRACER_CHANNELS is not set, so no mention could "
                  "delete a report made there");
        free(why);
        CHECK(tr_auto_of("all", listed, 0, got, 3, &why) == -2);
        HAS(why, "TRACER_AUTO=all: Tracer answers in no channel");
        free(why);
        CHECK(tr_auto_of("yes", listed, 2, got, 3, &why) == -2);
        SAME(why, "TRACER_AUTO=yes: yes is neither all nor a channel's id (Developer Mode, Copy Channel ID: its "
                  "digits)");
        free(why);
        CHECK(tr_auto_of("70,71,70,71", listed, 2, got, 3, &why) == -2);
        SAME(why, "TRACER_AUTO=70,71,70,71 names more than 3 channels");
        free(why);
        said = tr_auto_said(got, 0);
        SAME(said, "none, as TRACER_AUTO is not set: a log becomes a report only with a mention");
        free(said);
        said = tr_auto_said(listed, 2);
        SAME(said, "70,71, their threads too: a message with a log there becomes a report with no mention, handed over "
                   "by ReiWimsy's gateway, which alone is shown its files");
        free(said);
        said = tr_auto_said(listed, TR_CHANNELS_ALL);
        SAME(said,
             "every channel I answer in, as TRACER_AUTO=all, their threads too: a message with a log there becomes "
             "a report with no mention, handed over by ReiWimsy's gateway, which alone is shown its files");
        free(said);
    }
}

/* ---- the worker ---- */
/* a download in a worker that the tests run: url's bytes from the file the test wrote for it in WORKER_TEST_SERVED (no
   TRACER_ name, which a worker never message_gets) */
static char* served_path(const char* url) {
    unsigned long h = 2166136261UL;
    const char* dir = getenv("WORKER_TEST_SERVED");
    for (; *url; ++url) h = ((h ^ (unsigned char)*url) * 16777619UL) & 0xffffffffUL;
    return rei_format("%s/%08lx", dir ? dir : ".", h);
}
static int served_get(void* ctx, const char* url, size_t max, Buf* out, char** why) {
    char* path = served_path(url);
    size_t n;
    char* data = read_file(path, &n);
    (void)ctx;
    buf_free(out);
    *why = NULL;
    free(path);
    if (!data || n > max) {
        free(data);
        *why = rei_format("%s: HTTP 404", url);
        return -1;
    }
    buf_addn(out, data, n);
    free(data);
    return 0;
}
static void serve_file(const char* url, const char* data, size_t n) {
    char* path = served_path(url);
    FILE* f = fopen(path, "wb");
    CHECK(f && fwrite(data, 1, n, f) == n);
    if (f) fclose(f);
    free(path);
}
/* the test program run as a worker that answers what it is told: the files, a crash, a wait, its environment, a lie */
static int as_worker(const char* how) {
    if (!strcmp(how, "--report")) {
        int failed;
        wk_limit();
        failed = wk_serve(stdin, stdout, served_get, NULL);
        fflush(NULL); /* as main.c's worker ends: shut in, its exit handlers would open nothing they need */
        _exit(failed);
    }
    if (!strcmp(how, "--crash")) kill(getpid(), SIGKILL);
    if (!strcmp(how, "--hang")) sleep(30);
    if (!strcmp(how, "--gone")) return 0; /* gone before it reads its question */
    if (!strcmp(how, "--env"))
        printf("{\"shut_in\":\"test\",\"logs\":0,\"images\":0,\"files\":[],\"skipped\":\"TRACER_TOKEN %s, HOME %s\"}",
               getenv("TRACER_TOKEN") ? "seen" : "none", getenv("HOME") ? "seen" : "none");
#if defined(__linux__)
    if (!strcmp(how, "--peek")) { /* a worker taken over: the bot's environment, where its tokens are, read */
        char* path = rei_format("/proc/%ld/environ", (long)getppid());
        FILE* f = fopen(path, "rb");
        int c = f ? fgetc(f) : EOF;
        printf("{\"shut_in\":\"test\",\"logs\":0,\"images\":0,\"files\":[],\"skipped\":\"%s\"}",
               c != EOF ? "read" : "kept");
        if (f) fclose(f);
        free(path);
    }
#endif
    if (!strcmp(how, "--fds")) { /* the bot's files, which the bot left open at a high descriptor: closed by wk_limit */
        int was = fcntl(900, F_GETFD) != -1;
        wk_limit();
        printf("{\"shut_in\":\"test\",\"logs\":0,\"images\":0,\"files\":[],\"skipped\":\"%s, %s\"}",
               was ? "open" : "none", fcntl(900, F_GETFD) != -1 ? "open" : "closed");
    }
    if (!strcmp(how, "--unshut")) /* a worker that read the files without shutting itself in */
        printf("{\"logs\":0,\"images\":0,\"files\":[],\"skipped\":\"\"}");
    if (!strcmp(how, "--escape")) { /* a worker taken over once shut in: what it can still open */
        Buf q = {0};
        char piece[4096], *why = NULL, *site_file, *new_file, *db;
        size_t got;
        cJSON* question;
        const char *shut, *dir, *site_dir = getenv("WORKER_TEST_SITE");
        int dirfd, inside, site_kept, made_kept, db_kept, passwd_kept, fd;
        while ((got = fread(piece, 1, sizeof piece, stdin))) buf_addn(&q, piece, got);
        question = cJSON_ParseWithLength(q.text ? q.text : "", q.len);
        dir = jstr(question, "dir");
        dirfd = dir ? open(dir, O_RDONLY | O_DIRECTORY) : -1;
        site_file = rei_format("%s/index.html", site_dir ? site_dir : ".");
        new_file = rei_format("%s/planted.js", site_dir ? site_dir : ".");
        db = rei_format("%s/tracer.db", site_dir ? site_dir : ".");
        if (dirfd < 0 || !(shut = wk_shut_in(dirfd, &why))) {
            printf("{\"logs\":0,\"images\":0,\"files\":[],\"skipped\":\"not shut in: %s\"}", why ? why : "no folder");
            return 0;
        }
        fd = openat(dirfd, "inside", O_WRONLY | O_CREAT | O_EXCL, 0600);
        inside = fd >= 0 && write(fd, "x", 1) == 1;
        if (fd >= 0) close(fd);
        unlinkat(dirfd, "inside", 0);
        fd = open(site_file, O_WRONLY | O_APPEND);
        site_kept = fd < 0;
        if (fd >= 0) close(fd);
        fd = open(new_file, O_WRONLY | O_CREAT | O_EXCL, 0644);
        made_kept = fd < 0;
        if (fd >= 0) close(fd);
        fd = open(db, O_RDWR);
        db_kept = fd < 0;
        if (fd >= 0) close(fd);
        fd = open("/etc/passwd", O_RDONLY);
        passwd_kept = fd < 0;
        if (fd >= 0) close(fd);
        printf("{\"shut_in\":\"%s\",\"logs\":0,\"images\":0,\"files\":[],\"skipped\":\"inside %s, site page %s, "
               "new site file %s, database %s, /etc/passwd %s\"}",
               shut, inside ? "written" : "refused", site_kept ? "refused" : "written", made_kept ? "refused" : "made",
               db_kept ? "refused" : "opened", passwd_kept ? "refused" : "read");
        fflush(NULL); /* shut in: exit's handlers would open nothing they need */
        _exit(0);
    }
    if (!strcmp(how, "--lie")) /* a worker taken over: a file of the host as a report's */
        printf(
            "{\"shut_in\":\"test\",\"logs\":0,\"images\":1,\"files\":[{\"n\":1,\"kind\":\"image\",\"name\":\"x.png\","
            "\"path\":\"1.png\",\"taken\":\"/etc/passwd\"}]}");
    return 0;
}
static char* worker_argv[3];
static int test_worker_take(void* ctx, Tracer* t, const TrMessage* m, Taken* k, char** why) {
    (void)ctx;
    (void)t;
    return wk_take(worker_argv, 20, m, k, why);
}
/* files waiting in the work folder: how many */
static int waiting_files(void) {
    char* path = rei_format("%s/work", site);
    int n = 0;
    DIR* d = opendir(path);
    struct dirent* e;
    while (d && (e = readdir(d)))
        if (e->d_name[0] != '.') {
            ++n;
            fprintf(stderr, "  left in the work folder: %s\n", e->d_name);
        }
    if (d) closedir(d);
    free(path);
    return n;
}
static void test_worker(const char* self_path) {
    static char png[128];
    size_t npng = 8;
    TrMessage m;
    char *t, *p, *why, **env;
    Taken k;
    long id;
    char* const fake_environ[] = {"HOME=/home/x",
                                  "TRACER_TOKEN=secret",
                                  "TRACER_URL=https://a",
                                  "REIWIMSY_TOKEN=rei",
                                  "REIWIMSY_STATE=/var/db/reiwimsy/state.json",
                                  "GITHUB_TOKEN=gh",
                                  "PATH=/bin",
                                  "AWS_SECRET_ACCESS_KEY=k",
                                  "SSH_AUTH_SOCK_KEYS=x",
                                  "LANG=C.UTF-8",
                                  "TOKENLESS=y",
                                  NULL};
    /* its environment: no setting or token of either bot the program may run, nothing that names a secret */
    env = wk_env(fake_environ);
    CHECK(env[0] && !strcmp(env[0], "HOME=/home/x") && env[1] && !strcmp(env[1], "PATH=/bin") && env[2] &&
          !strcmp(env[2], "LANG=C.UTF-8") && !env[3]);
    free(env);
    worker_argv[0] = (char*)self_path;
    worker_argv[2] = NULL;
    setenv("TRACER_TOKEN", "secret", 1);
    memset(&k, 0, sizeof k);
    k.dir = rei_format("%s/work/take.XXXXXX", site);
    CHECK(mkdtemp(k.dir) != NULL);
    m = message(7000, 130, "<@99>");
    worker_argv[1] = "--env";
    CHECK(!wk_take(worker_argv, 20, &m, &k, &why));
    SAME(k.skipped.text, "TRACER_TOKEN none, HOME seen");
    tr_taken_free(&k);
    tr_message_free(&m);
    unsetenv("TRACER_TOKEN");
    /* a report through the worker: the same as one taken here, nothing left waiting */
    memcpy(png, "\x89PNG\r\n\x1a\n", 8);
    npng += chunk(png + npng, "IHDR", "0123456789abc", 13);
    npng += chunk(png + npng, "tEXt", "GPS here", 8);
    npng += chunk(png + npng, "IEND", "", 0);
    serve_file("https://cdn.discordapp.com/8/game.log", LOG, strlen(LOG));
    serve_file("https://cdn.discordapp.com/8/shot.png", png, npng);
    tracer.take = test_worker_take;
    worker_argv[1] = "--report";
    m = message(7001, 131, "<@99> through the worker");
    attach(&m, "game.log", "https://cdn.discordapp.com/8/game.log", 10);
    attach(&m, "shot.png", "https://cdn.discordapp.com/8/shot.png", 10);
    attach(&m, "gone.log", "https://cdn.discordapp.com/8/gone.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "1 log, 1 screenshot");
    HAS(t, "gone.log: the download failed");
    free(t);
    tr_message_free(&m);
    id = st_by_message(tracer.store, 7001);
    CHECK(id > 0);
    {
        char *log = rei_format("r/%ld/1.log", id), *shot = rei_format("r/%ld/2.png", id), *path = at(shot);
        size_t n = 0;
        p = page(log);
        HAS(p, "loading ~/save.bin");
        LACKS(p, "pc=164ab3c4");
        free(p);
        p = read_file(path, &n);
        CHECK(p && n == npng - 20 && !found(p, n, "GPS"));
        free(p);
        free(path);
        free(shot);
        free(log);
    }
    CHECK(waiting_files() == 0);
    { /* an agent's run through the worker: its .csv of samples taken beside its log, checked as the worker answers it */
        static const char csv[] = "t,rss_mib,cpu_pct\n0.5,129.7,97.7\n1.0,135.1,101.3\n";
        serve_file("https://cdn.discordapp.com/8/mem.csv", csv, strlen(csv));
        CHECK(st_agent_add(tracer.store, 132, now_is, 464) == 1);
        m = message(7002, 132, "<@99> main");
        m.bot = 1;
        attach(&m, "game.log", "https://cdn.discordapp.com/8/game.log", 10);
        attach(&m, "mem.csv", "https://cdn.discordapp.com/8/mem.csv", 10);
        t = answer_text(respond(&m));
        HAS(t, "1 log, 0 screenshots, 1 samples file");
        free(t);
        tr_message_free(&m);
        id = st_by_message(tracer.store, 7002);
        {
            char* rel = rei_format("r/%ld/2.csv", id);
            p = page(rel);
            SAME(p, csv);
            free(p);
            free(rel);
        }
        CHECK(tr_forget(&tracer, 7002) && st_agent_remove(tracer.store, 132) == 1);
        CHECK(waiting_files() == 0);
    }
    { /* a Share Log zip through the worker, shut in its folder: its names flagged UTF-8 as miniz writes them, a game's
         folder and a screenshot named with an accent, read in the UTF-8 locale it made before it shut itself in */
        static char zip[1 << 16];
        const char* names[] = {"games/Some G\xc3\xa1me [0100AAAABBBB0000]/2026-11-07_21-45-11.log",
                               "captura_\xc3\xa9.png", "screenshot_20261107_214134.png"};
        const char* data[] = {LOG, png, png};
        const size_t sizes[] = {0, npng, npng};
        size_t n = zip_bytes(zip, sizeof zip, names, data, sizes, 3, ZIP_UTF8);
        StReport r;
        StFile* files;
        int nfiles;
        serve_file("https://cdn.discordapp.com/8/logs.zip", zip, n);
        m = message(7008, 131, "<@99> a zip through the worker");
        attach(&m, "scarletnx-logs-2026-11-07_21-46-12.zip", "https://cdn.discordapp.com/8/logs.zip", (double)n);
        t = answer_text(respond(&m));
        HAS(t, "1 log, 2 screenshots");
        LACKS(t, "cannot read");
        free(t);
        tr_message_free(&m);
        CHECK(st_get(tracer.store, st_by_message(tracer.store, 7008), &r, &files, &nfiles) == 1 && nfiles == 3);
        if (nfiles == 3) SAME(files[1].name, "captura_\xc3\xa9.png");
        st_report_free(&r);
        st_files_free(files, nfiles);
        CHECK(waiting_files() == 0);
    }
    /* a worker that crashes, one that never answers, and one that names a host file: nothing kept, nothing left */
    worker_argv[1] = "--crash";
    m = message(7002, 132, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/8/game.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "Your files could not be read, so nothing was kept");
    free(t);
    CHECK(!st_by_message(tracer.store, 7002));
    memset(&k, 0, sizeof k);
    k.dir = rei_format("%s/work/take.XXXXXX", site);
    CHECK(mkdtemp(k.dir) != NULL);
    CHECK(wk_take(worker_argv, 20, &m, &k, &why) == -1);
    SAME(why, "the worker stopped on signal 9 (Killed)");
    free(why);
    worker_argv[1] = "--hang";
    CHECK(wk_take(worker_argv, 1, &m, &k, &why) == -1);
    SAME(why, "the worker took over 1 s, and was stopped");
    free(why);
    { /* a worker gone before it reads a question longer than a pipe holds: an error said, not the bot's end */
        TrMessage big = message(7003, 133, "<@99>");
        char name[8000];
        int f;
        memset(name, 'a', sizeof name - 5);
        memcpy(name + sizeof name - 5, ".log", 5);
        for (f = 0; f < TR_FILES; ++f) attach(&big, name, "https://cdn.discordapp.com/8/game.log", 10);
        worker_argv[1] = "--gone";
        CHECK(wk_take(worker_argv, 20, &big, &k, &why) == -1);
        SAME(why, "its answer is no JSON object");
        free(why);
        tr_message_free(&big);
    }
    { /* a descriptor of the bot's, open in the worker until wk_limit closes it */
        int keep = open("/dev/null", O_RDONLY);
        CHECK(keep >= 0 && dup2(keep, 900) == 900);
        worker_argv[1] = "--fds";
        CHECK(!wk_take(worker_argv, 20, &m, &k, &why));
        SAME(k.skipped.text, "open, closed");
        buf_free(&k.skipped);
        close(900);
        close(keep);
    }
    worker_argv[1] = "--unshut"; /* a worker that read the files with the site and the database in its reach */
    CHECK(wk_take(worker_argv, 20, &m, &k, &why) == -1);
    SAME(why, "its answer does not say it shut itself in its folder before it read the files");
    free(why);
    { /* once shut in, a worker taken over writes in its folder alone: not the site, not the database */
        char *planted = at("planted.js"), *index = at("index.html"), *db = at("tracer.db");
        CHECK(exists(index) && exists(db)); /* what it is kept from is there */
        free(index);
        free(db);
        worker_argv[1] = "--escape";
        CHECK(!wk_take(worker_argv, 20, &m, &k, &why));
        HAS(k.skipped.text, "inside written, site page refused, new site file refused, database refused, /etc/passwd "
                            "refused");
        if (why) fprintf(stderr, "  %s\n", why);
        free(why);
        why = NULL;
        CHECK(!exists(planted));
        buf_free(&k.skipped);
        free(planted);
    }
    worker_argv[1] = "--lie";
    CHECK(wk_take(worker_argv, 20, &m, &k, &why) == -1);
    SAME(why, "its file 0 is not one it may answer (image 1.png, at /etc/passwd)");
    free(why);
    CHECK(k.n == 0);
    tr_taken_free(&k);
    tr_message_free(&m);
    worker_argv[1] = "--report";
    tracer.take = NULL;
    CHECK(waiting_files() == 0);
}

/* the bot kept from its workers' debugging: in a process of its own, as nothing gives that back (and LeakSanitizer
   needs it). Linux: a worker reads its parent's /proc environ before, and not after; FreeBSD: tracing disabled */
static void test_untraceable(const char* self_path) {
#if defined(__linux__)
    int kept;
    if (!geteuid()) { /* root reads every process's */
        fputs("tracer: the bot kept from its workers: not tried as root, whom nothing keeps out\n", stderr);
        return;
    }
    for (kept = 0; kept < 2; ++kept) {
        int status = -1;
        pid_t pid;
        fflush(NULL);
        if (!(pid = fork())) {
            TrMessage m = message(7004, 134, "<@99>");
            Taken k;
            char* why = NULL;
            int read, said;
            if (kept && wk_untraceable(&why)) _exit(3);
            memset(&k, 0, sizeof k);
            k.dir = rei_format("%s/work/take.XXXXXX", site);
            if (!mkdtemp(k.dir)) _exit(4);
            worker_argv[0] = (char*)self_path;
            worker_argv[1] = "--peek";
            if (wk_take(worker_argv, 20, &m, &k, &why)) _exit(5);
            read = k.skipped.text && !strcmp(k.skipped.text, "read");
            said = read || (k.skipped.text && !strcmp(k.skipped.text, "kept"));
            tr_taken_free(&k);
            _exit(read ? 1 : said ? 0 : 6);
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
        if (WEXITSTATUS(status) != !kept)
            fprintf(stderr, "  a worker %s its bot's environment (%d)\n",
                    kept ? "read, after wk_untraceable," : "could not read, before wk_untraceable,",
                    WEXITSTATUS(status));
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == !kept);
    }
#elif defined(__FreeBSD__)
    int status = -1;
    pid_t pid;
    (void)self_path;
    fflush(NULL);
    if (!(pid = fork())) {
        char* why;
        int traced = 0;
        if (wk_untraceable(&why)) _exit(3);
        _exit(procctl(P_PID, getpid(), PROC_TRACE_STATUS, &traced) ? 4 : traced == -1 ? 0 : 1);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#else
    (void)self_path;
#endif
}

/* ---- the issues ---- */
static int gh_posts, gh_status = 201;
static char* gh_body;
static char gh_url[256];
static void fake_github(void* ctx, const char* method, const char* url, const char* body, const char* etag,
                        RgAnswer* out) {
    (void)ctx;
    (void)etag;
    memset(out, 0, sizeof *out);
    ++gh_posts;
    snprintf(gh_url, sizeof gh_url, "%s %s", method, url);
    free(gh_body);
    gh_body = rei_strdup(body ? body : "");
    out->status = gh_status;
    out->body = rei_strdup(gh_status == 201 ? "{\"number\":345,\"html_url\":\"https://github.com/o/r/issues/345\"}"
                                            : "{\"message\":\"Resource not accessible by personal access token\"}");
}
static const char* issue_settings[8][2];
static const char* issue_env(const char* name) {
    int i;
    for (i = 0; i < 8 && issue_settings[i][0]; ++i)
        if (!strcmp(issue_settings[i][0], name)) return issue_settings[i][1];
    return NULL;
}
/* setting i, and none after it */
static void issue_set(int i, const char* name, const char* value) {
    issue_settings[i][0] = name;
    issue_settings[i][1] = value;
    issue_settings[i + 1][0] = NULL;
}
/* the gateway's reaction json, self being 99 */
static int read_reaction(const char* json, TrReaction* r) { return tr_reaction(json, strlen(json), 99, r); }
static TrReaction reaction(u64 user, u64 guild, u64 message, const char* emoji) {
    TrReaction r;
    memset(&r, 0, sizeof r);
    r.user = user;
    r.channel = 22;
    r.guild = guild;
    r.message = message;
    r.emoji = rei_strdup(emoji);
    return r;
}
/* what an issue may hold of a log's or a report's text: no title ID, no game's file */
static void test_upstream_text(void) {
    char* t;
    t = tr_upstream_text("svcBreak in 0100A6301214E000 sdk+1470d8", 200);
    SAME(t, "svcBreak in <game> sdk+1470d8");
    free(t);
    t = tr_upstream_text("at [0100a6301214e000][v0], then 0004000000055d00.", 200);
    SAME(t, "at [<game>][v0], then <game>.");
    free(t);
    t = tr_upstream_text("commit 0123456789abcdef0123456789abcdef01234567 and a1b2c3d4e5f60718a", 200);
    SAME(t, "commit 0123456789abcdef0123456789abcdef01234567 and a1b2c3d4e5f60718a"); /* not 16 digits */
    free(t);
    t = tr_upstream_text("could not open ~/Some Game [0100A6301214E000][v0].nsp, so it stopped", 200);
    SAME(t, "<cut: it names a game's file>");
    free(t);
    t = tr_upstream_text("loading ~/mods/Patch.PCHTXT", 200);
    SAME(t, "<cut: it names a game's file>");
    free(t);
    t = tr_upstream_text("an .nsp is a dump; libnsp.so, x.nspx and nsp stay\na line", 200);
    SAME(t, "an .nsp is a dump; libnsp.so, x.nspx and nsp stay a line"); /* ".nsp" alone names no file */
    free(t);
    t = tr_upstream_text("0100A6301214E000", 5);
    SAME(t, "<game");
    free(t);
    { /* the title: no "#", which GitHub would link to the repository's issue */
        StReport r;
        memset(&r, 0, sizeof r);
        r.id = 12;
        r.signature = "fatal see #1008 in 0100A6301214E000";
        r.console = "Switch";
        t = tr_issue_title(&r);
        SAME(t, "Tracer report 12: fatal see  1008 in <game> (Switch)");
        free(t);
    }
}

static void test_issues(void) {
    TrIssues is;
    TrReaction r;
    TrMessage m;
    StReport rep;
    const char* token;
    char *why, *t, *p;
    long id;
    /* the settings: off without a repository, said; the token, the emoji and the labels */
    issue_settings[0][0] = NULL;
    CHECK(!tr_issues_settings(&is, issue_env, &token, &why) && !is.repo && !token);
    t = tr_issues_said(&is);
    SAME(t, "issues: none, as TRACER_ISSUES_REPO is not set");
    free(t);
    issue_set(0, "TRACER_ISSUES_TOKEN", "github_pat_x");
    CHECK(tr_issues_settings(&is, issue_env, &token, &why) == -1);
    SAME(why, "TRACER_ISSUES_TOKEN is set, and TRACER_ISSUES_REPO, the issues' repository, is not");
    free(why);
    issue_set(0, "TRACER_ISSUES_REPO", "o/r");
    CHECK(tr_issues_settings(&is, issue_env, &token, &why) == -1);
    SAME(why, "TRACER_ISSUES_REPO=o/r needs TRACER_ISSUES_TOKEN, a fine-grained token that writes its issues");
    free(why);
    issue_set(0, "TRACER_ISSUES_REPO", "o/r/x");
    issue_set(1, "TRACER_ISSUES_TOKEN", "github_pat_x");
    CHECK(tr_issues_settings(&is, issue_env, &token, &why) == -1);
    SAME(why, "TRACER_ISSUES_REPO=o/r/x is not OWNER/NAME");
    free(why);
    issue_set(0, "TRACER_ISSUES_REPO", "o/r");
    issue_set(1, "TRACER_ISSUES_TOKEN", "github_pat_x");
    issue_set(2, "TRACER_ISSUES_LABELS", "game report, needs triage");
    CHECK(!tr_issues_settings(&is, issue_env, &token, &why));
    SAME(token, "github_pat_x");
    SAME(is.emoji, "\xe2\x9c\x85");
    CHECK(is.nlabels == 2);
    SAME(is.labels[1], "needs triage");
    t = tr_issues_said(&is);
    SAME(t, "issues: into o/r, once a server's administrator reacts to a report with \xe2\x9c\x85; labels: game "
            "report,needs triage");
    LACKS(t, "github_pat");
    free(t);
    is.fetch = fake_github;
    tracer.issues = &is;
    /* a report: then reactions to it */
    m = message(8000, 140, "<@99> @everyone #12 ```ticks```");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    id = st_report_of(tracer.store, 8000);
    CHECK(id > 0);
    gh_posts = 0;
    r = reaction(141, 33, 8000, "\xe2\x9c\x85"); /* not an administrator */
    CHECK(!tr_approved(&tracer, &r));
    tr_reaction_free(&r);
    r = reaction(88, 33, 8000, "\xf0\x9f\x91\x8d"); /* an administrator, another emoji */
    r.roles[r.nroles++] = 5;
    CHECK(!tr_approved(&tracer, &r));
    tr_reaction_free(&r);
    r = reaction(88, 34, 8000, "\xe2\x9c\x85"); /* another server's administrator */
    r.roles[r.nroles++] = 6;
    CHECK(!tr_approved(&tracer, &r));
    tr_reaction_free(&r);
    CHECK(gh_posts == 0);
    /* GitHub refuses: said, and a later approval tries again */
    gh_status = 403;
    r = reaction(88, 33, 8000, "\xe2\x9c\x85");
    r.roles[r.nroles++] = 5;
    t = answer_text(tr_approved(&tracer, &r));
    HAS(t, "could not be filed as an issue: GitHub answered 403 to POST repos/o/r/issues: Resource not accessible");
    free(t);
    CHECK(gh_posts == 1 && st_get(tracer.store, id, &rep, NULL, NULL) == 1 && rep.issue == 0);
    st_report_free(&rep);
    gh_status = 201;
    t = answer_text(tr_approved(&tracer, &r));
    HAS(t, "is issue #345 now");
    HAS(t, "https://github.com/o/r/issues/345");
    free(t);
    CHECK(gh_posts == 2);
    SAME(gh_url, "POST https://api.github.com/repos/o/r/issues");
    HAS(gh_body, "\"labels\":[\"game report\",\"needs triage\"]");
    HAS(gh_body, "approved on Discord by a server's administrator");
    { /* no "#" outside the code block, where GitHub would link an issue */
        const char* fence = strstr(gh_body, "```text");
        CHECK(fence && !memchr(gh_body, '#', (size_t)(fence - gh_body)));
    }
    HAS(gh_body, "https://reports.example/r/");
    HAS(gh_body, "```text"); /* what the log says is code: no @ or # link */
    HAS(gh_body, "svcBreak");
    HAS(gh_body, "\"title\":\"Tracer report ");
    LACKS(gh_body, "140"); /* no Discord id */
    /* no game: its name, its title ID, the player's note and the last lines are the report page's alone */
    LACKS(gh_body, "Some Game");
    LACKS(gh_body, "0100aaaabbbb0000");
    LACKS(gh_body, "0100AAAABBBB0000");
    LACKS(gh_body, "@everyone");
    LACKS(gh_body, "Last lines");
    LACKS(gh_body, "save.bin");
    CHECK(st_get(tracer.store, id, &rep, NULL, NULL) == 1 && rep.issue == 345);
    SAME(rep.issue_url, "https://github.com/o/r/issues/345");
    st_report_free(&rep);
    {
        char* rel = rei_format("r/%ld/index.html", id);
        p = page(rel);
        HAS(p, "<dt>Issue</dt><dd><a href=\"https://github.com/o/r/issues/345\">#345</a></dd>");
        free(p);
        free(rel);
        rel = rei_format("api/r/%ld.json", id);
        p = page(rel);
        HAS(p, "\"issue\":345");
        free(p);
        free(rel);
    }
    /* approved again, by another administrator or on the bot's answer: no second issue */
    CHECK(!tr_approved(&tracer, &r));
    tr_reaction_free(&r);
    r = reaction(88, 33, last_reply, "\xe2\x9c\x85");
    r.roles[r.nroles++] = 5;
    CHECK(!tr_approved(&tracer, &r) && gh_posts == 2);
    tr_reaction_free(&r);
    /* the gateway's reaction read: a person's, never a bot's or self's */
    CHECK(
        read_reaction("{\"user_id\":\"88\",\"channel_id\":\"22\",\"message_id\":\"8000\",\"guild_id\":\"33\","
                      "\"member\":{\"roles\":[\"5\"],\"user\":{\"id\":\"88\"}},\"emoji\":{\"id\":null,\"name\":\"x\"}}",
                      &r));
    CHECK(r.user == 88 && r.guild == 33 && r.message == 8000 && r.nroles == 1 && r.roles[0] == 5);
    SAME(r.emoji, "x");
    tr_reaction_free(&r);
    CHECK(!read_reaction("{\"user_id\":\"99\",\"channel_id\":\"22\",\"message_id\":\"1\",\"emoji\":{\"name\":\"x\"}}",
                         &r));
    CHECK(!read_reaction(
        "{\"user_id\":\"7\",\"channel_id\":\"22\",\"message_id\":\"1\",\"member\":{\"user\":{\"bot\":true}},"
        "\"emoji\":{\"name\":\"x\"}}",
        &r));
    CHECK(tr_forget(&tracer, 8000));
    tracer.issues = NULL;
    tr_issues_free(&is);
    free(gh_body);
    gh_body = NULL;
}

/* GitHub for the links: issue 1234 open, pull request 77 closed, 5 none; a comment answered comment_status */
static int comment_status = 201, link_asks;
static char *comment_body, comment_url[256];
static void fake_links(void* ctx, const char* method, const char* url, const char* body, const char* etag,
                       RgAnswer* out) {
    (void)ctx;
    (void)etag;
    memset(out, 0, sizeof *out);
    ++link_asks;
    if (!strcmp(method, "POST") && strstr(url, "/comments")) {
        snprintf(comment_url, sizeof comment_url, "%s %s", method, url);
        free(comment_body);
        comment_body = rei_strdup(body ? body : "");
        out->status = comment_status;
        out->body = rei_strdup(comment_status == 201 ? "{\"id\":1}" : "{\"message\":\"Must have admin rights\"}");
    } else if (!strcmp(url, "https://api.github.com/repos/o/r/issues/1234")) {
        out->status = 200;
        out->body = rei_strdup("{\"number\":1234,\"html_url\":\"https://github.com/o/r/issues/1234\","
                               "\"state\":\"open\"}");
    } else if (!strcmp(url, "https://api.github.com/repos/o/r/issues/77")) {
        out->status = 200;
        out->body = rei_strdup("{\"number\":77,\"html_url\":\"https://github.com/o/r/pull/77\",\"state\":"
                               "\"closed\",\"pull_request\":{\"url\":\"x\"}}");
    } else {
        out->status = 404;
        out->body = rei_strdup("{\"message\":\"Not Found\"}");
    }
}

/* a report linked to an issue that exists, by an administrator: the link both ways (the database, the page, a comment
   on the issue), a pull request, an issue that is none, a refused comment, unlinked; no one else links */
static void test_links(void) {
    TrIssues is;
    TrMessage m;
    StReport rep;
    long id, n, issue;
    char *t, *p, *rel;
    /* the commands */
    CHECK(tr_link("<@99> link 12 1234", &n, &issue) == TR_LINK && n == 12 && issue == 1234);
    CHECK(tr_link("<@99> LINK #12 #1234", &n, &issue) == TR_LINK && n == 12 && issue == 1234);
    CHECK(tr_link("<@99> link #1234", &n, &issue) == TR_LINK && n == 0 && issue == 1234);
    CHECK(tr_link("<@99> unlink 12", &n, &issue) == TR_UNLINK && n == 12);
    CHECK(tr_link("<@99> unlink", &n, &issue) == TR_UNLINK && n == 0);
    CHECK(tr_link("<@99> link 12 1234 please", &n, &issue) == TR_REPORT);
    CHECK(tr_link("<@99> link it", &n, &issue) == TR_REPORT && tr_link("<@99> linked 12", &n, &issue) == TR_REPORT);
    CHECK(tr_link("<@99> unlink 12 x", &n, &issue) == TR_REPORT && tr_link("<@99> help", &n, &issue) == TR_REPORT);
    /* no repository: said */
    tracer.issues = NULL;
    m = message(8200, 150, "<@99> link 1 1234");
    t = answer_text(respond(&m));
    HAS(t, "No repository is set for the issues (TRACER_ISSUES_REPO), so a report links to none.");
    free(t);
    tr_message_free(&m);
    memset(&is, 0, sizeof is);
    is.repo = "o/r";
    is.emoji = "\xe2\x9c\x85";
    is.fetch = fake_links;
    tracer.issues = &is;
    m = message(8201, 150, "<@99> it crashes");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    id = st_report_of(tracer.store, 8201);
    CHECK(id > 0);
    /* its sender, no administrator: refused, GitHub not asked */
    link_asks = 0;
    m = message(8202, 150, "");
    free(m.content);
    m.content = rei_format("<@99> link %ld 1234", id);
    t = answer_text(respond(&m));
    HAS(t, "Only the server's owner and administrators link a report to an issue");
    free(t);
    tr_message_free(&m);
    CHECK(link_asks == 0);
    /* an administrator, in a reply to the report: linked, a comment on the issue */
    m = message(8203, 88, "<@99> link #1234");
    m.roles[m.nroles++] = 5;
    m.reply_to = 8201;
    t = answer_text(respond(&m));
    rel = rei_format("Report #%ld is linked to issue #1234 (open) now.", id);
    HAS(t, rel);
    free(rel);
    free(t);
    tr_message_free(&m);
    SAME(comment_url, "POST https://api.github.com/repos/o/r/issues/1234/comments");
    rel = rei_format("Tracer report %ld is linked to this issue, by a server's administrator on Discord: "
                     "https://reports.example/r/%ld/",
                     id, id);
    HAS(comment_body, rel);
    free(rel);
    CHECK(st_get(tracer.store, id, &rep, NULL, NULL) == 1 && rep.issue == 1234);
    SAME(rep.issue_url, "https://github.com/o/r/issues/1234");
    st_report_free(&rep);
    rel = rei_format("r/%ld/index.html", id);
    p = page(rel);
    HAS(p, "<dt>Issue</dt><dd><a href=\"https://github.com/o/r/issues/1234\">#1234</a></dd>");
    free(p);
    free(rel);
    /* the same again: nothing asked */
    link_asks = 0;
    m = message(8204, 88, "");
    free(m.content);
    m.content = rei_format("<@99> link %ld 1234", id);
    m.roles[m.nroles++] = 5;
    t = answer_text(respond(&m));
    HAS(t, "is linked to #1234 already.");
    free(t);
    tr_message_free(&m);
    CHECK(link_asks == 0);
    /* an issue that is none: said with GitHub's answer, the link as it was */
    m = message(8205, 88, "");
    free(m.content);
    m.content = rei_format("<@99> link %ld 5", id);
    m.roles[m.nroles++] = 5;
    t = answer_text(respond(&m));
    HAS(t, "was not linked to #5: GitHub answered 404 to GET repos/o/r/issues/5: Not Found");
    free(t);
    tr_message_free(&m);
    /* a pull request, its comment refused: linked all the same, the refusal said */
    comment_status = 403;
    m = message(8206, 88, "");
    free(m.content);
    m.content = rei_format("<@99> link %ld 77", id);
    m.roles[m.nroles++] = 5;
    t = answer_text(respond(&m));
    rel = rei_format("Report #%ld is linked to pull request #77 (closed) now, in place of #1234. Its comment that "
                     "links back to the report was refused: GitHub answered 403 to POST repos/o/r/issues/77/comments: "
                     "Must have admin rights",
                     id);
    HAS(t, rel);
    free(rel);
    free(t);
    tr_message_free(&m);
    comment_status = 201;
    CHECK(st_get(tracer.store, id, &rep, NULL, NULL) == 1 && rep.issue == 77);
    st_report_free(&rep);
    /* the approval opens none for a linked report */
    {
        TrReaction r = reaction(88, 33, 8201, "\xe2\x9c\x85");
        r.roles[r.nroles++] = 5;
        link_asks = 0;
        CHECK(!tr_approved(&tracer, &r) && link_asks == 0);
        tr_reaction_free(&r);
    }
    /* unlinked: none, and unlinked again said so */
    m = message(8207, 88, "");
    free(m.content);
    m.content = rei_format("<@99> unlink %ld", id);
    m.roles[m.nroles++] = 5;
    t = answer_text(respond(&m));
    HAS(t, "is linked to no issue now: it was #77, whose comment that links to the report stays.");
    free(t);
    tr_message_free(&m);
    m = message(8208, 88, "<@99> unlink");
    m.roles[m.nroles++] = 5;
    m.reply_to = 8201;
    t = answer_text(respond(&m));
    HAS(t, "is linked to no issue.");
    free(t);
    tr_message_free(&m);
    CHECK(st_get(tracer.store, id, &rep, NULL, NULL) == 1 && rep.issue == 0 && !rep.issue_url);
    st_report_free(&rep);
    /* no report named, none replied to */
    m = message(8209, 88, "<@99> link 1234");
    m.roles[m.nroles++] = 5;
    t = answer_text(respond(&m));
    HAS(t, "Which report? `@Tracer link 12 1234` links report 12 to issue 1234");
    free(t);
    tr_message_free(&m);
    CHECK(tr_forget(&tracer, 8201));
    tracer.issues = NULL;
    free(comment_body);
    comment_body = NULL;
}

/* ---- the reports of one failure ---- */
/* two reports of one failure: each named in the other's reply, page and JSON; the second's approval links it to the
   first's issue, no new one opened; the first gone from the second's page with its message */
static void test_same_failure(void) {
    TrIssues is;
    TrMessage m;
    TrReaction r;
    StReport rep;
    long first, second;
    char *t, *p, *rel, *want;
    memset(&is, 0, sizeof is);
    is.repo = "o/r";
    is.emoji = "\xe2\x9c\x85";
    is.fetch = fake_links;
    tracer.issues = &is;
    m = message(8400, 170, "<@99> it stops");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    first = st_by_message(tracer.store, 8400);
    CHECK(!st_set_issue(tracer.store, first, 1234, "https://github.com/o/r/issues/1234"));
    m = message(8401, 171, "<@99> it stops for me too");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    t = answer_text(respond(&m));
    tr_message_free(&m);
    second = st_by_message(tracer.store, 8401);
    want = rei_format("#%ld (issue #1234)", first);
    HAS(t, "Same failure");
    HAS(t, want);
    free(want);
    free(t);
    rel = rei_format("r/%ld/index.html", second);
    p = page(rel);
    want = rei_format("<dt>Same failure</dt><dd><a href=\"../%ld/\">#%ld</a> (issue #1234)", first, first);
    HAS(p, want);
    free(want);
    free(p);
    free(rel);
    rel = rei_format("r/%ld/index.html", first); /* drawn again as the second came */
    p = page(rel);
    want = rei_format("<a href=\"../%ld/\">#%ld</a>", second, second);
    HAS(p, want);
    free(want);
    free(p);
    free(rel);
    rel = rei_format("api/r/%ld.json", second);
    p = page(rel);
    want = rei_format("\"same_failure\":[{\"report\":%ld,\"issue\":1234}", first);
    HAS(p, want);
    free(want);
    free(p);
    free(rel);
    /* the second approved: linked to the first's issue, which a comment tells, and no issue opened */
    link_asks = 0;
    r = reaction(88, 33, 8401, "\xe2\x9c\x85");
    r.roles[r.nroles++] = 5;
    t = answer_text(tr_approved(&tracer, &r));
    tr_reaction_free(&r);
    want = rei_format("Report #%ld has the failure of report #%ld, which is issue #1234: linked to it, and no other "
                      "issue opened.",
                      second, first);
    HAS(t, want);
    free(want);
    free(t);
    CHECK(link_asks == 1);
    SAME(comment_url, "POST https://api.github.com/repos/o/r/issues/1234/comments");
    want = rei_format("Tracer report %ld has this issue's failure (the same game, the same signature as report %ld)",
                      second, first);
    HAS(comment_body, want);
    free(want);
    CHECK(st_get(tracer.store, second, &rep, NULL, NULL) == 1 && rep.issue == 1234);
    SAME(rep.issue_url, "https://github.com/o/r/issues/1234");
    st_report_free(&rep);
    /* the first gone: the second's page names it no more */
    CHECK(tr_forget(&tracer, 8400));
    rel = rei_format("r/%ld/index.html", second);
    p = page(rel);
    want = rei_format("<a href=\"../%ld/\">#%ld</a>", first, first);
    LACKS(p, want);
    free(want);
    free(p);
    free(rel);
    CHECK(tr_forget(&tracer, 8401));
    tracer.issues = NULL;
    free(comment_body);
    comment_body = NULL;
}

/* ---- the issues followed ---- */
static char* follow_answer; /* GraphQL's answer, whole */
static int follow_status = 200, follow_asks;
static char follow_query[8192];
static const char* compare_of[4][2]; /* a commit's first letters, and the compare's status for it */
static void fake_follow(void* ctx, const char* method, const char* url, const char* body, const char* etag,
                        RgAnswer* out) {
    int i;
    (void)ctx;
    (void)etag;
    memset(out, 0, sizeof *out);
    ++follow_asks;
    if (!strcmp(method, "POST") && !strcmp(url, "https://api.github.com/graphql")) {
        snprintf(follow_query, sizeof follow_query, "%s", body ? body : "");
        out->status = follow_status;
        out->body = rei_strdup(follow_status == 200 ? follow_answer : "{\"message\":\"Server Error\"}");
        return;
    }
    for (i = 0; i < 4 && compare_of[i][0]; ++i)
        if (strstr(url, "/compare/") && strstr(url, compare_of[i][0])) {
            out->status = 200;
            out->body = rei_format("{\"status\":\"%s\"}", compare_of[i][1]);
            return;
        }
    out->status = 404;
    out->body = rei_strdup("{\"message\":\"Not Found\"}");
}
static int tells, told_ping;
static char told_text[1024];
static u64 told_to;
static u64 fake_tell(void* ctx, u64 channel, u64 message, const cJSON* embed, int ping) {
    (void)ctx;
    (void)channel;
    ++tells;
    told_ping = ping;
    told_to = message;
    snprintf(told_text, sizeof told_text, "%s %s", jstr(embed, "title"), jstr(embed, "description"));
    return 990000 + (u64)tells;
}
/* GraphQL's answer: issue 1234's node, pull request 77's, and the newest nightly's tag */
static void follow_says(const char* issue, const char* pull, const char* tag) {
    free(follow_answer);
    follow_answer = rei_format("{\"data\":{\"repository\":{\"i1234\":%s,\"i77\":%s},\"nightly\":{\"latestRelease\":{"
                               "\"tagName\":\"%s\"}}}}",
                               issue, pull, tag);
}
#define FIX_A "f00d000000000000000000000000000000000000"
#define FIX_B "beef000000000000000000000000000000000000"
static void test_follow(void) {
    TrIssues is;
    TrAge a;
    TrNotify n;
    StReport r;
    TrMessage m;
    char *why, *p, *rel;
    long first, second;
    /* the setting */
    CHECK(!tr_notify_of(NULL, 0, &n, &why) && n == TR_NOTIFY_OFF);
    CHECK(!tr_notify_of("ping", 1, &n, &why) && n == TR_NOTIFY_PING);
    CHECK(!tr_notify_of("reply", 1, &n, &why) && n == TR_NOTIFY_REPLY);
    CHECK(tr_notify_of("loud", 1, &n, &why) == -1);
    SAME(why, "TRACER_NOTIFY=loud is none of off, reply and ping");
    free(why);
    CHECK(tr_notify_of("ping", 0, &n, &why) == -1);
    SAME(why, "TRACER_NOTIFY=ping needs TRACER_ISSUES_REPO: a report's fix is known by its issue");
    free(why);
    /* two reports: one linked to issue 1234, the other to pull request 77 */
    memset(&is, 0, sizeof is);
    is.repo = "o/r";
    is.emoji = "\xe2\x9c\x85";
    is.fetch = fake_follow;
    memset(&a, 0, sizeof a);
    snprintf(a.repo, sizeof a.repo, "o/r");
    snprintf(a.owner, sizeof a.owner, "o");
    snprintf(a.name, sizeof a.name, "r");
    tracer.issues = &is;
    tracer.age = &a;
    tracer.notify = TR_NOTIFY_PING;
    tracer.tell = fake_tell;
    m = message(8300, 160, "<@99> first");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    m = message(8301, 161, "<@99> second");
    attach(&m, "game.log", "https://cdn.discordapp.com/1/game.log", 10);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    first = st_by_message(tracer.store, 8300);
    second = st_by_message(tracer.store, 8301);
    CHECK(!st_set_issue(tracer.store, first, 1234, "https://github.com/o/r/issues/1234"));
    CHECK(!st_set_issue(tracer.store, second, 77, "https://github.com/o/r/pull/77"));
    /* both open: kept, nobody told */
    follow_says("{\"__typename\":\"Issue\",\"state\":\"OPEN\",\"stateReason\":null,\"timelineItems\":{\"nodes\":[]}}",
                "{\"__typename\":\"PullRequest\",\"state\":\"OPEN\",\"merged\":false,\"mergeCommit\":null}",
                "nightly-2026-11-17-aaaaaaa");
    tells = 0;
    CHECK(tr_follow(&tracer) == 2 && tells == 0);
    CHECK(strstr(follow_query, "i1234:issueOrPullRequest(number:1234)") != NULL);
    CHECK(strstr(follow_query, "i77:issueOrPullRequest(number:77)") != NULL);
    CHECK(strstr(follow_query, "\"nightly\":\"o\"") != NULL);
    CHECK(st_get(tracer.store, first, &r, NULL, NULL) == 1);
    SAME(r.issue_state, "open");
    CHECK(!r.fix_commit && !r.told);
    st_report_free(&r);
    CHECK(tr_follow(&tracer) == 0); /* nothing changed: nothing drawn again */
    /* the issue closed by a pull request whose commit no nightly has yet; the pull request merged, in the nightly: its
       sender told, pinged, once */
    follow_says("{\"__typename\":\"Issue\",\"state\":\"CLOSED\",\"stateReason\":\"COMPLETED\",\"timelineItems\":{"
                "\"nodes\":[{\"closer\":{\"__typename\":\"PullRequest\",\"number\":1479,\"merged\":true,"
                "\"mergeCommit\":{\"oid\":\"" FIX_A "\"}}}]}}",
                "{\"__typename\":\"PullRequest\",\"state\":\"MERGED\",\"merged\":true,\"mergeCommit\":{\"oid\":\"" FIX_B
                "\"}}",
                "nightly-2026-11-17-aaaaaaa");
    compare_of[0][0] = "f00d0000";
    compare_of[0][1] = "behind";
    compare_of[1][0] = "beef0000";
    compare_of[1][1] = "ahead";
    compare_of[2][0] = NULL;
    CHECK(tr_follow(&tracer) == 3 && tells == 1 && told_ping == 1 && told_to == 8301);
    rel = rei_format("Report #%ld: fixed Fixed by pull request #77 (beef000), in nightly 2026-11-17 (aaaaaaa). Try "
                     "it, and send a new log if it still fails.",
                     second);
    SAME(told_text, rel);
    free(rel);
    CHECK(st_get(tracer.store, first, &r, NULL, NULL) == 1);
    SAME(r.issue_state, "closed");
    SAME(r.issue_reason, "COMPLETED");
    SAME(r.fix_commit, FIX_A);
    CHECK(r.fix_pr == 1479 && !r.fix_nightly && !r.told);
    st_report_free(&r);
    CHECK(st_get(tracer.store, second, &r, NULL, NULL) == 1);
    SAME(r.issue_state, "merged");
    SAME(r.fix_nightly, "nightly-2026-11-17-aaaaaaa");
    CHECK(r.fix_pr == 77 && r.told > 0);
    st_report_free(&r);
    CHECK(st_report_of(tracer.store, 990001) == second); /* the reply leads to the report too */
    rel = rei_format("r/%ld/index.html", first);
    p = page(rel);
    HAS(p,
        ">#1234</a> closed (COMPLETED)<br>fixed by <a href=\"https://github.com/o/r/pull/1479\">pull request #1479</a>, "
        "<a href=\"https://github.com/o/r/commit/" FIX_A "\">f00d000</a>, in no nightly yet</dd>");
    free(p);
    free(rel);
    rel = rei_format("api/r/%ld.json", second);
    p = page(rel);
    HAS(p, "\"issue_state\":\"merged\"");
    HAS(p, "\"fix_pr\":77");
    HAS(p, "\"fix_nightly\":\"nightly-2026-11-17-aaaaaaa\"");
    free(p);
    free(rel);
    /* the next nightly has the first fix: its sender told, the second not again */
    follow_says("{\"__typename\":\"Issue\",\"state\":\"CLOSED\",\"stateReason\":\"COMPLETED\",\"timelineItems\":{"
                "\"nodes\":[{\"closer\":{\"__typename\":\"PullRequest\",\"number\":1479,\"merged\":true,"
                "\"mergeCommit\":{\"oid\":\"" FIX_A "\"}}}]}}",
                "{\"__typename\":\"PullRequest\",\"state\":\"MERGED\",\"merged\":true,\"mergeCommit\":{\"oid\":\"" FIX_B
                "\"}}",
                "nightly-2026-11-18-bbbbbbb");
    compare_of[0][1] = "identical";
    CHECK(tr_follow(&tracer) == 2 && tells == 2 && told_to == 8300);
    CHECK(strstr(follow_query, "i1234:") != NULL);
    CHECK(!strstr(follow_query, "i77:")); /* fixed in a nightly and told: no longer asked */
    CHECK(strstr(told_text, "Fixed by pull request #1479 (f00d000), in nightly 2026-11-18 (bbbbbbb)") != NULL);
    CHECK(tr_follow(&tracer) == 0 && tells == 2);
    /* GitHub failing: said, nothing changed */
    follow_status = 502;
    st_set_told(tracer.store, first, 0);
    CHECK(tr_follow(&tracer) == -1 && tells == 2);
    follow_status = 200;
    /* a report linked to another issue forgets what was followed of the first */
    tracer.notify = TR_NOTIFY_OFF;
    CHECK(!st_set_issue(tracer.store, second, 1234, "https://github.com/o/r/issues/1234"));
    CHECK(st_get(tracer.store, second, &r, NULL, NULL) == 1 && !r.issue_state && !r.fix_nightly && !r.told);
    st_report_free(&r);
    /* reopened: no fix; the first report, fixed in a nightly, is no longer asked */
    follow_says("{\"__typename\":\"Issue\",\"state\":\"OPEN\",\"stateReason\":\"REOPENED\",\"timelineItems\":{"
                "\"nodes\":[]}}",
                "null", "nightly-2026-11-18-bbbbbbb");
    CHECK(tr_follow(&tracer) == 1 && tells == 2);
    CHECK(st_get(tracer.store, second, &r, NULL, NULL) == 1);
    SAME(r.issue_state, "open");
    SAME(r.issue_reason, "REOPENED");
    CHECK(!r.fix_commit && !r.fix_nightly && !r.fix_pr);
    st_report_free(&r);
    /* fixed again, in a nightly, with no one told (TRACER_NOTIFY=off): kept, and asked no more */
    follow_says("{\"__typename\":\"Issue\",\"state\":\"CLOSED\",\"stateReason\":\"COMPLETED\",\"timelineItems\":{"
                "\"nodes\":[{\"closer\":{\"__typename\":\"Commit\",\"oid\":\"" FIX_A "\"}}]}}",
                "null", "nightly-2026-11-18-bbbbbbb");
    CHECK(tr_follow(&tracer) == 1 && tells == 2);
    CHECK(st_get(tracer.store, second, &r, NULL, NULL) == 1 && !r.fix_pr && r.fix_nightly && !r.told);
    st_report_free(&r);
    follow_asks = 0;
    CHECK(tr_follow(&tracer) == 0 && follow_asks == 0);
    CHECK(tr_forget(&tracer, 8300) && tr_forget(&tracer, 8301));
    tracer.issues = NULL;
    tracer.age = NULL;
    tracer.tell = NULL;
    free(follow_answer);
    follow_answer = NULL;
}

/* ---- the build's age ---- */
static int gql_asks, gql_status = 200;
static char *gql_answer, *gql_body;
static char gql_url[256];
static void fake_graphql(void* ctx, const char* method, const char* url, const char* body, const char* etag,
                         RgAnswer* out) {
    (void)ctx;
    (void)etag;
    memset(out, 0, sizeof *out);
    ++gql_asks;
    snprintf(gql_url, sizeof gql_url, "%s %s", method, url);
    free(gql_body);
    gql_body = rei_strdup(body ? body : "");
    out->status = gql_status;
    if (gql_status)
        out->body = rei_strdup(gql_answer);
    else
        out->error = rei_strdup("POST https://api.github.com/graphql: Could not resolve host: api.github.com");
}
/* GitHub's answer for a commit of the repository made at made, main's last at last, behind commits behind it */
static void github_says(const char* made, const char* last, long behind, const char* tag) {
    free(gql_answer);
    gql_answer =
        rei_format("{\"data\":{\"repository\":{\"object\":{\"committedDate\":\"%s\"},\"ref\":{\"target\":{"
                   "\"committedDate\":\"%s\"},\"compare\":{\"behindBy\":%ld}}},\"nightly\":{\"latestRelease\":{"
                   "\"tagName\":\"%s\"}}}}",
                   made, last, behind, tag);
}
static char age_log[2048];
static int age_served = -1;
/* a report of a log whose build is commit, sent by author as message id: the reply's text, owned; *report its id */
static char* age_report(u64 id, u64 author, const char* commit, long* report) {
    const char* at = strstr(LOG, "1234abc");
    TrMessage m;
    char* t;
    snprintf(age_log, sizeof age_log, "%.*s%s%s", (int)(at - LOG), LOG, commit, at + 7);
    if (age_served < 0) {
        age_served = nserved;
        serve("https://cdn.discordapp.com/age/game.log", age_log, 0);
    }
    served[age_served].n = strlen(age_log);
    m = message(id, author, "<@99> how old");
    attach(&m, "game.log", "https://cdn.discordapp.com/age/game.log", (double)strlen(age_log));
    t = answer_text(respond(&m));
    tr_message_free(&m);
    *report = st_report_of(tracer.store, id);
    return t;
}
static const char* age_settings[2][2];
static const char* age_env(const char* name) {
    return age_settings[0][0] && !strcmp(age_settings[0][0], name) ? age_settings[0][1] : NULL;
}
static void test_age(void) {
    static const char BEHIND[] = "Build aaaa111 (main) is 37 commits and 2 days behind main; the newest nightly is "
                                 "2026-11-04 (413fc2f): retry on it before we dig in.";
    static const char DIRTY[] =
        "Build bbbb222-dirty is not a published build (local changes): numbers from it may not match main.";
    TrAge a;
    StReport r;
    char *why, *t, *p, *rel;
    long id;
    /* the setting: scarletnx/ScarletNX by default, OWNER/NAME or refused, said with its value */
    age_settings[0][0] = NULL;
    CHECK(!tr_age_settings(&a, age_env, &why) && !why);
    SAME(a.repo, "scarletnx/ScarletNX");
    SAME(a.owner, "scarletnx");
    t = tr_age_said(&a);
    SAME(t, "build age: a -dirty build said not to be a published one, nothing asked of GitHub, as "
            "TRACER_ISSUES_TOKEN is not set");
    free(t);
    age_settings[0][0] = "TRACER_UPSTREAM_REPO";
    age_settings[0][1] = "o";
    CHECK(tr_age_settings(&a, age_env, &why) == -1);
    SAME(why, "TRACER_UPSTREAM_REPO=o is not OWNER/NAME");
    free(why);
    age_settings[0][1] = "o/r/x";
    CHECK(tr_age_settings(&a, age_env, &why) == -1);
    SAME(why, "TRACER_UPSTREAM_REPO=o/r/x is not OWNER/NAME");
    free(why);
    age_settings[0][1] = "o/r x";
    CHECK(tr_age_settings(&a, age_env, &why) == -1);
    SAME(why, "TRACER_UPSTREAM_REPO=o/r x is not OWNER/NAME");
    free(why);
    age_settings[0][1] = "o/r";
    CHECK(!tr_age_settings(&a, age_env, &why));
    SAME(a.owner, "o");
    SAME(a.name, "r");
    a.fetch = fake_graphql;
    t = tr_age_said(&a);
    SAME(t, "build age: each report's commit against o/r's main and o/nightly's newest nightly, asked of GitHub once "
            "in 3600 s a commit");
    free(t);
    tracer.age = &a;

    /* a build behind main: how far, and the newest nightly, in the reply and on the page, from one query */
    github_says("2026-11-02T23:59:59Z", "2026-11-04T00:00:01Z", 37, "nightly-2026-11-04-413fc2f");
    gql_asks = 0;
    t = age_report(9100, 300, "aaaa111", &id);
    HAS(t, BEHIND);
    free(t);
    CHECK(gql_asks == 1);
    SAME(gql_url, "POST https://api.github.com/graphql");
    HAS(gql_body, "\"owner\":\"o\"");
    HAS(gql_body, "\"name\":\"r\"");
    HAS(gql_body, "\"commit\":\"aaaa111\"");
    HAS(gql_body, "refs/heads/main");
    CHECK(st_get(tracer.store, id, &r, NULL, NULL) == 1);
    SAME(r.age, BEHIND);
    st_report_free(&r);
    rel = rei_format("r/%ld/index.html", id);
    p = page(rel);
    HAS(p, "<br>Build aaaa111 (main) is 37 commits and 2 days behind main; the newest nightly is 2026-11-04 (413fc2f)");
    HAS(p, "<a href=\"https://github.com/scarletnx/ScarletNX/commit/aaaa111\">aaaa111</a>");
    free(p);
    free(rel);
    rel = rei_format("api/r/%ld.json", id);
    p = page(rel);
    HAS(p, "\"build_age\":\"Build aaaa111 (main) is 37 commits");
    free(p);
    free(rel);
    /* the same commit within the hour: GitHub not asked again; past it, asked again */
    now_is += 600;
    t = age_report(9101, 301, "aaaa111", &id);
    HAS(t, BEHIND);
    free(t);
    CHECK(gql_asks == 1);
    now_is += TR_AGE_FRESH;
    github_says("2026-11-02T10:00:00Z", "2026-11-05T10:00:00Z", 40, "nightly-2026-11-05-5555aaa");
    t = age_report(9102, 302, "aaaa111", &id);
    HAS(t, "Build aaaa111 (main) is 40 commits and 3 days behind main; the newest nightly is 2026-11-05 (5555aaa)");
    free(t);
    CHECK(gql_asks == 2);

    /* local changes: said without asking */
    t = age_report(9103, 303, "bbbb222-dirty", &id);
    HAS(t, DIRTY);
    free(t);
    CHECK(gql_asks == 2);
    /* a commit the repository does not have: not a published build either, kept for the hour */
    free(gql_answer);
    gql_answer = rei_strdup(
        "{\"data\":{\"repository\":{\"object\":null,\"ref\":{\"target\":{\"committedDate\":\"2026-11-05T10:00:00Z\"},"
        "\"compare\":null}},\"nightly\":{\"latestRelease\":{\"tagName\":\"nightly-2026-11-05-5555aaa\"}}},\"errors\":["
        "{\"type\":\"NOT_FOUND\",\"path\":[\"repository\",\"ref\",\"compare\"],\"message\":\"Could not resolve head ref "
        "'cccc333'.\"}]}");
    t = age_report(9104, 304, "cccc333", &id);
    HAS(t, "Build cccc333 is not a published build (local changes): numbers from it may not match main.");
    free(t);
    t = age_report(9105, 305, "cccc333", &id);
    HAS(t, "Build cccc333 is not a published build");
    free(t);
    CHECK(gql_asks == 3);
    /* one commit and one day: no plural */
    github_says("2026-11-04T10:00:00Z", "2026-11-05T10:00:00Z", 1, "nightly-2026-11-05-5555aaa");
    t = age_report(9106, 306, "dddd444", &id);
    HAS(t, "Build dddd444 (main) is 1 commit and 1 day behind main; the newest nightly is 2026-11-05 (5555aaa)");
    free(t);
    /* no line for a build with every commit of main, nor for the newest nightly itself, nor without a nightly */
    github_says("2026-11-05T10:00:00Z", "2026-11-05T10:00:00Z", 0, "nightly-2026-11-05-5555aaa");
    t = age_report(9107, 307, "eeee555", &id);
    LACKS(t, "behind main");
    LACKS(t, "published build");
    free(t);
    CHECK(st_get(tracer.store, id, &r, NULL, NULL) == 1 && !r.age);
    st_report_free(&r);
    rel = rei_format("r/%ld/index.html", id);
    p = page(rel);
    LACKS(p, "behind main");
    free(p);
    free(rel);
    github_says("2026-11-05T10:00:00Z", "2026-11-05T12:00:00Z", 3, "nightly-2026-11-05-5555aaa");
    t = age_report(9108, 308, "5555aaa", &id);
    LACKS(t, "behind main");
    free(t);
    github_says("2026-11-04T10:00:00Z", "2026-11-05T12:00:00Z", 3, "v1.0.0");
    t = age_report(9109, 309, "ffff666", &id);
    LACKS(t, "behind main");
    free(t);
    /* GitHub silent or refusing: no line, and asked again at the next report */
    gql_asks = 0;
    gql_status = 0;
    t = age_report(9110, 310, "1111aaa", &id);
    LACKS(t, "behind main");
    free(t);
    gql_status = 502;
    free(gql_answer);
    gql_answer = rei_strdup("{\"message\":\"Server Error\"}");
    t = age_report(9111, 311, "1111aaa", &id);
    LACKS(t, "behind main");
    free(t);
    gql_status = 200;
    free(gql_answer);
    gql_answer = rei_strdup("{\"data\":{\"repository\":null,\"nightly\":null},\"errors\":[{\"type\":\"NOT_FOUND\","
                            "\"message\":\"Could not resolve to a Repository with the name 'o/r'.\"}]}");
    t = age_report(9112, 312, "1111aaa", &id);
    LACKS(t, "behind main");
    LACKS(t, "published build"); /* not the commit's fault */
    free(t);
    CHECK(gql_asks == 3);
    /* without a token: nothing asked, a -dirty build still said */
    a.fetch = NULL;
    t = age_report(9113, 313, "2222bbb", &id);
    LACKS(t, "behind main");
    free(t);
    t = age_report(9114, 314, "bbbb222-dirty", &id);
    HAS(t, DIRTY);
    free(t);
    CHECK(gql_asks == 3);
    /* a build without git: nothing to ask */
    a.fetch = fake_graphql;
    t = age_report(9115, 315, "unknown", &id);
    LACKS(t, "published build");
    free(t);
    CHECK(gql_asks == 3);
    tracer.age = NULL;
    free(gql_answer);
    free(gql_body);
    gql_answer = gql_body = NULL;
}

/* a log sent in a .zip or a .gz is kept as its text: the report page's Download saves that text under a name of a log,
   never the archive's, which no program opens as one */
static void test_archive_download(void) {
    static char zip[1 << 16], gz[1 << 16];
    size_t nzip, ngz;
    TrMessage m;
    StFile* files;
    StReport r;
    int nfiles;
    char *t, *p, *rel, *data;
    data = packed(1, "games/Some Game/scarletnx.log", LOG, &nzip); /* one buffer of packed's: copied before the next */
    memcpy(zip, data, nzip);
    data = packed(0, "data", LOG, &ngz);
    memcpy(gz, data, ngz);
    serve("https://cdn.discordapp.com/9/scarletnx-logs-2026-11-07.zip", zip, nzip);
    serve("https://cdn.discordapp.com/9/game.log.gz", gz, ngz);
    m = message(9500, 950, "<@99> from the launcher's Share Zip");
    attach(&m, "scarletnx-logs-2026-11-07.zip", "https://cdn.discordapp.com/9/scarletnx-logs-2026-11-07.zip",
           (double)nzip);
    attach(&m, "game.log.gz", "https://cdn.discordapp.com/9/game.log.gz", (double)ngz);
    t = answer_text(respond(&m));
    HAS(t, "2 logs, 0 screenshots");
    free(t);
    CHECK(st_get(tracer.store, st_by_message(tracer.store, 9500), &r, &files, &nfiles) == 1);
    CHECK(nfiles == 2);
    if (nfiles == 2) {
        SAME(files[0].name, "scarletnx-logs-2026-11-07.zip"); /* what was sent, as the page's heading and JSON say */
        rel = rei_format("r/%ld/index.html", r.id);
        p = page(rel);
        HAS(p, "<h2>scarletnx-logs-2026-11-07.zip <small>");
        CHECK(strstr(p, "\" download=\"scarletnx-logs-2026-11-07.log\">Download</a>") != NULL);
        CHECK(strstr(p, "\" download=\"game.log\">Download</a>") != NULL);
        LACKS(p, "download=\"scarletnx-logs-2026-11-07.zip\"");
        LACKS(p, "download=\"game.log.gz\"");
        free(p);
        free(rel);
        /* and the file the link names is the log's text, not a zip's bytes */
        rel = rei_format("r/%ld/%s", r.id, files[0].path);
        p = page(rel);
        CHECK(p && strncmp(p, "PK", 2));
        HAS(p, "ScarletNX - Some Game");
        free(p);
        free(rel);
    }
    st_report_free(&r);
    st_files_free(files, nfiles);
    tr_message_free(&m);
}

/* the screenshots a player puts in the launcher's Share Log zip, beside its logs (report 66's: five PNGs at its root):
   kept with the log, by their entry's names, a PPM as a PNG, metadata out, past the report's room named with that
   room; a picture never read as a log; on the issue as the site's images */
static void test_zip_reports(void) {
    static char share[1 << 16], many[1 << 16], more[1 << 16], late[1 << 16], big[1 << 16], broken[1 << 16];
    static char game_log[sizeof LOG + 512], png[128], photo[128], names_of[12][16];
    static const char ppm[] = "P6\n2 2\n255\nRGBrgbRGBrgb";
    size_t npng = small_png(png, "GPS 52.1N"), nphoto = small_png(photo, "a photo"), n;
    TrMessage m;
    StReport r;
    StFile* files;
    int nfiles, i;
    long a, b;
    char *t, *p, *rel;
    snprintf(game_log, sizeof game_log, "%s%s", LOG,
             "[   0,08] fs: ExeFS and RomFS read from the dump /mnt/Files/Games/NSW/ROMS/Some Game/Some Game "
             "[0100AAAABBBB0000] [v1376256] (1G+1U).nsp (11509,5 MB mapped)\n"
             "[   0,09] fs: saves in /media/someone/Disk/Saves/x.sav\n");
    { /* the Share Log zip: the game's log first, the launcher's, five pictures at its root (one a PPM in a folder, one
         no picture at all), a Mac's fork, the summary */
        const char* names[] = {"games/Some G\xc3\xa1me [0100AAAABBBB0000]/2026-11-07_21-45-11.log",
                               "launcher/last-run.log",
                               "screenshot_20261107_214134.png",
                               "screenshot_20261107_214311.png",
                               "captures/screenshot_20261107_214321.ppm",
                               "__MACOSX/._screenshot_20261107_214134.png",
                               "broken.png",
                               "summary.txt"};
        const char* data[] = {game_log, "the run's output\n", png, photo, ppm, "fork", "no picture", "== summary ==\n"};
        const size_t sizes[] = {0, 0, npng, nphoto, sizeof ppm - 1, 0, 0, 0};
        n = zip_bytes(share, sizeof share, names, data, sizes, 8, ZIP_UTF8); /* as miniz writes it */
        serve("https://cdn.discordapp.com/66/scarletnx-logs-2026-11-07_21-46-12.zip", share, n);
    }
    m = message(9900, 990, "<@99> images in .zip");
    attach(&m, "scarletnx-logs-2026-11-07_21-46-12.zip",
           "https://cdn.discordapp.com/66/scarletnx-logs-2026-11-07_21-46-12.zip", (double)n);
    t = answer_text(respond(&m));
    HAS(t, "1 log, 3 screenshots");
    HAS(t, "broken.png in scarletnx-logs-2026-11-07_21-46-12.zip: not a PNG, JPEG, WebP, GIF or PPM image");
    LACKS(t, "._screenshot");
    free(t);
    tr_message_free(&m);
    a = st_by_message(tracer.store, 9900);
    CHECK(st_get(tracer.store, a, &r, &files, &nfiles) == 1);
    CHECK(nfiles == 4);
    if (nfiles == 4) {
        SAME(files[0].kind, "log");
        SAME(files[1].name, "screenshot_20261107_214134.png");
        SAME(files[1].path, "2.png");
        SAME(files[2].name, "screenshot_20261107_214311.png");
        SAME(files[3].name, "screenshot_20261107_214321.ppm");
        SAME(files[3].path, "4.png");
        LACKS(files[0].summary, "Files/Games");
    }
    st_report_free(&r);
    st_files_free(files, nfiles);
    rel = rei_format("r/%ld/1.log", a);
    p = page(rel);
    HAS(p, "ScarletNX - Some Game"); /* the game's log, no picture */
    HAS(p, "read from the dump ~/Some Game [0100AAAABBBB0000] [v1376256] (1G+1U).nsp (11509,5 MB mapped)");
    LACKS(p, "Files/Games");
    HAS(p, "saves in ~/x.sav\n"); /* cut before the homes' ~, which keeps the folders under /media/<user> */
    LACKS(p, "someone");
    free(p);
    free(rel);
    rel = rei_format("%s/r/%ld/2.png", site, a);
    p = read_file(rel, &n);
    CHECK(p && n > 8 && !memcmp(p, "\x89PNG", 4) && !found(p, n, "GPS"));
    free(p);
    free(rel);
    rel = rei_format("%s/r/%ld/4.png", site, a);
    p = read_file(rel, NULL);
    CHECK(p && !memcmp(p, "\x89PNG", 4));
    free(p);
    free(rel);
    rel = rei_format("r/%ld/index.html", a);
    p = page(rel);
    HAS(p, "<h2>Screenshots</h2>");
    HAS(p, "<a href=\"2.png\"><img src=\"2.png\" alt=\"screenshot_20261107_214134.png\" loading=\"lazy\"></a>");
    HAS(p, "<img src=\"4.png\" alt=\"screenshot_20261107_214321.ppm\"");
    free(p);
    free(rel);

    /* approved: the issue shows the screenshots as the site's images, each linked to its own */
    {
        TrIssues is;
        TrReaction rr;
        memset(&is, 0, sizeof is);
        is.repo = "o/r";
        is.emoji = "\xe2\x9c\x85";
        is.fetch = fake_github;
        tracer.issues = &is;
        rr = reaction(88, 33, 9900, "\xe2\x9c\x85");
        rr.roles[rr.nroles++] = 5;
        t = answer_text(tr_approved(&tracer, &rr));
        HAS(t, "is issue #345 now");
        free(t);
        tr_reaction_free(&rr);
        tracer.issues = NULL;
        p = rei_format(
            "<a href=\\\"https://reports.example/r/%ld/2.png\\\"><img src=\\\"https://reports.example/r/%ld/2.png\\\" "
            "width=\\\"320\\\" alt=\\\"Screenshot 2\\\"></a>",
            a, a);
        HAS(gh_body, p);
        free(p);
        p = rei_format("r/%ld/4.png\\\" width=\\\"320\\\" alt=\\\"Screenshot 4\\\">", a);
        HAS(gh_body, p);
        free(p);
        LACKS(gh_body, "screenshot_20261107"); /* a file's name is a player's words: outside the code block, none */
        LACKS(gh_body, "Files/Games");
    }

    /* twelve pictures: eight kept, the rest named in one line with the room; an update with two more, no room left */
    {
        const char* names[13];
        const char* data[13];
        size_t sizes[13];
        names[0] = "scarletnx.log";
        data[0] = game_log;
        sizes[0] = 0;
        for (i = 0; i < 12; ++i) {
            snprintf(names_of[i], sizeof names_of[i], "shot_%d.png", i + 1);
            names[i + 1] = names_of[i];
            data[i + 1] = png;
            sizes[i + 1] = npng;
        }
        n = zip_bytes(many, sizeof many, names, data, sizes, 13, 0);
        serve("https://cdn.discordapp.com/66/many.zip", many, n);
        n = zip_bytes(more, sizeof more, names + 1, data + 1, sizes + 1, 2, 0);
        serve("https://cdn.discordapp.com/66/more.zip", more, n);
    }
    m = message(9901, 990, "<@99>");
    attach(&m, "many.zip", "https://cdn.discordapp.com/66/many.zip", 100);
    t = answer_text(respond(&m));
    HAS(t, "1 log, 8 screenshots");
    HAS(t, "shot_9.png, shot_10.png, shot_11.png and 1 more in many.zip: a report keeps 8 screenshots");
    free(t);
    tr_message_free(&m);
    b = st_by_message(tracer.store, 9901);
    m = message(9902, 990, "<@99>");
    m.reply_to = 9901;
    attach(&m, "more.zip", "https://cdn.discordapp.com/66/more.zip", 100);
    t = answer_text(respond(&m));
    HAS(t, "Nothing was added to report #");
    HAS(t, "more.zip: more.zip holds no log, only pictures or videos");
    HAS(t, "shot_1.png, shot_2.png in more.zip: a report keeps 8 screenshots");
    free(t);
    tr_message_free(&m);

    /* a log attached whose bytes are a picture: a screenshot, never read as a log */
    serve("https://cdn.discordapp.com/66/photo.log", photo, nphoto);
    serve("https://cdn.discordapp.com/66/game.log", game_log, strlen(game_log));
    m = message(9903, 991, "<@99>");
    attach(&m, "game.log", "https://cdn.discordapp.com/66/game.log", 100);
    attach(&m, "photo.log", "https://cdn.discordapp.com/66/photo.log", 100);
    t = answer_text(respond(&m));
    HAS(t, "1 log, 1 screenshot");
    LACKS(t, "photo.log: not a ScarletNX log");
    free(t);
    tr_message_free(&m);
    b = st_by_message(tracer.store, 9903);
    CHECK(st_get(tracer.store, b, &r, &files, &nfiles) == 1 && nfiles == 2);
    if (nfiles == 2) {
        SAME(files[1].kind, "image");
        SAME(files[1].name, "photo.log");
        SAME(files[1].path, "2.png");
    }
    st_report_free(&r);
    st_files_free(files, nfiles);

    /* the report's three logs in: a later zip's log has no room, its screenshots do; one over 25 MiB says how much */
    m = message(9904, 991, "<@99>");
    m.reply_to = 9903;
    attach(&m, "second.log", "https://cdn.discordapp.com/66/game.log", 100);
    attach(&m, "third.log", "https://cdn.discordapp.com/66/game.log", 100);
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    {
        size_t huge_n = TR_IMAGE_MAX + ((size_t)1 << 20);
        char* huge = calloc(1, huge_n);
        const char* names[] = {"scarletnx.log", "late.png", "huge.png"};
        const char* data[] = {game_log, png, huge};
        const size_t sizes[] = {0, npng, huge_n};
        memcpy(huge, "\x89PNG\r\n\x1a\n", 8);
        n = zip_bytes(late, sizeof late, names, data, sizes, 3, 0);
        serve("https://cdn.discordapp.com/66/late.zip", late, n);
        free(huge);
    }
    m = message(9905, 991, "<@99>");
    m.reply_to = 9903;
    attach(&m, "late.zip", "https://cdn.discordapp.com/66/late.zip", 100);
    t = answer_text(respond(&m));
    HAS(t, "0 logs, 1 screenshot");
    HAS(t, "late.zip: a report keeps 3 logs");
    HAS(t, "huge.png in late.zip: it is 26.0 MiB, over the 25 MiB a screenshot may be");
    free(t);
    tr_message_free(&m);

    /* a picture whose bytes are broken in the zip (its CRC fails): said, the others kept */
    {
        const char* names[] = {"scarletnx.log", "bad.png", "good.png"};
        const char* data[] = {game_log, photo, png};
        const size_t sizes[] = {0, nphoto, npng};
        size_t at;
        n = zip_bytes(broken, sizeof broken, names, data, sizes, 3, ZIP_STORED);
        for (at = 0; at + 7 <= n && memcmp(broken + at, "a photo", 7); ++at) continue;
        CHECK(at + 7 <= n);
        if (at + 7 <= n) broken[at] = 'A'; /* the bytes stored, not what the zip's CRC says */
        serve("https://cdn.discordapp.com/66/broken.zip", broken, n);
    }
    m = message(9906, 992, "<@99>");
    attach(&m, "broken.zip", "https://cdn.discordapp.com/66/broken.zip", 100);
    t = answer_text(respond(&m));
    HAS(t, "1 log, 1 screenshot");
    HAS(t, "bad.png in broken.zip: it could not be unpacked");
    free(t);
    tr_message_free(&m);
    (void)big;
}

/* ---- runs of edenprobe ---- */

/* ScarletNX's log of a run: its machine, then the report's lines as [game] lines. The account case's detail names a
   player, the nifm case's an address, the net note a session; a suite edenprobe's table lacks says nothing of what it
   holds */
static const char PROBE_LOG[] =
    "[   0.00] ScarletNX - edenprobe\n"
    "[   0.00] build: ScarletNX main 1234abc, committed 2026-11-01 (clang 23.1.3, Linux x86_64)\n"
    "[   0.00] system: 'Some Linux' (Linux 6.1.0), Some CPU 9000, 12 threads, 32 GB RAM\n"
    "[   0.18] vulkan: the driver that runs: radv, Mesa 26.1.8 (driver ID 3)\n"
    "[   0.18] vulkan: Some GPU 3000 (RADV X), Vulkan 1.4.354, driver 06801008, graphics queue family 0, compute 1\n"
    "[   0.19] game: 0100000000001000, version 0.9.0\n"
    "[   0.20] [game] {\"type\":\"note\",\"text\":\"edenprobe 0.9.0 (v0.9.0) starting\"}\n"
    "[   0.20] [game] {\"type\":\"note\",\"text\":\"folder: sdmc:/edenprobe/runs/2a3ec1e_x\"}\n"
    "[   0.20] [game] {\"type\":\"note\",\"text\":\"mode: quick, from the mode file; pictures of failures only; "
    "families cpu graphics net; no timing passes; label x\"}\n"
    "[   0.21] [game] {\"type\":\"case\",\"suite\":\"clear\",\"name\":\"clear to opaque red\",\"tier\":\"exact\","
    "\"result\":\"pass\",\"detail\":\"\",\"us\":12}\n"
    "[   0.21] [game] {\"type\":\"case\",\"suite\":\"astc\",\"name\":\"a 4x4 block decodes\",\"tier\":\"exact\","
    "\"result\":\"fail\",\"detail\":\"texel 0 reads 00ff00ff, it holds ff0000ff\"}\n"
    "[   0.21] [game] {\"type\":\"case\",\"suite\":\"account\",\"name\":\"the user's nickname reads back\",\"tier\":"
    "\"exact\",\"result\":\"pass\",\"detail\":\"uid 0123456789abcdeffedcba9876543210, nickname Someone\"}\n"
    "[   0.21] [game] {\"type\":\"case\",\"suite\":\"nifm\",\"name\":\"a machine has an address\",\"tier\":\"exact\","
    "\"result\":\"pass\",\"detail\":\"got 192.168.1.20\"}\n"
    "[   0.21] [game] {\"type\":\"note\",\"text\":\"net: sdmc:/edenprobe/net; session tok-abcdef; account named\"}\n"
    "[   0.22] [game] {\"type\":\"case\",\"suite\":\"index\",\"name\":\"an indexed draw\",\"tier\":\"none\",\"result\":"
    "\"skip\",\"reason\":\"crashed\",\"detail\":\"the program ended inside it\"}\n"
    "[   0.22] [game] {\"type\":\"case\",\"suite\":\"newsuite\",\"name\":\"something new\",\"tier\":\"exact\","
    "\"result\":\"fail\",\"detail\":\"what it holds nobody said\"}\n"
    "[   0.23] [game] {\"type\":\"summary\",\"passed\":3,\"failed\":2,\"skipped\":0,\"crashed\":1}\n"
    "[   0.23] [game] EDENPROBE DONE passed=3 failed=2 skipped=0 crashed=1\n";
/* Eden's log of a run, as its yuzu_cmd writes it */
static const char EDEN_LOG[] =
    "[   0.905119] Frontend <Info> yuzu_cmd/emu_window/emu_window_sdl3_vk.cpp:91:EmuWindow_SDL3_VK: Eden Version: Eden "
    "| HEAD-4534fde3aa-HEAD (Vulkan)\n"
    "[   1.320106] Render.Vulkan <Info> video_core/renderer_vulkan/renderer_vulkan.cpp:264:Report: Driver: NVIDIA "
    "580.95.5.0\n"
    "[   1.320108] Render.Vulkan <Info> video_core/renderer_vulkan/renderer_vulkan.cpp:265:Report: Device: Some "
    "GeForce 9000\n"
    "[   1.320109] Render.Vulkan <Info> video_core/renderer_vulkan/renderer_vulkan.cpp:266:Report: Vulkan: 1.4.329\n"
    "[   1.400000] Frontend <Info> qt_common/qt_common.cpp:265:Init: Host OS: Windows 11 Version 24H2\n"
    "[   3.092326] Debug.Emulated <Info> core/hle/kernel/svc/svc_debug_string.cpp:25:OutputDebugString: "
    "{\"type\":\"note\",\"text\":\"edenprobe 0.9.0 (v0.9.0) starting\"}\n"
    "[   3.092400] Debug.Emulated <Info> core/hle/kernel/svc/svc_debug_string.cpp:25:OutputDebugString: "
    "{\"type\":\"note\",\"text\":\"mode: quick, from the mode file; pictures of failures only; families graphics\"}\n"
    "[   3.130376] Debug.Emulated <Info> core/hle/kernel/svc/svc_debug_string.cpp:25:OutputDebugString: "
    "{\"type\":\"case\",\"suite\":\"astc\",\"name\":\"a 4x4 block decodes\",\"tier\":\"exact\",\"result\":\"fail\","
    "\"detail\":\"texel 0 reads 0000ff00\"}\n"
    "[   3.130400] Debug.Emulated <Info> core/hle/kernel/svc/svc_debug_string.cpp:25:OutputDebugString: "
    "{\"type\":\"summary\",\"passed\":0,\"failed\":1,\"skipped\":0,\"crashed\":0}\n";
/* the report itself, as the card keeps it */
static const char PROBE_JSONL[] =
    "{\"type\":\"note\",\"text\":\"edenprobe 0.9.0 (v0.9.0) starting\"}\n"
    "{\"type\":\"note\",\"text\":\"mode: quick, from the mode file; pictures of failures only; families graphics\"}\n"
    "{\"type\":\"case\",\"suite\":\"astc\",\"name\":\"a 4x4 block decodes\",\"tier\":\"exact\",\"result\":\"pass\","
    "\"detail\":\"\"}\n"
    "{\"type\":\"summary\",\"passed\":1,\"failed\":0,\"skipped\":0,\"crashed\":0}\n";

/* text with each "edenprobe 0.9.0 (v0.9.0) starting" as Amberlith 1.0.0 writes its own; owned */
static char* amberlith_of(const char* text) {
    static const char old[] = "edenprobe 0.9.0 (v0.9.0) starting", now[] = "Amberlith 1.0.0 (v1.0.0) starting";
    char *out = rei_strdup(text), *at;
    for (at = strstr(out, old); at; at = strstr(at, old)) memcpy(at, now, sizeof now - 1); /* the same length */
    return out;
}

static void test_probe_parts(void) {
    char text[64];
    unsigned long v = 0;
    /* the families: service, net, pad and a suite the table has not lose their detail */
    CHECK(probe_family("tex8k") == PROBE_GRAPHICS && probe_family("acc-app") == PROBE_SERVICE);
    CHECK(probe_family("friend") == PROBE_NET && probe_family("touch") == PROBE_PAD);
    CHECK(probe_family("nonesuch") == PROBE_OTHER && probe_family(NULL) == PROBE_OTHER);
    SAME(probe_family_name(PROBE_KERNEL), "kernel");
    CHECK(probe_keeps_detail("astc") && probe_keeps_detail("fs") && probe_keeps_detail("game"));
    CHECK(!probe_keeps_detail("account") && !probe_keeps_detail("ldn") && !probe_keeps_detail("nifm"));
    CHECK(!probe_keeps_detail("pad") && !probe_keeps_detail("nonesuch"));
    /* Amberlith 1.0.0's families: its new suites in them, libc's losing their detail as the network's do */
    CHECK(probe_family("pace-gpu") == PROBE_PACE && probe_family("mandelbrot") == PROBE_DEMO);
    CHECK(probe_family("nvn") == PROBE_NVN && probe_family("music") == PROBE_MUSIC &&
          probe_family("wimsy") == PROBE_GAME);
    CHECK(probe_family("socket") == PROBE_LIBC && probe_family("svc") == PROBE_KERNEL &&
          probe_family("sdk") == PROBE_SERVICE);
    CHECK(probe_family("stencil") == PROBE_GRAPHICS && probe_family("xfb") == PROBE_GRAPHICS);
    SAME(probe_family_name(PROBE_PACE), "pace");
    SAME(probe_family_name(PROBE_LIBC), "libc");
    SAME(probe_family_name(PROBE_OTHER), "other");
    CHECK(probe_keeps_detail("pace-timer") && probe_keeps_detail("julia") && probe_keeps_detail("nvn"));
    CHECK(probe_keeps_detail("music") && probe_keeps_detail("coverage"));
    CHECK(!probe_keeps_detail("system") && !probe_keeps_detail("socket") && !probe_keeps_detail("audin"));
    /* the drivers, by the ban table's names, and by their own names as Eden logs them */
    SAME(probe_driver_name(3), "radv");
    SAME(probe_driver_name(30), "apesoft");
    CHECK(!probe_driver_name(0) && !probe_driver_name(31));
    SAME(probe_driver_label(4), "NVIDIA's driver");
    CHECK(probe_driver_id("turnip") == 18 && probe_driver_id("nonesuch") == 0);
    CHECK(probe_driver_of_name("radv") == 3 && probe_driver_of_name("NVIDIA") == 4 &&
          probe_driver_of_name("NVK") == 24);
    CHECK(probe_driver_of_name("Qualcomm Technologies Inc. Adreno Vulkan Driver") == 8);
    CHECK(probe_driver_of_name("turnip Mesa driver") == 18);
    CHECK(probe_driver_of_name("Intel open-source Mesa driver") == 6 && probe_driver_of_name("Intel Corporation") == 5);
    CHECK(probe_driver_of_name("Some Driver") == 0 && probe_driver_of_name(NULL) == 0);
    /* each driver's numbering, both ways */
    probe_version_text(4, 0x9b404000UL, text, sizeof text);
    SAME(text, "621.1.00");
    probe_version_text(3, 0x06801008UL, text, sizeof text);
    SAME(text, "26.1.8");
    CHECK(probe_version_parse(5, "101.4502", &v) && v == 1659286UL);
    probe_version_text(5, v, text, sizeof text);
    SAME(text, "101.4502");
    CHECK(probe_version_parse(14, "1.2.11", &v) && v == 10211UL);
    CHECK(probe_version_parse(3, "26.1.8", &v) && v == 0x06801008UL);
    CHECK(probe_version_parse(4, "580.95.5.0", &v));
    probe_version_text(4, v, text, sizeof text);
    SAME(text, "580.95.05");
    CHECK(!probe_version_parse(3, "abc", &v) && !probe_version_parse(3, "26.", &v) &&
          !probe_version_parse(3, "1..2", &v));
    CHECK(!probe_version_parse(3, "26", &v) && !probe_version_parse(3, "2000.1.1", &v));
    /* the system's family */
    SAME(probe_os("'Gentoo Linux' (Linux 6.18.57)"), "linux");
    SAME(probe_os("Android 15 (Linux 6.1.75)"), "android");
    SAME(probe_os("Windows 11 26H2"), "windows");
    SAME(probe_os("macOS 15.1"), "macos");
    SAME(probe_os("FreeBSD 15.0-RELEASE"), "freebsd");
    SAME(probe_os("CachyOS"), "unknown");
    SAME(probe_os(NULL), "unknown");
}

static void test_probe_lines(void) {
    size_t n;
    int cases, notes, i;
    char *cut, *why, digest[17], other[17], *t;
    Probe p, q;
    cJSON* o;
    /* the cut: the details of service, net, pad and unknown suites, and the net notes; nothing else */
    cut = probe_cut(PROBE_LOG, strlen(PROBE_LOG), &n, &cases, &notes);
    CHECK(cases == 3 && notes == 1);
    LACKS(cut, "nickname Someone");
    LACKS(cut, "192.168.1.20");
    LACKS(cut, "tok-abcdef");
    LACKS(cut, "what it holds nobody said");
    HAS(cut, "\"suite\":\"account\",\"name\":\"the user's nickname reads back\",\"tier\":\"exact\",\"result\":\"pass\","
             "\"detail\":\"\"}");
    HAS(cut, "net: left out by Tracer");
    HAS(cut, "texel 0 reads 00ff00ff, it holds ff0000ff"); /* graphics keeps its detail */
    HAS(cut, "\"reason\":\"crashed\",\"detail\":\"the program ended inside it\"");
    HAS(cut, "[   0.18] vulkan: the driver that runs: radv, Mesa 26.1.8 (driver ID 3)\n");
    free(cut);
    cut = probe_cut(LOG, strlen(LOG), &n, &cases, &notes); /* a game's log: as it was */
    CHECK(cases == 0 && notes == 0 && n == strlen(LOG) && !memcmp(cut, LOG, n));
    free(cut);
    /* what a text holds of a run */
    CHECK(probe_marks(LOG, strlen(LOG)) == 0);
    CHECK(probe_marks(PROBE_LOG, strlen(PROBE_LOG)) == 2);
    CHECK(probe_marks(PROBE_LOG, (size_t)(strstr(PROBE_LOG, "[   0.23]") - PROBE_LOG)) == 1);
    CHECK(probe_marks(EDEN_LOG, strlen(EDEN_LOG)) == 2 && probe_marks(PROBE_JSONL, strlen(PROBE_JSONL)) == 2);
    /* ScarletNX's log */
    cut = probe_cut(PROBE_LOG, strlen(PROBE_LOG), &n, &cases, &notes);
    CHECK(probe_parse(cut, n, &p, &why) == 1 && !why);
    SAME(p.emulator, "ScarletNX");
    SAME(p.emulator_version, "main 1234abc");
    SAME(p.commit, "1234abc");
    CHECK(p.built == 1793491200.0);
    SAME(p.program, "edenprobe");
    SAME(p.version, "0.9.0");
    SAME(p.describe, "v0.9.0");
    SAME(p.words, "cpu graphics net notime");
    SAME(p.os, "linux");
    SAME(p.gpu, "Some GPU 3000 (RADV X)");
    SAME(p.vulkan, "1.4.354");
    SAME(p.driver_name, "radv");
    SAME(p.driver_info, "Mesa 26.1.8");
    CHECK(p.driver_id == 3 && !p.inferred && p.driver_version == 0x06801008UL);
    SAME(p.driver_text, "26.1.8");
    CHECK(p.whole && p.passed == 3 && p.failed == 2 && p.skipped == 0 && p.crashed == 1 && p.ncases == 6);
    CHECK(!p.unread && !p.over);
    SAME(p.cases[1].suite, "astc");
    SAME(p.cases[1].result, "fail");
    SAME(p.cases[4].reason, "crashed");
    CHECK(p.cases[0].us == 12 && p.cases[1].us == -1);
    SAME(p.cases[2].detail, "");
    t = probe_counts(&p);
    SAME(t, "3 passed, 2 failed (astc 1, newsuite 1), 0 skipped, 1 crashed");
    free(t);
    t = probe_machine(&p);
    SAME(t, "radv, Mesa 26.1.8 (Linux)");
    free(t);
    /* through JSON, as a worker answers it: the same run, the same mark */
    o = probe_json(&p);
    CHECK(!probe_of_json(o, &q, &why) && !why);
    probe_digest(&p, digest);
    probe_digest(&q, other);
    SAME(digest, other);
    CHECK(q.ncases == 6 && q.driver_id == 3);
    SAME(q.driver_text, "26.1.8");
    probe_free(&q);
    /* an answer that is no run's, or keeps a detail the cut takes out */
    cJSON_ReplaceItemInObjectCaseSensitive(o, "emulator", cJSON_CreateString("Ryu"));
    CHECK(probe_of_json(o, &q, &why) == -1);
    HAS(why, "no emulator it may (Ryu)");
    free(why);
    cJSON_ReplaceItemInObjectCaseSensitive(o, "emulator", cJSON_CreateString("ScarletNX"));
    cJSON_AddStringToObject(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(o, "cases"), 2), "detail",
                            "nickname Someone"); /* probe_json writes no empty detail */
    CHECK(probe_of_json(o, &q, &why) == -1);
    HAS(why, "keeps a detail of a family that loses it (account)");
    free(why);
    cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(o, "cases"),
                         cJSON_Parse("{\"suite\":\"a b;c\",\"name\":\"x\","
                                     "\"result\":\"pass\"}"));
    cJSON_ReplaceItemInObjectCaseSensitive(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(o, "cases"), 2),
                                           "detail", cJSON_CreateString(""));
    CHECK(probe_of_json(o, &q, &why) == -1);
    HAS(why, "case 7 is not one Amberlith writes");
    free(why);
    cJSON_Delete(o);
    /* another result is another mark */
    free(p.cases[0].result);
    p.cases[0].result = rei_strdup("fail");
    probe_digest(&p, other);
    CHECK(strcmp(digest, other) != 0);
    probe_free(&p);
    free(cut);
    /* Amberlith, edenprobe's name since its 1.0.0: its starting note opens a run as the old one did */
    {
        char* amber = amberlith_of(PROBE_LOG);
        CHECK(probe_marks(amber, strlen(amber)) == 2);
        cut = probe_cut(amber, strlen(amber), &n, &cases, &notes);
        CHECK(probe_parse(cut, n, &p, &why) == 1 && !why);
        SAME(p.program, "Amberlith");
        SAME(p.version, "1.0.0");
        SAME(p.describe, "v1.0.0");
        CHECK(p.ncases == 6 && p.whole && p.driver_id == 3);
        /* through JSON: the program kept; one it may not name, or none, refused */
        o = probe_json(&p);
        SAME(jstr(o, "program"), "Amberlith");
        CHECK(!probe_of_json(o, &q, &why) && !why);
        SAME(probe_program(&q), "Amberlith");
        probe_free(&q);
        cJSON_ReplaceItemInObjectCaseSensitive(o, "program", cJSON_CreateString("Amberlith2"));
        CHECK(probe_of_json(o, &q, &why) == -1);
        HAS(why, "names no program it may (Amberlith2)");
        free(why);
        cJSON_DeleteItemFromObjectCaseSensitive(o, "program");
        CHECK(probe_of_json(o, &q, &why) == -1);
        HAS(why, "names no program it may (none)");
        free(why);
        cJSON_Delete(o);
        probe_free(&p);
        free(cut);
        /* a name that only begins like it opens nothing */
        memcpy(strstr(amber, "Amberlith 1.0.0"), "Amberlithe", 10);
        CHECK(probe_marks(amber, strlen(amber)) == 0);
        CHECK(probe_parse(amber, strlen(amber), &p, &why) == 0 && !why);
        free(amber);
    }
    /* Eden's log: its driver ID read from the driver's name, its version as NVIDIA numbers it */
    CHECK(probe_parse(EDEN_LOG, strlen(EDEN_LOG), &p, &why) == 1);
    SAME(p.emulator, "Eden");
    SAME(p.emulator_version, "Eden | HEAD-4534fde3aa-HEAD (Vulkan)");
    SAME(p.driver_name, "NVIDIA");
    SAME(p.driver_info, "580.95.5.0");
    CHECK(p.driver_id == 4 && p.inferred);
    SAME(p.driver_text, "580.95.05");
    SAME(p.gpu, "Some GeForce 9000");
    SAME(p.os, "windows");
    SAME(p.words, "graphics");
    CHECK(p.whole && p.ncases == 1 && !p.commit && p.built == 0);
    t = probe_machine(&p);
    SAME(t, "NVIDIA 580.95.5.0, driver ID inferred (Windows)");
    free(t);
    probe_free(&p);
    { /* rEden logs as Eden does, and says so in its version */
        char* reden = rei_strdup(EDEN_LOG);
        memcpy(strstr(reden, "Eden | HEAD"), "rEden| HEAD", 11);
        CHECK(probe_parse(reden, strlen(reden), &p, &why) == 1);
        SAME(p.emulator, "rEden");
        probe_free(&p);
        free(reden);
    }
    /* the report alone: the console's, no machine */
    CHECK(probe_parse(PROBE_JSONL, strlen(PROBE_JSONL), &p, &why) == 1);
    SAME(p.emulator, "console");
    CHECK(!p.driver_name && !p.gpu && !p.driver_id);
    SAME(p.os, "unknown");
    t = probe_machine(&p);
    SAME(t, "the console (a report.jsonl alone names no machine)");
    free(t);
    probe_free(&p);
    /* two copies of a run (the Share Log's summary.txt has the run's output and its log): the later, each case once;
       a run cut short before them is passed over for a whole one */
    {
        char* two = rei_format("%s%s%s", PROBE_JSONL, PROBE_LOG,
                               "[   9.00] [game] {\"type\":\"note\",\"text\":"
                               "\"edenprobe 0.8.0 (v0.8.0) starting\"}\n");
        CHECK(probe_parse(two, strlen(two), &p, &why) == 1);
        SAME(p.version, "0.9.0");
        SAME(p.emulator, "ScarletNX");
        CHECK(p.ncases == 6 && p.whole);
        probe_free(&p);
        free(two);
    }
    /* a run without its summary: what it has, counted from its lines */
    {
        char* part = rei_format("%.*s", (int)(strstr(PROBE_LOG, "[   0.23]") - PROBE_LOG), PROBE_LOG);
        CHECK(probe_parse(part, strlen(part), &p, &why) == 1);
        CHECK(!p.whole && p.passed == -1 && p.ncases == 6);
        t = probe_counts(&p);
        SAME(t, "3 passed, 2 failed (astc 1, newsuite 1), 0 skipped, 1 crashed");
        free(t);
        probe_free(&p);
        free(part);
    }
    /* a launch that went on with a run: lines with no start */
    {
        static const char resumed[] =
            "[   0.20] [game] {\"type\":\"note\",\"text\":\"journal: launch 2 resumes the run; the program ended "
            "inside index case \\\"an indexed draw\\\"\"}\n"
            "[   0.21] [game] {\"type\":\"case\",\"suite\":\"clear\",\"name\":\"clear to opaque red\",\"tier\":"
            "\"exact\",\"result\":\"pass\",\"detail\":\"\"}\n";
        CHECK(probe_parse(resumed, strlen(resumed), &p, &why) == -1);
        HAS(why, "a launch that went on with a run after a crash");
        free(why);
        CHECK(probe_parse(LOG, strlen(LOG), &p, &why) == 0 && !why);
    }
    /* lines that are not edenprobe's are counted, not read */
    {
        char* odd = rei_format("%s{\"type\":\"case\",\"suite\":\"clear\",\"name\":\"\",\"result\":\"pass\"}\n"
                               "{\"type\":\"wobble\"}\n",
                               PROBE_JSONL);
        CHECK(probe_parse(odd, strlen(odd), &p, &why) == 1);
        CHECK(p.unread == 2 && p.ncases == 1);
        probe_free(&p);
        free(odd);
    }
    /* a case's page name: the same for the same case */
    probe_case_key("astc", "a 4x4 block decodes", digest);
    probe_case_key("astc", "a 4x4 block decodes", other);
    SAME(digest, other);
    CHECK(strlen(digest) == 16);
    probe_case_key("astc", "a 4x4 block decode", other);
    CHECK(strcmp(digest, other) != 0);
    for (i = 0; i < 16; ++i) CHECK(isxdigit((unsigned char)digest[i]));
    /* .jsonl is a log's name now */
    CHECK(tr_kind("report.jsonl", "") == TR_LOG);
    t = tr_unpacked_name("report.jsonl.gz");
    SAME(t, "report.jsonl");
    free(t);
}

/* a zip of several files, each name and text, written by libarchive into out (64 KiB) */
static size_t zipped(char* out, size_t cap, const char* const* names, const char* const* texts, int n) {
    struct archive* a = archive_write_new();
    size_t used = 0;
    int i;
    archive_write_set_format_zip(a);
    archive_write_open_memory(a, out, cap, &used);
    for (i = 0; i < n; ++i) {
        struct archive_entry* e = archive_entry_new();
        archive_entry_set_pathname(e, names[i]);
        archive_entry_set_size(e, (la_int64_t)strlen(texts[i]));
        archive_entry_set_filetype(e, AE_IFREG);
        archive_entry_set_perm(e, 0644);
        archive_write_header(a, e);
        archive_write_data(a, texts[i], strlen(texts[i]));
        archive_entry_free(e);
    }
    archive_write_close(a);
    archive_write_free(a);
    return used;
}

/* the run in a Share Log zip: the entry that holds it, though other logs come first */
static void test_probe_zip(void) {
    static char zip[1 << 16];
    char* part = rei_format("%.*s", (int)(strstr(PROBE_LOG, "[   0.23]") - PROBE_LOG), PROBE_LOG);
    const char* names[] = {"summary.txt", "launcher/scarletnx-console-2026-11-07.log", "games/edenprobe/edenprobe.log",
                           "games/edenprobe/edenprobe-old.log"};
    const char* texts[] = {"== summary ==\nnothing here\n", LOG, PROBE_LOG, part};
    Buf out = {0};
    char* why;
    size_t n = zipped(zip, sizeof zip, names, texts, 4);
    CHECK(!tr_unpack("scarletnx-logs-2026-11-07.zip", zip, n, TR_LOG_MAX, &out, &why));
    CHECK(out.len == strlen(PROBE_LOG) && !memcmp(out.text, PROBE_LOG, out.len));
    /* a run begun and no whole one: that one, before the first .log */
    texts[2] = "no run here\n";
    n = zipped(zip, sizeof zip, names, texts, 4);
    CHECK(!tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
    CHECK(out.len == strlen(part) && !memcmp(out.text, part, out.len));
    /* no run at all: the first .log, .txt or .jsonl as before */
    texts[3] = "nor here\n";
    n = zipped(zip, sizeof zip, names, texts, 4);
    CHECK(!tr_unpack("logs.zip", zip, n, TR_LOG_MAX, &out, &why));
    SAME(out.text, "== summary ==\nnothing here\n");
    buf_free(&out);
    free(part);
}

/* whole runs sent as reports: kept with their cases, the details that name the player left out of the database and
   the log, answered with the counts, never twice from one person, gone with their message */
static void test_probe_reports(void) {
    TrMessage m;
    char *t, *p, *rel, *why;
    long id, eden, console;
    StReport r;
    Probe run;
    StGame* games;
    int ngames, i;
    serve("https://cdn.discordapp.com/20/edenprobe.log", PROBE_LOG, strlen(PROBE_LOG));
    serve("https://cdn.discordapp.com/20/eden_log.txt", EDEN_LOG, strlen(EDEN_LOG));
    serve("https://cdn.discordapp.com/20/report.jsonl", PROBE_JSONL, strlen(PROBE_JSONL));
    m = message(9600, 960, "<@99> my run");
    attach(&m, "edenprobe.log", "https://cdn.discordapp.com/20/edenprobe.log", (double)strlen(PROBE_LOG));
    t = answer_text(respond(&m));
    HAS(t, "edenprobe 0.9.0 on radv, Mesa 26.1.8 (Linux): 3 passed, 2 failed (astc 1, newsuite 1), 0 skipped, 1 "
           "crashed");
    HAS(t, "Report #");
    HAS(t, ": edenprobe 0.9.0 on ScarletNX");
    HAS(t, "the detail of 3 cases of the service, net, pad and libc families (or of no family edenprobe names) and 1 "
           "net note, which can name the player");
    HAS(t, "main 1234abc");
    free(t);
    tr_message_free(&m);
    id = st_by_message(tracer.store, 9600);
    CHECK(id > 0);
    CHECK(st_get(tracer.store, id, &r, NULL, NULL) == 1);
    SAME(r.key, PROBE_KEY);
    SAME(r.title, "edenprobe 0.9.0 on ScarletNX");
    SAME(r.version, "0.9.0");
    SAME(r.driver, "26.1.8");
    SAME(r.commit, "1234abc");
    st_report_free(&r);
    CHECK(st_probe_get(tracer.store, id, &run, 1) == 1);
    CHECK(run.ncases == 6 && run.driver_id == 3 && run.cut_cases == 3 && run.cut_notes == 1);
    SAME(run.words, "cpu graphics net notime");
    for (i = 0; i < run.ncases; ++i)
        if (!strcmp(run.cases[i].suite, "account") || !strcmp(run.cases[i].suite, "nifm") ||
            !strcmp(run.cases[i].suite, "newsuite"))
            SAME(run.cases[i].detail, "");
        else if (!strcmp(run.cases[i].suite, "index"))
            SAME(run.cases[i].reason, "crashed");
    probe_free(&run);
    /* the kept log says nothing of the player either */
    rel = rei_format("r/%ld/1.log", id);
    p = page(rel);
    LACKS(p, "nickname Someone");
    LACKS(p, "tok-abcdef");
    LACKS(p, "192.168");
    HAS(p, "texel 0 reads 00ff00ff");
    free(p);
    free(rel);
    /* no game's: the games and the lists leave it out */
    CHECK(!st_games(tracer.store, &games, &ngames));
    for (i = 0; i < ngames; ++i) CHECK(strcmp(games[i].key, PROBE_KEY) != 0);
    st_games_free(games, ngames);
    p = page("all.html");
    rel = rei_format("href=\"r/%ld/\"", id);
    LACKS(p, rel);
    free(p);
    p = page("api/reports.json");
    LACKS(p, "edenprobe 0.9.0 on ScarletNX");
    free(p);
    free(rel);
    /* the same run again from the same person: its link, nothing kept; from another person, a report of its own */
    m = message(9601, 960, "<@99> again");
    attach(&m, "edenprobe.log", "https://cdn.discordapp.com/20/edenprobe.log", (double)strlen(PROBE_LOG));
    t = answer_text(respond(&m));
    rel = rei_format("This run of edenprobe is report #%ld already", id);
    HAS(t, rel);
    free(rel);
    free(t);
    CHECK(!st_by_message(tracer.store, 9601));
    tr_message_free(&m);
    m = message(9602, 961, "<@99> mine too");
    attach(&m, "edenprobe.log", "https://cdn.discordapp.com/20/edenprobe.log", (double)strlen(PROBE_LOG));
    t = answer_text(respond(&m));
    HAS(t, "3 passed, 2 failed");
    free(t);
    tr_message_free(&m);
    CHECK(st_by_message(tracer.store, 9602) > id);
    /* Eden's log, and the report alone */
    m = message(9603, 962, "<@99>");
    attach(&m, "eden_log.txt", "https://cdn.discordapp.com/20/eden_log.txt", (double)strlen(EDEN_LOG));
    t = answer_text(respond(&m));
    HAS(t, "edenprobe 0.9.0 on NVIDIA 580.95.5.0, driver ID inferred (Windows): 0 passed, 1 failed (astc 1)");
    HAS(t, "Eden logs no driver ID: it is read from the driver's name.");
    free(t);
    tr_message_free(&m);
    eden = st_by_message(tracer.store, 9603);
    CHECK(st_get(tracer.store, eden, &r, NULL, NULL) == 1);
    SAME(r.build, "Eden | HEAD-4534fde3aa-HEAD (Vulkan)");
    SAME(r.gpu, "Some GeForce 9000");
    SAME(r.driver, "580.95.05");
    CHECK(!r.outcome && !r.commit);
    st_report_free(&r);
    m = message(9604, 963, "<@99> from my console");
    attach(&m, "report.jsonl", "https://cdn.discordapp.com/20/report.jsonl", (double)strlen(PROBE_JSONL));
    t = answer_text(respond(&m));
    HAS(t, "edenprobe 0.9.0 on the console (a report.jsonl alone names no machine): 1 passed, 0 failed, 0 skipped");
    HAS(t, "kept as the console's reference");
    free(t);
    tr_message_free(&m);
    console = st_by_message(tracer.store, 9604);
    CHECK(console > 0);
    /* gone with its message: its run and cases with it */
    CHECK(tr_forget(&tracer, 9604));
    CHECK(st_probe_get(tracer.store, console, &run, 1) == 0);
    {
        StProbeResult* results;
        int nresults, left = 0;
        CHECK(!st_probe_results(tracer.store, &results, &nresults));
        for (i = 0; i < nresults; ++i) left += results[i].report == console;
        CHECK(left == 0 && nresults == 6 + 6 + 1);
        free(results);
    }
    /* a launch that went on after a crash: kept as the game's log, said not to be a run */
    {
        static char resumed[sizeof LOG + 512];
        snprintf(resumed, sizeof resumed, "%s%s", LOG,
                 "[   2.30] [game] {\"type\":\"note\",\"text\":\"journal: launch 2 resumes the run\"}\n"
                 "[   2.31] [game] {\"type\":\"case\",\"suite\":\"clear\",\"name\":\"clear to opaque red\",\"tier\":"
                 "\"exact\",\"result\":\"pass\",\"detail\":\"\"}\n");
        serve("https://cdn.discordapp.com/20/resumed.log", resumed, strlen(resumed));
        m = message(9605, 964, "<@99>");
        attach(&m, "resumed.log", "https://cdn.discordapp.com/20/resumed.log", 10);
        t = answer_text(respond(&m));
        HAS(t, "Report #");
        HAS(t, "Not a run of Amberlith");
        HAS(t, "resumed.log: its Amberlith lines are a launch that went on with a run after a crash");
        free(t);
        tr_message_free(&m);
        CHECK(st_get(tracer.store, st_by_message(tracer.store, 9605), &r, NULL, NULL) == 1);
        SAME(r.key, "0100AAAABBBB0000");
        st_report_free(&r);
    }
    /* a run of Amberlith: its name in the reply, the title, the run kept and the report's page; one kept before the
       database knew the program's name (version 8) is edenprobe's */
    {
        char* amber = amberlith_of(PROBE_LOG);
        long amber_id;
        sqlite3* db;
        char* path = rei_format("%s/tracer.db", site);
        serve("https://cdn.discordapp.com/20/amberlith.log", amber, strlen(amber));
        m = message(9607, 966, "<@99> the new one");
        attach(&m, "amberlith.log", "https://cdn.discordapp.com/20/amberlith.log", (double)strlen(amber));
        t = answer_text(respond(&m));
        HAS(t, "Amberlith 1.0.0 on radv, Mesa 26.1.8 (Linux): 3 passed, 2 failed (astc 1, newsuite 1), 0 skipped, 1 "
               "crashed");
        HAS(t, ": Amberlith 1.0.0 on ScarletNX");
        HAS(t, "(or of no family Amberlith names)");
        LACKS(t, "edenprobe");
        free(t);
        tr_message_free(&m);
        amber_id = st_by_message(tracer.store, 9607);
        CHECK(st_get(tracer.store, amber_id, &r, NULL, NULL) == 1);
        SAME(r.key, PROBE_KEY);
        SAME(r.title, "Amberlith 1.0.0 on ScarletNX");
        st_report_free(&r);
        CHECK(st_probe_get(tracer.store, amber_id, &run, 0) == 1);
        SAME(probe_program(&run), "Amberlith");
        probe_free(&run);
        rel = rei_format("r/%ld/index.html", amber_id);
        p = page(rel);
        HAS(p, "<h2>Amberlith <small>");
        HAS(p, "<dt>Amberlith</dt><dd>1.0.0 (v1.0.0)</dd>");
        free(p);
        free(rel);
        CHECK(sqlite3_open(path, &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db,
                           "UPDATE probe_runs SET program = NULL WHERE report IN (SELECT id FROM reports WHERE"
                           " message = 9607)",
                           NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
        CHECK(st_probe_get(tracer.store, amber_id, &run, 0) == 1);
        SAME(probe_program(&run), "edenprobe");
        probe_free(&run);
        CHECK(tr_forget(&tracer, 9607)); /* the runs the pages below count are the ones above */
        free(path);
        free(amber);
    }
    /* through a worker: the run in its answer, checked, the same as one read here */
    serve_file("https://cdn.discordapp.com/21/edenprobe.log", PROBE_LOG, strlen(PROBE_LOG));
    tracer.take = test_worker_take;
    worker_argv[1] = "--report";
    m = message(9606, 965, "<@99> through the worker");
    attach(&m, "edenprobe.log", "https://cdn.discordapp.com/21/edenprobe.log", 10);
    t = answer_text(respond(&m));
    HAS(t, "edenprobe 0.9.0 on radv, Mesa 26.1.8 (Linux): 3 passed, 2 failed");
    HAS(t, "the detail of 3 cases of the service, net, pad and libc families");
    free(t);
    tr_message_free(&m);
    tracer.take = NULL;
    CHECK(st_probe_get(tracer.store, st_by_message(tracer.store, 9606), &run, 1) == 1);
    CHECK(run.ncases == 6 && run.cut_cases == 3);
    probe_free(&run);
    CHECK(waiting_files() == 0);
    (void)why;
}

/* a run of edenprobe on a machine: the driver's line (name, info, ID), the raw driverVersion, the system, the build's
   commit and day, and the astc case's result */
static char* machine_log(const char* driver, int id, const char* raw, const char* system, const char* commit,
                         const char* day, const char* result) {
    int pass = !strcmp(result, "pass");
    return rei_format(
        "[   0.00] ScarletNX - edenprobe\n"
        "[   0.00] build: ScarletNX main %s, committed %s (clang 23.1.3, x86_64)\n"
        "[   0.00] system: %s, Some CPU, 8 threads, 16 GB RAM\n"
        "[   0.18] vulkan: the driver that runs: %s (driver ID %d)\n"
        "[   0.18] vulkan: Some GPU, Vulkan 1.4.354, driver %s, graphics queue family 0\n"
        "[   0.20] [game] {\"type\":\"note\",\"text\":\"edenprobe 0.9.0 (v0.9.0) starting\"}\n"
        "[   0.20] [game] {\"type\":\"note\",\"text\":\"mode: quick, from the mode file; pictures of "
        "failures only; families graphics\"}\n"
        "[   0.21] [game] {\"type\":\"case\",\"suite\":\"astc\",\"name\":\"a 4x4 block decodes\",\"tier\":"
        "\"exact\",\"result\":\"%s\",\"detail\":\"%s\"}\n"
        "[   0.23] [game] {\"type\":\"summary\",\"passed\":%d,\"failed\":%d,\"skipped\":0,\"crashed\":0}\n",
        commit, day, system, driver, id, raw, result, pass ? "" : "texel 0 reads 0000ffff", pass, !pass);
}

/* the Probe pages and their JSON over the runs test_probe_reports left, then a ban candidate made of whole reports,
   drawn, given to the MCP server, and gone with its reports */
static void test_probe_site(void) {
    static const struct {
        const char *driver, *raw, *system, *commit, *day, *result;
        int id;
        u64 poster;
    } machines[] = {
        {"radv, Mesa 26.1.0", "06801000", "'Some Linux' (Linux 6.1)", "aaaa111", "2026-11-01", "fail", 3, 980},
        {"radv, Mesa 26.1.8", "06801008", "'Some Linux' (Linux 6.1)", "aaaa111", "2026-11-01", "fail", 3, 981},
        {"radv, Mesa 26.1.8", "06801008", "'Some Linux' (Linux 6.1)", "bbbb222", "2026-11-02", "fail", 3, 980},
        {"radv, Mesa 26.2.0", "06802000", "'Some Linux' (Linux 6.1)", "bbbb222", "2026-11-02", "pass", 3, 982},
        {"NVIDIA, 621.14", "9b404000", "Windows 11 26H2", "aaaa111", "2026-11-01", "pass", 4, 983},
        {"NVIDIA, 621.14", "9b404000", "Windows 11 26H2", "bbbb222", "2026-11-02", "pass", 4, 984},
        {"Intel open-source Mesa driver, Mesa 25.3.5", "06403005", "'Some Linux' (Linux 6.1)", "bbbb222", "2026-11-03",
         "pass", 6, 985},
    };
    static char logs[7][1200];
    char *p, *t, *rel, key[17], url[80];
    long ids[7];
    Mcp mcp;
    size_t i;
    probe_case_key("astc", "a 4x4 block decodes", key);
    mcp.root = site;
    mcp.url = "https://reports.example";
    /* the runs so far: the matrix, a case, a driver, the report's own page and JSON */
    p = page("probe/index.html");
    HAS(p, "<h1>Runs of Amberlith</h1>");
    HAS(p, "<th>ScarletNX<br>radv 26.1.8<br>Linux</th>");
    HAS(p, "<th>Eden<br>nvidia 580.95.05*<br>Windows</th>");
    rel = rei_format("<a href=\"c/%s.html\">a 4x4 block decodes</a></td><td><span class=\"badge bad\">", key);
    HAS(p, rel);
    free(rel);
    LACKS(p, "data-family=\"service\""); /* the account case is in no failing row: it passed */
    free(p);
    rel = rei_format("probe/c/%s.html", key);
    p = page(rel);
    HAS(p, "<h1>a 4x4 block decodes</h1>");
    HAS(p, "<h2>By machine</h2>");
    HAS(p, "texel 0 reads 00ff00ff, it holds ff0000ff");
    free(p);
    free(rel);
    p = page("probe/d/radv.html");
    HAS(p, "<h1>RADV</h1>");
    HAS(p, "radv · VkDriverId 3");
    free(p);
    p = page("probe/candidates.html");
    HAS(p, "<h2>Ban candidates <small>0</small></h2>");
    free(p);
    {
        long id = st_by_message(tracer.store, 9600);
        rel = rei_format("r/%ld/index.html", id);
        p = page(rel);
        HAS(p, "<h2>edenprobe <small>3 passed, 2 failed (astc 1, newsuite 1), 0 skipped, 1 crashed</small></h2>");
        HAS(p, "<a href=\"../../probe/index.html\">Probe</a> / edenprobe 0.9.0 on ScarletNX</p>");
        HAS(p, "<h3>Failed: 2</h3>");
        HAS(p, "crashed: the program ended inside it");
        LACKS(p, "nickname Someone");
        free(p);
        free(rel);
        rel = rei_format("api/r/%ld.json", id);
        p = page(rel);
        HAS(p, "\"probe\":{");
        HAS(p, "\"not_passed\":[");
        LACKS(p, "Someone"); /* the JSON names no player either */
        free(p);
        free(rel);
    }
    /* a ban candidate from whole reports: radv fails it from 26.1.0 for two people and passes on 26.2.0, and NVIDIA
       and ANV pass it */
    for (i = 0; i < sizeof machines / sizeof *machines; ++i) {
        char *log = machine_log(machines[i].driver, machines[i].id, machines[i].raw, machines[i].system,
                                machines[i].commit, machines[i].day, machines[i].result),
             name[32];
        TrMessage m;
        snprintf(logs[i], sizeof logs[i], "%s", log);
        free(log);
        snprintf(url, sizeof url, "https://cdn.discordapp.com/30/%zu.log", i);
        serve(rei_strdup(url), logs[i], strlen(logs[i]));
        m = message(9800 + (u64)i, machines[i].poster, "<@99>");
        snprintf(name, sizeof name, "run%zu.log", i);
        attach(&m, name, url, 10);
        t = answer_text(respond(&m));
        HAS(t, "edenprobe 0.9.0 on");
        free(t);
        tr_message_free(&m);
        ids[i] = st_by_message(tracer.store, 9800 + (u64)i);
        CHECK(ids[i] > 0);
    }
    p = page("probe/candidates.html");
    HAS(p, "<h2>Ban candidates <small>1</small></h2>");
    rel =
        rei_format("&lt;key&gt; | off | radv | &gt;= 26.1.0 &lt; 26.2.0 | linux | * | fails edenprobe&#39;s astc case "
                   "&quot;a 4x4 block decodes&quot; | Tracer #%ld, #%ld, #%ld; edenprobe 0.9.0 &quot;a 4x4 block "
                   "decodes&quot; | edenprobe:astc: a 4x4 block decodes | ",
                   ids[0], ids[1], ids[2]);
    HAS(p, rel);
    free(rel);
    HAS(p, "3 reports from 2 people");
    HAS(p, "3 reports of 2 other drivers");
    free(p);
    p = page("probe/d/radv.html");
    HAS(p, "<h2>Ban candidates</h2>");
    free(p);
    p = page("api/probe/candidates.json");
    HAS(p, "\"versions\":\">= 26.1.0 < 26.2.0\"");
    free(p);
    /* the MCP server's tools over it */
    t = call(&mcp, "ban_candidates", "{\"driver\":\"radv\"}");
    HAS(t, ">= 26.1.0 < 26.2.0");
    HAS(t, "probe/candidates.html");
    free(t);
    t = call(&mcp, "ban_candidates", "{\"driver\":\"nvidia\",\"kind\":\"candidates\"}");
    LACKS(t, "26.1.0");
    LACKS(t, "regressions");
    free(t);
    t = call(&mcp, "ban_candidates", "{\"kind\":\"bans\"}");
    HAS(t, "kind=bans is none of candidates, general, regressions");
    HAS(t, "\"isError\":true");
    free(t);
    t = call(&mcp, "probe_matrix", "{\"driver\":\"radv\",\"query\":\"4x4\"}");
    HAS(t, "\\\"name\\\":\\\"a 4x4 block decodes\\\"");
    HAS(t, "\\\"driver\\\":\\\"radv\\\"");
    LACKS(t, "\\\"driver\\\":\\\"nvidia\\\"");
    free(t);
    t = call(&mcp, "probe_matrix", "{\"suite\":\"clear\"}"); /* it passes everywhere: none failing */
    HAS(t, "\\\"matched\\\":0");
    free(t);
    t = call(&mcp, "probe_matrix", "{\"suite\":\"clear\",\"failing\":false}");
    HAS(t, "\\\"matched\\\":1");
    free(t);
    t = call(&mcp, "probe_case", "{\"query\":\"4x4 block\"}");
    HAS(t, "\\\"family\\\":\\\"graphics\\\"");
    HAS(t, "texel 0 reads 0000ffff");
    free(t);
    rel = rei_format("{\"case\":\"%s\"}", key);
    t = call(&mcp, "probe_case", rel);
    HAS(t, "\\\"name\\\":\\\"a 4x4 block decodes\\\"");
    free(t);
    free(rel);
    t = call(&mcp, "probe_case", "{\"case\":\"../../etc/passwd\"}");
    HAS(t, "is not a case's key");
    free(t);
    t = call(&mcp, "probe_case", "{\"query\":\"a\"}"); /* several: the list */
    HAS(t, "\\\"matched\\\":");
    free(t);
    t = call(&mcp, "probe_case", "{\"query\":\"nonesuch\"}");
    HAS(t, "no case's suite or name holds nonesuch");
    free(t);
    /* gone with their reports: the candidate, and a case no run names any more loses its page */
    for (i = 0; i < sizeof machines / sizeof *machines; ++i) CHECK(tr_forget(&tracer, 9800 + (u64)i));
    p = page("probe/candidates.html");
    HAS(p, "<h2>Ban candidates <small>0</small></h2>");
    free(p);
    {
        long left[] = {st_by_message(tracer.store, 9600), st_by_message(tracer.store, 9602),
                       st_by_message(tracer.store, 9603), st_by_message(tracer.store, 9606)};
        char* path;
        for (i = 0; i < sizeof left / sizeof *left; ++i) CHECK(st_remove(tracer.store, left[i]) == 0);
        CHECK(!site_probe(tracer.store, site));
        rel = rei_format("probe/c/%s.html", key);
        path = at(rel);
        CHECK(!exists(path)); /* no run names the case now */
        free(path);
        free(rel);
    }
}

/* a report kept before Tracer knew runs of edenprobe: the next start makes it the run's, its log cut */
static void test_probe_rescan(void) {
    StReport r;
    StFile f;
    Probe run;
    char *rel, *p;
    StReport* all;
    int n;
    memset(&r, 0, sizeof r);
    memset(&f, 0, sizeof f);
    r.when = now_is;
    r.message = 9700;
    r.poster = 970;
    r.key = "0100000000001000";
    r.title = "edenprobe";
    r.named = 1;
    f.n = 1;
    strcpy(f.kind, "log");
    f.name = "edenprobe.log";
    f.path = "1.log";
    f.bytes = (double)strlen(PROBE_LOG);
    CHECK(!st_add(tracer.store, &r, &f, 1));
    rel = rei_format("r/%ld/1.log", r.id);
    CHECK(!site_write(site, rel, PROBE_LOG, strlen(PROBE_LOG)));
    CHECK(!st_reports(tracer.store, NULL, &all, &n));
    st_reports_free(all, n);
    CHECK(tr_rescan(&tracer, "probe rescan") == n);
    CHECK(st_probe_get(tracer.store, r.id, &run, 1) == 1);
    CHECK(run.ncases == 6);
    SAME(run.emulator, "ScarletNX");
    probe_free(&run);
    {
        StReport now;
        CHECK(st_get(tracer.store, r.id, &now, NULL, NULL) == 1);
        SAME(now.key, PROBE_KEY);
        SAME(now.title, "edenprobe 0.9.0 on ScarletNX");
        SAME(now.driver, "26.1.8");
        st_report_free(&now);
    }
    p = page(rel);
    LACKS(p, "nickname Someone");
    HAS(p, "texel 0 reads 00ff00ff");
    free(p);
    free(rel);
}

/* ---- the rules over the runs ---- */

#define DAY        86400.0
#define D0         1793491200.0 /* 2026-11-01 */
#define V(a, b, c) (((unsigned long)(a) << 22) | ((unsigned long)(b) << 12) | (unsigned long)(c))
/* a run as the rules read it: its report, who sent it, the emulator, the driver, its version, the system's family, the
   build's commit and day (0 for none), edenprobe's words */
static StProbeRun rule_run(long report, u64 poster, const char* emulator, int driver, unsigned long version,
                           const char* os, const char* commit, double built, const char* words) {
    StProbeRun r;
    memset(&r, 0, sizeof r);
    r.report = report;
    r.poster = poster;
    r.when = built ? built + 3600 : D0;
    r.p.emulator = (char*)emulator;
    r.p.version = (char*)"0.9.0";
    r.p.words = (char*)words;
    r.p.os = (char*)os;
    r.p.driver_id = driver;
    r.p.inferred = strcmp(emulator, "ScarletNX") != 0;
    r.p.driver_version = version;
    r.p.commit = (char*)commit;
    r.p.built = built;
    return r;
}
/* the rules over runs, each one's result of case 1 given in results (ST_*), in the runs' order */
static Rules rules_of(const StProbeRun* runs, int n, const int* results) {
    StProbeResult r[64];
    Rules out;
    int i;
    for (i = 0; i < n; ++i) {
        r[i].report = runs[i].report;
        r[i].name = 1;
        r[i].result = results[i];
    }
    for (i = 1; i < n; ++i) /* st_probe_results' order: by case, then report */
        CHECK(r[i - 1].report < r[i].report);
    CHECK(!rules_make(runs, n, r, n, &out));
    return out;
}

static void test_rules(void) {
    /* radv fails the case from 26.1.0 to 26.1.8 for two people, and passes on 26.2.0; two other drivers pass it */
    StProbeRun base[] = {
        rule_run(1, 101, "ScarletNX", 3, V(26, 1, 0), "linux", "1111111", D0, "graphics"),
        rule_run(2, 102, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0 + DAY, "graphics"),
        rule_run(3, 101, "ScarletNX", 3, V(26, 1, 8), "linux", "2222222", D0 + 2 * DAY, "graphics"),
        rule_run(4, 103, "ScarletNX", 3, V(26, 2, 0), "linux", "2222222", D0 + 3 * DAY, "graphics"),
        rule_run(5, 104, "ScarletNX", 4, 0x9b404000UL, "windows", "1111111", D0, "graphics"),
        rule_run(6, 105, "ScarletNX", 4, 0x9b404000UL, "windows", "1111111", D0 + DAY, "graphics"),
        rule_run(7, 106, "ScarletNX", 6, V(25, 3, 5), "linux", "2222222", D0 + 2 * DAY, "graphics"),
        rule_run(8, 107, "Eden", 3, V(26, 1, 8), "unknown", NULL, 0, "graphics"),
        rule_run(9, 108, "console", 0, 0, "unknown", NULL, 0, "graphics"),
    };
    int results[] = {ST_FAIL, ST_FAIL, ST_FAIL, ST_PASS, ST_PASS, ST_PASS, ST_PASS, ST_FAIL, ST_PASS};
    StProbeRun runs[16];
    int res[16];
    Rules r = rules_of(base, 9, results);
    char* line;
    CHECK(r.ncandidates == 1 && r.ngeneral == 0);
    if (r.ncandidates == 1) {
        RuleCandidate* c = &r.candidates[0];
        CHECK(c->name == 1 && c->driver_id == 3 && !c->mixed && c->low == V(26, 1, 0) && c->high == V(26, 2, 0));
        SAME(c->os, "linux");
        SAME(c->versions, ">= 26.1.0 < 26.2.0");
        SAME(c->broken, "26.1.8");
        CHECK(c->nfailing == 3 && c->failing[0] == 1 && c->failing[2] == 3 && c->people == 2);
        CHECK(c->npassing == 3 && c->pass_drivers == 2 && c->passing[0] == 5);
        CHECK(c->eden_fail == 1 && c->eden_pass == 0);
        CHECK(!c->extensions);
        line = rules_draft(c, "astc", "a 4x4 block | decodes");
        SAME(line, "<key> | off | radv | >= 26.1.0 < 26.2.0 | linux | * | fails edenprobe's astc case \"a 4x4 block / "
                   "decodes\" | Tracer #1, #2, #3; edenprobe 0.9.0 \"a 4x4 block / decodes\" | edenprobe:astc: a 4x4 "
                   "block / decodes | 2026-11-03 broken on 26.1.8 | -");
        free(line);
    }
    rules_free(&r);
    /* one person's failures are not enough */
    memcpy(runs, base, sizeof base);
    memcpy(res, results, sizeof results);
    runs[1].poster = 101;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    /* nor two reports */
    memcpy(runs, base, sizeof base);
    res[2] = ST_SKIP;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    memcpy(res, results, sizeof results);
    /* the passes of one other driver only: the failure may be ScarletNX's */
    runs[6].p.driver_id = 4;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    /* two passing reports only */
    memcpy(runs, base, sizeof base);
    res[5] = ST_SKIP;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    memcpy(res, results, sizeof results);
    /* a passing build seven days from a failing one counts, eight days does not; before it as after it */
    runs[5].p.built = D0 + 9 * DAY;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 1);
    rules_free(&r);
    runs[5].p.built = D0 + 10 * DAY;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    runs[5].p.built = D0 - 7 * DAY;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 1);
    rules_free(&r);
    runs[5].p.built = D0 - 8 * DAY;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    runs[5].p.built = 0; /* no build day: the day it came */
    runs[5].when = D0 - 8 * DAY;
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    /* the version above that fails too is a mixed end; with none above, no end */
    memcpy(runs, base, sizeof base);
    runs[9] = rule_run(10, 109, "ScarletNX", 3, V(26, 2, 0), "linux", "2222222", D0 + 3 * DAY, "graphics");
    res[9] = ST_FAIL;
    r = rules_of(runs, 10, res);
    CHECK(r.ncandidates == 1 && r.candidates[0].mixed && r.candidates[0].high == V(26, 2, 0));
    rules_free(&r);
    res[3] = ST_SKIP; /* 26.2.0 passes nowhere now */
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 1 && r.candidates[0].high == 0);
    if (r.ncandidates == 1) SAME(r.candidates[0].versions, ">= 26.1.0");
    rules_free(&r);
    memcpy(res, results, sizeof results);
    /* a version that passes splits the range: the part below has too few failures, the part above enough */
    {
        StProbeRun split[] = {
            rule_run(1, 101, "ScarletNX", 3, V(26, 1, 0), "linux", "1111111", D0, "graphics"),
            rule_run(2, 102, "ScarletNX", 3, V(26, 1, 0), "linux", "1111111", D0, "graphics"),
            rule_run(3, 103, "ScarletNX", 3, V(26, 1, 4), "linux", "1111111", D0, "graphics"),
            rule_run(4, 101, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
            rule_run(5, 102, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
            rule_run(6, 104, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
            rule_run(7, 105, "ScarletNX", 4, 0x9b404000UL, "windows", "1111111", D0, "graphics"),
            rule_run(8, 106, "ScarletNX", 4, 0x9b404000UL, "windows", "1111111", D0, "graphics"),
            rule_run(9, 107, "ScarletNX", 6, V(25, 3, 5), "linux", "1111111", D0, "graphics"),
        };
        int split_res[] = {ST_FAIL, ST_FAIL, ST_PASS, ST_FAIL, ST_FAIL, ST_FAIL, ST_PASS, ST_PASS, ST_PASS};
        r = rules_of(split, 9, split_res);
        CHECK(r.ncandidates == 1);
        if (r.ncandidates == 1) {
            SAME(r.candidates[0].versions, ">= 26.1.8");
            CHECK(r.candidates[0].nfailing == 3 && r.candidates[0].people == 3);
        }
        rules_free(&r);
        /* the same driver on another system is another range: its runs do not join */
        split[3].p.os = (char*)"android";
        r = rules_of(split, 9, split_res);
        CHECK(r.ncandidates == 0);
        rules_free(&r);
    }
    /* Eden's failures show beside a candidate and count for none; another mode is another comparison */
    memcpy(runs, base, sizeof base);
    runs[2].p.emulator = (char*)"Eden";
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    memcpy(runs, base, sizeof base);
    runs[2].p.words = (char*)"graphics notime";
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 0);
    rules_free(&r);
    /* the extensions on in every failing run */
    memcpy(runs, base, sizeof base);
    runs[0].p.extensions = (char*)"VK_EXT_a, VK_EXT_b, VK_EXT_c";
    runs[1].p.extensions = (char*)"VK_EXT_c,VK_EXT_a";
    runs[2].p.extensions = (char*)" VK_EXT_a , VK_EXT_c, VK_EXT_d";
    r = rules_of(runs, 9, res);
    CHECK(r.ncandidates == 1);
    if (r.ncandidates == 1) SAME(r.candidates[0].extensions, "VK_EXT_a, VK_EXT_c");
    rules_free(&r);
    /* ScarletNX's own: failing on three drivers, which no candidate is then; on every driver seen, two of them */
    memcpy(runs, base, sizeof base);
    res[3] = res[4] = res[5] = res[6] = ST_FAIL;
    r = rules_of(runs, 9, res);
    CHECK(r.ngeneral == 1 && r.ncandidates == 0);
    if (r.ngeneral == 1) {
        CHECK(r.general[0].ndrivers == 3 && r.general[0].seen == 3 && r.general[0].nreports == 7);
        CHECK(r.general[0].eden_runs == 1 && r.general[0].eden_pass == 0);
    }
    rules_free(&r);
    res[3] = ST_PASS; /* radv passes on 26.2.0: a driver with a pass is not one that fails */
    r = rules_of(runs, 9, res);
    CHECK(r.ngeneral == 0);
    rules_free(&r);
    res[3] = ST_FAIL;
    res[6] = ST_PASS; /* anv passes: two of three drivers fail, radv and nvidia */
    r = rules_of(runs, 9, res);
    CHECK(r.ngeneral == 0);
    rules_free(&r);
    res[6] = ST_SKIP; /* anv says nothing: both drivers seen fail */
    r = rules_of(runs, 9, res);
    CHECK(r.ngeneral == 1);
    rules_free(&r);
    {
        int one[] = {ST_FAIL, ST_FAIL, ST_FAIL, ST_FAIL, ST_SKIP, ST_SKIP, ST_SKIP, ST_FAIL, ST_PASS};
        r = rules_of(runs, 9, one); /* one driver seen: no rule says whose */
        CHECK(r.ngeneral == 0 && r.ncandidates == 0);
        rules_free(&r);
        runs[7].p.driver_id = 24; /* Eden failing on another driver is no driver ScarletNX was seen on */
        r = rules_of(runs, 9, one);
        CHECK(r.ngeneral == 0);
        rules_free(&r);
        runs[7].p.driver_id = 3;
    }
    memcpy(res, results, sizeof results);
    /* three drivers of five fail it: ScarletNX's, though two others pass it often enough to clear radv */
    {
        StProbeRun five[] = {
            rule_run(1, 101, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
            rule_run(2, 102, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
            rule_run(3, 103, "ScarletNX", 3, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
            rule_run(4, 104, "ScarletNX", 4, 0x9b404000UL, "windows", "1111111", D0, "graphics"),
            rule_run(5, 105, "ScarletNX", 6, V(25, 3, 5), "linux", "1111111", D0, "graphics"),
            rule_run(6, 106, "ScarletNX", 18, V(26, 1, 8), "android", "1111111", D0, "graphics"),
            rule_run(7, 107, "ScarletNX", 18, V(26, 1, 8), "android", "1111111", D0, "graphics"),
            rule_run(8, 108, "ScarletNX", 24, V(26, 1, 8), "linux", "1111111", D0, "graphics"),
        };
        int five_res[] = {ST_FAIL, ST_FAIL, ST_FAIL, ST_FAIL, ST_FAIL, ST_PASS, ST_PASS, ST_PASS};
        r = rules_of(five, 8, five_res);
        CHECK(r.ngeneral == 1 && r.ncandidates == 0);
        if (r.ngeneral == 1) CHECK(r.general[0].ndrivers == 3 && r.general[0].seen == 5);
        rules_free(&r);
        five_res[4] = ST_PASS; /* two drivers fail of five: radv is the candidate, and the failure no one's own */
        r = rules_of(five, 8, five_res);
        CHECK(r.ngeneral == 0 && r.ncandidates == 1);
        rules_free(&r);
    }
    /* a regression: passed on a build, failed on each after it, on one driver and version */
    {
        StProbeRun builds[] = {
            rule_run(1, 101, "ScarletNX", 3, V(26, 1, 8), "linux", "aaaaaaa", D0, "graphics"),
            rule_run(2, 102, "ScarletNX", 3, V(26, 1, 8), "linux", "aaaaaaa", D0, "graphics"),
            rule_run(3, 101, "ScarletNX", 3, V(26, 1, 8), "linux", "bbbbbbb", D0 + DAY, "graphics"),
            rule_run(4, 103, "ScarletNX", 3, V(26, 1, 8), "linux", "ccccccc", D0 + 2 * DAY, "graphics"),
            rule_run(5, 104, "ScarletNX", 3, V(26, 1, 8), "linux", "ccccccc", D0 + 2 * DAY, "graphics"),
            rule_run(6, 105, "ScarletNX", 3, V(26, 2, 0), "linux", "ccccccc", D0 + 2 * DAY, "graphics"),
            rule_run(7, 106, "ScarletNX", 3, V(26, 1, 8), "linux", "ddddddd-dirty", D0 + 3 * DAY, "graphics"),
        };
        int regress[] = {ST_PASS, ST_PASS, ST_FAIL, ST_FAIL, ST_FAIL, ST_PASS, ST_PASS};
        r = rules_of(builds, 7, regress);
        CHECK(r.nregressions == 1);
        if (r.nregressions == 1) {
            RuleRegression* g = &r.regressions[0];
            SAME(g->passed_commit, "aaaaaaa");
            SAME(g->failed_commit, "bbbbbbb");
            CHECK(g->passed_report == 1 && g->failed_report == 3 && g->builds == 2 && g->driver_id == 3);
            CHECK(g->driver_version == V(26, 1, 8) && g->failed_built == D0 + DAY);
        }
        rules_free(&r);
        regress[4] = ST_PASS; /* the newest build passes in one run: not a build that fails */
        r = rules_of(builds, 7, regress);
        CHECK(r.nregressions == 0);
        rules_free(&r);
        regress[4] = ST_FAIL;
        regress[1] = ST_FAIL; /* the build before passes in one run only: no build that passed */
        r = rules_of(builds, 7, regress);
        CHECK(r.nregressions == 0);
        rules_free(&r);
        regress[1] = ST_PASS;
        builds[6].p.commit = (char*)"ddddddd"; /* a published build after them that passes: fixed */
        r = rules_of(builds, 7, regress);
        CHECK(r.nregressions == 0);
        rules_free(&r);
    }
}

/* the reports of agents (store.h's agents): a run of a build, main's or a pull request's head, that its words name
   first; a bot's message only when it is an agent's */
static char* agent_page(long id, const char* form) {
    char *rel = rei_format(form, id), *text = page(rel);
    free(rel);
    return text;
}
static void test_agents(void) {
    static const char unbuilt[] = "[   0.00] ScarletNX - Some Game\n[   0.30] game: 0100aaaabbbb0000, version 1.2.3\n";
    static const char dirty[] = "[   0.00] ScarletNX - Some Game\n"
                                "[   0.00] build: ScarletNX dravee/x 1234abc-dirty (clang 23.1.3, Linux x86_64)\n"
                                "[   0.30] game: 0100aaaabbbb0000, version 1.2.3\n";
    TrMessage m;
    cJSON* e;
    char *t, *said, *p, *want;
    long report, made, run;
    StReport r;
    StAgent* agents;
    int n, i;
    serve("https://cdn.discordapp.com/40/game.log", LOG, strlen(LOG));
    serve("https://cdn.discordapp.com/40/unbuilt.log", unbuilt, strlen(unbuilt));
    serve("https://cdn.discordapp.com/40/dirty.log", dirty, strlen(dirty));
    serve("https://cdn.discordapp.com/40/probe.log", PROBE_LOG, strlen(PROBE_LOG));
    serve("https://cdn.discordapp.com/40/report.jsonl", PROBE_JSONL, strlen(PROBE_JSONL));
    serve("https://cdn.discordapp.com/40/notes.txt", "just some notes\n", 16);
    now_is += 3601; /* a new hour for the limits */

    /* the list: each agent once, with who added it and when; removed once */
    CHECK(st_agent(tracer.store, 501) == 0);
    CHECK(st_agent_add(tracer.store, 501, now_is, 464) == 1);
    CHECK(st_agent_add(tracer.store, 501, now_is + 5, 465) == 0); /* one already: kept as it was */
    CHECK(st_agent_add(tracer.store, 502, now_is + 1, 464) == 1);
    CHECK(st_agents(tracer.store, &agents, &n) == 0 && n == 2);
    CHECK(n == 2 && agents[0].user == 501 && agents[0].by == 464 && agents[0].added == now_is && agents[1].user == 502);
    free(agents);
    CHECK(st_agent(tracer.store, 501) == 1);
    CHECK(st_agent_remove(tracer.store, 502) == 1 && st_agent_remove(tracer.store, 502) == 0);
    CHECK(st_agent(tracer.store, 502) == 0);

    /* a bot that is no agent, with a mention: nothing answered, downloaded or counted; the log says whose */
    downloads = 0;
    m = message(4001, 503, "<@99> main");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    log_catch();
    e = respond(&m);
    said = log_caught();
    CHECK(!e && downloads == 0 && asks_of(503) == 0 && !st_by_message(tracer.store, 4001));
    SAME(said, "tracer: message 4001 in channel 22: a bot's (user 503), which is no agent, so nothing is answered or "
               "kept\n");
    free(said);
    tr_message_free(&m);

    /* an agent's bot, with a mention: a run of main at its log's commit, the words after the build its note */
    m = message(4002, 501, "<@99> main, 3 rounds on devola");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    t = answer_text(respond(&m));
    made = st_by_message(tracer.store, 4002);
    CHECK(made > 0);
    HAS(t, "\"name\":\"An agent's run of\",\"value\":\"main at 1234abc\"");
    HAS(t, ": Some Game\"");
    free(t);
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 1 && r.agent == 1 && r.pr == 0 && r.poster == 501);
    SAME(r.note, "3 rounds on devola");
    SAME(r.commit, "1234abc");
    st_report_free(&r);
    p = agent_page(made, "r/%ld/index.html");
    HAS(p, "<dt>An agent's run of</dt><dd>main at <a href=\"https://github.com/scarletnx/ScarletNX/commit/1234abc\">"
           "1234abc</a></dd>");
    free(p);
    p = agent_page(made, "api/r/%ld.json");
    HAS(p, "\"agent\":{\"build\":\"main\"}");
    free(p);
    tr_message_free(&m);

    /* a person the list names (an agent may drive a person's account), with no mention: a run of a pull request's
       head, its footer as any report's with no mention */
    m = unmentioned(4003, 501, "PR #3197 RX 9070 XT <@&5>");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    t = answer_text(auto_answer(&m, &report, &said));
    free(said);
    CHECK(report > 0 && report == st_by_message(tracer.store, 4003));
    HAS(t, "\"name\":\"An agent's run of\",\"value\":\"PR #3197 at 1234abc\"");
    HAS(t, "Made from your log with no mention");
    free(t);
    CHECK(st_get(tracer.store, report, &r, NULL, NULL) == 1 && r.agent == 1 && r.pr == 3197);
    SAME(r.note, "RX 9070 XT");
    st_report_free(&r);
    p = agent_page(report, "r/%ld/index.html");
    HAS(p, "<dt>An agent's run of</dt><dd><a href=\"https://github.com/scarletnx/ScarletNX/pull/3197\">PR #3197</a> at "
           "<a href=\"https://github.com/scarletnx/ScarletNX/commit/1234abc\">1234abc</a></dd>");
    free(p);
    p = agent_page(report, "api/r/%ld.json");
    HAS(p, "\"agent\":{\"build\":\"pr\",\"pr\":3197}");
    free(p);
    tr_message_free(&m);

    /* a person's report says no build of an agent's, whatever its words */
    m = message(4010, 504, "<@99> main");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    t = answer_text(respond(&m));
    LACKS(t, "An agent's run");
    free(t);
    made = st_by_message(tracer.store, 4010);
    CHECK(st_get(tracer.store, made, &r, NULL, NULL) == 1 && !r.agent && !r.pr);
    SAME(r.note, "main");
    st_report_free(&r);
    p = agent_page(made, "r/%ld/index.html");
    LACKS(p, "An agent's run");
    free(p);
    p = agent_page(made, "api/r/%ld.json");
    LACKS(p, "\"agent\"");
    free(p);
    tr_message_free(&m);

    /* an agent's message is told why it made no report, with no mention too: no build first in its words, nothing
       downloaded; a log that names no build; a build with local changes; a report.jsonl first, which names none */
    downloads = 0;
    m = unmentioned(4004, 501, "3 rounds, main");
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    t = answer_text(auto_answer(&m, &report, &said));
    CHECK(!report && downloads == 0 && !st_by_message(tracer.store, 4004));
    HAS(t, "An agent's report says its build first: `main`, or `PR #N` for a pull request's head, then any words. "
           "This one's words: \\\"3 rounds, main\\\"");
    free(t);
    HAS(said, "tracer: message 4004 in channel 22, an agent's: no report, as its words name no build\n");
    free(said);
    tr_message_free(&m);
    m = message(4005, 501, "<@99>");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    t = answer_text(respond(&m));
    HAS(t, "then any words. This one has no words.");
    free(t);
    tr_message_free(&m);
    m = message(4006, 501, "<@99> main");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/unbuilt.log", (double)strlen(unbuilt));
    t = answer_text(respond(&m));
    HAS(t, "An agent's report is a run of a build, and its first log names no build: send ScarletNX's log of the run "
           "first, then its report.jsonl or other logs.");
    free(t);
    CHECK(downloads == 1 && !st_by_message(tracer.store, 4006));
    tr_message_free(&m);
    m = message(4007, 501, "<@99> #3197");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/dirty.log", (double)strlen(dirty));
    t = answer_text(respond(&m));
    HAS(t, "Build 1234abc-dirty has local changes, so it is neither main nor a pull request's head: an agent's report "
           "is a run of a published commit.");
    free(t);
    CHECK(!st_by_message(tracer.store, 4007));
    tr_message_free(&m);
    m = message(4008, 501, "<@99> main");
    m.bot = 1;
    attach(&m, "report.jsonl", "https://cdn.discordapp.com/40/report.jsonl", (double)strlen(PROBE_JSONL));
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/probe.log", (double)strlen(PROBE_LOG));
    t = answer_text(respond(&m));
    HAS(t, "its first log names no build");
    free(t);
    CHECK(!st_by_message(tracer.store, 4008));
    tr_message_free(&m);

    /* an agent's run of Amberlith: the run's report, marked as any agent's */
    m = message(4009, 501, "<@99> PR 3197: radv");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/probe.log", (double)strlen(PROBE_LOG));
    attach(&m, "report.jsonl", "https://cdn.discordapp.com/40/report.jsonl", (double)strlen(PROBE_JSONL));
    t = answer_text(respond(&m));
    run = st_by_message(tracer.store, 4009);
    CHECK(run > 0);
    HAS(t, "edenprobe 0.9.0 on radv");
    HAS(t, "\"name\":\"An agent's run of\",\"value\":\"PR #3197 at 1234abc\"");
    free(t);
    CHECK(st_get(tracer.store, run, &r, NULL, NULL) == 1 && r.agent == 1 && r.pr == 3197);
    SAME(r.key, PROBE_KEY);
    SAME(r.note, "radv");
    st_report_free(&r);
    p = agent_page(run, "api/r/%ld.json");
    HAS(p, "\"agent\":{\"build\":\"pr\",\"pr\":3197}");
    HAS(p, "\"probe\":{");
    free(p);
    tr_message_free(&m);

    /* out of the list: its bot's messages are left out again, and its reports stay an agent's */
    CHECK(st_agent_remove(tracer.store, 501) == 1);
    downloads = 0;
    m = unmentioned(4011, 501, "main");
    m.bot = 1;
    attach(&m, "scarletnx.log", "https://cdn.discordapp.com/40/game.log", (double)strlen(LOG));
    CHECK(!auto_answer(&m, &report, &said) && !report && downloads == 0);
    HAS(said, "a bot's (user 501), which is no agent");
    free(said);
    tr_message_free(&m);
    CHECK(st_get(tracer.store, run, &r, NULL, NULL) == 1 && r.agent == 1);
    st_report_free(&r);

    /* an agent's hourly limit: TR_HOURLY_AGENT reports and updates, past a person's TR_HOURLY */
    CHECK(st_agent_add(tracer.store, 505, now_is, 464) == 1);
    now_is += 3601;
    for (i = 0; i < TR_HOURLY_AGENT; ++i) {
        m = message(4100 + (u64)i, 505, "<@99> main");
        m.bot = 1;
        attach(&m, "notes.txt", "https://cdn.discordapp.com/40/notes.txt", 16);
        t = answer_text(respond(&m));
        HAS(t, "No ScarletNX log here");
        free(t);
        tr_message_free(&m);
    }
    CHECK(asks_of(505) == TR_HOURLY_AGENT);
    m = message(4300, 505, "<@99> main");
    m.bot = 1;
    attach(&m, "notes.txt", "https://cdn.discordapp.com/40/notes.txt", 16);
    t = answer_text(respond(&m));
    want =
        rei_format("You sent %d reports and updates in the last hour: send this one later, please.", TR_HOURLY_AGENT);
    HAS(t, want);
    free(want);
    free(t);
    tr_message_free(&m);
    CHECK(st_agent_remove(tracer.store, 505) == 1);
    /* the reports made here gone, so that the runs' and the site's tests after these count their own */
    CHECK(tr_forget(&tracer, 4002) && tr_forget(&tracer, 4003) && tr_forget(&tracer, 4009) && tr_forget(&tracer, 4010));
}

/* /tracer (command.h): its definition, an interaction read, and each answer, the database changed by it */
static char* slash_json(const char* group, const char* verb, const char* kind, const char* target, u64 user,
                        const char* roles) {
    const char* arg = !target                 ? ""
                      : !strcmp(kind, "user") ? ",\"options\":[{\"type\":6,\"name\":\"user\",\"value\":\""
                                              : ",\"options\":[{\"type\":8,\"name\":\"role\",\"value\":\"";
    return rei_format("{\"id\":\"9000\",\"application_id\":\"200\",\"type\":2,\"token\":\"tok-en_1\",\"guild_id\":"
                      "\"33\",\"channel_id\":\"22\",\"member\":{\"user\":{\"id\":\"%llu\"},\"roles\":[%s]},\"data\":{"
                      "\"name\":\"tracer\",\"options\":[{\"type\":2,\"name\":\"%s\",\"options\":[{\"type\":1,\"name\":"
                      "\"%s\"%s%s%s}]}],\"resolved\":{\"users\":{\"600\":{\"id\":\"600\",\"bot\":true}}}}}",
                      (unsigned long long)user, roles, group, verb, arg, target ? target : "", target ? "\"}]" : "");
}
/* the answer to that use, by its server's owner (owner 1) or not: its text, and whether it is shown to its user alone */
static char* slash_said(const char* group, const char* verb, const char* kind, const char* target, u64 user,
                        const char* roles, int owner, int* alone) {
    static const u64 admins[] = {77};
    char* json = slash_json(group, verb, kind, target, user, roles);
    TrSlash use;
    cJSON* e;
    char* text = NULL;
    *alone = -1;
    if (!tr_slash_of(json, strlen(json), &use)) {
        fprintf(stderr, "  not a use of /tracer: %s\n", json);
        free(json);
        return rei_strdup("");
    }
    e = tr_slash_answer(tracer.store, &use, owner, admins, 1, 1796256000.0);
    CHECK(jnum(e, "type") == 4);
    CHECK(cJSON_IsArray(jpath(e, "data.allowed_mentions.parse")) &&
          cJSON_GetArraySize(jpath(e, "data.allowed_mentions.parse")) == 0); /* it pings no one */
    *alone = jnum(jpath(e, "data"), "flags") == 64;
    text = rei_strdup(jstr(jpath(e, "data"), "content") ? jstr(jpath(e, "data"), "content") : "");
    cJSON_Delete(e);
    tr_slash_free(&use);
    free(json);
    return text;
}
static void slash_is(const char* group, const char* verb, const char* kind, const char* target, u64 user,
                     const char* roles, int owner, int alone, const char* want) {
    int shown;
    char* got = slash_said(group, verb, kind, target, user, roles, owner, &shown);
    SAME(got, want);
    CHECK(shown == alone);
    free(got);
}
static void test_slash(void) {
    TrSlash use;
    cJSON* defined = tr_slash_commands();
    char* t = cJSON_PrintUnformatted(defined);
    u64 application, guilds[4];
    /* the definition: /tracer agents and roles, each add (one required user or role), remove and list */
    CHECK(cJSON_GetArraySize(defined) == 1);
    SAME(jstr(cJSON_GetArrayItem(defined, 0), "name"), "tracer");
    HAS(t, "{\"type\":2,\"name\":\"agents\"");
    HAS(t, "{\"type\":1,\"name\":\"add\",\"description\":\"Make someone an agent\",\"options\":[{\"type\":6,\"name\":"
           "\"user\",\"description\":\"The bot or the person\",\"required\":true}]}");
    HAS(t, "{\"type\":2,\"name\":\"roles\"");
    HAS(t, "{\"type\":8,\"name\":\"role\",\"description\":\"The role\",\"required\":true}");
    /* tests pr, its one number from 1, and tests main */
    HAS(t, "{\"type\":2,\"name\":\"tests\"");
    HAS(t, "{\"type\":4,\"name\":\"number\",\"description\":\"The pull request\",\"required\":true,"
           "\"min_value\":1}");
    HAS(t, "{\"type\":1,\"name\":\"main\",\"description\":\"Main's newest runs, machine by machine, against its "
           "head\"}");
    free(t);
    cJSON_Delete(defined);
    {
        const char* ready = "{\"application\":{\"id\":\"200\"},\"guilds\":[{\"id\":\"33\",\"unavailable\":true},{"
                            "\"id\":\"34\"},{\"id\":\"x\"}]}";
        CHECK(tr_ready_guilds(ready, strlen(ready), &application, guilds, 4) == 2 && application == 200 &&
              guilds[0] == 33 && guilds[1] == 34);
        CHECK(tr_ready_guilds(ready, strlen(ready), &application, guilds, 1) == 1); /* max at most */
        CHECK(tr_ready_guilds("{}", 2, &application, guilds, 4) == 0 && !application);
    }

    /* an interaction read: its user, roles, target and whether that is a bot; others are no use of /tracer */
    t = slash_json("agents", "add", "user", "600", 8, "\"5\",\"6\"");
    CHECK(tr_slash_of(t, strlen(t), &use));
    CHECK(use.id == 9000 && use.guild == 33 && use.channel == 22 && use.user == 8 && use.nroles == 2 &&
          use.roles[1] == 6 && use.group == TR_SLASH_AGENTS && use.verb == TR_SLASH_ADD && use.target == 600 &&
          use.bot);
    SAME(use.token, "tok-en_1");
    SAME(use.asked, "agents add");
    tr_slash_free(&use);
    free(t);
    {
        static const char* const not_ours[] = {
            "{\"id\":\"1\",\"type\":3,\"token\":\"t\",\"user\":{\"id\":\"8\"},\"data\":{\"name\":\"tracer\"}}",
            "{\"id\":\"1\",\"type\":2,\"token\":\"t\",\"user\":{\"id\":\"8\"},\"data\":{\"name\":\"aogo\"}}",
            "{\"id\":\"1\",\"type\":2,\"user\":{\"id\":\"8\"},\"data\":{\"name\":\"tracer\"}}",
            "{\"id\":\"1\",\"type\":2,\"token\":\"t\",\"data\":{\"name\":\"tracer\"}}",
            "not json",
        };
        size_t i;
        for (i = 0; i < sizeof not_ours / sizeof *not_ours; ++i)
            CHECK(!tr_slash_of(not_ours[i], strlen(not_ours[i]), &use) && !use.token);
    }

    /* no role yet: the owner and TRACER_ADMINS alone add agents and roles, the others told so, to them alone */
    slash_is("roles", "list", "", NULL, 8, "", 0, 1,
             "No role: only the server's owner and Tracer's administrators (TRACER_ADMINS) add and remove agents "
             "here.");
    slash_is("agents", "add", "user", "600", 8, "\"5\"", 0, 1,
             "Only the server's owner and Tracer's administrators (TRACER_ADMINS) add and remove agents here, as no "
             "role does yet (`/tracer roles add`).");
    slash_is("roles", "add", "role", "5", 8, "\"5\"", 0, 1,
             "Only the server's owner and Tracer's administrators (TRACER_ADMINS) choose the roles that add and remove "
             "agents.");
    slash_is("roles", "add", "role", "5", 1, "", 1, 0, "Members with <@&5> add and remove agents now, as <@1> set.");
    slash_is("roles", "add", "role", "5", 77, "", 0, 0,
             "Members with <@&5> add and remove agents already, as <@1> set on 2026-12-03: nothing changed.");
    slash_is("roles", "list", "", NULL, 8, "", 0, 1,
             "The roles whose members add and remove agents here (1), beside the server's owner and Tracer's "
             "administrators (TRACER_ADMINS): <@&5> (by <@1>, 2026-12-03)");

    /* a member with the role changes the agents, never the roles */
    slash_is("roles", "add", "role", "6", 8, "\"5\"", 0, 1,
             "Only the server's owner and Tracer's administrators (TRACER_ADMINS) choose the roles that add and remove "
             "agents.");
    slash_is("roles", "remove", "role", "5", 8, "\"5\"", 0, 1,
             "Only the server's owner and Tracer's administrators (TRACER_ADMINS) choose the roles that add and remove "
             "agents.");
    /* a member with the role adds an agent, said in the channel; one without it is told which roles do */
    slash_is("agents", "add", "user", "600", 8, "\"4\",\"5\"", 0, 0,
             "<@600> is an agent now, added by <@8>: a log it sends is a run of the build its words name first, `main` "
             "or `PR #N`.");
    CHECK(st_agent(tracer.store, 600) == 1);
    slash_is("agents", "add", "user", "600", 77, "", 0, 0,
             "<@600> is an agent already, added by <@8> on 2026-12-03: nothing changed.");
    slash_is("agents", "add", "user", "601", 9, "\"4\"", 0, 1,
             "Only the server's owner, Tracer's administrators (TRACER_ADMINS) and members with one of these roles "
             "add and remove agents here: <@&5> (by <@1>, 2026-12-03). You have none of them.");
    CHECK(st_agent(tracer.store, 601) == 0);
    slash_is("agents", "add", "user", "601", 77, "", 0, 0, /* a TRACER_ADMINS user, with no role */
             "<@601> is an agent now, added by <@77>: a log it sends is a run of the build its words name first, "
             "`main` or `PR #N`.");
    slash_is("agents", "list", "", NULL, 9, "", 0, 1,
             "The agents (2): <@600> (by <@8>, 2026-12-03), <@601> (by <@77>, 2026-12-03)");
    slash_is("agents", "remove", "user", "602", 1, "", 1, 0,
             "<@602> is no agent, so nothing was removed. The agents (2): <@600> (by <@8>, 2026-12-03), <@601> (by "
             "<@77>, 2026-12-03)");
    slash_is("agents", "remove", "user", "600", 8, "\"5\"", 0, 0,
             "<@600> is no agent now, removed by <@8>; the reports it sent stay runs of their builds.");
    CHECK(st_agent(tracer.store, 600) == 0);
    CHECK(st_agent_remove(tracer.store, 601) == 1);
    slash_is("agents", "list", "", NULL, 9, "", 0, 1, "There are no agents: a bot's message is taken from none.");

    /* a role is its server's: another server's members with it change nothing here */
    {
        char *json = slash_json("agents", "add", "user", "600", 8, "\"5\""), *at = strstr(json, "\"33\"");
        cJSON* e;
        memcpy(at, "\"34\"", 4);
        CHECK(tr_slash_of(json, strlen(json), &use) && use.guild == 34);
        e = tr_slash_answer(tracer.store, &use, 0, NULL, 0, 1796256000.0);
        HAS(jstr(jpath(e, "data"), "content"), "as no role does yet");
        CHECK(st_agent(tracer.store, 600) == 0);
        cJSON_Delete(e);
        tr_slash_free(&use);
        free(json);
    }
    /* the roles taken back; one that is none said with the roles there are */
    slash_is("roles", "remove", "role", "5", 77, "", 0, 0,
             "Members with <@&5> add and remove agents no more, as <@77> set.");
    slash_is("roles", "remove", "role", "5", 1, "", 1, 0,
             "<@&5> is not a role that adds and removes agents, so nothing was removed. No role is one: the server's "
             "owner and Tracer's administrators (TRACER_ADMINS) alone are.");

    /* tests pr and main: their number read as Discord sends an integer, and the answer deferred, to the user alone */
    {
        static const char* const tests[] = {"\"pr\",\"options\":[{\"type\":4,\"name\":\"number\",\"value\":4242}]",
                                            "\"main\"",
                                            "\"pr\",\"options\":[{\"type\":4,\"name\":\"number\",\"value\":0}]",
                                            "\"pr\",\"options\":[{\"type\":4,\"name\":\"number\",\"value\":\"12\"}]",
                                            "\"pr\",\"options\":[{\"type\":4,\"name\":\"number\",\"value\":1.5}]"};
        static const long want[] = {4242, 0, -1, -1, -1}; /* -1: no use of tests */
        size_t i;
        for (i = 0; i < sizeof tests / sizeof *tests; ++i) {
            char* json = rei_format("{\"id\":\"9000\",\"type\":2,\"token\":\"t\",\"guild_id\":\"33\",\"channel_id\":"
                                    "\"22\",\"member\":{\"user\":{\"id\":\"9\"},\"roles\":[]},\"data\":{\"name\":"
                                    "\"tracer\",\"options\":[{\"type\":2,\"name\":\"tests\",\"options\":[{\"type\":1,"
                                    "\"name\":%s}]}]}}",
                                    tests[i]);
            cJSON* e;
            CHECK(tr_slash_of(json, strlen(json), &use));
            if (want[i] < 0)
                CHECK(use.group == TR_SLASH_UNKNOWN);
            else {
                CHECK(use.group == TR_SLASH_TESTS && use.pr == want[i] &&
                      use.verb == (want[i] ? TR_SLASH_PR : TR_SLASH_MAIN));
                e = tr_slash_answer(tracer.store, &use, 0, NULL, 0, 1796256000.0);
                CHECK(jnum(e, "type") == 5 && jnum(jpath(e, "data"), "flags") == 64);
                cJSON_Delete(e);
            }
            tr_slash_free(&use);
            free(json);
        }
    }

    /* a command Tracer does not have, one with no user, and a direct message */
    slash_is("agents", "purge", "", NULL, 1, "", 1, 1,
             "Tracer has no `/tracer agents purge`: it has `/tracer agents add`, `remove` and `list`, `/tracer roles "
             "add`, `remove` and `list`, and `/tracer tests pr <number>` and `/tracer tests main`.");
    slash_is("agents", "add", "", NULL, 1, "", 1, 1,
             "Tracer has no `/tracer agents add`: it has `/tracer agents add`, `remove` and `list`, `/tracer roles "
             "add`, `remove` and `list`, and `/tracer tests pr <number>` and `/tracer tests main`.");
    {
        const char* dm = "{\"id\":\"1\",\"type\":2,\"token\":\"t\",\"channel_id\":\"3\",\"user\":{\"id\":\"8\"},"
                         "\"data\":{\"name\":\"tracer\",\"options\":[{\"type\":2,\"name\":\"agents\",\"options\":[{"
                         "\"type\":1,\"name\":\"list\"}]}]}}";
        cJSON* e;
        CHECK(tr_slash_of(dm, strlen(dm), &use) && !use.guild && use.user == 8);
        e = tr_slash_answer(tracer.store, &use, 0, NULL, 0, 1796256000.0);
        SAME(jstr(jpath(e, "data"), "content"), "Tracer's commands answer in a server, not in a direct message.");
        cJSON_Delete(e);
        tr_slash_free(&use);
    }
}

/* /tracer tests (tests.h): where a pull request's runs and main's stand, GitHub answered by fixtures */
#define HEAD_PR   "9f8e7d6c5b4a39281706f5e4d3c2b1a098765432"
#define HEAD_MAIN "0123456789abcdef0123456789abcdef01234567"
static int tests_pulls_status = 200, tests_asked;
static void tests_github(void* ctx, const char* method, const char* url, const char* body, const char* etag,
                         RgAnswer* out) {
    const char* path = url + strlen("https://api.github.com/");
    (void)ctx;
    (void)body;
    memset(out, 0, sizeof *out);
    ++tests_asked;
    CHECK(!strcmp(method, "GET"));
    if (etag && !strcmp(etag, "\"kept\"")) { /* asked again: unchanged */
        out->status = 304;
        return;
    }
    out->etag = rei_strdup("\"kept\"");
    out->status = 200;
    if (!strcmp(path, "repos/o/r/pulls/4242")) {
        out->status = tests_pulls_status;
        out->body =
            rei_strdup(tests_pulls_status == 200
                           ? "{\"title\":\"Draw setup\",\"state\":\"open\",\"merged_at\":null,\"head\":{\"sha\":"
                             "\"" HEAD_PR "\"}}"
                           : "{\"message\":\"API rate limit exceeded\"}");
    } else if (!strcmp(path, "repos/o/r/commits/main"))
        out->body =
            rei_strdup("{\"sha\":\"" HEAD_MAIN "\",\"commit\":{\"committer\":{\"date\":\"2026-12-03T10:00:00Z\"}}}");
    else if (!strcmp(path, "repos/o/r/compare/1234abc..." HEAD_PR))
        out->body = rei_strdup("{\"status\":\"ahead\",\"ahead_by\":3,\"behind_by\":0}");
    else if (!strcmp(path, "repos/o/r/compare/aaaaaaa..." HEAD_MAIN))
        out->body = rei_strdup("{\"status\":\"ahead\",\"ahead_by\":12,\"behind_by\":0,\"base_commit\":{\"commit\":{"
                               "\"committer\":{\"date\":\"2026-11-30T23:00:00Z\"}}}}");
    else if (!strcmp(path, "repos/o/r/compare/ccccccc..." HEAD_MAIN))
        out->body = rei_strdup("{\"status\":\"diverged\",\"ahead_by\":1,\"behind_by\":2,\"base_commit\":{\"commit\":{"
                               "\"committer\":{\"date\":\"2026-12-02T23:00:00Z\"}}}}");
    else {
        out->status = 404;
        out->body = rei_strdup("{\"message\":\"Not Found\"}");
        free(out->etag);
        out->etag = NULL;
    }
}
/* an agent's report (agent 1) of pull request pr (0: main), or another's (agent 0) */
static void tests_report(Store* st, int agent, long pr, const char* key, const char* title, const char* commit,
                         const char* system, double ago_s) {
    static u64 message = 8000;
    StReport r;
    memset(&r, 0, sizeof r);
    r.when = now_is - ago_s;
    r.message = ++message; /* a report is its message's */
    r.poster = 700;
    r.key = (char*)key;
    r.title = (char*)title;
    r.named = 1;
    r.commit = (char*)commit;
    r.system = (char*)system;
    r.gpu = (char*)"Some GPU 3000";
    r.driver = (char*)"Mesa 26.2.6";
    r.agent = agent;
    r.pr = pr;
    CHECK(!st_add(st, &r, NULL, 0));
}
static char* tests_said(Store* st, Rg* g, long pr) {
    cJSON* e = tr_tests_answer(st, g, "o/r", pr, "https://reports.example", now_is);
    const cJSON* embed = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(e, "embeds"), 0);
    char* text = rei_format("%s\n%s\n%s", jstr(embed, "title"), jstr(embed, "url"), jstr(embed, "description"));
    CHECK(cJSON_IsArray(jpath(e, "allowed_mentions.parse")) && !cJSON_GetArraySize(jpath(e, "allowed_mentions.parse")));
    cJSON_Delete(e);
    return text;
}
static void test_tests(void) {
    static const char a[] = "'Some Linux' (Linux 6.1.0), Some CPU 9000", b[] = "'Other' (FreeBSD 16.0), Other CPU";
    char *path = at("tests.db"), *t;
    Store* st = st_open(path);
    Rg g;
    long first;
    int i;
    CHECK(st != NULL);
    if (!st) return;
    rg_init(&g, "o/r", "", tests_github, NULL);

    /* none yet: said, and GitHub not asked */
    t = tests_said(st, &g, 4242);
    SAME(t,
         "Pull request #4242: its runs\nhttps://recompready.scarletnx.dev/pr/scarletnx/4242\nNo agent has sent a run "
         "of this pull request yet: an agent's log whose message says `PR #<number>` is one.");
    free(t);
    CHECK(tests_asked == 0);

    /* the reports as they came, the oldest first */
    tests_report(st, 1, 0, "game-1", "Some Game", "ccccccc", b, 3 * 86400);
    tests_report(st, 1, 0, "amberlith", "amberlith", "aaaaaaa", a, 2 * 86400);
    tests_report(st, 1, 4242, "amberlith", "amberlith", "0aa0aa0", a, 250000); /* an older build's */
    tests_report(st, 1, 4242, "game-1", "Some Game", "1234abc-dirty", b, 200000);
    tests_report(st, 1, 4242, "amberlith", "amberlith", "bbbbbbb", b, 90000);
    tests_report(st, 1, 4242, "amberlith", "amberlith", "1234abc", a, 10800);
    tests_report(st, 1, 4242, "amberlith", "amberlith", "1234abc", a, 7200);
    tests_report(st, 1, 4242, "game-1", "Some Game", "9f8e7d6", a, 600);
    tests_report(st, 1, 4241, "amberlith", "amberlith", "1234abc", a, 60); /* another pull request's */
    tests_report(st, 0, 0, "game-1", "Some Game", "ddddddd", a, 30);       /* a person's report: no run */
    first = 1;

    /* the pull request: each machine, each subject's newest run against its head, the oldest machine last */
    t = tests_said(st, &g, 4242);
    SAME(t,
         "Pull request #4242: its runs\nhttps://recompready.scarletnx.dev/pr/scarletnx/4242\nIts head is `9f8e7d6`, "
         "\"Draw setup\" (open). Each machine, each subject's newest run against it:\n"
         "**'Some Linux' (Linux 6.1.0), Some CPU 9000, Some GPU 3000 (Mesa 26.2.6)**\n"
         "- Some Game: 1 run, 1 of its newest build; the newest [#8](https://reports.example/r/8/) 10 min ago, build "
         "`9f8e7d6`, the head\n"
         "- amberlith: 3 runs, 2 of its newest build; the newest [#7](https://reports.example/r/7/) 2 h ago, build "
         "`1234abc`, 3 commits behind the head\n"
         "**'Other' (FreeBSD 16.0), Other CPU, Some GPU 3000 (Mesa 26.2.6)**\n"
         "- amberlith: 1 run, 1 of its newest build; the newest [#5](https://reports.example/r/5/) 25 h ago, build "
         "`bbbbbbb`, a commit o/r does not have\n"
         "- Some Game: 1 run, 1 of its newest build; the newest [#4](https://reports.example/r/4/) 2 days ago, build "
         "`1234abc-dirty`, with local changes: not set against the head");
    free(t);

    /* main: its newest runs, in commits and days behind main's head; a person's report is none */
    t = tests_said(st, &g, 0);
    SAME(t,
         "main: its newest runs\nhttps://recompready.scarletnx.dev/pr\nmain's head is `0123456`. Each machine, each "
         "subject's newest run against it:\n"
         "**'Some Linux' (Linux 6.1.0), Some CPU 9000, Some GPU 3000 (Mesa 26.2.6)**\n"
         "- amberlith: 1 run, 1 of its newest build; the newest [#2](https://reports.example/r/2/) 2 days ago, build "
         "`aaaaaaa`, 12 commits and 3 days behind the head\n"
         "**'Other' (FreeBSD 16.0), Other CPU, Some GPU 3000 (Mesa 26.2.6)**\n"
         "- Some Game: 1 run, 1 of its newest build; the newest [#1](https://reports.example/r/1/) 3 days ago, build "
         "`ccccccc`, 1 commit and 1 day behind the head, off its line");
    free(t);

    /* asked again: each answer kept, GitHub says it is unchanged */
    i = (int)g.unchanged;
    t = tests_said(st, &g, 0);
    free(t);
    CHECK(g.unchanged == i + 3); /* main's head and two comparisons */

    /* GitHub saying no head: the runs listed all the same, and why they are not set against it */
    rg_free(&g);
    rg_init(&g, "o/r", "", tests_github, NULL);
    tests_pulls_status = 403;
    t = tests_said(st, &g, 4242);
    HAS(t, "\nGitHub did not say the pull request's head (it answered 403): the runs are not set against it.\n");
    HAS(t, "build `1234abc`\n");
    free(t);
    tests_pulls_status = 200;
    t = tests_said(st, NULL, 4242);
    HAS(t, "\nGitHub did not say the pull request's head (no answer): the runs are not set against it.\n");
    free(t);

    /* past TR_TESTS_LINES subjects, the rest counted, another machine's too */
    tests_report(st, 1, 77, "game-99", "game-99", "1234abc", b, 1000);
    for (i = 0; i < TR_TESTS_LINES + 3; ++i) {
        char key[32];
        snprintf(key, sizeof key, "game-%d", 100 + i);
        tests_report(st, 1, 77, key, key, "1234abc", a, 100 + i);
    }
    t = tests_said(st, NULL, 77);
    HAS(t, "game-103: 1 run,"); /* the newest first: game-102 and older go */
    CHECK(!strstr(t, "game-102:") && !strstr(t, "'Other'"));
    HAS(t, "\n4 more not listed.");
    free(t);
    /* past the bytes a message holds, the last lines cut, counted */
    for (i = 0; i < TR_TESTS_LINES; ++i) {
        char key[32], title[301];
        snprintf(key, sizeof key, "long-%d", i);
        memset(title, 'x', 300);
        title[300] = 0;
        tests_report(st, 1, 78, key, title, "1234abc", a, 100 + i);
    }
    t = tests_said(st, NULL, 78);
    HAS(t, " more lines cut: a message holds 4000 bytes here.");
    free(t);
    (void)first;
    rg_free(&g);
    st_close(st);
    free(path);
}

/* the agents' runs in recomp-run/1, for RecompReady (runs.h): a game's, a run of Amberlith's, the index, and what
   makes none */
static cJSON* run_of(long id) {
    char *rel = rei_format("api/runs/tracer-%ld.json", id), *text = page(rel);
    cJSON* o = text ? cJSON_Parse(text) : NULL;
    free(rel);
    free(text);
    return o;
}
static void test_runs(void) {
    static const char played[] =
        "[   0.00] ScarletNX - Some Game\n"
        "[   0.00] build: ScarletNX main 1234abc, committed 2026-12-01 (clang 23.1.3, Linux x86_64)\n"
        "[   0.00] run: started 2026-12-03 22:07:16 UTC\n"
        "[   0.00] system: 'Some Linux' (Linux 6.1.0), Some CPU 9000, 12 threads, 32 GB RAM\n"
        "[   0.27] vulkan: Some GPU 3000, Vulkan 1.4.351, driver 99d38200, graphics queue family 0, compute 2\n"
        "[   0.30] game: 0100aaaabbbb0000, version 1.2.3\n"
        "[   5.30] perf: 12.4 frames a second over 5.0 s (62 shown in all)\n"
        "[  10.30] perf: 59.9 frames a second over 5.0 s (362 shown in all)\n"
        "[  12.50] the game ended\n";
    char* amber = rei_format("%s", PROBE_LOG);
    char *t, *said, hex[65], *want;
    TrMessage m;
    cJSON *o, *index;
    long game, probe, person, unstarted;
    {
        char* at = strstr(amber, "[   0.00] system:"); /* the run's log, with its start */
        char* with = rei_format("%.*s[   0.00] run: started 2026-12-03 23:00:00 UTC\n%s", (int)(at - amber), amber, at);
        free(amber);
        amber = with;
    }
    serve("https://cdn.discordapp.com/50/played.log", played, strlen(played));
    serve("https://cdn.discordapp.com/50/game.log", LOG, strlen(LOG));
    serve("https://cdn.discordapp.com/50/amber.log", amber, strlen(amber));
    CHECK(!tr_sha256("abc", 3, hex));
    SAME(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    now_is += 3601;
    site_set_url("https://reports.example");
    CHECK(st_agent_add(tracer.store, 701, now_is, 464) == 1);

    /* an agent's game run: the build, the machine from the log's system line, when it ran, its frames */
    m = message(5001, 701, "<@99> PR #3197 round 1");
    m.bot = 1;
    attach(&m, "played.log", "https://cdn.discordapp.com/50/played.log", (double)strlen(played));
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    game = st_by_message(tracer.store, 5001);
    o = run_of(game);
    CHECK(o != NULL);
    t = rei_format("tracer-%ld", game);
    SAME(jstr(o, "id"), t);
    free(t);
    SAME(jstr(o, "format"), "recomp-run/1");
    SAME(jstr(o, "project"), "scarletnx");
    SAME(jstr(o, "kind"), "game");
    t = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(o, "build"));
    SAME(t, "{\"kind\":\"pr\",\"pr\":3197,\"commit\":\"1234abc\",\"branch\":\"main\",\"repo\":"
            "\"https://github.com/scarletnx/ScarletNX\"}");
    free(t);
    t = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(o, "machine"));
    SAME(t, "{\"kind\":\"pc\",\"os\":\"linux\",\"os_version\":\"6.1.0\",\"cpu\":\"Some CPU 9000\",\"threads\":12,"
            "\"ram_gb\":32,\"gpu\":\"Some GPU 3000\",\"driver_version\":\"99d38200\"}");
    free(t);
    SAME(jstr(o, "ran_at"), "2026-12-03T22:07:16Z");
    CHECK(jnum(o, "seconds") == 12.5);
    SAME(jstr(o, "outcome"), "finished");
    t = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(o, "game"));
    HAS(t, "\"key\":\"tracer-");
    LACKS(t, "0100"); /* never the title ID */
    HAS(t, "\"title\":\"Some Game\",\"version\":\"1.2.3\",\"platform\":\"Switch\",\"frames\":{\"window_s\":5,\"fps\":"
           "[12.4,59.9]}");
    free(t);
    t = rei_format("https://reports.example/r/%ld/1.log", game);
    SAME(jstr(jpath(o, "source"), "log"), t);
    free(t);
    cJSON_Delete(o);

    /* an agent's game run with its samples: kept as the run's, on its page, its CPU and memory over the run */
    {
        static const char csv[] = "t,rss_mib,cpu_pct,thread:main,thread:gpu\n0.5,129.7,97.7,95.1,2.6\n"
                                  "1.0,135.1,101.3,98.0,3.3\n1.5,140.2,100.9,97.2,3.7\n";
        static const char bad[] = "t,rss_mib,cpu_pct\n0.5,129.7\n";
        long sampled;
        char* p;
        serve("https://cdn.discordapp.com/50/mem.csv", csv, strlen(csv));
        serve("https://cdn.discordapp.com/50/bad.csv", bad, strlen(bad));
        m = message(5005, 701, "<@99> main");
        m.bot = 1;
        attach(&m, "played.log", "https://cdn.discordapp.com/50/played.log", (double)strlen(played));
        attach(&m, "mem.csv", "https://cdn.discordapp.com/50/mem.csv", (double)strlen(csv));
        attach(&m, "bad.csv", "https://cdn.discordapp.com/50/bad.csv", (double)strlen(bad));
        t = answer_text(respond(&m));
        HAS(t, "1 log, 0 screenshots, 1 samples file");
        HAS(t, "bad.csv: line 2 has 2 fields, and line 1 names 3 columns");
        free(t);
        tr_message_free(&m);
        sampled = st_by_message(tracer.store, 5005);
        o = run_of(sampled);
        t = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(o, "cpu"));
        SAME(t, "{\"interval_s\":0.5,\"process_pct\":[97.7,101.3,100.9],\"threads\":{\"main\":[95.1,98,97.2],"
                "\"gpu\":[2.6,3.3,3.7]}}");
        free(t);
        t = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(o, "memory"));
        SAME(t, "{\"interval_s\":0.5,\"rss_mib\":[129.7,135.1,140.2]}");
        free(t);
        cJSON_Delete(o);
        p = agent_page(sampled, "r/%ld/index.html");
        HAS(p, "<h2>Samples</h2>");
        HAS(p, "download=\"mem.csv\">mem.csv</a>");
        free(p);
        /* a person's .csv is no run's samples */
        m = message(5006, 702, "<@99>");
        attach(&m, "played.log", "https://cdn.discordapp.com/50/played.log", (double)strlen(played));
        attach(&m, "mem.csv", "https://cdn.discordapp.com/50/mem.csv", (double)strlen(csv));
        t = answer_text(respond(&m));
        HAS(t, "mem.csv: a .csv is a run's samples, which Tracer takes with an agent's new report alone");
        free(t);
        tr_message_free(&m);
        CHECK(tr_forget(&tracer, 5005) && tr_forget(&tracer, 5006));
    }

    /* an agent's run of Amberlith: its cases, a timed one in ms, a crash as a crash; main, the commit's day */
    m = message(5002, 701, "<@99> main");
    m.bot = 1;
    attach(&m, "amber.log", "https://cdn.discordapp.com/50/amber.log", (double)strlen(amber));
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    probe = st_by_message(tracer.store, 5002);
    o = run_of(probe);
    CHECK(o != NULL);
    SAME(jstr(o, "kind"), "suite");
    SAME(jstr(jpath(o, "build"), "kind"), "main");
    SAME(jstr(jpath(o, "build"), "committed"), "2026-11-01");
    SAME(jstr(jpath(o, "machine"), "driver"), "radv");
    SAME(jstr(jpath(o, "machine"), "driver_version"), "Mesa 26.1.8");
    SAME(jstr(jpath(o, "suite"), "name"), "edenprobe");
    SAME(jstr(jpath(o, "suite"), "version"), "0.9.0");
    t = cJSON_PrintUnformatted(jpath(o, "suite.cases"));
    HAS(t, "{\"suite\":\"clear\",\"name\":\"clear to opaque red\",\"result\":\"pass\",\"ms\":0.012}");
    HAS(t, "{\"suite\":\"index\",\"name\":\"an indexed draw\",\"result\":\"crash\"}");
    HAS(t, "{\"suite\":\"astc\",\"name\":\"a 4x4 block decodes\",\"result\":\"fail\"}");
    free(t);
    SAME(jstr(o, "ran_at"), "2026-12-03T23:00:00Z");
    cJSON_Delete(o);

    /* a person's report has no run; an agent's log with no "run: started" none either, said in the log */
    m = message(5003, 702, "<@99> main");
    attach(&m, "game.log", "https://cdn.discordapp.com/50/game.log", (double)strlen(LOG));
    free(answer_text(respond(&m)));
    tr_message_free(&m);
    person = st_by_message(tracer.store, 5003);
    CHECK(person > 0 && !run_of(person));
    m = message(5004, 701, "<@99> main");
    m.bot = 1;
    attach(&m, "game.log", "https://cdn.discordapp.com/50/game.log", (double)strlen(LOG));
    log_catch();
    free(answer_text(respond(&m)));
    said = log_caught();
    tr_message_free(&m);
    unstarted = st_by_message(tracer.store, 5004);
    CHECK(unstarted > 0 && !run_of(unstarted));
    want = rei_format("tracer: report #%ld: no run of it for RecompReady, as its log has no \"run: started\" line, so "
                      "when it ran is not known\n",
                      unstarted);
    HAS(said, want);
    free(want);
    free(said);

    /* the index: each run whose file is there, the oldest first, with its file's SHA-256 */
    t = page("api/runs/index.json");
    index = cJSON_Parse(t);
    free(t);
    SAME(jstr(index, "format"), "recomp-runs-index/1");
    CHECK(cJSON_GetArraySize(jpath(index, "runs")) == 2);
    {
        const cJSON* first = cJSON_GetArrayItem(jpath(index, "runs"), 0);
        char *rel = rei_format("api/runs/tracer-%ld.json", game), *file = page(rel), *url;
        CHECK(!tr_sha256(file, strlen(file), hex));
        SAME(jstr(first, "sha256"), hex);
        url = rei_format("https://reports.example/%s", rel);
        SAME(jstr(first, "url"), url);
        CHECK(jstr(first, "sent") && strlen(jstr(first, "sent")) == 20);
        free(url);
        free(file);
        free(rel);
        t = rei_format("tracer-%ld", probe);
        SAME(jstr(cJSON_GetArrayItem(jpath(index, "runs"), 1), "id"), t);
        free(t);
    }
    cJSON_Delete(index);

    if (getenv("TRACER_RUNS_OUT")) { /* the files, for RecompReady's pnpm recomp:validate to check by hand */
        const char* rels[3];
        char *a = rei_format("api/runs/tracer-%ld.json", game), *b = rei_format("api/runs/tracer-%ld.json", probe);
        int i;
        rels[0] = a;
        rels[1] = b;
        rels[2] = "api/runs/index.json";
        for (i = 0; i < 3; ++i) {
            char* text = page(rels[i]);
            CHECK(text && !site_write(getenv("TRACER_RUNS_OUT"), strrchr(rels[i], '/') + 1, text, strlen(text)));
            free(text);
        }
        free(a);
        free(b);
    }
    /* a run deleted: its file and its line in the index gone */
    CHECK(tr_forget(&tracer, 5001));
    CHECK(!run_of(game));
    t = page("api/runs/index.json");
    index = cJSON_Parse(t);
    free(t);
    CHECK(cJSON_GetArraySize(jpath(index, "runs")) == 1);
    cJSON_Delete(index);

    CHECK(tr_forget(&tracer, 5002) && tr_forget(&tracer, 5003) && tr_forget(&tracer, 5004));
    CHECK(st_agent_remove(tracer.store, 701) == 1);
    site_set_url(NULL);
    free(amber);
}

static int rules_only(void) {
    test_rules();
    fprintf(stderr, "tracer rules: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
/* what a log holds of a run (probe.h), alone: scripts/test-mutants.py's */
static int probe_only(void) {
    test_probe_parts();
    test_probe_lines();
    fprintf(stderr, "tracer probe: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}

/* every test, the database's and the site's with them; self_path the test's own program, for its workers */
static void every_test(const char* self_path) {
    test_message();
    test_command();
    test_build_of();
    test_kind_and_text();
    test_images();
    test_unpack();
    test_zip_images();
    test_public_log();
    test_channels();
    test_game();
    test_probe_parts();
    test_probe_lines();
    test_probe_zip();
    test_upstream_text();
    test_rules();
    if (tracer.store) {
        test_reports();
        test_mcp();
        test_upgrade();
        test_rescan();
        test_titles();
        test_names();
        test_missed();
        test_limits();
        test_disk();
        test_other_guild();
        test_replies();
        test_auto();
        test_agents();
        test_slash();
        test_tests();
        test_runs();
        test_mcp_grep();
        test_mcp_keys();
        test_worker(self_path);
        test_untraceable(self_path);
        test_issues();
        test_links();
        test_follow();
        test_same_failure();
        test_age();
        test_archive_download();
        test_zip_reports();
        test_probe_reports();
        test_probe_site();
        test_probe_rescan();
    }
}

int main(int argc, char** argv) {
    char *db, *command;
    int files_only = argc == 2 && !strcmp(argv[1], "--files"); /* scripts/test-mutants.py's, as --rules */
    int auto_only = argc == 2 && !strcmp(argv[1], "--auto");   /* the same: TRACER_AUTO and its reports */
    if (argc == 2 && !strcmp(argv[1], "--rules")) return rules_only();
    if (argc == 2 && !strcmp(argv[1], "--probe")) return probe_only();
    if (argc == 2 && !files_only && !auto_only) return as_worker(argv[1]);
    rei_now = clock_now;
    strcpy(site, "/tmp/tracer-test-XXXXXX");
    if (!mkdtemp(site)) {
        perror("mkdtemp");
        return 1;
    }
    db = rei_format("%s/tracer.db", site);
    tracer.store = st_open(db);
    tracer.root = site;
    tracer.work = rei_format("%s/work", site);
    CHECK(!mkdir(tracer.work, 0700));
    {
        char* files = rei_format("%s/served", site);
        CHECK(!mkdir(files, 0700));
        setenv("WORKER_TEST_SERVED", files, 1);
        setenv("WORKER_TEST_SITE", site, 1);
        free(files);
    }
    tracer.url = "https://reports.example";
    tracer.get = fake_get;
    tracer.administers = fake_administers;
    tracer.admins = NULL;
    CHECK(tracer.store != NULL);
    SAME(REI_AGENT, "DiscordBot (https://github.com/scarletnx/wimsy-core, 1) tracer");
    if (files_only) { /* which files a report keeps and what of them: the attachments, a zip's, the logs' cuts */
        test_kind_and_text();
        test_images();
        test_unpack();
        test_zip_images();
        test_public_log();
        test_upstream_text();
        if (tracer.store) test_zip_reports();
    } else if (auto_only) {
        test_channels();
        if (tracer.store) {
            test_auto();
            test_agents();
            test_slash();
            test_tests();
            test_runs();
        }
    } else
        every_test(argv[0]);
    st_close(tracer.store);
    if (getenv("TRACER_TEST_KEEP")) fprintf(stderr, "kept %s\n", site);
    command = rei_format(getenv("TRACER_TEST_KEEP") ? "true %s" : "rm -rf '%s'", site);
    if (system(command)) fprintf(stderr, "%s failed\n", command);
    free(command);
    free(db);
    fprintf(stderr, "tracer: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
