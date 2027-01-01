/* test-loop.c - a deterministic stand-in for the event loop, used by the unit tests.
 *
 * The real event-loop.c drives epoll/timerfd/signalfd. The process-service tests need to
 * "deliver" file descriptor, child and timer events on demand instead, so this file provides
 * the same dinit_event_loop_* API backed by simple tables plus hooks for the tests.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/event-loop.h"
#include "daemon/dinit.h"

/* Prototypes for this file's helpers: nothing includes them as a header, and a declaration keeps
 * -Wmissing-prototypes honest about their signatures. */
void test_loop_reset(void);
size_t test_loop_active_timers(void);
dinit_rearm_t test_loop_fire_fd(int fd, unsigned events);
int test_loop_watcher_fd(int watcher_id);
bool test_loop_has_fd(int fd);
void test_loop_fire_child(pid_t pid, const dinit_proc_status_t *status);
unsigned test_loop_advance(int64_t sec, int64_t nsec);


struct dinit_event_loop {
    dinit_timeval_t now;
};

dinit_event_loop_t *dinit_event_loop = nullptr;

/* --------------------------------------------------------------------------
 * Watcher tables
 * -------------------------------------------------------------------------- */

#define MAX_WATCHERS 64

typedef struct {
    int id;
    int fd;
    unsigned events;
    bool active;
    dinit_fd_cb_t cb;
    void *user;
} loop_fd_t;

typedef struct {
    int id;
    pid_t pid;
    dinit_child_cb_t cb;
    void *user;
} loop_child_t;

typedef struct {
    int id;
    dinit_timeval_t deadline;
    dinit_timer_cb_t cb;
    void *user;
    bool active;
} loop_timer_t;

static loop_fd_t loop_fds[MAX_WATCHERS];
static size_t loop_fd_count;
static int fd_next_id = 1;

static loop_child_t loop_children[MAX_WATCHERS];
static size_t loop_child_count;
static int child_next_id = 1;

static loop_timer_t loop_timers[MAX_WATCHERS];
static size_t loop_timer_count;
static int timer_next_id = 1;

void test_loop_reset(void)
{
    loop_fd_count = 0;
    loop_child_count = 0;
    loop_timer_count = 0;
    fd_next_id = 1;
    child_next_id = 1;
    timer_next_id = 1;
    if (dinit_event_loop != nullptr) {
        dinit_event_loop->now.sec = 0;
        dinit_event_loop->now.nsec = 0;
    }
}

/* Number of timers currently armed (asserted on after each transition). */
size_t test_loop_active_timers(void)
{
    size_t n = 0;
    for (size_t i = 0; i < loop_timer_count; i++) {
        if (loop_timers[i].active) n++;
    }
    return n;
}

/* Deliver an event to the watcher registered for (fd, events). Returns the callback's
 * rearm request, or DINIT_REARM_NONE if nobody was watching. */
dinit_rearm_t test_loop_fire_fd(int fd, unsigned events)
{
    for (size_t i = 0; i < loop_fd_count; i++) {
        if (loop_fds[i].fd == fd && loop_fds[i].active) {
            return loop_fds[i].cb(fd, events, loop_fds[i].user);
        }
    }
    return DINIT_REARM_NONE;
}

int test_loop_watcher_fd(int watcher_id)
{
    for (size_t i = 0; i < loop_fd_count; i++) {
        if (loop_fds[i].id == watcher_id) return loop_fds[i].fd;
    }
    return -1;
}

bool test_loop_has_fd(int fd)
{
    for (size_t i = 0; i < loop_fd_count; i++) {
        if (loop_fds[i].fd == fd && loop_fds[i].active) return true;
    }
    return false;
}

/* Deliver a child status event. */
void test_loop_fire_child(pid_t pid, const dinit_proc_status_t *status)
{
    for (size_t i = 0; i < loop_child_count; i++) {
        if (loop_children[i].pid == pid) {
            loop_children[i].cb(pid, status, loop_children[i].user);
            return;
        }
    }
}

/* Advance the loop clock by the given amount and fire every timer whose deadline has
 * passed. Returns the number of timers fired. */
unsigned test_loop_advance(int64_t sec, int64_t nsec)
{
    /* Test-only helper: the loop's clock fields are 32-bit; callers stay well inside range. */
    dinit_event_loop->now.sec += (int32_t)sec;
    dinit_event_loop->now.nsec += (int32_t)nsec;
    while (dinit_event_loop->now.nsec >= 1000000000) {
        dinit_event_loop->now.sec++;
        dinit_event_loop->now.nsec -= 1000000000;
    }

    unsigned fired = 0;
    /* Timers may be re-armed (or removed) by their callbacks, so pick one at a time. */
    bool again = true;
    while (again) {
        again = false;
        for (size_t i = 0; i < loop_timer_count; i++) {
            if (!loop_timers[i].active) continue;
            if (dinit_timeval_compare(&loop_timers[i].deadline, &dinit_event_loop->now) > 0) {
                continue;
            }
            dinit_timer_cb_t cb = loop_timers[i].cb;
            void *user = loop_timers[i].user;
            loop_timers[i].active = false;
            cb(user);
            fired++;
            again = true;
            break;
        }
    }
    return fired;
}

/* --------------------------------------------------------------------------
 * dinit_event_loop_* API
 * -------------------------------------------------------------------------- */

dinit_event_loop_t *dinit_event_loop_new(void)
{
    dinit_event_loop_t *loop = calloc(1, sizeof(*loop));
    dinit_event_loop = loop;
    return loop;
}

void dinit_event_loop_free(dinit_event_loop_t *loop)
{
    if (dinit_event_loop == loop) {
        dinit_event_loop = nullptr;
    }
    free(loop);
}

int dinit_event_loop_run(dinit_event_loop_t *loop)
{
    (void)loop;
    /* Nothing runs by itself: the tests drive events explicitly. */
    return 0;
}

void dinit_event_loop_exit(dinit_event_loop_t *loop)
{
    (void)loop;
}

dinit_fd_watcher_t dinit_event_loop_add_fd(dinit_event_loop_t *loop, int fd, unsigned events,
        dinit_fd_cb_t cb, void *user)
{
    (void)loop;
    if (loop_fd_count >= MAX_WATCHERS) return DINIT_WATCHER_INVALID;
    loop_fd_t *w = &loop_fds[loop_fd_count++];
    w->id = fd_next_id++;
    w->fd = fd;
    w->events = events;
    w->active = true;
    w->cb = cb;
    w->user = user;
    return w->id;
}

void dinit_event_loop_remove_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t dc23_watcher)
{
    (void)loop;
    for (size_t i = 0; i < loop_fd_count; i++) {
        if (loop_fds[i].id == dc23_watcher) {
            loop_fds[i] = loop_fds[--loop_fd_count];
            return;
        }
    }
}

void dinit_event_loop_disable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t dc23_watcher)
{
    (void)loop;
    for (size_t i = 0; i < loop_fd_count; i++) {
        if (loop_fds[i].id == dc23_watcher) {
            loop_fds[i].active = false;
        }
    }
}

void dinit_event_loop_enable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t dc23_watcher,
        unsigned events)
{
    (void)loop;
    for (size_t i = 0; i < loop_fd_count; i++) {
        if (loop_fds[i].id == dc23_watcher) {
            loop_fds[i].active = true;
            loop_fds[i].events = events;
        }
    }
}

dinit_timer_watcher_t dinit_event_loop_add_timer(dinit_event_loop_t *loop,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user)
{
    (void)loop;
    if (loop_timer_count >= MAX_WATCHERS) return DINIT_WATCHER_INVALID;
    loop_timer_t *t = &loop_timers[loop_timer_count++];
    t->id = timer_next_id++;
    t->deadline = *deadline;
    t->cb = cb;
    t->user = user;
    t->active = true;
    return t->id;
}

void dinit_event_loop_remove_timer(dinit_event_loop_t *loop, dinit_timer_watcher_t dc23_watcher)
{
    (void)loop;
    for (size_t i = 0; i < loop_timer_count; i++) {
        if (loop_timers[i].id == dc23_watcher) {
            loop_timers[i] = loop_timers[--loop_timer_count];
            return;
        }
    }
}

dinit_child_watcher_t dinit_event_loop_add_child(dinit_event_loop_t *loop, pid_t pid,
        dinit_child_cb_t cb, void *user)
{
    (void)loop;
    if (loop_child_count >= MAX_WATCHERS) return DINIT_WATCHER_INVALID;
    loop_child_t *w = &loop_children[loop_child_count++];
    w->id = child_next_id++;
    w->pid = pid;
    w->cb = cb;
    w->user = user;
    return w->id;
}

void dinit_event_loop_remove_child(dinit_event_loop_t *loop, dinit_child_watcher_t dc23_watcher)
{
    (void)loop;
    for (size_t i = 0; i < loop_child_count; i++) {
        if (loop_children[i].id == dc23_watcher) {
            loop_children[i] = loop_children[--loop_child_count];
            return;
        }
    }
}

dinit_signal_watcher_t dinit_event_loop_add_signal(dinit_event_loop_t *loop, int signo,
        dinit_signal_cb_t cb, void *user)
{
    (void)loop;
    (void)signo;
    (void)cb;
    (void)user;
    return DINIT_WATCHER_INVALID;
}

void dinit_event_loop_remove_signal(dinit_event_loop_t *loop, dinit_signal_watcher_t dc23_watcher)
{
    (void)loop;
    (void)dc23_watcher;
}

void dinit_event_loop_get_time(dinit_event_loop_t *loop, dinit_timeval_t *tv)
{
    if (loop != nullptr) {
        *tv = loop->now;
    }
    else {
        tv->sec = 0;
        tv->nsec = 0;
    }
}
