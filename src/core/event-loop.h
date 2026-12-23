#ifndef EVENT_LOOP_H_INCLUDED
#define EVENT_LOOP_H_INCLUDED 1

/* Linux epoll/signalfd/timerfd-based event loop for dinit-c23.
 *
 * Replaces the original dasynq C++ template event loop.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <signal.h>

#include <daemon/dinit.h>

#ifdef __cplusplus
extern "C" {
#endif

/* dinit_timeval_t and dinit_event_loop are defined in dinit.h. */

/* The one place a `struct timespec` becomes a dinit_timeval_t.
 *
 * `sec` is int64_t, so the seconds value goes across unchanged: narrowing it to int32 -- which
 * one of the two hand-written copies of this conversion used to do -- wraps once
 * CLOCK_MONOTONIC passes INT32_MAX seconds (about 68 years of uptime), and every deadline
 * derived from the result lands in the past. `nsec` is int32_t, and timespec guarantees
 * 0 <= tv_nsec < 1e9, so that narrowing is real and safe.
 *
 * Written once, inline, because the previous duplication is what let the two paths disagree:
 * the timer queue compared against a full-width value while the clock handed out a truncated
 * one. */
static inline void dinit_timeval_from_timespec(dinit_timeval_t *tv, const struct timespec *ts)
{
    tv->sec = (int64_t)ts->tv_sec;
    tv->nsec = (int32_t)ts->tv_nsec;
}

static inline void dinit_timeval_now_clock(clockid_t clock, dinit_timeval_t *tv)
{
    struct timespec ts;
    clock_gettime(clock, &ts);
    dinit_timeval_from_timespec(tv, &ts);
}

static inline void dinit_timeval_now(dinit_timeval_t *tv)
{
    dinit_timeval_now_clock(CLOCK_MONOTONIC, tv);
}

/* File descriptor events. */
enum {
    DINIT_EV_READ  = 1u << 0,
    DINIT_EV_WRITE = 1u << 1,
    DINIT_EV_ERROR = 1u << 2,
    DINIT_EV_HUP   = 1u << 3
};

/* Return values for fd event callbacks. */
typedef enum dinit_rearm {
    DINIT_REARM_NONE,    /* remove watcher */
    DINIT_REARM_REARM,   /* continue watching */
    DINIT_REARM_DEFER    /* process later; internal use */
} dinit_rearm_t;

/* Process exit status information. */
typedef struct dinit_proc_status {
    int exit_status;   /* valid if did_exit is true */
    int term_signal;   /* valid if did_term is true */
    bool did_exit : 1;
    bool did_term : 1;
    bool did_fail : 1; /* core dump or other abnormal */
} dinit_proc_status_t;

/* Callback signatures. */
typedef dinit_rearm_t (*dinit_fd_cb_t)(int fd, unsigned revents, void *user);
typedef void (*dinit_timer_cb_t)(void *user);
typedef void (*dinit_child_cb_t)(pid_t pid, const dinit_proc_status_t *status, void *user);
typedef void (*dinit_signal_cb_t)(int signo, void *user);

/* Watcher handles (opaque indices). */
typedef int dinit_fd_watcher_t;
typedef int dinit_timer_watcher_t;
typedef int dinit_child_watcher_t;
typedef int dinit_signal_watcher_t;

enum { DINIT_WATCHER_INVALID = -1 };

/* Create/destroy the event loop. */
dinit_event_loop_t *dinit_event_loop_new(void);
void dinit_event_loop_free(dinit_event_loop_t *loop);

/* Run the loop. */
int dinit_event_loop_run(dinit_event_loop_t *loop);
void dinit_event_loop_exit(dinit_event_loop_t *loop);

/* FD watcher. */
dinit_fd_watcher_t dinit_event_loop_add_fd(dinit_event_loop_t *loop, int fd, unsigned events,
        dinit_fd_cb_t cb, void *user);
void dinit_event_loop_remove_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher);
void dinit_event_loop_disable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher);
void dinit_event_loop_enable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher,
        unsigned events);

/* Timer watcher (one-shot). */
/* Test hook: the epoll data word must survive a round trip for any descriptor and watcher
 * id, including values past 65535 (which the original 16/16 split truncated). */
bool dinit_event_loop_fd_tag_roundtrips(int fd, int id);

/* Test hook: whether a watcher's descriptor had to be emulated because epoll refused it
 * (EPERM on regular files). An emulated watcher is dispatched once per loop iteration instead
 * of on readiness, which is how upstream dasynq keeps a log file on the event loop. */
bool dinit_event_loop_fd_is_emulated(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher);

/* Test hook (also the allocator used for every watcher kind): hand out the next watcher id from
 * `*next`, skipping id 0 and any id for which `taken()` returns true. Returns
 * DINIT_WATCHER_INVALID if every id in reach was taken (inconsistent `live`/`taken`). */
typedef bool (*dinit_id_taken_fn)(void *ctx, int id);
int dinit_event_loop_alloc_watcher_id(unsigned *next, size_t live, dinit_id_taken_fn taken,
        void *ctx);

/* Test hook: reports whether the internal timer heap still satisfies heap order. */
bool dinit_event_loop_timer_heap_is_valid(const dinit_event_loop_t *loop);

/* Test-only: close the timerfds so that arming them fails, and report whether either timer
 * queue has fallen back to deadline-based wakeups. The daemon never calls these. */
void dinit_event_loop_break_timerfds(dinit_event_loop_t *loop);
bool dinit_event_loop_timers_degraded(const dinit_event_loop_t *loop);

/* Deadlines are on CLOCK_MONOTONIC; see dinit_event_loop_get_time(). */
dinit_timer_watcher_t dinit_event_loop_add_timer(dinit_event_loop_t *loop,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user);

/* Same, but the deadline is on CLOCK_REALTIME (a wall-clock deadline, affected by clock
 * steps). The loop keeps a realtime timerfd for it exactly as dasynq does; dinit itself
 * arms only monotonic timers (upstream uses clock_type::MONOTONIC throughout). */
dinit_timer_watcher_t dinit_event_loop_add_timer_system(dinit_event_loop_t *loop,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user);

void dinit_event_loop_remove_timer(dinit_event_loop_t *loop, dinit_timer_watcher_t watcher);

/* Child process watcher. */
dinit_child_watcher_t dinit_event_loop_add_child(dinit_event_loop_t *loop, pid_t pid,
        dinit_child_cb_t cb, void *user);
void dinit_event_loop_remove_child(dinit_event_loop_t *loop, dinit_child_watcher_t watcher);

/* Signal watcher. */
dinit_signal_watcher_t dinit_event_loop_add_signal(dinit_event_loop_t *loop, int signo,
        dinit_signal_cb_t cb, void *user);
void dinit_event_loop_remove_signal(dinit_event_loop_t *loop, dinit_signal_watcher_t watcher);

/* Current time from the loop's monotonic clock. */
void dinit_event_loop_get_time(dinit_event_loop_t *loop, dinit_timeval_t *tv);

#ifdef __cplusplus
}
#endif

#endif
