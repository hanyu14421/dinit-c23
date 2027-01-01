/* Logging subsystem implementation for dinit.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/syslog.h>
#include <sys/uio.h>

#include <core/dinit-log.h>
#include <core/dinit-util.h>
#include <service/baseproc-sys.h>

/* Logging uses synchronous writes into a simple dynamic buffer, with the
 * event loop only signalling write readiness for the buffered data. */

loglevel_t log_level[DLOG_NUM] = { DLOG_NOTICE, DLOG_WARN };
bool console_service_status = true;

static bool log_format_syslog[DLOG_NUM] = { true, false };
static bool log_current_line[DLOG_NUM];
static bool console_enabled = true;
/* Monotonic time when the console was last handed off (CLOCK_MONOTONIC, zero at startup).
 * Used to give stale console log lines a 1-second grace window before discarding them. */
static struct timespec console_release_time;

bool external_log_open = false;  /* default until external log is configured */

#define LOG_BUFFER_SIZE 4096

typedef struct log_stream {
    int fd;
    char buf[LOG_BUFFER_SIZE];
    size_t len;
    bool discarded;
    bool released;     /* permanently shut down after a write error */
} log_stream_t;

/* Console output is asynchronous, exactly like upstream: the line is buffered and written
 * from an event-loop fd watcher. This matters for ordering - a client process that is woken
 * by the corresponding state change can print its own line before the console line reaches
 * the terminal, which is the order upstream produces. */
static void (*log_arm_hook)(int fd) = nullptr;
static void (*log_disarm_hook)(void) = nullptr;
static void (*log_main_arm_hook)(int fd) = nullptr;
static void (*log_main_disarm_hook)(void) = nullptr;
static bool log_console_armed = false;
static bool log_main_armed = false;

void log_set_write_hooks(void (*arm)(int fd), void (*disarm)(void))
{
    log_arm_hook = arm;
    log_disarm_hook = disarm;
}

/* Hooks for the main stream (the log file). That stream is registered with the event loop
 * for write readiness as well, so a blocking write here would be wrong: a full log device
 * would stall the daemon instead of leaving the data buffered for a later writable event. */
void log_set_main_write_hooks(void (*arm)(int fd), void (*disarm)(void))
{
    log_main_arm_hook = arm;
    log_main_disarm_hook = disarm;
}

void log_console_mark_disarmed(void)
{
    log_console_armed = false;
}

void log_main_mark_disarmed(void)
{
    log_main_armed = false;
}

static log_stream_t log_stream[DLOG_NUM];

static int log_level_to_syslog_level(loglevel_t l)
{
    switch (l) {
    case DLOG_DEBUG: return LOG_DEBUG;
    case DLOG_NOTICE: return LOG_NOTICE;
    case DLOG_WARN: return LOG_WARNING;
    case DLOG_ERROR: return LOG_ERR;
    default: break;
    }
    return LOG_CRIT;
}

/* Shut a log stream down after a hard write error (e.g. ENOSPC): this mirrors the upstream
 * behaviour, where the watcher is removed and the file descriptor is closed so that we do not
 * keep retrying writes on a broken log. */
static void log_stream_shutdown(log_stream_t *s)
{
    if (s->fd > STDERR_FILENO) {
        bp_close(s->fd);
    }
    s->fd = -1;
    s->len = 0;
    s->discarded = false;
    s->released = true;

    /* Only two streams exist; the main log is identifiable by address. */
    if (s == &log_stream[DLOG_MAIN]) {
        external_log_open = false;
    }
    else {
        console_enabled = false;
    }
}

/* Write as much of the buffered content as the fd accepts. Returns true if the buffer is
 * now empty. */
static bool log_stream_write_now(log_stream_t *s)
{
    if (s->fd == -1) {
        /* No stream yet: keep what is buffered. The main log file is opened a little later
         * (setup_external_log() runs after find_cgroup_path()), and upstream replays the
         * messages logged in between once the file exists. Clearing here made the port drop
         * the cgroup-root warning from the log file while the reference kept it. */
        return false;
    }

    size_t written = 0;
    while (written < s->len) {
        ssize_t r = bp_write(s->fd, s->buf + written, s->len - written);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Leave unwritten data in the buffer. */
                memmove(s->buf, s->buf + written, s->len - written);
                s->len -= written;
                return false;
            }
            log_stream_shutdown(s);
            return true;
        }
        written += (size_t)r;
    }
    s->len = 0;
    return true;
}

bool log_console_drain(void)
{
    return log_stream_write_now(&log_stream[DLOG_CONS]);
}

bool log_main_drain(void)
{
    return log_stream_write_now(&log_stream[DLOG_MAIN]);
}

/* Buffer and let the event loop write it out. Both streams are event-loop driven: the
 * console and the main (log-file) stream are each registered for write readiness. */
static void log_stream_flush(log_stream_t *s)
{
    if (s->fd == -1 || s->len == 0) return;

    bool *armed;
    void (*arm)(int fd);
    if (s == &log_stream[DLOG_CONS]) {
        armed = &log_console_armed;
        arm = log_arm_hook;
    }
    else {
        armed = &log_main_armed;
        arm = log_main_arm_hook;
    }

    if (arm == nullptr) {
        /* No event loop (e.g. a short-lived helper): write synchronously. */
        log_stream_write_now(s);
        return;
    }

    if (!*armed) {
        *armed = true;
        arm(s->fd);
    }
}

/* Flush everything that is still buffered, synchronously. */
void log_flush_all(void)
{
    if (log_disarm_hook != nullptr && log_console_armed) {
        log_disarm_hook();
        log_console_armed = false;
    }
    if (log_main_disarm_hook != nullptr && log_main_armed) {
        log_main_disarm_hook();
        log_main_armed = false;
    }
    log_stream_write_now(&log_stream[DLOG_CONS]);
    log_stream_write_now(&log_stream[DLOG_MAIN]);
}

static bool log_stream_append(log_stream_t *s, const char *data, size_t n)
{
    if (n > LOG_BUFFER_SIZE - s->len) {
        s->discarded = true;
        return false;
    }
    memcpy(s->buf + s->len, data, n);
    s->len += n;
    return true;
}

static void log_stream_rollback(log_stream_t *s, size_t mark)
{
    s->len = mark;
}

static void log_stream_discard(log_stream_t *s)
{
    s->len = 0;
    s->discarded = false;
}

void init_log(bool syslog_format)
{
    log_format_syslog[DLOG_MAIN] = syslog_format;
    log_format_syslog[DLOG_CONS] = false;
    log_stream[DLOG_CONS].fd = STDOUT_FILENO;
    log_stream[DLOG_CONS].len = 0;
    log_stream[DLOG_CONS].released = false;
    log_stream[DLOG_MAIN].fd = -1;
    log_stream[DLOG_MAIN].len = 0;
    log_stream[DLOG_MAIN].released = false;
    log_console_armed = false;
    log_main_armed = false;
    console_enabled = true;
    console_release_time.tv_sec = 0;
    console_release_time.tv_nsec = 0;
}

void close_log(void)
{
    /* Shutdown path: everything buffered must reach its stream now, not at the next
     * writable event. */
    log_flush_all();
    if (log_stream[DLOG_MAIN].fd != -1 && log_stream[DLOG_MAIN].fd > STDERR_FILENO) {
        bp_close(log_stream[DLOG_MAIN].fd);
    }
    log_stream[DLOG_MAIN].fd = -1;
    external_log_open = false;
}

void setup_main_log(int fd)
{
    log_stream[DLOG_MAIN].fd = fd;
    log_stream[DLOG_MAIN].released = false;
    external_log_open = true;
    /* Write out anything logged before the log file was opened (see log_stream_write_now).
     * Through the event loop when there is one: the file stream is asynchronous upstream
     * too. */
    log_stream_flush(&log_stream[DLOG_MAIN]);
}

bool is_log_flushed(void)
{
    return log_stream[DLOG_CONS].len == 0 &&
           (log_stream[DLOG_MAIN].fd == -1 || log_stream[DLOG_MAIN].len == 0);
}

void enable_console_log(bool do_enable)
{
    if (do_enable && log_stream[DLOG_CONS].released) {
        /* The console log was shut down after a write error; do not resurrect it. */
        return;
    }

    if (do_enable && !console_enabled) {
        int flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
        if (flags != -1) {
            fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK);
        }
        log_stream[DLOG_CONS].fd = STDOUT_FILENO;
        console_enabled = true;
        /* Flush anything retained from before handoff (e.g. kept by the 1-second grace rule). */
        log_stream_flush(&log_stream[DLOG_CONS]);
    }
    else if (!do_enable && console_enabled) {
        /* Preparing the terminal for a service (upstream release_console / flush_for_release):
         * 1. Disarm the writable watcher first so nothing writes to fd 1 asynchronously while
         *    the service owns the terminal.
         * 2. Try once more while O_NONBLOCK is still set so pending lines reach the tty if it
         *    can take them; an EAGAIN tail stays buffered for the 1-second grace rule.
         * 3. Restore blocking mode on stdout: a service that writes a full line to a blocking
         *    terminal must not inherit dinit's O_NONBLOCK flag and fail with EAGAIN. */
        if (log_disarm_hook != nullptr && log_console_armed) {
            log_disarm_hook();
            log_console_armed = false;
        }
        log_stream_write_now(&log_stream[DLOG_CONS]);
        clock_gettime(CLOCK_MONOTONIC, &console_release_time);

        int flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
        if (flags != -1) {
            fcntl(STDOUT_FILENO, F_SETFL, flags & ~O_NONBLOCK);
        }
        console_enabled = false;
    }
}

void discard_console_log_buffer(void)
{
    /* Upstream's 1-second rule: only discard when console output was held for at least a second
     * (so the buffer really is stale). Discarding unconditionally on every handoff return threw
     * away lines that had just been queued and not yet written. */
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        time_t sec = now.tv_sec - console_release_time.tv_sec;
        long nsec = now.tv_nsec - console_release_time.tv_nsec;
        if (sec < 1 || (sec == 1 && nsec < 0)) {
            return;
        }
    }
    log_stream_discard(&log_stream[DLOG_CONS]);
}

/* Emit the syslog priority mark and/or the "dinit: " prefix shared by the
 * ordinary log lines and multi-part messages. */
static void log_stream_append_prefix(log_stream_t *s, loglevel_t lvl,
        bool syslog_mark, bool dinit_prefix)
{
    if (syslog_mark) {
        int slvl = LOG_DAEMON | log_level_to_syslog_level(lvl);
        char mark[16];
        int n = snprintf(mark, sizeof(mark), "<%d>", slvl);
        if (n > 0 && (size_t)n < sizeof(mark)) {
            log_stream_append(s, mark, (size_t)n);
        }
    }
    if (dinit_prefix) {
        log_stream_append(s, "dinit: ", 7);
    }
}

static void log_stream_append_parts(log_stream_t *s, const char *const *parts)
{
    for (const char *const *p = parts; *p != nullptr; p++) {
        log_stream_append(s, *p, strlen(*p));
    }
}

/* Console-side service status lines ("[  OK  ] svc") carry no "dinit: " prefix upstream,
 * while ordinary messages and everything in the main log do. prefix_cons selects that. */
static void do_log_parts(loglevel_t lvl, bool to_cons, const char *const *parts,
        bool prefix_cons)
{
    /* to_cons already encodes the console policy (plain messages: level threshold;
     * service status lines: console_service_status). Re-checking the level here would
     * silently drop the "[  OK  ]" line, whose NOTICE level sits below the console
     * threshold of WARN. */
    log_current_line[DLOG_CONS] = to_cons && console_enabled;
    log_current_line[DLOG_MAIN] = (lvl >= log_level[DLOG_MAIN]);

    for (int idx = 0; idx < DLOG_NUM; idx++) {
        if (!log_current_line[idx]) continue;
        log_stream_append_prefix(&log_stream[idx], lvl,
                idx == DLOG_MAIN && log_format_syslog[DLOG_MAIN],
                idx == DLOG_MAIN || prefix_cons);
        log_stream_append_parts(&log_stream[idx], parts);
        log_stream_append(&log_stream[idx], "\n", 1);
        log_stream_flush(&log_stream[idx]);
    }
}

void dinit_log(loglevel_t lvl, const char *msg)
{
    const char *parts[] = { msg, nullptr };
    do_log_parts(lvl, lvl >= log_level[DLOG_CONS], parts, true);
}

void log_to_cons(loglevel_t lvl, bool to_cons, const char *msg)
{
    const char *parts[] = { msg, nullptr };
    do_log_parts(lvl, to_cons && lvl >= log_level[DLOG_CONS], parts, true);
}

void log_fmt_unknown(loglevel_t lvl, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    dinit_log(lvl, buf);
}

void log_simple(loglevel_t lvl, const char *msg)
{
    dinit_log(lvl, msg);
}

void log_simple_to_cons(loglevel_t lvl, bool to_cons, const char *msg)
{
    log_to_cons(lvl, to_cons, msg);
}

static size_t log_msg_mark[DLOG_NUM];

void log_msg_begin_multi(loglevel_t lvl, const char *const *parts)
{
    log_current_line[DLOG_CONS] = (lvl >= log_level[DLOG_CONS]) && console_enabled;
    log_current_line[DLOG_MAIN] = (lvl >= log_level[DLOG_MAIN]);

    for (int i = 0; i < DLOG_NUM; i++) {
        log_msg_mark[i] = log_stream[i].len;
        if (!log_current_line[i]) continue;
        log_stream_append_prefix(&log_stream[i], lvl,
                i == DLOG_MAIN && log_format_syslog[DLOG_MAIN], true);
        log_stream_append_parts(&log_stream[i], parts);
    }
}

void log_msg_begin(loglevel_t lvl, const char *msg)
{
    const char *parts[] = { msg, nullptr };
    log_msg_begin_multi(lvl, parts);
}

void log_msg_part(const char *msg)
{
    /* msg may be nullptr, exactly as for log_msg_end(): a part that is "not there" and a part that
     * is empty are the same thing. log_msg_end() was fixed for this earlier; leaving the same
     * asymmetry in log_msg_part() meant a caller that passed one of its parts conditionally had
     * to remember which of the three calls tolerates nullptr. */
    if (msg == nullptr) msg = "";
    for (int i = 0; i < DLOG_NUM; i++) {
        if (!log_current_line[i]) continue;
        if (!log_stream_append(&log_stream[i], msg, strlen(msg))) {
            log_stream_rollback(&log_stream[i], log_msg_mark[i]);
            log_current_line[i] = false;
            log_stream[i].discarded = true;
        }
    }
}

void log_msg_end(const char *msg)
{
    /* msg may be nullptr: several error paths end a message that had no trailing part with
     * log_msg_end(nullptr), which used to strlen() a null pointer -- the error handler crashed
     * the daemon while reporting an error it had just survived. An empty tail and "no tail" are
     * the same thing, so both are accepted. */
    for (int i = 0; i < DLOG_NUM; i++) {
        if (!log_current_line[i]) continue;
        const char *tail = msg != nullptr ? msg : "";
        log_stream_append(&log_stream[i], tail, strlen(tail));
        log_stream_append(&log_stream[i], "\n", 1);
        log_stream_flush(&log_stream[i]);
        log_current_line[i] = false;
    }
}

/* Service status lines ("[  OK  ] svc") belong to the console only: the main log gets the
 * plain "service <name> started." sentence instead. Routing the bracketed form through
 * do_log_parts() as well duplicated the event in the log file, which only becomes visible
 * when a daemon is started with -l (every other suite runs with --quiet). */
static void do_log_cons_line(bool to_cons, const char *const *parts)
{
    if (!to_cons || !console_enabled || log_stream[DLOG_CONS].fd == -1) {
        return;
    }

    log_current_line[DLOG_CONS] = true;
    log_current_line[DLOG_MAIN] = false;

    log_stream_append_parts(&log_stream[DLOG_CONS], parts);
    log_stream_append(&log_stream[DLOG_CONS], "\n", 1);
    log_stream_flush(&log_stream[DLOG_CONS]);
}

void log_service_started(const char *service_name)
{
    loglevel_t cons_lvl = DLOG_NOTICE;
    bool to_cons = console_service_status || cons_lvl >= log_level[DLOG_CONS];
    const char *cons_parts[] = { "[  OK  ] ", service_name, nullptr };
    do_log_cons_line(to_cons, cons_parts);

    const char *main_parts[] = { "service ", service_name, " started.", nullptr };
    do_log_parts(DLOG_NOTICE, false, main_parts, true);
}

void log_service_failed(const char *service_name, bool dep_failed)
{
    loglevel_t cons_lvl = dep_failed ? DLOG_WARN : DLOG_ERROR;
    bool to_cons = console_service_status || cons_lvl >= log_level[DLOG_CONS];
    const char *cons_parts[] = { "[FAILED] ", service_name, nullptr };
    do_log_cons_line(to_cons, cons_parts);

    const char *main_parts[] = { "service ", service_name, " failed to start.", nullptr };
    do_log_parts(DLOG_ERROR, false, main_parts, true);
}

void log_service_stopped(const char *service_name)
{
    loglevel_t cons_lvl = DLOG_NOTICE;
    bool to_cons = console_service_status || cons_lvl >= log_level[DLOG_CONS];
    const char *cons_parts[] = { "[STOPPD] ", service_name, nullptr };
    do_log_cons_line(to_cons, cons_parts);

    const char *main_parts[] = { "service ", service_name, " stopped.", nullptr };
    do_log_parts(DLOG_NOTICE, false, main_parts, true);
}

void log_parts(loglevel_t lvl, ...)
{
    va_list ap;
    va_start(ap, lvl);

    /* Collect up to 16 parts. */
    const char *parts[17];
    size_t count = 0;
    const char *p;
    while ((p = va_arg(ap, const char *)) != nullptr && count < 16) {
        parts[count++] = p;
    }
    parts[count] = nullptr;
    va_end(ap);

    do_log_parts(lvl, lvl >= log_level[DLOG_CONS], parts, true);
}
