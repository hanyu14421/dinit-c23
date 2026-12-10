/* subproc-buffer-tests.c - overflow marking in the subprocess output buffer.
 *
 * When output arrives faster than it is drained, the buffer must keep complete lines, record
 * where output was lost, and emit a notice at that point once drained. Discarding the whole
 * buffer (the old behaviour) loses the context that makes a shutdown failure diagnosable.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include "core/event-loop.h"
#include "daemon/subproc-buffer.h"

static int checks = 0;
static int failures = 0;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

/* Drain everything currently readable from rd into out (NUL-terminated). The caller must have
 * made rd non-blocking, otherwise a drain on an empty pipe would block forever. */
static int drain(int rd, char *out, int cap)
{
    int total = 0;
    for (;;) {
        int space = cap - 1 - total;
        if (space <= 0) break;
        ssize_t n = read(rd, out + total, (size_t)space);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        total += (int)n;
    }
    out[total] = '\0';
    return total;
}

static int make_pipe(int fds[2])
{
    if (pipe(fds) != 0) return -1;
    int fl = fcntl(fds[0], F_GETFL);
    if (fl == -1) return -1;
    return fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
}

static int count_notices(const char *s)
{
    int n = 0;
    const char *p = s;
    while ((p = strstr(p, SUBPROC_OVERFLOW_NOTICE)) != nullptr) {
        n++;
        p += strlen(SUBPROC_OVERFLOW_NOTICE);
    }
    return n;
}

int main(void)
{
    dinit_event_loop_t *loop = dinit_event_loop_new();
    CHECK(loop != nullptr, "event loop creation");
    if (loop == nullptr) {
        return 1;
    }

    static char out[65536];
    int fds[2];

    /* --- 1. plain output goes through unchanged --- */
    CHECK(make_pipe(fds) == 0, "pipe");
    subproc_buffer_t buf;
    subproc_buffer_init(&buf, loop, fds[1]);
    subproc_buffer_append(&buf, "hello\n");
    subproc_buffer_append(&buf, "world\n");
    subproc_buffer_flush_to_fd(fds[1], &buf);
    drain(fds[0], out, sizeof out);
    CHECK(strcmp(out, "hello\nworld\n") == 0, "plain output, got [%s]", out);
    subproc_buffer_destroy(&buf);
    close(fds[0]);
    close(fds[1]);

    /* --- 2. overflow keeps complete lines and emits exactly one notice --- */
    CHECK(make_pipe(fds) == 0, "pipe");
    subproc_buffer_init(&buf, loop, fds[1]);

    char line[32];
    /* 227 lines of 18 bytes leave 10 bytes free: the next message cannot fit, so it is the
     * one that stages a marker. */
    for (int i = 0; i < 227; i++) {
        snprintf(line, sizeof line, "line-%03d-abcdefgh\n", i);
        subproc_buffer_append(&buf, line);
    }
    CHECK(buf.overflow_marker == -1, "no marker before the buffer is full");
    /* This one does not fit: it stages the overflow marker. */
    subproc_buffer_append(&buf, "overflow-trigger\n");
    subproc_buffer_flush_to_fd(fds[1], &buf);
    int got = drain(fds[0], out, sizeof out);

    CHECK(got > 0, "output produced");
    CHECK(count_notices(out) == 1, "exactly one notice, got %d", count_notices(out));
    CHECK(strstr(out, "line-000-") != nullptr, "first complete line retained");
    CHECK(strstr(out, "overflow-trigger") == nullptr, "dropped line not emitted");

    const char *np = strstr(out, SUBPROC_OVERFLOW_NOTICE);
    CHECK(np != nullptr && np > out && np[-1] == '\n',
            "notice follows a complete line");

    /* Output after the overflow is still shown. */
    subproc_buffer_append(&buf, "after\n");
    subproc_buffer_flush_to_fd(fds[1], &buf);
    drain(fds[0], out, sizeof out);
    CHECK(strcmp(out, "after\n") == 0, "output after overflow, got [%s]", out);
    subproc_buffer_destroy(&buf);
    close(fds[0]);
    close(fds[1]);

    /* --- 3. repeated overflow collapses into one notice --- */
    CHECK(make_pipe(fds) == 0, "pipe");
    subproc_buffer_init(&buf, loop, fds[1]);
    for (int round = 0; round < 10; round++) {
        for (int i = 0; i < 100; i++) {
            snprintf(line, sizeof line, "noise-%02d-%03d-xxxx\n", round, i);
            subproc_buffer_append(&buf, line);
        }
    }
    subproc_buffer_flush_to_fd(fds[1], &buf);
    drain(fds[0], out, sizeof out);
    CHECK(count_notices(out) == 1, "10 overflows must produce one notice, got %d",
            count_notices(out));
    subproc_buffer_destroy(&buf);
    close(fds[0]);
    close(fds[1]);

    /* --- 4. a single message larger than the buffer keeps its head --- */
    CHECK(make_pipe(fds) == 0, "pipe");
    subproc_buffer_init(&buf, loop, fds[1]);
    static char big[SUBPROC_BUFSIZE * 2];
    memset(big, 'A', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    subproc_buffer_append(&buf, big);
    subproc_buffer_flush_to_fd(fds[1], &buf);
    got = drain(fds[0], out, sizeof out);
    CHECK(got > 0, "oversized message produced output");
    CHECK(count_notices(out) == 1, "oversized message marks overflow once, got %d",
            count_notices(out));
    CHECK(out[0] == 'A', "head of the oversized message retained");
    subproc_buffer_destroy(&buf);
    close(fds[0]);
    close(fds[1]);

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
