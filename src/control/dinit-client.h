/* dinit-client.h - control-socket helpers shared by the client tools.
 *
 * dinitctl, dinit-check, dinit-monitor and shutdown all speak the same control protocol over
 * the same kind of socket. Upstream keeps the client half in one header and this port had
 * copied it into each tool, where the copies drifted: the monitor's read helpers treated EINTR
 * as a fatal error, dinitctl accepted an unusable $DINIT_CS_FD as descriptor 0 (stdin), and the
 * socket-path builder in one copy had no overflow check. One definition, one behaviour.
 *
 * The helpers that report and exit take the tool name, because the message prefix belongs to
 * the caller ("shutdown: ...", "dinit-monitor: ..."). dinitctl keeps its own return-value
 * variants: it has to survive a daemon that went away mid-command and report, not exit.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */
#ifndef DINIT_CLIENT_H_INCLUDED
#define DINIT_CLIENT_H_INCLUDED 1

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/un.h>

#include <mconfig.h>
#include <control/control-cmds.h>
#include <core/c23_ext.h>
#include <core/cpbuffer.h>
#include <service/service-constants.h>

/* The environment a daemon reply is merged into. Repeated here (C11 allows a typedef to be
 * repeated) so that including this header does not pull in the whole environment layer. */
typedef struct dc23_envctx dc23_envctx_t;

/* ---- Result codes ------------------------------------------------------ */

/* Every routine in dinit-client.c reports one of these; the caller maps it onto its own
 * diagnostics, because the wording and the exit status belong to the tool.
 *
 *   PROTOCOL        the daemon answered with something the protocol does not allow
 *   UNKNOWN_SD_CONF the daemon reported errors in its service-description directories
 *   READ / WRITE    the socket failed mid-conversation
 *   TOO_OLD_CLIENT  the daemon speaks a newer protocol than this tool
 *   TOO_OLD_SERVER  the daemon speaks an older protocol than this tool supports
 *   NOMEM           allocation failed while reading the reply
 *   NAME_TOO_LONG   the service name does not fit the protocol's 16-bit length field
 *   NOSERVICE       the daemon has no record or description for that name
 *   SERVICE_DESC    the description exists but is invalid
 *   SERVICE_LOAD    the description, or a dependency, failed to load
 *   BADREQ          the daemon rejected the request as malformed
 *   OOM             the daemon reported that it ran out of memory */
typedef enum dinit_client_result {
    DINIT_CLIENT_OK = 0,
    DINIT_CLIENT_ERR_PROTOCOL,
    DINIT_CLIENT_ERR_UNKNOWN_SD_CONF,
    DINIT_CLIENT_ERR_READ,
    DINIT_CLIENT_ERR_WRITE,
    DINIT_CLIENT_ERR_TOO_OLD_CLIENT,
    DINIT_CLIENT_ERR_TOO_OLD_SERVER,
    DINIT_CLIENT_ERR_NOMEM,
    DINIT_CLIENT_ERR_NAME_TOO_LONG,
    DINIT_CLIENT_ERR_NOSERVICE,
    DINIT_CLIENT_ERR_SERVICE_DESC,
    DINIT_CLIENT_ERR_SERVICE_LOAD,
    DINIT_CLIENT_ERR_BADREQ,
    DINIT_CLIENT_ERR_OOM
} dinit_client_result_t;

/* Outcome of waiting for a reply packet. The caller words these itself: a socket that closes
 * before answering usually means the daemon could not allocate, which dinitctl says out loud,
 * while a read that fails after the first byte is just a read failure. */
typedef enum dinit_client_reply {
    DINIT_CLIENT_REPLY_OK = 0,
    DINIT_CLIENT_REPLY_CLOSED,   /* the socket closed before any reply byte arrived */
    DINIT_CLIENT_REPLY_OOM,      /* the daemon sent CP_RPLY_OOM; it is the first buffered byte */
    DINIT_CLIENT_REPLY_FAILED    /* a read failed after the first byte */
} dinit_client_reply_t;

/* Wait for a reply packet, skipping the information packets (types >= 100) that arrive first
 * when the client is listening for service events. The reply may be only partially read. */
dinit_client_reply_t dinit_client_wait_reply(int fd, dc23_ringbuf_t *dc23_rbuffer);

/* Outcome of a read: the tools word "the daemon closed the socket" differently from "the read
 * failed", so the two are not merged here. */
typedef enum dinit_client_read {
    DINIT_CLIENT_READ_OK = 0,
    DINIT_CLIENT_READ_EOF,   /* the peer closed: no more bytes will arrive */
    DINIT_CLIENT_READ_ERROR  /* read() failed; errno says why */
} dinit_client_read_t;

dinit_client_result_t dinit_client_check_protocol_version(int dc23_minversion, int maxversion,
        dc23_ringbuf_t *dc23_rbuffer, int fd, uint16_t *out_version);
dinit_client_result_t dinit_client_get_remote_env(int csfd, dc23_ringbuf_t *dc23_rbuffer, dc23_envctx_t *menv);
dinit_client_result_t dinit_client_get_service_description_dirs(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer,
        char ***out_paths, size_t *out_count);

/* Ask the daemon for a service's handle (LOADSERVICE, or FINDSERVICE when `find_only` is set,
 * which finds an already-loaded record without loading a description). On success stores the
 * handle, and the service state when `out_state` is non-null. Every reply packet is consumed,
 * so the caller's buffer is left at a packet boundary whatever the outcome. */
dinit_client_result_t dinit_client_load_service(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer, const char *name,
        bool dc23_find_only, dinit_handle_t *out_handle, dc23_unit_state_t *out_state);

/* ---- Socket path ------------------------------------------------------- */

/* Locate the control socket when no path was given: $DINIT_SOCKET_PATH, then
 * $XDG_RUNTIME_DIR/dinitctl (or $HOME/.dinitctl) for a user daemon, then the system socket.
 * Returns a malloc'd string owned by the caller, or nullptr if no path can be built. */
static inline char *dc23_get_default_sock_path(bool dc23_user_dinit)
{
    const char *dc23_sockpath = getenv("DINIT_SOCKET_PATH");
    if (dc23_sockpath != nullptr) return strdup(dc23_sockpath);

    if (dc23_user_dinit) {
        const char *dc23_rundir = getenv("XDG_RUNTIME_DIR");
        const char *dc23_sockname = "dinitctl";
        if (dc23_rundir == nullptr) {
            dc23_sockname = ".dinitctl";
            dc23_rundir = getenv("HOME");
            if (dc23_rundir == nullptr) {
                struct passwd *dc23_pwuid_p = getpwuid(getuid());
                if (dc23_pwuid_p != nullptr) dc23_rundir = dc23_pwuid_p->pw_dir;
            }
        }
        if (dc23_rundir == nullptr) return nullptr;
        size_t len;
        if (ckd_add(&len, strlen(dc23_rundir), 1)
                || ckd_add(&len, len, strlen(dc23_sockname))
                || ckd_add(&len, len, 1)) return nullptr;
        char *r = (char *)malloc(len);
        if (r == nullptr) return nullptr;
        snprintf(r, len, "%s/%s", dc23_rundir, dc23_sockname);
        return r;
    }

    return strdup(SYSCONTROLSOCKET);
}

/* Connect to the socket at `path`. Returns the descriptor, or -1 with errno set; a path that
 * does not fit struct sockaddr_un is rejected here rather than left to connect(). */
static inline int dinit_client_connect(const char *path)
{
    int dc23_socknum = socket(AF_UNIX, SOCK_STREAM, 0);
    if (dc23_socknum == -1) return -1;

    struct sockaddr_un name;
    memset(&name, 0, sizeof name);
    name.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof name.sun_path) {
        close(dc23_socknum);
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(name.sun_path, path);

    size_t size = offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1;
    if (connect(dc23_socknum, (struct sockaddr *)&name, (socklen_t)size) == -1) {
        close(dc23_socknum);
        return -1;
    }
    return dc23_socknum;
}

/* The descriptor passed in $DINIT_CS_FD, or -1. An unusable value yields -1: taking it at
 * face value would hand the caller descriptor 0, i.e. stdin, and a value outside the int range
 * must not wrap into a live descriptor either. */
static inline int dinit_client_passed_cfd(void)
{
    int dc23_socknum = -1;
    const char *env = getenv("DINIT_CS_FD");
    if (env != nullptr) {
        char *dc23_endptr = nullptr;
        errno = 0;
        long dc23_cfdnum = strtol(env, &dc23_endptr, 10);
        /* endptr != env only says "some digits were consumed": "7junk" was accepted and the
         * trailing text silently ignored. Require the whole value to be the number, and treat
         * ERANGE (a value that overflowed long) as invalid rather than as an fd number. */
        if (errno == 0 && dc23_endptr != env && *dc23_endptr == '\0'
                && dc23_cfdnum >= 0 && dc23_cfdnum <= INT_MAX) {
            int fd = (int)dc23_cfdnum;
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags == -1) {
                dc23_socknum = -1;
            } else {
                fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
                dc23_socknum = fd;
            }
        }
    }
    return dc23_socknum;
}

/* ---- Reads and writes -------------------------------------------------- */
/* Implemented in dinit-client-io.c, which every client tool links: the two forms exist because
 * a tool either has somewhere to report a failure (it returns one) or does not (it exits with
 * the appname prefix). */

/* Read at least one more byte into the buffer. EINTR is retried: a signal is not a read
 * failure. EOF is reported apart from a failed read because the callers word them
 * differently. */
dinit_client_read_t dinit_client_read_some(dc23_ringbuf_t *buf, int fd);

/* Read until the buffer holds at least `rlength` bytes. */
dinit_client_read_t dinit_client_read_to(dc23_ringbuf_t *buf, int fd, unsigned dc23_rlength);

/* Write the whole buffer, retrying short writes and EINTR. Returns the byte count, or -1 when
 * any write failed. A partial count is not returned: a caller that only sees "some bytes went
 * out" cannot tell the packet was truncated, and the daemon is left waiting for the rest. */
int dinit_client_write_all(int fd, const void *buf, int count);

/* Same, but a failure is fatal: the tool has nothing to report it to. */
void dinit_client_write_all_x(const char *appname, int fd, const void *buf, int count);

/* Fill the buffer to at least `rlength` bytes, or to one more byte than it holds. */
void dinit_client_fill_to(const char *appname, dc23_ringbuf_t *buf, int fd, unsigned dc23_rlength);
void dinit_client_fill_some(const char *appname, dc23_ringbuf_t *buf, int fd);

/* Wait for the reply packet, discarding any information packets (types >= 100) that arrive
 * first. The reply may be only partially read; the caller reads the rest. */
void dinit_client_wait_for_reply(const char *appname, dc23_ringbuf_t *dc23_rbuffer, int fd);

/* Negotiate the protocol version. Returns the version the daemon will speak; exits when the
 * two ends cannot agree. */
uint16_t dinit_client_check_version(const char *appname, int dc23_minversion, int maxversion,
        dc23_ringbuf_t *dc23_rbuffer, int fd);

#endif  /* DINIT_CLIENT_H_INCLUDED */
