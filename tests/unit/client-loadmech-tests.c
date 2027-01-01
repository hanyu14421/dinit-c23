/* client-loadmech-tests.c - the QUERY_LOAD_MECH reply is parsed within its advertised size.
 *
 * The reply carries its own total size in a 32-bit field, followed by a entry count, a string
 * length and that many bytes, then a length-prefixed string per entry. The parser used to read
 * the size and then ignore it: the count and the lengths were taken on trust. A reply whose
 * fields disagree with its size therefore did one of two things - ask for an allocation as large
 * as the count said, or read past the end of the packet into whatever the daemon would have sent
 * next - and neither is distinguishable from a well-formed reply by anything the client checks.
 *
 * A socketpair stands in for the daemon. Every case here is a reply a real daemon would never
 * send; what is being pinned is that the client refuses it instead of acting on it.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include "core/cpbuffer.h"
#include "control/control-cmds.h"
#include "control/dinit-client.h"

static int checks;
static int dc23_failed;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        dc23_failed++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static char wire[1024];
static unsigned wlen;

static void reset_wire(void)
{
    wlen = 0;
}

static void wbytes(const void *p, size_t n)
{
    memcpy(wire + wlen, p, n);
    wlen += n;
}

static void wstr(const char *s)
{
    wbytes(s, strlen(s) + 1);
}

/* Write the fixed part of a LOAD_MECH reply. `pktsize` is written as given, which is the point of
 * the malformed cases: the caller controls what the header claims. */
static void w_header(uint32_t dc23_pktsize, uint32_t dc23_alt_entries, uint32_t dc23_cwd_len)
{
    char type = (char)CP_RPLY_LOADER_MECH;
    char mech = (char)SSET_TYPE_DIRLOAD;
    wbytes(&type, 1);
    wbytes(&mech, 1);
    wbytes(&dc23_pktsize, sizeof dc23_pktsize);
    wbytes(&dc23_alt_entries, sizeof dc23_alt_entries);
    wbytes(&dc23_cwd_len, sizeof dc23_cwd_len);
}

/* Run the parser against the accumulated wire. */
static dinit_client_result_t parse(char ***paths, size_t *count)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("socketpair");
        exit(1);
    }
    if (wlen > 0 && write(sv[1], wire, wlen) != (ssize_t)wlen) {
        perror("write");
        exit(1);
    }
    /* Half-close the fake daemon's end: a parser that reads beyond the reply it was given sees
     * end-of-file instead of blocking, while the client's own command write still succeeds. */
    shutdown(sv[1], SHUT_WR);

    dc23_ringbuf_t rbuf;
    if (!cpbuffer_init(&rbuf, 1024)) {
        printf("out of memory\n");
        exit(1);
    }
    dinit_client_result_t r = dinit_client_get_service_description_dirs(sv[0], &rbuf, paths, count);
    cpbuffer_free(&rbuf);
    close(sv[0]);
    close(sv[1]);
    reset_wire();
    return r;
}

static void free_paths(char **paths, size_t count)
{
    for (size_t i = 0; i < count; i++) free(paths[i]);
    free(paths);
}

int main(void)
{
    /* The client writes its command to the same socket pair; with the fake daemon's end closed
     * that write raises SIGPIPE, which would take the test down instead of the parser. */
    signal(SIGPIPE, SIG_IGN);

    char **paths;
    size_t count;

    /* 1. A well-formed reply: the fields add up to the size the header claims. */
    {
        const char *cwd = "/root";
        const char *a = "svc";
        const char *b = "/etc/dinit.d";
        uint32_t dc23_cwd_len = (uint32_t)strlen(cwd) + 1;
        uint32_t la = (uint32_t)strlen(a) + 1;
        uint32_t lb = (uint32_t)strlen(b) + 1;
        uint32_t total = 2 + 3 * sizeof(uint32_t) + dc23_cwd_len + (sizeof(uint32_t) + la)
                + (sizeof(uint32_t) + lb);
        w_header(total, 2, dc23_cwd_len);
        wstr(cwd);
        wbytes(&la, sizeof la);
        wstr(a);
        wbytes(&lb, sizeof lb);
        wstr(b);

        paths = nullptr;
        count = 0;
        dinit_client_result_t r = parse(&paths, &count);
        CHECK(r == DINIT_CLIENT_OK, "a well-formed reply must parse, got %d", (int)r);
        CHECK(count == 2, "two entries expected, got %zu", count);
        if (count == 2 && paths != nullptr) {
            CHECK(strcmp(paths[0], "/root/svc") == 0, "relative entry joins the cwd: %s", paths[0]);
            CHECK(strcmp(paths[1], "/etc/dinit.d") == 0, "absolute entry stays: %s", paths[1]);
        }
        if (paths != nullptr) free_paths(paths, count);
    }

    /* 2. A size smaller than the fixed header: nothing in it can be trusted. */
    {
        w_header(2 + 3 * sizeof(uint32_t) - 1, 0, 0);
        paths = nullptr;
        count = 0;
        dinit_client_result_t r = parse(&paths, &count);
        CHECK(r == DINIT_CLIENT_ERR_PROTOCOL, "an undersized header must be refused, got %d", (int)r);
        free_paths(paths, count);
    }

    /* 3. A cwd length that reaches past the advertised end. */
    {
        const char *cwd = "/root";
        uint32_t dc23_cwd_len = (uint32_t)strlen(cwd) + 1;
        w_header(2 + 3 * sizeof(uint32_t) + dc23_cwd_len - 1, 0, dc23_cwd_len);
        wstr(cwd);
        paths = nullptr;
        count = 0;
        dinit_client_result_t r = parse(&paths, &count);
        CHECK(r == DINIT_CLIENT_ERR_PROTOCOL, "an over-long cwd must be refused, got %d", (int)r);
        free_paths(paths, count);
    }

    /* 4. A count far larger than the packet could hold: refused before an allocation is made on
     * its word. The old parser would have asked calloc() for 0x40000000 pointers. */
    {
        const char *cwd = "/root";
        uint32_t dc23_cwd_len = (uint32_t)strlen(cwd) + 1;
        uint32_t total = 2 + 3 * sizeof(uint32_t) + dc23_cwd_len;
        w_header(total, 0x40000000u, dc23_cwd_len);
        wstr(cwd);
        paths = nullptr;
        count = 0;
        dinit_client_result_t r = parse(&paths, &count);
        CHECK(r == DINIT_CLIENT_ERR_PROTOCOL, "an impossible count must be refused, got %d", (int)r);
        free_paths(paths, count);
    }

    /* 5. A path length that reaches past the advertised end. */
    {
        const char *cwd = "/root";
        const char *a = "svc";
        uint32_t dc23_cwd_len = (uint32_t)strlen(cwd) + 1;
        uint32_t la = (uint32_t)strlen(a) + 1;
        /* The header claims one byte less than the entry really needs. */
        uint32_t total = 2 + 3 * sizeof(uint32_t) + dc23_cwd_len + sizeof(uint32_t) + la - 1;
        w_header(total, 1, dc23_cwd_len);
        wstr(cwd);
        wbytes(&la, sizeof la);
        wstr(a);
        paths = nullptr;
        count = 0;
        dinit_client_result_t r = parse(&paths, &count);
        CHECK(r == DINIT_CLIENT_ERR_PROTOCOL, "an over-long entry must be refused, got %d", (int)r);
        free_paths(paths, count);
    }

    /* 6. A reply that ends early: the parser must land exactly on the advertised end, because
     * bytes it does not consume would be read as the start of the next reply. */
    {
        const char *cwd = "/root";
        uint32_t dc23_cwd_len = (uint32_t)strlen(cwd) + 1;
        uint32_t total = 2 + 3 * sizeof(uint32_t) + dc23_cwd_len + 8;
        w_header(total, 0, dc23_cwd_len);
        wstr(cwd);
        paths = nullptr;
        count = 0;
        dinit_client_result_t r = parse(&paths, &count);
        CHECK(r == DINIT_CLIENT_ERR_PROTOCOL, "an unclaimed tail must be refused, got %d", (int)r);
        free_paths(paths, count);
    }

    printf("%d checks, %d failures\n", checks, dc23_failed);
    return dc23_failed == 0 ? 0 : 1;
}
