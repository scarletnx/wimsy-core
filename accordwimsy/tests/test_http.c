/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* aw_http_upload against a server on 127.0.0.1 that keeps the request it gets: the file goes under the name it is
   given, not the name of the file on disk (a release's file is fetched into ACCORDWIMSY_STATE/release.part) */
#include "aw.h"
#include "http.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed, checks;
#define CHECK(x)                                                         \
    do {                                                                 \
        ++checks;                                                        \
        if (!(x)) {                                                      \
            ++failed;                                                    \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #x); \
        }                                                                \
    } while (0)

/* the server: one request on fd, kept whole in a file at keep, answered 201 */
static void serve(int listener, const char* keep) {
    Buf got = {0};
    char chunk[4096], *end, *length;
    ssize_t n;
    size_t want = 0, head = 0;
    int c = accept(listener, NULL, NULL), sent_continue = 0;
    FILE* f;
    if (c < 0) _exit(1);
    for (;;) {
        n = read(c, chunk, sizeof chunk);
        if (n <= 0) break;
        buf_addn(&got, chunk, (size_t)n);
        if (!head && (end = strstr(got.text, "\r\n\r\n"))) {
            head = (size_t)(end - got.text) + 4;
            if ((length = strstr(got.text, "Content-Length: ")) && length < end) want = strtoul(length + 16, NULL, 10);
            if (!sent_continue && strstr(got.text, "Expect: 100-continue")) {
                sent_continue = 1;
                if (write(c, "HTTP/1.1 100 Continue\r\n\r\n", 25) != 25) _exit(1);
            }
        }
        if (head && got.len >= head + want && (want || strstr(got.text + head, "\r\n0\r\n\r\n"))) break;
    }
    f = fopen(keep, "wb");
    if (!f || fwrite(got.text, 1, got.len, f) != got.len || fclose(f)) _exit(1);
    {
        const char* answer = "HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: 2\r\n"
                             "Connection: close\r\n\r\n{}";
        if (write(c, answer, strlen(answer)) != (ssize_t)strlen(answer)) _exit(1);
    }
    close(c);
    _exit(0);
}

/* the file at path, owned, NUL-terminated; NULL when it cannot be read */
static char* read_file(const char* path) {
    Buf b = {0};
    char chunk[4096];
    size_t n;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) buf_addn(&b, chunk, n);
    fclose(f);
    return buf_take(&b);
}

int main(void) {
    char dir[] = "/tmp/test_http.XXXXXX", *part, *keep, *url, *request;
    struct sockaddr_in at;
    socklen_t size = sizeof at;
    int listener, status;
    pid_t server;
    FILE* f;
    AwAnswer out;
    if (!mkdtemp(dir)) return 1;
    part = aw_format("%s/release.part", dir);
    keep = aw_format("%s/request", dir);
    f = fopen(part, "wb");
    if (!f || fputs("the file's bytes\n", f) == EOF || fclose(f)) return 1;

    listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(&at, 0, sizeof at);
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener < 0 || bind(listener, (struct sockaddr*)&at, sizeof at) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr*)&at, &size))
        return 1;
    server = fork();
    if (server == 0) serve(listener, keep);
    close(listener);

    url = aw_format("http://127.0.0.1:%d/api/v1/repos/org/tools/releases/7/assets", ntohs(at.sin_port));
    aw_http_upload(NULL, url, "token secret", part, "tools-1.0.tar.gz", &out);
    CHECK(!out.error && out.status == 201);
    CHECK(waitpid(server, &status, 0) == server && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    request = read_file(keep);
    CHECK(request != NULL);
    if (request) {
        /* the name given, never the file's own on disk */
        CHECK(strstr(request, "name=\"attachment\"; filename=\"tools-1.0.tar.gz\"") != NULL);
        CHECK(strstr(request, "release.part") == NULL);
        CHECK(strstr(request, "the file's bytes\n") != NULL);
        CHECK(strstr(request, "Authorization: token secret") != NULL);
    }
    aw_answer_free(&out);
    free(request);
    unlink(part);
    unlink(keep);
    rmdir(dir);
    free(part);
    free(keep);
    free(url);
    printf("test_http: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
