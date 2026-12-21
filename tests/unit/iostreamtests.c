/* Translated from dinit's C++ unit test suite (upstream src/tests/iostreamtests.cc).
 * Upstream: Copyright (c) 2017-2024 The dinit authors, Apache License 2.0.
 * SPDX-License-Identifier: Apache-2.0
 */

/* iostreamtests.c - unit tests for dinit-iostream (dio_ostream_t / dio_istream_t).
 *
 * Ported from upstream src/tests/iostreamtests.cc. Upstream fakes the file descriptor layer
 * through bp_sys (allocfd / extract_written_data / supply_file_content); here the same behaviour is
 * produced with real pipes, which needs no fakes and exercises the same code paths in
 * dinit-iostream.c.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "core/dinit-iostream.h"

static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Create a pipe whose write end feeds the object under test; returns the read end for the output
 * stream tests, or -1 on failure. */
static int make_pipe(int fds[2])
{
    if (pipe(fds) != 0) {
        printf("FATAL: pipe: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Read exactly 'len' bytes from 'fd' into 'out'. */
static size_t read_exact(int fd, char *out, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, out + got, len - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    return got;
}

/* Ported from iostreamtests.cc ostream_basic_test. */
static void case_ostream_basic(void)
{
    printf("ostream_basic...            ");

    int fds[2];
    if (make_pipe(fds) != 0) return;

    dio_ostream_t os;
    CHECK(dio_ostream_init_fd(&os, fds[1]));
    CHECK(os.buf != NULL);
    CHECK(dio_ostream_good(&os));

    const char msg[] = "This is a test message!\n";

    CHECK(dio_ostream_write_cstr(&os, msg));
    CHECK(cpbuffer_get_length(os.buf) == sizeof(msg) - 1);

    char *ptr = cpbuffer_get_ptr(os.buf, 0);
    unsigned len = cpbuffer_get_contiguous_length(os.buf, ptr);
    CHECK(len == sizeof(msg) - 1);
    CHECK(strncmp(ptr, msg, len) == 0);

    CHECK(dio_ostream_flush(&os));
    CHECK(cpbuffer_get_length(os.buf) == 0);

    close(fds[1]);
    char out[64];
    size_t got = read_exact(fds[0], out, sizeof(msg) - 1);
    CHECK(got == sizeof(msg) - 1);
    CHECK(strncmp(out, msg, got) == 0);

    close(fds[0]);
    printf("PASSED\n");
}

/* Ported from iostreamtests.cc ostream_write_buf_test. */
static void case_ostream_write_buf(void)
{
    printf("ostream_write_buf...        ");

    int fds[2];
    if (make_pipe(fds) != 0) return;

    dio_ostream_t os;
    CHECK(dio_ostream_init_fd(&os, fds[1]));
    CHECK(os.buf != NULL);
    CHECK(dio_ostream_good(&os));

    const char msg[] = "This is a test message!\n";

    CHECK(dio_ostream_write_buf(&os, msg, sizeof(msg) - 1) == (ssize_t)(sizeof(msg) - 1));
    CHECK(cpbuffer_get_length(os.buf) == sizeof(msg) - 1);

    CHECK(dio_ostream_flush(&os));
    CHECK(cpbuffer_get_length(os.buf) == 0);

    close(fds[1]);
    char out[64];
    size_t got = read_exact(fds[0], out, sizeof(msg) - 1);
    CHECK(got == sizeof(msg) - 1);
    CHECK(strncmp(out, msg, got) == 0);
    close(fds[0]);

    printf("PASSED\n");
}

/* Ported from iostreamtests.cc ostream_int_conversion_test. */
static void case_ostream_int(void)
{
    printf("ostream_int_conversion...  ");

    int fds[2];
    if (make_pipe(fds) != 0) return;

    dio_ostream_t os;
    CHECK(dio_ostream_init_fd(&os, fds[1]));

    const char msg1[] = "The 2 + 2 equals to: ";
    const char msg_full[] = "The 2 + 2 equals to: 4";

    CHECK(dio_ostream_write_cstr(&os, msg1));
    CHECK(dio_ostream_write_int(&os, 4));
    CHECK(cpbuffer_get_length(os.buf) == sizeof(msg_full) - 1);

    CHECK(dio_ostream_flush(&os));
    CHECK(cpbuffer_get_length(os.buf) == 0);

    close(fds[1]);
    char out[64];
    size_t got = read_exact(fds[0], out, sizeof(msg_full) - 1);
    CHECK(got == sizeof(msg_full) - 1);
    CHECK(strncmp(out, msg_full, got) == 0);
    close(fds[0]);

    printf("PASSED\n");
}

/* Ported from iostreamtests.cc ostream_large_msg_test: a message larger than the buffer is
 * written straight through, leaving the buffer empty. */
static void case_ostream_large(void)
{
    printf("ostream_large_msg...       ");

    int fds[2];
    if (make_pipe(fds) != 0) return;

    dio_ostream_t os;
    CHECK(dio_ostream_init_fd(&os, fds[1]));
    CHECK(os.buf != NULL);

    size_t msglen = IOSTREAM_BUFSIZE + 1;
    char *msg = malloc(msglen + 1);
    if (msg == NULL) {
        printf("FATAL: out of memory\n");
        return;
    }
    memset(msg, 'a', msglen);
    msg[msglen] = '\0';

    CHECK(dio_ostream_write_buf(&os, msg, msglen) == (ssize_t)msglen);
    CHECK(cpbuffer_get_length(os.buf) == 0);

    close(fds[1]);
    char *out = malloc(msglen + 1);
    size_t got = out != NULL ? read_exact(fds[0], out, msglen) : 0;
    CHECK(got == msglen);
    CHECK(got == msglen && strncmp(out, msg, msglen) == 0);

    free(out);
    free(msg);
    close(fds[0]);

    printf("PASSED\n");
}

/* Feed 'data' to an istream through a pipe, then close the write end. */
static bool istream_from_pipe(dio_istream_t *is, const char *data, size_t len, int fds[2])
{
    if (make_pipe(fds) != 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fds[1], data + off, len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fds[1]);
    if (!dio_istream_init_fd(is, fds[0])) return false;
    return true;
}

static void check_line(dio_istream_t *is, ha_string_t *line, const char *expected)
{
    ha_string_init(line);
    CHECK(dio_istream_get_line_until_eof(is, line, '\n'));
    const char *actual = ha_string_cstr(line);
    checks_run++;
    if (actual == NULL || strcmp(actual, expected) != 0) {
        checks_failed++;
        printf("FAIL line: expected \"%s\", got \"%s\"\n", expected,
                actual != NULL ? actual : "(null)");
    }
    ha_string_free(line);
}

/* Ported from iostreamtests.cc istream_basic_test: the last line has no linefeed and is only
 * reachable through get_line_until_eof(). */
static void case_istream_basic(void)
{
    printf("istream_basic...            ");

    const char data[] = "L1\nL2\n\nL3";
    int fds[2];
    dio_istream_t is;
    dio_istream_init(&is);

    /* Before opening, the stream is not good and has no buffer. */
    CHECK(is.buf == NULL);
    CHECK(!dio_istream_good(&is));

    if (!istream_from_pipe(&is, data, sizeof(data) - 1, fds)) return;

    CHECK(dio_istream_is_open(&is));
    CHECK(dio_istream_get_fd(&is) >= 0);
    CHECK(is.buf != NULL);
    CHECK(dio_istream_good(&is));

    ha_string_t line;
    check_line(&is, &line, "L1");
    check_line(&is, &line, "L2");
    check_line(&is, &line, "");   /* the empty line: delimiter is the first character */
    check_line(&is, &line, "L3"); /* final line without a trailing newline */

    /* Another read once end-of-file is reached must fail. */
    ha_string_init(&line);
    CHECK(!dio_istream_get_line_until_eof(&is, &line, '\n'));
    ha_string_free(&line);

    CHECK(dio_istream_eof(&is));
    CHECK(!dio_istream_buffer_failure(&is));
    CHECK(!dio_istream_input_failure(&is));
    dio_istream_clear(&is);
    dio_istream_close(&is);

    printf("PASSED\n");
}

/* Ported from iostreamtests.cc istream_getline_at_eof: after the final newline, reading once more
 * succeeds with an empty line, and only the read after that fails. */
static void case_istream_getline_at_eof(void)
{
    printf("istream_getline_at_eof...   ");

    const char data[] = "L1\nL2\n";
    int fds[2];
    dio_istream_t is;
    dio_istream_init(&is);
    if (!istream_from_pipe(&is, data, sizeof(data) - 1, fds)) return;

    ha_string_t line;
    check_line(&is, &line, "L1");
    check_line(&is, &line, "L2");
    check_line(&is, &line, "");

    ha_string_init(&line);
    CHECK(!dio_istream_get_line_until_eof(&is, &line, '\n'));
    ha_string_free(&line);

    CHECK(dio_istream_eof(&is));
    CHECK(!dio_istream_buffer_failure(&is));
    CHECK(!dio_istream_input_failure(&is));
    dio_istream_clear(&is);
    dio_istream_close(&is);

    printf("PASSED\n");
}

/* Ported from iostreamtests.cc istream_buffer_boundary_test: append/consume past the wrap point,
 * then read the whole buffer as one line. */
static void case_istream_buffer_boundary(void)
{
    printf("istream_buffer_boundary... ");

    int fds[2];
    if (make_pipe(fds) != 0) return;
    close(fds[1]); /* immediate EOF, no data from the fd */

    dio_istream_t is;
    CHECK(dio_istream_init_fd(&is, fds[0]));
    CHECK(is.buf != NULL);

    char *msg = malloc(IOSTREAM_BUFSIZE);
    if (msg == NULL) { printf("FATAL: out of memory\n"); return; }
    memset(msg, 'a', IOSTREAM_BUFSIZE);
    cpbuffer_append(is.buf, msg, IOSTREAM_BUFSIZE);

    memset(msg, 'b', 100);
    cpbuffer_consume(is.buf, 100);
    cpbuffer_append(is.buf, msg, 100);

    ha_string_t line;
    ha_string_init(&line);
    CHECK(dio_istream_get_line_until_eof(&is, &line, '\n'));
    CHECK(ha_string_length(&line) == IOSTREAM_BUFSIZE);

    /* The remaining 100 bytes are 'b', the rest 'a'. */
    bool content_ok = true;
    const char *d = ha_string_cstr(&line);
    for (size_t i = 0; d != NULL && i < ha_string_length(&line); i++) {
        char want = (i >= IOSTREAM_BUFSIZE - 100) ? 'b' : 'a';
        if (d[i] != want) { content_ok = false; break; }
    }
    CHECK(content_ok);

    ha_string_free(&line);
    free(msg);
    dio_istream_close(&is);

    printf("PASSED\n");
}

int main(void)
{
    case_ostream_basic();
    case_ostream_write_buf();
    case_ostream_int();
    case_ostream_large();
    case_istream_basic();
    case_istream_getline_at_eof();
    case_istream_buffer_boundary();

    printf("\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}