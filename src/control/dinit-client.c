/* dinit-client: common client routines for communicating with a dinit daemon.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 *
 * Every routine reports failures as a dinit_client_result_t; the callers map the result onto
 * their own diagnostics.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>

#include <mconfig.h>
#include <core/c23_ext.h>
#include <core/cpbuffer.h>
#include <core/dinit-util.h>
#include <env/dinit-env.h>
#include <service/service-constants.h>
#include <control/control-datatypes.h>
#include <control/control-cmds.h>
#include <control/dinit-client.h>

/* An owned NUL-terminated string vector with an explicit element count (the
 * array is calloc'd to path_entries and not nullptr-terminated). */
typedef struct strv_owned {
    char **items;
    size_t count;
} strv_owned_t;

/* Destructor for the owned vector above. */
c23_always_inline void c23_strv_cleanup(void *p)
{
    strv_owned_t *v = (strv_owned_t *)p;
    for (size_t k = 0; k < v->count; k++) free(v->items[k]);
    free(v->items);
}
#define _cleanup_strv_ c23_cleanup(c23_strv_cleanup) __attribute__((unused))


/* --------------------------------------------------------------------------
 * Blocking I/O helpers
 * -------------------------------------------------------------------------- */

static bool write_all_raw(int fd, const void *buf, size_t count)
{
    const char *p = (const char *)buf;
    while (count > 0) {
        ssize_t n = write(fd, p, count);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        count -= (size_t)n;
    }
    return true;
}

/* cpbuffer's fill helpers pass the read() result through, so a signal arriving mid-read shows
 * up as -1/EINTR. A signal is not a transport failure; retry instead of reporting the daemon as
 * gone. */
static int fill_retry(cpbuffer_t *buf, int fd)
{
    for (;;) {
        int r = cpbuffer_fill(buf, fd);
        if (r != -1 || errno != EINTR) return r;
    }
}

static int fill_to_retry(cpbuffer_t *buf, int fd, unsigned rlength)
{
    for (;;) {
        int r = cpbuffer_fill_to(buf, fd, rlength);
        if (r != -1 || errno != EINTR) return r;
    }
}

/* Ensure at least one byte is buffered. */
static dinit_client_result_t wait_for_reply(cpbuffer_t *rbuffer, int fd)
{
    if (rbuffer->length == 0) {
        if (fill_retry(rbuffer, fd) < 1) {
            return DINIT_CLIENT_ERR_READ;
        }
    }
    return DINIT_CLIENT_OK;
}

dinit_client_reply_t dinit_client_wait_reply(int fd, cpbuffer_t *rbuffer)
{
    if (fill_to_retry(rbuffer, fd, 1) < 1) {
        return DINIT_CLIENT_REPLY_CLOSED;
    }
    if ((unsigned char)cpbuffer_char_at(rbuffer, 0) == (unsigned char)CP_RPLY_OOM) {
        return DINIT_CLIENT_REPLY_OOM;
    }

    while ((unsigned char)cpbuffer_char_at(rbuffer, 0) >= 100) {
        if (fill_to_retry(rbuffer, fd, 2) < 1) return DINIT_CLIENT_REPLY_FAILED;
        unsigned pktlen = (unsigned char)cpbuffer_char_at(rbuffer, 1);
        cpbuffer_consume(rbuffer, 1);
        if (fill_to_retry(rbuffer, fd, pktlen) < 1) return DINIT_CLIENT_REPLY_FAILED;
        cpbuffer_consume(rbuffer, pktlen - 1);
    }
    return DINIT_CLIENT_REPLY_OK;
}

/* Same, as a result code for the request routines below. */
static dinit_client_result_t wait_for_reply_skip_info(cpbuffer_t *rbuffer, int fd)
{
    switch (dinit_client_wait_reply(fd, rbuffer)) {
    case DINIT_CLIENT_REPLY_OK:
        return DINIT_CLIENT_OK;
    case DINIT_CLIENT_REPLY_OOM:
        return DINIT_CLIENT_ERR_OOM;
    case DINIT_CLIENT_REPLY_CLOSED:
    case DINIT_CLIENT_REPLY_FAILED:
        return DINIT_CLIENT_ERR_READ;
    }
    return DINIT_CLIENT_ERR_READ;
}

/* --------------------------------------------------------------------------
 * Protocol version negotiation
 * -------------------------------------------------------------------------- */

/* Query and validate the control protocol version; on success stores it in *out_version. */
dinit_client_result_t dinit_client_check_protocol_version(int minversion, int maxversion, cpbuffer_t *rbuffer,
        int fd, uint16_t *out_version)
{
    char buf[1] = { (char)CP_CMD_QUERYVERSION };
    if (!write_all_raw(fd, buf, 1)) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    dinit_client_result_t r = wait_for_reply(rbuffer, fd);
    if (r != DINIT_CLIENT_OK) return r;

    if ((unsigned char)cpbuffer_char_at(rbuffer, 0) != (unsigned char)CP_RPLY_CPVERSION) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    const unsigned rbufsize = 1 + 2 * sizeof(uint16_t);
    if (fill_to_retry(rbuffer, fd, rbufsize) < 1) {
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

/* --------------------------------------------------------------------------
 * Environment retrieval
 * -------------------------------------------------------------------------- */

/* Fetch the daemon's environment into menv (GETALLENV). */
dinit_client_result_t dinit_client_get_remote_env(int csfd, cpbuffer_t *rbuffer, environment_t *menv)
{
    char buf[2] = { (char)CP_CMD_GETALLENV, 0 };
    if (!write_all_raw(csfd, buf, 2)) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    dinit_client_result_t r = wait_for_reply(rbuffer, csfd);
    if (r != DINIT_CLIENT_OK) return r;

    if ((unsigned char)cpbuffer_char_at(rbuffer, 0) != (unsigned char)CP_RPLY_ALLENV) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    const unsigned allenv_hdr_size = 1 + sizeof(size_t);
    if (fill_to_retry(rbuffer, csfd, allenv_hdr_size) < 1) {
        return DINIT_CLIENT_ERR_READ;
    }

    size_t data_size;
    cpbuffer_extract(rbuffer, &data_size, 1, sizeof(size_t));
    cpbuffer_consume(rbuffer, allenv_hdr_size);

    if (data_size == 0) return DINIT_CLIENT_OK;

    if (rbuffer->length == 0) {
        if (fill_retry(rbuffer, csfd) < 1) return DINIT_CLIENT_ERR_READ;
    }

    _cleanup_ha_string_ ha_string_t env_var;
    ha_string_init(&env_var);

    while (data_size > 0) {
        char *base = cpbuffer_get_ptr(rbuffer, 0);
        unsigned contig_len = cpbuffer_get_contiguous_length(rbuffer, base);
        unsigned check_len = (size_t)contig_len < data_size ? contig_len : (unsigned)data_size;

        bool found = false;
        for (unsigned i = 0; i < check_len; i++) {
            if (base[i] == '\0') {
                if (!ha_string_append_parts(&env_var, base, i)) {
                    return DINIT_CLIENT_ERR_NOMEM;
                }
                cpbuffer_consume(rbuffer, i + 1);
                data_size -= i + 1;

                if (!environment_set_var(menv, ha_string_cstr(&env_var), false)) {
                    return DINIT_CLIENT_ERR_NOMEM;
                }
                ha_string_clear(&env_var);
                found = true;
                break;
            }
        }

        if (!found) {
            if (!ha_string_append_parts(&env_var, base, check_len)) {
                return DINIT_CLIENT_ERR_NOMEM;
            }
            cpbuffer_consume(rbuffer, check_len);
            data_size -= check_len;

            if (data_size == 0) {
                /* Variable longer than the advertised data size: malformed packet. */
                return DINIT_CLIENT_ERR_PROTOCOL;
            }
        }
        else if (data_size == 0) {
            break;
        }

        if (rbuffer->length == 0) {
            if (fill_retry(rbuffer, csfd) < 1) {
                return DINIT_CLIENT_ERR_READ;
            }
        }
    }

    return DINIT_CLIENT_OK;
}

/* --------------------------------------------------------------------------
 * Service description directories (QUERY_LOAD_MECH)
 * -------------------------------------------------------------------------- */

/* Read exactly n bytes into a newly allocated NUL-terminated string (the receive buffer can be
 * smaller than a path, so this loops). */
static char *read_exact_string(int fd, cpbuffer_t *rbuffer, uint32_t n)
{
    size_t alloc_size;
    if (ckd_add(&alloc_size, (size_t)n, 1)) return nullptr;
    _cleanup_free_ char *out = (char *)malloc(alloc_size);
    if (out == nullptr) return nullptr;

    uint32_t got = 0;
    while (got < n) {
        unsigned avail = rbuffer->length;
        if (avail == 0) {
            if (fill_retry(rbuffer, fd) < 1) {
                return nullptr;
            }
            avail = rbuffer->length;
        }
        unsigned take = (n - got) < avail ? (n - got) : avail;
        memcpy(out + got, cpbuffer_get_ptr(rbuffer, 0), take);
        cpbuffer_consume(rbuffer, take);
        got += take;
    }
    out[n] = '\0';
    char *result = out;
    out = nullptr;   /* ownership transferred */
    return result;
}

/* Ask the daemon which service description directories it uses.  On success *out_paths holds
 * *out_count absolute paths (caller frees each entry and the array). */
dinit_client_result_t dinit_client_get_service_description_dirs(int socknum, cpbuffer_t *rbuffer,
        char ***out_paths, size_t *out_count)
{
    char cmd = (char)CP_CMD_QUERY_LOAD_MECH;
    if (!write_all_raw(socknum, &cmd, 1)) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    dinit_client_result_t r = wait_for_reply(rbuffer, socknum);
    if (r != DINIT_CLIENT_OK) return r;

    if ((unsigned char)cpbuffer_char_at(rbuffer, 0) != (unsigned char)CP_RPLY_LOADER_MECH) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    if (fill_to_retry(rbuffer, socknum, 2 + sizeof(uint32_t)) < 1) {
        return DINIT_CLIENT_ERR_READ;
    }

    if ((unsigned char)cpbuffer_get_char(rbuffer, 1) != (unsigned char)SSET_TYPE_DIRLOAD) {
        return DINIT_CLIENT_ERR_UNKNOWN_SD_CONF;
    }

    uint32_t pktsize;
    cpbuffer_extract(rbuffer, &pktsize, 2, sizeof(uint32_t));

    if (fill_to_retry(rbuffer, socknum, 2 + sizeof(uint32_t) * 3) < 1) {
        return DINIT_CLIENT_ERR_READ;
    }

    uint32_t path_entries;
    uint32_t cwd_len;
    cpbuffer_extract(rbuffer, &path_entries, 2 + sizeof(uint32_t), sizeof(uint32_t));
    cpbuffer_extract(rbuffer, &cwd_len, 2 + sizeof(uint32_t) * 2, sizeof(uint32_t));
    cpbuffer_consume(rbuffer, 2 + sizeof(uint32_t) * 3);

    _cleanup_free_ char *cwd = read_exact_string(socknum, rbuffer, cwd_len);
    if (cwd == nullptr) return DINIT_CLIENT_ERR_NOMEM;

    _cleanup_strv_ strv_owned_t owned = {0};
    if (path_entries > 0) {
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)path_entries, sizeof(char *))) {
            return DINIT_CLIENT_ERR_NOMEM;
        }
        owned.items = (char **)calloc(1, bytes);
        if (owned.items == nullptr) return DINIT_CLIENT_ERR_NOMEM;
    }

    for (uint32_t i = 0; i < path_entries; i++) {
        if (fill_to_retry(rbuffer, socknum, sizeof(uint32_t)) < 1) {
            return DINIT_CLIENT_ERR_READ;
        }
        uint32_t plen;
        cpbuffer_extract(rbuffer, &plen, 0, sizeof(uint32_t));
        cpbuffer_consume(rbuffer, sizeof(uint32_t));

        _cleanup_free_ char *rel = read_exact_string(socknum, rbuffer, plen);
        if (rel == nullptr) return DINIT_CLIENT_ERR_NOMEM;
        if (rel[0] == '\0') return DINIT_CLIENT_ERR_PROTOCOL;
        if (rel[0] != '/' && cwd[0] == '\0') return DINIT_CLIENT_ERR_UNKNOWN_SD_CONF;

        char *full = combine_paths_cstr(cwd, rel);
        if (full == nullptr) return DINIT_CLIENT_ERR_NOMEM;
        owned.items[owned.count++] = full;
    }

    *out_paths = owned.items;
    *out_count = owned.count;
    owned.items = nullptr;   /* ownership transferred */
    owned.count = 0;
    return DINIT_CLIENT_OK;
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
    if (!write_all_raw(socknum, hdr, sizeof hdr) || !write_all_raw(socknum, name, namelen)) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    dinit_client_result_t r = wait_for_reply_skip_info(rbuffer, socknum);
    if (r != DINIT_CLIENT_OK) return r;

    unsigned char reply = (unsigned char)cpbuffer_char_at(rbuffer, 0);
    switch (reply) {
    case CP_RPLY_SERVICERECORD: {
        const unsigned pktlen = 2 + (unsigned)sizeof(dinit_handle_t) + 1;
        if (fill_to_retry(rbuffer, socknum, pktlen) < 1) {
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
