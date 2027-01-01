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
#include <unistd.h>

#include <sys/syslog.h>
#include <sys/uio.h>

#include <core/dinit-log.h>
#include <core/dinit-util.h>
#include <service/baseproc-sys.h>

/* Logging uses synchronous writes into a simple dynamic buffer, with the
 * event loop only signalling write readiness for the buffered data. */

dc23_loglevel_t dc23_log_level[DLOG_NUM] = { DLOG_NOTICE, DLOG_WARN };
bool dc23_term_unit_phase = true;

static bool dc23_log_format_syslog[DLOG_NUM] = { true, false };
static bool dc23_log_current_line[DLOG_NUM];
static bool console_enabled = true;

bool dc23_external_log_open = false;  /* default until external log is configured */

#define LOG_BUFFER_SIZE 4096

typedef struct dc23_log_stream {
    int fd;
    char buf[LOG_BUFFER_SIZE];
    size_t len;
    bool dc23_discarded;
    bool released;     /* permanently shut down after a write error */
} dc23_log_stream_t;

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

void log_set_write_hooks(void (*arm)(int fd), void (*dc23_disarm)(void))
{
    log_arm_hook = arm;
    log_disarm_hook = dc23_disarm;
}

/* Hooks for the main stream (the log file). That stream is registered with the event loop
 * for write readiness as well, so a blocking write here would be wrong: a full log device
 * would stall the daemon instead of leaving the data buffered for a later writable event. */
void log_set_main_write_hooks(void (*arm)(int fd), void (*dc23_disarm)(void))
{
    log_main_arm_hook = arm;
    log_main_disarm_hook = dc23_disarm;
}

void log_console_mark_disarmed(void)
{
    log_console_armed = false;
}

void log_main_mark_disarmed(void)
{
    log_main_armed = false;
}

static dc23_log_stream_t dc23_log_stream[DLOG_NUM];

static int dc23_log_level_to_syslog_level(dc23_loglevel_t l)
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
static void log_stream_shutdown(dc23_log_stream_t *s)
{
    if (s->fd > STDERR_FILENO) {
        bp_close(s->fd);
    }
    s->fd = -1;
    s->len = 0;
    s->dc23_discarded = false;
    s->released = true;

    /* Only two streams exist; the main log is identifiable by address. */
    if (s == &dc23_log_stream[DLOG_MAIN]) {
        dc23_external_log_open = false;
    }
    else {
        console_enabled = false;
    }
}

/* Write as much of the buffered content as the fd accepts. Returns true if the buffer is
 * now empty. */
static bool log_stream_write_now(dc23_log_stream_t *s)
{
    if (s->fd == -1) {
        /* No stream yet: keep what is buffered. The main log file is opened a little later
         * (setup_external_log() runs after find_cgroup_path()), and upstream replays the
         * messages logged in between once the file exists. Clearing here made the port drop
         * the cgroup-root warning from the log file while the reference kept it. */
        return false;
    }

    size_t dc23_written = 0;
    while (dc23_written < s->len) {
        ssize_t r = bp_write(s->fd, s->buf + dc23_written, s->len - dc23_written);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Leave unwritten data in the buffer. */
                memmove(s->buf, s->buf + dc23_written, s->len - dc23_written);
                s->len -= dc23_written;
                return false;
            }
            log_stream_shutdown(s);
            return true;
        }
        dc23_written += (size_t)r;
    }
    s->len = 0;
    return true;
}

bool log_console_drain(void)
{
    return log_stream_write_now(&dc23_log_stream[DLOG_CONS]);
}

bool log_main_drain(void)
{
    return log_stream_write_now(&dc23_log_stream[DLOG_MAIN]);
}

/* Buffer and let the event loop write it out. Both streams are event-loop driven: the
 * console and the main (log-file) stream are each registered for write readiness. */
static void log_stream_flush(dc23_log_stream_t *s)
{
    if (s->fd == -1 || s->len == 0) return;

    bool *armed;
    void (*arm)(int fd);
    if (s == &dc23_log_stream[DLOG_CONS]) {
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
    log_stream_write_now(&dc23_log_stream[DLOG_CONS]);
    log_stream_write_now(&dc23_log_stream[DLOG_MAIN]);
}

static bool log_stream_append(dc23_log_stream_t *s, const char *data, size_t n)
{
    if (n > LOG_BUFFER_SIZE - s->len) {
        s->dc23_discarded = true;
        return false;
    }
    memcpy(s->buf + s->len, data, n);
    s->len += n;
    return true;
}

static void log_stream_rollback(dc23_log_stream_t *s, size_t mark)
{
    s->len = mark;
}

static void log_stream_discard(dc23_log_stream_t *s)
{
    s->len = 0;
    s->dc23_discarded = false;
}

void dc23_init_log(bool dc23_syslog_format)
{
    dc23_log_format_syslog[DLOG_MAIN] = dc23_syslog_format;
    dc23_log_format_syslog[DLOG_CONS] = false;
    dc23_log_stream[DLOG_CONS].fd = STDOUT_FILENO;
    dc23_log_stream[DLOG_CONS].len = 0;
    dc23_log_stream[DLOG_CONS].released = false;
    dc23_log_stream[DLOG_MAIN].fd = -1;
    dc23_log_stream[DLOG_MAIN].len = 0;
    dc23_log_stream[DLOG_MAIN].released = false;
    log_console_armed = false;
    log_main_armed = false;
    console_enabled = true;
}

void dc23_close_log(void)
{
    /* Shutdown path: everything buffered must reach its stream now, not at the next
     * writable event. */
    log_flush_all();
    if (dc23_log_stream[DLOG_MAIN].fd != -1 && dc23_log_stream[DLOG_MAIN].fd > STDERR_FILENO) {
        bp_close(dc23_log_stream[DLOG_MAIN].fd);
    }
    dc23_log_stream[DLOG_MAIN].fd = -1;
    dc23_external_log_open = false;
}

void dc23_setup_main_log(int fd)
{
    dc23_log_stream[DLOG_MAIN].fd = fd;
    dc23_log_stream[DLOG_MAIN].released = false;
    dc23_external_log_open = true;
    /* Write out anything logged before the log file was opened (see log_stream_write_now).
     * Through the event loop when there is one: the file stream is asynchronous upstream
     * too. */
    log_stream_flush(&dc23_log_stream[DLOG_MAIN]);
}

bool dc23_is_log_flushed(void)
{
    return dc23_log_stream[DLOG_CONS].len == 0 &&
           (dc23_log_stream[DLOG_MAIN].fd == -1 || dc23_log_stream[DLOG_MAIN].len == 0);
}

void dc23_allow_term_log(bool dc23_do_allow)
{
    if (dc23_do_allow && dc23_log_stream[DLOG_CONS].released) {
        /* The console log was shut down after a write error; do not resurrect it. */
        return;
    }

    if (dc23_do_allow && !console_enabled) {
        int flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
        if (flags != -1) {
            fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK);
        }
        dc23_log_stream[DLOG_CONS].fd = STDOUT_FILENO;
        console_enabled = true;
    }
    else if (!dc23_do_allow && console_enabled) {
        log_stream_flush(&dc23_log_stream[DLOG_CONS]);
        console_enabled = false;
    }
}

void dc23_discard_term_log_buf(void)
{
    log_stream_discard(&dc23_log_stream[DLOG_CONS]);
}

/* Emit the syslog priority mark and/or the "dinit: " prefix shared by the
 * ordinary log lines and multi-part messages. */
static void log_stream_append_prefix(dc23_log_stream_t *s, dc23_loglevel_t lvl,
        bool syslog_mark, bool dinit_prefix)
{
    if (syslog_mark) {
        int slvl = LOG_DAEMON | dc23_log_level_to_syslog_level(lvl);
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

static void log_stream_append_parts(dc23_log_stream_t *s, const char *const *parts)
{
    for (const char *const *p = parts; *p != nullptr; p++) {
        log_stream_append(s, *p, strlen(*p));
    }
}

/* Console-side service status lines ("[  OK  ] svc") carry no "dinit: " prefix upstream,
 * while ordinary messages and everything in the main log do. prefix_cons selects that. */
static void do_log_parts(dc23_loglevel_t lvl, bool dc23_to_cons, const char *const *parts,
        bool prefix_cons)
{
    /* to_cons already encodes the console policy (plain messages: level threshold;
     * service status lines: console_service_status). Re-checking the level here would
     * silently drop the "[  OK  ]" line, whose NOTICE level sits below the console
     * threshold of WARN. */
    dc23_log_current_line[DLOG_CONS] = dc23_to_cons && console_enabled;
    dc23_log_current_line[DLOG_MAIN] = (lvl >= dc23_log_level[DLOG_MAIN]);

    for (int idx = 0; idx < DLOG_NUM; idx++) {
        if (!dc23_log_current_line[idx]) continue;
        log_stream_append_prefix(&dc23_log_stream[idx], lvl,
                idx == DLOG_MAIN && dc23_log_format_syslog[DLOG_MAIN],
                idx == DLOG_MAIN || prefix_cons);
        log_stream_append_parts(&dc23_log_stream[idx], parts);
        log_stream_append(&dc23_log_stream[idx], "\n", 1);
        log_stream_flush(&dc23_log_stream[idx]);
    }
}

void dc23_log_emit(dc23_loglevel_t lvl, const char *msg)
{
    const char *parts[] = { msg, nullptr };
    do_log_parts(lvl, lvl >= dc23_log_level[DLOG_CONS], parts, true);
}

void log_to_cons(dc23_loglevel_t lvl, bool dc23_to_cons, const char *msg)
{
    const char *parts[] = { msg, nullptr };
    do_log_parts(lvl, dc23_to_cons && lvl >= dc23_log_level[DLOG_CONS], parts, true);
}

void log_fmt_unknown(dc23_loglevel_t lvl, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    dc23_log_emit(lvl, buf);
}

void log_simple(dc23_loglevel_t lvl, const char *msg)
{
    dc23_log_emit(lvl, msg);
}

void log_simple_to_cons(dc23_loglevel_t lvl, bool dc23_to_cons, const char *msg)
{
    log_to_cons(lvl, dc23_to_cons, msg);
}

static size_t log_msg_mark[DLOG_NUM];

void log_msg_begin_multi(dc23_loglevel_t lvl, const char *const *parts)
{
    dc23_log_current_line[DLOG_CONS] = (lvl >= dc23_log_level[DLOG_CONS]) && console_enabled;
    dc23_log_current_line[DLOG_MAIN] = (lvl >= dc23_log_level[DLOG_MAIN]);

    for (int i = 0; i < DLOG_NUM; i++) {
        log_msg_mark[i] = dc23_log_stream[i].len;
        if (!dc23_log_current_line[i]) continue;
        log_stream_append_prefix(&dc23_log_stream[i], lvl,
                i == DLOG_MAIN && dc23_log_format_syslog[DLOG_MAIN], true);
        log_stream_append_parts(&dc23_log_stream[i], parts);
    }
}

void dc23_log_msg_begin(dc23_loglevel_t lvl, const char *msg)
{
    const char *parts[] = { msg, nullptr };
    log_msg_begin_multi(lvl, parts);
}

void dc23_log_msg_part(const char *msg)
{
    /* msg may be nullptr, exactly as for log_msg_end(): a part that is "not there" and a part that
     * is empty are the same thing. log_msg_end() was fixed for this earlier; leaving the same
     * asymmetry in log_msg_part() meant a caller that passed one of its parts conditionally had
     * to remember which of the three calls tolerates nullptr. */
    if (msg == nullptr) msg = "";
    for (int i = 0; i < DLOG_NUM; i++) {
        if (!dc23_log_current_line[i]) continue;
        if (!log_stream_append(&dc23_log_stream[i], msg, strlen(msg))) {
            log_stream_rollback(&dc23_log_stream[i], log_msg_mark[i]);
            dc23_log_current_line[i] = false;
            dc23_log_stream[i].dc23_discarded = true;
        }
    }
}

void dc23_log_msg_end(const char *msg)
{
    /* msg may be nullptr: several error paths end a message that had no trailing part with
     * log_msg_end(nullptr), which used to strlen() a null pointer -- the error handler crashed
     * the daemon while reporting an error it had just survived. An empty tail and "no tail" are
     * the same thing, so both are accepted. */
    for (int i = 0; i < DLOG_NUM; i++) {
        if (!dc23_log_current_line[i]) continue;
        const char *tail = msg != nullptr ? msg : "";
        log_stream_append(&dc23_log_stream[i], tail, strlen(tail));
        log_stream_append(&dc23_log_stream[i], "\n", 1);
        log_stream_flush(&dc23_log_stream[i]);
        dc23_log_current_line[i] = false;
    }
}

/* Service status lines ("[  OK  ] svc") belong to the console only: the main log gets the
 * plain "service <name> started." sentence instead. Routing the bracketed form through
 * do_log_parts() as well duplicated the event in the log file, which only becomes visible
 * when a daemon is started with -l (every other suite runs with --quiet). */
static void do_log_cons_line(bool dc23_to_cons, const char *const *parts)
{
    if (!dc23_to_cons || !console_enabled || dc23_log_stream[DLOG_CONS].fd == -1) {
        return;
    }

    dc23_log_current_line[DLOG_CONS] = true;
    dc23_log_current_line[DLOG_MAIN] = false;

    log_stream_append_parts(&dc23_log_stream[DLOG_CONS], parts);
    log_stream_append(&dc23_log_stream[DLOG_CONS], "\n", 1);
    log_stream_flush(&dc23_log_stream[DLOG_CONS]);
}

void dc23_log_unit_running(const char *dc23_unit_name)
{
    dc23_loglevel_t dc23_cons_lvl = DLOG_NOTICE;
    bool dc23_to_cons = dc23_term_unit_phase || dc23_cons_lvl >= dc23_log_level[DLOG_CONS];
    const char *cons_parts[] = { "[  OK  ] ", dc23_unit_name, nullptr };
    do_log_cons_line(dc23_to_cons, cons_parts);

    const char *main_parts[] = { "service ", dc23_unit_name, " started.", nullptr };
    do_log_parts(DLOG_NOTICE, false, main_parts, true);
}

void dc23_log_unit_broken(const char *dc23_unit_name, bool dc23_prereq_broken)
{
    dc23_loglevel_t dc23_cons_lvl = dc23_prereq_broken ? DLOG_WARN : DLOG_ERROR;
    bool dc23_to_cons = dc23_term_unit_phase || dc23_cons_lvl >= dc23_log_level[DLOG_CONS];
    const char *cons_parts[] = { "[FAILED] ", dc23_unit_name, nullptr };
    do_log_cons_line(dc23_to_cons, cons_parts);

    const char *main_parts[] = { "service ", dc23_unit_name, " failed to start.", nullptr };
    do_log_parts(DLOG_ERROR, false, main_parts, true);
}

void dc23_log_unit_halted(const char *dc23_unit_name)
{
    dc23_loglevel_t dc23_cons_lvl = DLOG_NOTICE;
    bool dc23_to_cons = dc23_term_unit_phase || dc23_cons_lvl >= dc23_log_level[DLOG_CONS];
    const char *cons_parts[] = { "[STOPPD] ", dc23_unit_name, nullptr };
    do_log_cons_line(dc23_to_cons, cons_parts);

    const char *main_parts[] = { "service ", dc23_unit_name, " stopped.", nullptr };
    do_log_parts(DLOG_NOTICE, false, main_parts, true);
}

void dc23_log_parts(dc23_loglevel_t lvl, ...)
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

    do_log_parts(lvl, lvl >= dc23_log_level[DLOG_CONS], parts, true);
}
