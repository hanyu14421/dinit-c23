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
 * Environment retrieval
 * -------------------------------------------------------------------------- */

/* Fetch the daemon's environment into menv (GETALLENV). */
dinit_client_result_t dinit_client_get_remote_env(int csfd, dc23_ringbuf_t *dc23_rbuffer, dc23_envctx_t *menv)
{
    char buf[2] = { (char)CP_CMD_GETALLENV, 0 };
    if (dinit_client_write_all(csfd, buf, 2) < 0) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    if (dc23_rbuffer->length == 0
            && dinit_client_read_some(dc23_rbuffer, csfd) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }

    if ((unsigned char)cpbuffer_char_at(dc23_rbuffer, 0) != (unsigned char)CP_RPLY_ALLENV) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    const unsigned dc23_allenv_hdr_size = 1 + sizeof(size_t);
    if (dinit_client_read_to(dc23_rbuffer, csfd, dc23_allenv_hdr_size) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }

    size_t dc23_data_size;
    cpbuffer_extract(dc23_rbuffer, &dc23_data_size, 1, sizeof(size_t));
    cpbuffer_consume(dc23_rbuffer, dc23_allenv_hdr_size);

    if (dc23_data_size == 0) return DINIT_CLIENT_OK;

    if (dc23_rbuffer->length == 0) {
        if (dinit_client_read_some(dc23_rbuffer, csfd) != DINIT_CLIENT_READ_OK) return DINIT_CLIENT_ERR_READ;
    }

    _cleanup_ha_string_ dc23_dynstr_t dc23_env_var;
    ha_string_init(&dc23_env_var);

    while (dc23_data_size > 0) {
        char *base = cpbuffer_get_ptr(dc23_rbuffer, 0);
        unsigned dc23_contig_len = cpbuffer_get_contiguous_length(dc23_rbuffer, base);
        unsigned dc23_check_len = (size_t)dc23_contig_len < dc23_data_size ? dc23_contig_len : (unsigned)dc23_data_size;

        bool found = false;
        for (unsigned i = 0; i < dc23_check_len; i++) {
            if (base[i] == '\0') {
                if (!ha_string_append_parts(&dc23_env_var, base, i)) {
                    return DINIT_CLIENT_ERR_NOMEM;
                }
                cpbuffer_consume(dc23_rbuffer, i + 1);
                dc23_data_size -= i + 1;

                if (!environment_set_var(menv, ha_string_cstr(&dc23_env_var), false)) {
                    return DINIT_CLIENT_ERR_NOMEM;
                }
                ha_string_clear(&dc23_env_var);
                found = true;
                break;
            }
        }

        if (!found) {
            if (!ha_string_append_parts(&dc23_env_var, base, dc23_check_len)) {
                return DINIT_CLIENT_ERR_NOMEM;
            }
            cpbuffer_consume(dc23_rbuffer, dc23_check_len);
            dc23_data_size -= dc23_check_len;

            if (dc23_data_size == 0) {
                /* Variable longer than the advertised data size: malformed packet. */
                return DINIT_CLIENT_ERR_PROTOCOL;
            }
        }
        else if (dc23_data_size == 0) {
            break;
        }

        if (dc23_rbuffer->length == 0) {
            if (dinit_client_read_some(dc23_rbuffer, csfd) != DINIT_CLIENT_READ_OK) {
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
static char *read_exact_string(int fd, dc23_ringbuf_t *dc23_rbuffer, uint32_t n)
{
    size_t alloc_size;
    if (ckd_add(&alloc_size, (size_t)n, 1)) return nullptr;
    _cleanup_free_ char *out = (char *)malloc(alloc_size);
    if (out == nullptr) return nullptr;

    uint32_t got = 0;
    while (got < n) {
        unsigned avail = dc23_rbuffer->length;
        if (avail == 0) {
            if (dinit_client_read_some(dc23_rbuffer, fd) != DINIT_CLIENT_READ_OK) {
                return nullptr;
            }
            avail = dc23_rbuffer->length;
        }
        unsigned take = (n - got) < avail ? (n - got) : avail;
        memcpy(out + got, cpbuffer_get_ptr(dc23_rbuffer, 0), take);
        cpbuffer_consume(dc23_rbuffer, take);
        got += take;
    }
    out[n] = '\0';
    char *result = out;
    out = nullptr;   /* ownership transferred */
    return result;
}

/* Ask the daemon which service description directories it uses.  On success *out_paths holds
 * *out_count absolute paths (caller frees each entry and the array). */
dinit_client_result_t dinit_client_get_service_description_dirs(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer,
        char ***out_paths, size_t *out_count)
{
    char cmd = (char)CP_CMD_QUERY_LOAD_MECH;
    if (dinit_client_write_all(dc23_socknum, &cmd, 1) < 0) {
        return DINIT_CLIENT_ERR_WRITE;
    }

    if (dc23_rbuffer->length == 0
            && dinit_client_read_some(dc23_rbuffer, dc23_socknum) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }

    if ((unsigned char)cpbuffer_char_at(dc23_rbuffer, 0) != (unsigned char)CP_RPLY_LOADER_MECH) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    if (dinit_client_read_to(dc23_rbuffer, dc23_socknum, 2 + sizeof(uint32_t)) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }

    if ((unsigned char)cpbuffer_get_char(dc23_rbuffer, 1) != (unsigned char)SSET_TYPE_DIRLOAD) {
        return DINIT_CLIENT_ERR_UNKNOWN_SD_CONF;
    }

    uint32_t dc23_pktsize;
    cpbuffer_extract(dc23_rbuffer, &dc23_pktsize, 2, sizeof(uint32_t));

    /* The reply carries its own total size, and everything below has to fit inside it. Without
     * that bound the count and length fields are taken on trust: a malformed reply could ask for
     * an arbitrary number of entries (a calloc of gigabytes before anything is read), or a
     * string length that reaches past the packet into whatever the daemon sent next. Track the
     * bytes the fields account for and stop as soon as they exceed pktsize. */
    const size_t header_size = 2 + sizeof(uint32_t) * 3;
    if (dc23_pktsize < header_size) return DINIT_CLIENT_ERR_PROTOCOL;
    size_t accounted = header_size;

    if (dinit_client_read_to(dc23_rbuffer, dc23_socknum, header_size) != DINIT_CLIENT_READ_OK) {
        return DINIT_CLIENT_ERR_READ;
    }

    uint32_t dc23_path_entries;
    uint32_t dc23_cwd_len;
    cpbuffer_extract(dc23_rbuffer, &dc23_path_entries, 2 + sizeof(uint32_t), sizeof(uint32_t));
    cpbuffer_extract(dc23_rbuffer, &dc23_cwd_len, 2 + sizeof(uint32_t) * 2, sizeof(uint32_t));
    cpbuffer_consume(dc23_rbuffer, header_size);

    if ((size_t)dc23_cwd_len > (size_t)dc23_pktsize - accounted) return DINIT_CLIENT_ERR_PROTOCOL;
    accounted += dc23_cwd_len;

    /* Every entry needs at least its 4-byte length, so the count alone must fit in what is
     * left; checking that before allocating keeps a bogus count from turning into a huge
     * allocation. */
    if ((size_t)dc23_path_entries > ((size_t)dc23_pktsize - accounted) / sizeof(uint32_t)) {
        return DINIT_CLIENT_ERR_PROTOCOL;
    }

    _cleanup_free_ char *cwd = read_exact_string(dc23_socknum, dc23_rbuffer, dc23_cwd_len);
    if (cwd == nullptr) return DINIT_CLIENT_ERR_NOMEM;

    _cleanup_strv_ strv_owned_t owned = {0};
    if (dc23_path_entries > 0) {
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)dc23_path_entries, sizeof(char *))) {
            return DINIT_CLIENT_ERR_NOMEM;
        }
        owned.items = (char **)calloc(1, bytes);
        if (owned.items == nullptr) return DINIT_CLIENT_ERR_NOMEM;
    }

    for (uint32_t i = 0; i < dc23_path_entries; i++) {
        if (dinit_client_read_to(dc23_rbuffer, dc23_socknum, sizeof(uint32_t)) != DINIT_CLIENT_READ_OK) {
            return DINIT_CLIENT_ERR_READ;
        }
        uint32_t plen;
        cpbuffer_extract(dc23_rbuffer, &plen, 0, sizeof(uint32_t));
        cpbuffer_consume(dc23_rbuffer, sizeof(uint32_t));

        accounted += sizeof(uint32_t);
        if ((size_t)plen > (size_t)dc23_pktsize - accounted) return DINIT_CLIENT_ERR_PROTOCOL;
        accounted += plen;

        _cleanup_free_ char *rel = read_exact_string(dc23_socknum, dc23_rbuffer, plen);
        if (rel == nullptr) return DINIT_CLIENT_ERR_NOMEM;
        if (rel[0] == '\0') return DINIT_CLIENT_ERR_PROTOCOL;
        if (rel[0] != '/' && cwd[0] == '\0') return DINIT_CLIENT_ERR_UNKNOWN_SD_CONF;

        char *full = combine_paths_cstr(cwd, rel);
        if (full == nullptr) return DINIT_CLIENT_ERR_NOMEM;
        owned.items[owned.count++] = full;
    }

    /* The parser must land exactly on the advertised end. Fewer bytes means the reply is
     * incomplete or its size field disagrees with its contents, and the bytes it skipped over
     * would be read as the start of the next packet. */
    if (accounted != (size_t)dc23_pktsize) return DINIT_CLIENT_ERR_PROTOCOL;

    *out_paths = owned.items;
    *out_count = owned.count;
    owned.items = nullptr;   /* ownership transferred */
    owned.count = 0;
    return DINIT_CLIENT_OK;
}
