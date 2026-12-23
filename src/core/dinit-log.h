#ifndef DINIT_LOG_H
#define DINIT_LOG_H 1

/* Logging for Dinit.
 *
 * The C++ variadic template log() is replaced by a C variadic interface that accepts a series of
 * const char* parts, terminated by nullptr. Integer conversions use dec_digits_buf_t helpers from
 * dinit-util.h.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>

#include <core/dinit-util.h>

#ifdef __cplusplus
extern "C" {
#endif

struct service_set;

typedef enum loglevel {
    DLOG_DEBUG,
    DLOG_NOTICE,
    DLOG_WARN,
    DLOG_ERROR,
    DLOG_ZERO    /* log absolutely nothing */
} loglevel_t;

enum {
    DLOG_MAIN = 0, /* main log facility */
    DLOG_CONS = 1  /* console */
};

enum {
    DLOG_NUM = 2
};

/* Defined in dinit-log.c */
extern loglevel_t log_level[DLOG_NUM];
extern bool console_service_status;  /* show service status messages to console? */

void enable_console_log(bool do_enable);
/* Whether an external (main) log is currently open. */
extern bool external_log_open;

void init_log(bool syslog_format);
void close_log(void);
void setup_main_log(int fd);
bool is_log_flushed(void);
void discard_console_log_buffer(void);

/* Log a simple string (always includes a newline and "dinit: " prefix). */
void log_to_cons(loglevel_t lvl, bool to_cons, const char *msg);

/* Asynchronous console writes (upstream writes console output from a watcher rather than
 * synchronously; the ordering of console lines vs. output of other processes depends on it).
 * The daemon registers the hooks; other binaries simply write synchronously. */
void log_set_write_hooks(void (*arm)(int fd), void (*disarm)(void));
/* Same for the main (log-file) stream. Upstream registers that stream with the event loop
 * too, so a full log device must leave its data buffered for a later writable event rather
 * than blocking the daemon. */
void log_set_main_write_hooks(void (*arm)(int fd), void (*disarm)(void));
/* Write out buffered console data; returns true when the buffer is empty. */
bool log_console_drain(void);
/* Write out buffered main-log data; returns true when the buffer is empty. */
bool log_main_drain(void);
/* Called by the hook owner once the watcher has been removed. */
void log_console_mark_disarmed(void);
void log_main_mark_disarmed(void);

/* Write out anything still buffered; used before exec/exit. */
void log_flush_all(void);

/* Log a printf-style formatted message (for transitional/warning use only). */
void log_fmt_unknown(loglevel_t lvl, const char *fmt, ...) DINIT_PRINTF_FMT(2, 3);

/* Core log function (renamed from 'log' to avoid collision with math.h). */
void dinit_log(loglevel_t lvl, const char *msg);

/* Log a simple string. */
void log_simple(loglevel_t lvl, const char *msg);

void log_simple_to_cons(loglevel_t lvl, bool to_cons, const char *msg);

/* Log a message in parts; calls to these functions must not be interleaved. */
void log_msg_begin(loglevel_t lvl, const char *msg);
/* Begin a multi-part message from a NULL-terminated part list. Use this (rather than
 * log_parts) when the line continues with log_msg_part*()/log_msg_end(): log_parts emits a
 * complete, flushed line, so mixing the two splits the message in half. */
void log_msg_begin_multi(loglevel_t lvl, const char *const *parts);
/* msg may be NULL, meaning "nothing in this part" (same contract as log_msg_end). */
void log_msg_part(const char *msg);
/* msg may be NULL, meaning the message has no trailing part. */
void log_msg_end(const char *msg);

void log_service_started(const char *service_name);
void log_service_failed(const char *service_name, bool dep_failed);
void log_service_stopped(const char *service_name);

/* Convenience inline overloads for integer and ha_string arguments. */
static inline void log_msg_begin_int(loglevel_t lvl, long long a)
{
    char buf[32];
    to_dec_digits(buf, a);
    log_msg_begin(lvl, buf);
}

static inline void log_msg_part_int(long long a)
{
    char buf[32];
    to_dec_digits(buf, a);
    log_msg_part(buf);
}

static inline void log_msg_end_int(long long a)
{
    char buf[32];
    to_dec_digits(buf, a);
    log_msg_end(buf);
}

static inline void log_service_started_hs(const ha_string_t *str)
{
    log_service_started(ha_string_cstr(str));
}

static inline void log_service_failed_hs(const ha_string_t *str, bool dep_failed)
{
    log_service_failed(ha_string_cstr(str), dep_failed);
}

static inline void log_service_stopped_hs(const ha_string_t *str)
{
    log_service_stopped(ha_string_cstr(str));
}

/* Variadic log: accepts loglevel_t, then a nullptr-terminated list of const char* parts. */
void log_parts(loglevel_t lvl, ...);

#ifdef __cplusplus
}
#endif

#endif
