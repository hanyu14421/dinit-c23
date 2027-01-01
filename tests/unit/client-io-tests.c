/* client-io-tests.c - skipping information packets while waiting for a reply.
 *
 * A client tool may receive information packets before the reply it is waiting for: the daemon
 * queues them on the same connection. Each one must be skipped whole. The environment event is
 * the single packet whose length byte does not cover the whole packet -- it counts the fixed
 * part only, and the NAME=VALUE payload that follows is sized by a field inside the fixed part
 * -- so a one-size-fits-all skip leaves payload bytes where the reply is expected.
 *
 * A socketpair stands in for the daemon: the test end is written to, the client end is handed
 * to dinit_client_wait_reply().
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
#include <sys/socket.h>
#include <unistd.h>

#include "core/cpbuffer.h"
#include "control/control-cmds.h"
#include "control/control-datatypes.h"
#include "control/dinit-client.h"

static int checks;
static int dc23_failed;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        dc23_failed++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Everything the fake daemon is to send, in order. */
static char wire[2048];
static unsigned wlen;

static void wbyte(unsigned v)
{
    wire[wlen++] = (char)v;
}

static void wbytes(const void *p, size_t n)
{
    memcpy(wire + wlen, p, n);
    wlen += n;
}

/* Service event: type, total length, handle, event, status. The status size only has to be
 * self-consistent: what is under test is the arithmetic that skips the packet. */
static void w_service_event(unsigned dc23_handle)
{
    static const unsigned char status[4] = { 0xA5, 0x5A, 0x01, 0x02 };
    unsigned total = 3 + sizeof(dinit_handle_t) + sizeof status;
    wbyte(CP_INFO_SERVICEEVENT);
    wbyte(total);
    wbytes(&dc23_handle, sizeof(dinit_handle_t));
    wbyte(1);
    wbytes(status, sizeof status);
}

/* Environment event in the shape the daemon sends it: the length byte covers the fixed part
 * (type, length, overridden flag, length field), and the payload with its terminating NUL
 * follows, sized by that field. */
static void w_env_event(const char *dc23_var_and_val)
{
    unsigned len = (unsigned)strlen(dc23_var_and_val) + 1;
    dinit_envvar_len_t wire_len = (dinit_envvar_len_t)len;
    wbyte(CP_INFO_ENVEVENT);
    wbyte(3 + sizeof(dinit_envvar_len_t));
    wbyte(0);
    wbytes(&wire_len, sizeof wire_len);
    wbytes(dc23_var_and_val, len);
}

/* Send the accumulated wire to a fresh socketpair and wait for the reply. */
static dinit_client_reply_t exchange(dc23_ringbuf_t *rbuf)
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
    dinit_client_reply_t r = dinit_client_wait_reply(sv[0], rbuf);
    close(sv[0]);
    close(sv[1]);
    wlen = 0;
    return r;
}

/* The reply is what the caller sees next, untouched by whatever preceded it. */
static void check_reply_is_ack(dc23_ringbuf_t *rbuf)
{
    CHECK(rbuf->length >= 1);
    if (rbuf->length >= 1) {
        CHECK((unsigned char)cpbuffer_char_at(rbuf, 0) == (unsigned char)CP_RPLY_ACK);
    }
    cpbuffer_reset(rbuf);
}

int main(void)
{
    dc23_ringbuf_t rbuf;
    if (!cpbuffer_init(&rbuf, 4096)) {
        printf("out of memory\n");
        return 1;
    }

    /* 1. A bare reply. */
    wbyte(CP_RPLY_ACK);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
    check_reply_is_ack(&rbuf);

    /* 2. Service events before the reply. */
    w_service_event(7);
    w_service_event(7);
    w_service_event(9);
    wbyte(CP_RPLY_ACK);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
    check_reply_is_ack(&rbuf);

    /* 3. Environment events before the reply: the payload must not be mistaken for the reply. */
    w_env_event("PATH=/usr/local/bin:/usr/bin:/bin");
    w_env_event("HOME=/root");
    wbyte(CP_RPLY_ACK);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
    check_reply_is_ack(&rbuf);

    /* 4. A payload of maximum size (the daemon caps it there to keep the packet under 256). */
    char big[253];
    memset(big, 'V', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    big[0] = 'B';
    big[1] = 'I';
    big[2] = 'G';
    big[3] = '=';
    w_env_event(big);
    wbyte(CP_RPLY_ACK);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
    check_reply_is_ack(&rbuf);

    /* 5. A payload whose second byte looks like a packet type: skipping short would leave a
     * byte >= 100 there, and the loop would go on consuming the reply as a packet body. */
    {
        static const char hostile[] = { 'A', (char)200, '=', '1', '\0' };
        w_env_event(hostile);
        wbyte(CP_RPLY_ACK);
        CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
        check_reply_is_ack(&rbuf);
    }

    /* 6. Mixed information packets, including a service event *after* an environment event. */
    w_service_event(3);
    w_env_event("LANG=C");
    w_service_event(4);
    w_env_event("TZ=UTC");
    wbyte(CP_RPLY_ACK);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
    check_reply_is_ack(&rbuf);

    /* 7. Bytes after the reply belong to the caller and are not consumed. */
    wbyte(CP_RPLY_ACK);
    wbyte('Z');
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_OK);
    CHECK(rbuf.length == 2);
    CHECK(rbuf.length == 2 && cpbuffer_char_at(&rbuf, 1) == 'Z');
    cpbuffer_reset(&rbuf);

    /* 8. A truncated environment event header is a protocol error, not something to skip. */
    wbyte(CP_INFO_ENVEVENT);
    wbyte(3);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_FAILED);
    cpbuffer_reset(&rbuf);

    /* 9. So is a packet that claims to be one byte long. */
    wbyte(CP_INFO_SERVICEEVENT);
    wbyte(1);
    CHECK(exchange(&rbuf) == DINIT_CLIENT_REPLY_FAILED);
    cpbuffer_reset(&rbuf);

    cpbuffer_free(&rbuf);
    printf("%d checks, %d failures\n", checks, dc23_failed);
    return dc23_failed == 0 ? 0 : 1;
}
