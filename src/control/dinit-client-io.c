/* dinit-client-io: the blocking socket operations every client tool needs.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 *
 * Split from dinit-client.c so that `shutdown`, which talks to the control socket but has no
 * business pulling in the environment layer, can link the I/O half alone. Each operation exists
 * once: the result-based form for the tools that report, and the exit-based form for the tools
 * that have nowhere to report to.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mconfig.h>
#include <core/c23_ext.h>
#include <core/cpbuffer.h>
#include <service/service-constants.h>
#include <control/control-datatypes.h>
#include <control/control-cmds.h>
#include <control/dinit-client.h>

/* --------------------------------------------------------------------------
 * Reads
 * -------------------------------------------------------------------------- */

dinit_client_read_t dinit_client_read_some(cpbuffer_t *buf, int fd)
{
    for (;;) {
        int r = cpbuffer_fill(buf, fd);
        if (r > 0) return DINIT_CLIENT_READ_OK;
        if (r < 0 && errno == EINTR) continue;
        return r == 0 ? DINIT_CLIENT_READ_EOF : DINIT_CLIENT_READ_ERROR;
    }
}

dinit_client_read_t dinit_client_read_to(cpbuffer_t *buf, int fd, unsigned rlength)
{
    for (;;) {
        int r = cpbuffer_fill_to(buf, fd, rlength);
        if (r > 0) return DINIT_CLIENT_READ_OK;
        if (r < 0 && errno == EINTR) continue;
        return r == 0 ? DINIT_CLIENT_READ_EOF : DINIT_CLIENT_READ_ERROR;
    }
}

/* Ensure at least one byte is buffered. */
static dinit_client_result_t wait_for_reply(cpbuffer_t *rbuffer, int fd)
{
    if (rbuffer->length == 0
            && dinit_client_read_some(rbuffer, fd) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }
    return DINIT_CLIENT_OK;
}

/* Read and discard count bytes, then leave exactly the byte after them buffered, so the caller
 * can peek at what comes next. Bounded by the buffer on purpose: an environment-event payload
 * may be up to UINT16_MAX bytes and will not fit in the caller's receive buffer. */
static dinit_client_result_t skip_bytes(cpbuffer_t *rbuffer, int fd, unsigned count)
{
    while (count > 0) {
        unsigned chunk = (count < 256) ? count : 256;
        if (dinit_client_read_to(rbuffer, fd, chunk) != DINIT_CLIENT_READ_OK) {
            return DINIT_CLIENT_ERR_READ;
        }
        cpbuffer_consume(rbuffer, chunk);
        count -= chunk;
    }
    return dinit_client_read_to(rbuffer, fd, 1) == DINIT_CLIENT_READ_OK
            ? DINIT_CLIENT_OK : DINIT_CLIENT_ERR_READ;
}

dinit_client_reply_t dinit_client_wait_reply(int fd, cpbuffer_t *rbuffer)
{
    if (dinit_client_read_to(rbuffer, fd, 1) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_REPLY_CLOSED;
    }
    if ((unsigned char)cpbuffer_char_at(rbuffer, 0) == (unsigned char)CP_RPLY_OOM) {
        return DINIT_CLIENT_REPLY_OOM;
    }

    while ((unsigned char)cpbuffer_char_at(rbuffer, 0) >= 100) {
        if (dinit_client_read_to(rbuffer, fd, 2) != DINIT_CLIENT_READ_OK) {
            return DINIT_CLIENT_REPLY_FAILED;
        }
        unsigned pkt_type = (unsigned char)cpbuffer_char_at(rbuffer, 0);
        unsigned pktlen = (unsigned char)cpbuffer_char_at(rbuffer, 1);
        if (pktlen < 2) {
            return DINIT_CLIENT_REPLY_FAILED;
        }
        cpbuffer_consume(rbuffer, 1);

        /* Bytes of the packet that follow the type byte. For every information packet except
         * the environment event the length byte counts the whole packet. */
        unsigned body = pktlen - 1;
        if (pkt_type == (unsigned)CP_INFO_ENVEVENT) {
            /* The environment event's length byte counts only the fixed part -- type, length,
             * overridden flag, length field -- and the NAME=VALUE payload, sized by that field,
             * trails it. Skipping just `pktlen` bytes would leave the payload in the buffer,
             * and the reply would then be read from inside the variable. */
            if (pktlen < 3 + (unsigned)sizeof(dinit_envvar_len_t)) {
                return DINIT_CLIENT_REPLY_FAILED;
            }
            if (dinit_client_read_to(rbuffer, fd, pktlen) != DINIT_CLIENT_READ_OK) {
                return DINIT_CLIENT_REPLY_FAILED;
            }
            dinit_envvar_len_t envlen = 0;
            cpbuffer_extract(rbuffer, &envlen, 2, sizeof envlen);
            /* The payload is sized by envlen and the server allows up to UINT16_MAX bytes,
             * while clients typically use a 1024-byte buffer: requiring the whole event to be
             * buffered fails with ENOBUFS on a perfectly valid packet. Drop the header and
             * stream the payload past in chunks instead. */
            cpbuffer_consume(rbuffer, pktlen - 1);
            if (skip_bytes(rbuffer, fd, (unsigned)envlen) != DINIT_CLIENT_OK) {
                return DINIT_CLIENT_REPLY_FAILED;
            }
            continue;
        }

        /* Read one byte past the packet: the loop condition peeks at it to tell whether another
         * information packet follows before the reply. */
        if (dinit_client_read_to(rbuffer, fd, body + 1) != DINIT_CLIENT_READ_OK) {
            return DINIT_CLIENT_REPLY_FAILED;
        }
        cpbuffer_consume(rbuffer, body);
    }
    return DINIT_CLIENT_REPLY_OK;
}

static void report_read_failure(const char *appname, dinit_client_read_t status)
{
    if (status == DINIT_CLIENT_READ_EOF) {
        fprintf(stderr, "%s: control socket read failure or protocol error\n", appname);
    } else {
        fprintf(stderr, "%s: control socket read failure: %s\n", appname, strerror(errno));
    }
    exit(1);
}

void dinit_client_fill_to(const char *appname, cpbuffer_t *buf, int fd, unsigned rlength)
{
    dinit_client_read_t status = dinit_client_read_to(buf, fd, rlength);
    if (status != DINIT_CLIENT_READ_OK) {
        report_read_failure(appname, status);
    }
}

void dinit_client_fill_some(const char *appname, cpbuffer_t *buf, int fd)
{
    dinit_client_read_t status = dinit_client_read_some(buf, fd);
    if (status != DINIT_CLIENT_READ_OK) {
        report_read_failure(appname, status);
    }
}

void dinit_client_wait_for_reply(const char *appname, cpbuffer_t *rbuffer, int fd)
{
    switch (dinit_client_wait_reply(fd, rbuffer)) {
    case DINIT_CLIENT_REPLY_OK:
        return;
    case DINIT_CLIENT_REPLY_CLOSED:
        report_read_failure(appname, DINIT_CLIENT_READ_EOF);
        break;
    case DINIT_CLIENT_REPLY_FAILED:
        report_read_failure(appname, DINIT_CLIENT_READ_ERROR);
        break;
    case DINIT_CLIENT_REPLY_OOM:
        fprintf(stderr, "%s: the daemon is out of memory\n", appname);
        break;
    }
    exit(1);
}

/* --------------------------------------------------------------------------
 * Writes
 * -------------------------------------------------------------------------- */

int dinit_client_write_all(int fd, const void *buf, int count)
{
    const char *cbuf = (const char *)buf;
    int w = 0;
    while (count > 0) {
        ssize_t r = write(fd, cbuf, (size_t)count);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        w += (int)r;
        cbuf += r;
        count -= (int)r;
    }
    return w;
}

void dinit_client_write_all_x(const char *appname, int fd, const void *buf, int count)
{
    if (dinit_client_write_all(fd, buf, count) < 0) {
        fprintf(stderr, "%s: control socket write error: %s\n", appname, strerror(errno));
        exit(1);
    }
}

/* --------------------------------------------------------------------------
 * Protocol version negotiation
 * -------------------------------------------------------------------------- */

dinit_client_result_t dinit_client_check_protocol_version(int minversion, int maxversion,
        cpbuffer_t *rbuffer, int fd, uint16_t *out_version)
{
    char buf[1] = { (char)CP_CMD_QUERYVERSION };
    if (dinit_client_write_all(fd, buf, 1) < 0) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    dinit_client_result_t r = wait_for_reply(rbuffer, fd);
    if (r != DINIT_CLIENT_OK) return r;

    if ((unsigned char)cpbuffer_char_at(rbuffer, 0) != (unsigned char)CP_RPLY_CPVERSION) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    const unsigned rbufsize = 1 + 2 * sizeof(uint16_t);
    if (dinit_client_read_to(rbuffer, fd, rbufsize) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }

    uint16_t rminversion;
    uint16_t cpversion;
    cpbuffer_extract(rbuffer, &rminversion, 1, sizeof(uint16_t));
    cpbuffer_extract(rbuffer, &cpversion, 1 + sizeof(uint16_t), sizeof(uint16_t));
    cpbuffer_consume(rbuffer, rbufsize);

    if (rminversion > (uint16_t)maxversion) {
        return DINIT_CLIENT_ERR_TOO_OLD_CLIENT;
    }
    if (cpversion < (uint16_t)minversion) {
        return DINIT_CLIENT_ERR_TOO_OLD_SERVER;
    }

    if (out_version != nullptr) *out_version = cpversion;
    return DINIT_CLIENT_OK;
}

uint16_t dinit_client_check_version(const char *appname, int minversion, int maxversion,
        cpbuffer_t *rbuffer, int fd)
{
    uint16_t version = 0;
    switch (dinit_client_check_protocol_version(minversion, maxversion, rbuffer, fd, &version)) {
    case DINIT_CLIENT_OK:
        return version;
    case DINIT_CLIENT_ERR_TOO_OLD_CLIENT:
        fprintf(stderr, "%s: too old (daemon reports newer protocol version)\n", appname);
        break;
    case DINIT_CLIENT_ERR_TOO_OLD_SERVER:
        fprintf(stderr, "%s: daemon too old or protocol error\n", appname);
        break;
    case DINIT_CLIENT_ERR_WRITE:
        fprintf(stderr, "%s: control socket write error: %s\n", appname, strerror(errno));
        break;
    case DINIT_CLIENT_ERR_PROTOCOL:
        fprintf(stderr, "%s: control socket protocol error\n", appname);
        break;
    case DINIT_CLIENT_ERR_READ:
        fprintf(stderr, "%s: control socket read failure or protocol error\n", appname);
        break;
    default:
        fprintf(stderr, "%s: control socket protocol error\n", appname);
        break;
    }
    exit(1);
}

/* --------------------------------------------------------------------------
 * Load / find service
 * -------------------------------------------------------------------------- */

/* One LOADSERVICE (or FINDSERVICE) exchange. The reply that carries a record is
 * type(1) + state(1) + handle + target-state(1); the failure replies are a single byte.
 * All of them are consumed here: the caller reuses the buffer for its next request, and a
 * leftover byte would be read back as that request's reply. */
dinit_client_result_t dinit_client_load_service(int socknum, cpbuffer_t *rbuffer, const char *name,
        bool find_only, dinit_handle_t *out_handle, service_state_t *out_state)
{
    size_t namelen = strlen(name);
    if (namelen > UINT16_MAX) {
        return DINIT_CLIENT_ERR_NAME_TOO_LONG;
    }
    dinit_srvname_len_t wire_len = (dinit_srvname_len_t)namelen;

    char hdr[1 + sizeof wire_len];
    hdr[0] = (char)(find_only ? CP_CMD_FINDSERVICE : CP_CMD_LOADSERVICE);
    memcpy(hdr + 1, &wire_len, sizeof wire_len);
    if (dinit_client_write_all(socknum, hdr, (int)sizeof hdr) < 0
            || dinit_client_write_all(socknum, name, (int)namelen) < 0) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    /* The reply may be preceded by information packets when the client is listening, and the
     * daemon answers with CP_RPLY_OOM when it cannot allocate the record. */
    switch (dinit_client_wait_reply(socknum, rbuffer)) {
    case DINIT_CLIENT_REPLY_OK:
        break;
    case DINIT_CLIENT_REPLY_OOM:
        return DINIT_CLIENT_ERR_OOM;
    case DINIT_CLIENT_REPLY_CLOSED:
    case DINIT_CLIENT_REPLY_FAILED:
        return DINIT_CLIENT_ERR_READ;
    }

    unsigned char reply = (unsigned char)cpbuffer_char_at(rbuffer, 0);
    switch (reply) {
    case CP_RPLY_SERVICERECORD: {
        const unsigned pktlen = 2 + (unsigned)sizeof(dinit_handle_t) + 1;
        if (dinit_client_read_to(rbuffer, socknum, pktlen) != DINIT_CLIENT_READ_OK) {
            return DINIT_CLIENT_ERR_READ;
        }
        /* The state is one wire byte but service_state_t is an enum: extracting straight into
         * it would set only the low byte and leave the rest indeterminate. */
        unsigned char state_byte = 0;
        cpbuffer_extract(rbuffer, &state_byte, 1, 1);
        cpbuffer_extract(rbuffer, out_handle, 2, sizeof(dinit_handle_t));
        cpbuffer_consume(rbuffer, pktlen);
        if (out_state != nullptr) *out_state = (service_state_t)state_byte;
        return DINIT_CLIENT_OK;
    }
    case CP_RPLY_NOSERVICE:
        cpbuffer_consume(rbuffer, 1);
        return DINIT_CLIENT_ERR_NOSERVICE;
    case CP_RPLY_SERVICE_DESC_ERR:
        cpbuffer_consume(rbuffer, 1);
        return DINIT_CLIENT_ERR_SERVICE_DESC;
    case CP_RPLY_SERVICE_LOAD_ERR:
        cpbuffer_consume(rbuffer, 1);
        return DINIT_CLIENT_ERR_SERVICE_LOAD;
    case CP_RPLY_BADREQ:
        cpbuffer_consume(rbuffer, 1);
        return DINIT_CLIENT_ERR_BADREQ;
    default:
        return DINIT_CLIENT_ERR_PROTOCOL;
    }
}
