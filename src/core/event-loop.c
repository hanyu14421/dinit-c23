/* Linux epoll/signalfd/timerfd event loop implementation for dinit-c23.
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted to C23 for the dinit-c23 project.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "core/dinit-log.h"
#include "core/event-loop.h"
#include "core/dinit-ll.h"

#define EVENT_LOOP_INITIAL_FD_CAPACITY 16
#define EVENT_LOOP_INITIAL_TIMER_CAPACITY 8
#define EVENT_LOOP_INITIAL_CHILD_CAPACITY 8
#define EVENT_LOOP_INITIAL_SIGNAL_CAPACITY 4
#define EVENT_LOOP_MAX_EVENTS 64

struct dinit_event_loop {
    int epoll_fd;
    bool running;
    bool exit_requested;

    /* Timer heap. */
    struct timer_entry {
        int id;
        dinit_timeval_t deadline;
        dinit_timer_cb_t cb;
        void *user;
    } *timers;
    size_t timer_count;
    size_t timer_capacity;
    int timer_next_id;
    int timer_fd;       /* single timerfd for the next deadline */
    dinit_fd_watcher_t timer_fd_watcher;

    /* FD watchers indexed by watcher id. */
    struct fd_entry {
        int id;
        int fd;
        unsigned events;
        bool active;        /* registered in epoll? */
        bool pending_remove;
        dinit_fd_cb_t cb;
        void *user;
    } *fds;
    size_t fd_count;
    size_t fd_capacity;
    int fd_next_id;

    /* Child watchers. */
    struct child_entry {
        int id;
        pid_t pid;
        dinit_child_cb_t cb;
        void *user;
    } *children;
    size_t child_count;
    size_t child_capacity;
    int child_next_id;

    /* Signal watchers. */
    struct signal_entry {
        int id;
        int signo;
        dinit_signal_cb_t cb;
        void *user;
    } *signals;
    size_t signal_count;
    size_t signal_capacity;
    int signal_next_id;
    int signalfd_fd;
    dinit_fd_watcher_t signalfd_watcher;
    sigset_t signal_mask;
};

/* Local logging helper; forwards to dinit-log.h API. */
__attribute__((unused)) static void log_err(const char *msg)
{
    log_msg_begin(DLOG_ERROR, msg);
    log_msg_end(nullptr);
}

/* ---------- time helpers ---------- */

__attribute__((unused)) static void timeval_to_timespec(const dinit_timeval_t *tv, struct timespec *ts)
{
    ts->tv_sec = (time_t)tv->sec;
    ts->tv_nsec = tv->nsec;
}

static void dinit_timeval_from_timespec(dinit_timeval_t *tv, const struct timespec *ts)
{
    tv->sec = ts->tv_sec;
    tv->nsec = (int32_t)ts->tv_nsec;
}

/* ---------- fd watcher vector ---------- */

static struct fd_entry *fd_entry_by_id(dinit_event_loop_t *loop, int id)
{
    for (size_t i = 0; i < loop->fd_count; ++i) {
        if (loop->fds[i].id == id) return &loop->fds[i];
    }
    return nullptr;
}

static int fd_entry_alloc(dinit_event_loop_t *loop)
{
    if (loop->fd_count == loop->fd_capacity) {
        size_t new_cap = loop->fd_capacity ? loop->fd_capacity * 2 : EVENT_LOOP_INITIAL_FD_CAPACITY;
        struct fd_entry *new_fds = realloc(loop->fds, new_cap * sizeof(*new_fds));
        if (!new_fds) return -1;
        loop->fds = new_fds;
        loop->fd_capacity = new_cap;
    }
    int id = loop->fd_next_id++;
    if (id == DINIT_WATCHER_INVALID) id = loop->fd_next_id++; /* skip sentinel */
    struct fd_entry *e = &loop->fds[loop->fd_count++];
    memset(e, 0, sizeof(*e));
    e->id = id;
    e->fd = -1;
    return id;
}

static void fd_entry_remove_at(dinit_event_loop_t *loop, size_t idx)
{
    if (idx >= loop->fd_count) return;
    loop->fds[idx] = loop->fds[--loop->fd_count];
}

/* ---------- timer heap ---------- */

static void timer_heap_swap(struct timer_entry *a, struct timer_entry *b)
{
    struct timer_entry t = *a; *a = *b; *b = t;
}

static void timer_heap_sift_up(dinit_event_loop_t *loop, size_t idx)
{
    while (idx > 0) {
        size_t parent = (idx - 1) / 2;
        if (dinit_timeval_compare(&loop->timers[idx].deadline,
                                  &loop->timers[parent].deadline) >= 0) break;
        timer_heap_swap(&loop->timers[idx], &loop->timers[parent]);
        idx = parent;
    }
}

static void timer_heap_sift_down(dinit_event_loop_t *loop, size_t idx)
{
    for (;;) {
        size_t left = idx * 2 + 1;
        size_t right = left + 1;
        size_t smallest = idx;
        if (left < loop->timer_count &&
            dinit_timeval_compare(&loop->timers[left].deadline,
                                  &loop->timers[smallest].deadline) < 0)
            smallest = left;
        if (right < loop->timer_count &&
            dinit_timeval_compare(&loop->timers[right].deadline,
                                  &loop->timers[smallest].deadline) < 0)
            smallest = right;
        if (smallest == idx) break;
        timer_heap_swap(&loop->timers[idx], &loop->timers[smallest]);
        idx = smallest;
    }
}

/* Verification hook: true when every node in the timer heap is no later than its children.
 * The heap order is an internal invariant; a unit test cannot observe it through timers firing
 * (a single-threaded loop repairs the order on the next root pop), so it checks this instead. */
bool dinit_event_loop_timer_heap_is_valid(const dinit_event_loop_t *loop)
{
    for (size_t i = 1; i < loop->timer_count; i++) {
        size_t parent = (i - 1) / 2;
        if (dinit_timeval_compare(&loop->timers[i].deadline,
                                  &loop->timers[parent].deadline) < 0) {
            return false;
        }
    }
    return true;
}

static int timer_entry_alloc(dinit_event_loop_t *loop)
{
    if (loop->timer_count == loop->timer_capacity) {
        size_t new_cap = loop->timer_capacity ? loop->timer_capacity * 2
                                              : EVENT_LOOP_INITIAL_TIMER_CAPACITY;
        struct timer_entry *new_timers = realloc(loop->timers, new_cap * sizeof(*new_timers));
        if (!new_timers) return -1;
        loop->timers = new_timers;
        loop->timer_capacity = new_cap;
    }
    int id = loop->timer_next_id++;
    if (id == DINIT_WATCHER_INVALID) id = loop->timer_next_id++;
    return id;
}

__attribute__((unused)) static struct timer_entry *timer_entry_by_id(dinit_event_loop_t *loop, int id)
{
    for (size_t i = 0; i < loop->timer_count; ++i) {
        if (loop->timers[i].id == id) return &loop->timers[i];
    }
    return nullptr;
}

static void timer_arm(dinit_event_loop_t *loop)
{
    struct itimerspec its = {0};
    if (loop->timer_count > 0) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        dinit_timeval_t now;
        dinit_timeval_from_timespec(&now, &now_ts);

        const dinit_timeval_t *deadline = &loop->timers[0].deadline;
        if (dinit_timeval_compare(deadline, &now) > 0) {
            dinit_timeval_t diff;
            diff.sec = deadline->sec - now.sec;
            diff.nsec = deadline->nsec - now.nsec;
            if (diff.nsec < 0) {
                diff.nsec += 1000000000;
                diff.sec -= 1;
            }
            its.it_value.tv_sec = (time_t)diff.sec;
            its.it_value.tv_nsec = diff.nsec;
        } else {
            /* already expired */
            its.it_value.tv_sec = 0;
            its.it_value.tv_nsec = 1;
        }
    }
    if (timerfd_settime(loop->timer_fd, 0, &its, nullptr) < 0) {
        log_msg_begin(DLOG_ERROR, "timerfd_settime failed: ");
        log_msg_part(strerror(errno));
        log_msg_end(nullptr);
    }
}

static dinit_rearm_t timer_fd_callback(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    dinit_event_loop_t *loop = (dinit_event_loop_t *)user;
    uint64_t exp;
    ssize_t r = read(loop->timer_fd, &exp, sizeof(exp));
    (void)r;

    dinit_timeval_t now;
    dinit_timeval_now(&now);

    while (loop->timer_count > 0 &&
           dinit_timeval_compare(&loop->timers[0].deadline, &now) <= 0) {
        struct timer_entry e = loop->timers[0];
        /* remove from heap */
        loop->timers[0] = loop->timers[--loop->timer_count];
        if (loop->timer_count > 0) timer_heap_sift_down(loop, 0);
        timer_arm(loop);
        if (e.cb) e.cb(e.user);
    }
    timer_arm(loop);
    return DINIT_REARM_REARM;
}

/* ---------- signal handling ---------- */

static dinit_rearm_t signalfd_callback(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    dinit_event_loop_t *loop = (dinit_event_loop_t *)user;
    struct signalfd_siginfo fdsi;
    for (;;) {
        ssize_t n = read(loop->signalfd_fd, &fdsi, sizeof(fdsi));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            log_msg_begin(DLOG_ERROR, "signalfd read: ");
            log_msg_part(strerror(errno));
            log_msg_end(nullptr);
            break;
        }
        if ((size_t)n != sizeof(fdsi)) break;
        int signo = (int)fdsi.ssi_signo;
        for (size_t i = 0; i < loop->signal_count; ++i) {
            if (loop->signals[i].signo == signo && loop->signals[i].cb) {
                loop->signals[i].cb(signo, loop->signals[i].user);
            }
        }
        if (signo == SIGCHLD) {
            /* drain child statuses for watched pids */
            for (size_t i = 0; i < loop->child_count; ) {
                struct child_entry *ce = &loop->children[i];
                siginfo_t info;
                memset(&info, 0, sizeof(info));
                int r = waitid(P_PID, ce->pid, &info, WEXITED | WNOHANG);
                if (r == 0 && info.si_pid != 0) {
                    dinit_proc_status_t ps = {0};
                    if (info.si_code == CLD_EXITED) {
                        ps.did_exit = true;
                        ps.exit_status = info.si_status;
                    } else if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
                        ps.did_term = true;
                        ps.term_signal = info.si_status;
                        if (info.si_code == CLD_DUMPED) ps.did_fail = true;
                    }
                    dinit_child_cb_t cb = ce->cb;
                    pid_t pid = ce->pid;
                    void *cu = ce->user;
                    /* remove before callback in case callback re-adds */
                    loop->children[i] = loop->children[--loop->child_count];
                    if (cb) cb(pid, &ps, cu);
                } else {
                    ++i;
                }
            }
        }
    }
    return DINIT_REARM_REARM;
}

/* ---------- fd watcher callback wrapper ---------- */

static void fd_dispatch_id(dinit_event_loop_t *loop, int id, int fd, unsigned revents)
{
    struct fd_entry *e = fd_entry_by_id(loop, id);
    if (e == nullptr || e->pending_remove || e->fd != fd || !e->cb) return;
    dinit_rearm_t action = e->cb(fd, revents, e->user);
    if (action == DINIT_REARM_NONE) {
        /* Removal only unregisters; the descriptor stays with whoever owns it. Callers that
         * want it closed do so themselves (most already run their own cleanup for the fd). */
        dinit_event_loop_remove_fd(loop, id);
    }
}

__attribute__((unused)) static void fd_dispatch(dinit_event_loop_t *loop, int fd, unsigned revents)
{
    /* Find entry by fd. */
    for (size_t i = 0; i < loop->fd_count; ++i) {
        struct fd_entry *e = &loop->fds[i];
        if (e->fd != fd || e->pending_remove) continue;
        if (!e->cb) continue;
        dinit_fd_watcher_t id = e->id;
        dinit_rearm_t action = e->cb(fd, revents, e->user);
        if (action == DINIT_REARM_NONE) {
            dinit_event_loop_remove_fd(loop, id);
        }
        return;
    }
}

/* ---------- public API ---------- */

dinit_event_loop_t *dinit_event_loop_new(void)
{
    dinit_event_loop_t *loop = calloc(1, sizeof(*loop));
    if (!loop) return nullptr;

    loop->epoll_fd = -1;
    loop->timer_fd = -1;
    loop->signalfd_fd = -1;
    loop->fd_next_id = 1;
    loop->timer_next_id = 1;
    loop->child_next_id = 1;
    loop->signal_next_id = 1;

    loop->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epoll_fd < 0) goto fail;

    loop->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (loop->timer_fd < 0) goto fail;

    sigemptyset(&loop->signal_mask);

    loop->signalfd_fd = signalfd(-1, &loop->signal_mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (loop->signalfd_fd < 0) goto fail;

    /* Internal watchers for timerfd and signalfd. */
    loop->timer_fd_watcher = dinit_event_loop_add_fd(loop, loop->timer_fd,
            DINIT_EV_READ, timer_fd_callback, loop);
    if (loop->timer_fd_watcher == DINIT_WATCHER_INVALID) goto fail;

    loop->signalfd_watcher = dinit_event_loop_add_fd(loop, loop->signalfd_fd,
            DINIT_EV_READ, signalfd_callback, loop);
    if (loop->signalfd_watcher == DINIT_WATCHER_INVALID) goto fail;

    return loop;

fail:
    dinit_event_loop_free(loop);
    return nullptr;
}

void dinit_event_loop_free(dinit_event_loop_t *loop)
{
    if (!loop) return;
    if (loop->epoll_fd >= 0) close(loop->epoll_fd);
    if (loop->timer_fd >= 0) close(loop->timer_fd);
    if (loop->signalfd_fd >= 0) close(loop->signalfd_fd);
    free(loop->fds);
    free(loop->timers);
    free(loop->children);
    free(loop->signals);
    free(loop);
}

int dinit_event_loop_run(dinit_event_loop_t *loop)
{
    /* Process one batch of events and return.  Callers that want to keep running
     * (dinit main loop, shutdown) loop around this; that keeps the "run until no
     * more active services / until terminated" decision in the caller, matching
     * the upstream dasynq semantics. */
    loop->running = true;
    loop->exit_requested = false;

    struct epoll_event events[EVENT_LOOP_MAX_EVENTS];
    int timeout = -1;

    /* If we have timers or pending children, use a short timeout. */
    if (loop->timer_count > 0 || loop->child_count > 0) {
        timeout = 1000; /* 1 second; refined by timerfd */
    }

    int n;
    do {
        n = epoll_wait(loop->epoll_fd, events, EVENT_LOOP_MAX_EVENTS, timeout);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        log_msg_begin(DLOG_ERROR, "epoll_wait: ");
        log_msg_part(strerror(errno));
        log_msg_end(nullptr);
        return -1;
    }

    /* Signals first. A child that exits and closes its readiness pipe makes both the
     * signalfd and the pipe ready in the same epoll round. If the pipe were dispatched
     * first, dinit would report "failed to start" before the exit status was reaped,
     * and the SERVICEEVENT would carry an empty si_code/si_status - upstream dispatches
     * SIGCHLD (dasynq) ahead of the readiness fd, so its event always carries the status.
     * Marking the entry as handled keeps the loop below from dispatching it twice. */
    if (loop->signalfd_fd >= 0) {
        for (int i = 0; i < n; ++i) {
            if ((int)(events[i].data.u32 >> 16) == loop->signalfd_fd) {
                fd_dispatch_id(loop, (int)(events[i].data.u32 & 0xffff),
                        loop->signalfd_fd, DINIT_EV_READ);
                events[i].data.u32 = 0;
            }
        }
    }

    for (int i = 0; i < n; ++i) {
        if (events[i].data.u32 == 0) continue;
        int fd = (int)(events[i].data.u32 >> 16);
        int ev_id = (int)(events[i].data.u32 & 0xffff);
        unsigned revents = 0;
        if (events[i].events & EPOLLIN) revents |= DINIT_EV_READ;
        if (events[i].events & EPOLLOUT) revents |= DINIT_EV_WRITE;
        if (events[i].events & EPOLLERR) revents |= DINIT_EV_ERROR;
        if (events[i].events & EPOLLHUP) revents |= DINIT_EV_HUP;
        fd_dispatch_id(loop, ev_id, fd, revents);
        if (loop->exit_requested) break;
    }

    /* Fire any expired timers even if epoll returned early. */
    if (!loop->exit_requested && loop->timer_count > 0) {
        timer_fd_callback(loop->timer_fd, DINIT_EV_READ, loop);
    }

    return 0;
}

void dinit_event_loop_exit(dinit_event_loop_t *loop)
{
    if (loop) loop->exit_requested = true;
}

dinit_fd_watcher_t dinit_event_loop_add_fd(dinit_event_loop_t *loop, int fd, unsigned events,
        dinit_fd_cb_t cb, void *user)
{
    if (fd < 0 || !cb) return DINIT_WATCHER_INVALID;

    /* A previously-watched descriptor may have been closed without its bookkeeping
     * entry being removed; the number can then be reused.  Drop any stale entry so
     * that dispatch (which is keyed on the entry id) never sees a duplicate. */
    for (size_t i = 0; i < loop->fd_count; ) {
        if (loop->fds[i].fd == fd) {
            epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
            fd_entry_remove_at(loop, i);
            continue;
        }
        i++;
    }

    int id = fd_entry_alloc(loop);
    if (id < 0) return DINIT_WATCHER_INVALID;

    struct fd_entry *e = &loop->fds[loop->fd_count - 1];
    e->fd = fd;
    e->events = events;
    e->active = true;
    e->pending_remove = false;
    e->cb = cb;
    e->user = user;

    struct epoll_event ev = {0};
    ev.events = 0;
    if (events & DINIT_EV_READ) ev.events |= EPOLLIN;
    if (events & DINIT_EV_WRITE) ev.events |= EPOLLOUT;
    ev.data.u32 = ((unsigned)fd << 16) | ((unsigned)id & 0xffffu);

    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        e->active = false;
        fd_entry_remove_at(loop, loop->fd_count - 1);
        return DINIT_WATCHER_INVALID;
    }

    return id;
}

void dinit_event_loop_remove_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher)
{
    for (size_t i = 0; i < loop->fd_count; ++i) {
        struct fd_entry *e = &loop->fds[i];
        if (e->id != watcher) continue;
        if (e->active) {
            epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, e->fd, nullptr);
        }
        /* The descriptor is left open: the watcher only borrows it. Callers that own the fd
         * close it themselves, which is also what upstream's dasynq watchers do. */
        fd_entry_remove_at(loop, i);
        return;
    }
}

void dinit_event_loop_disable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher)
{
    struct fd_entry *e = fd_entry_by_id(loop, watcher);
    if (!e || !e->active) return;
    struct epoll_event ev = {0};
    ev.events = 0; /* disabled */
    ev.data.u32 = ((unsigned)e->fd << 16) | ((unsigned)e->id & 0xffffu);
    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_MOD, e->fd, &ev) == 0) {
        e->active = false;
    }
}

void dinit_event_loop_enable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher,
        unsigned events)
{
    struct fd_entry *e = fd_entry_by_id(loop, watcher);
    if (!e) return;

    struct epoll_event ev = {0};
    ev.events = 0;
    if (events & DINIT_EV_READ) ev.events |= EPOLLIN;
    if (events & DINIT_EV_WRITE) ev.events |= EPOLLOUT;
    ev.data.u32 = ((unsigned)e->fd << 16) | ((unsigned)e->id & 0xffffu);

    int op = e->active ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    int rc = epoll_ctl(loop->epoll_fd, op, e->fd, &ev);
    /* disable_fd() parks the descriptor with EPOLL_CTL_MOD(events=0) instead of removing
     * it, so the addition can fail with EEXIST when a watcher is re-enabled after being
     * disabled. Fall back to MOD, otherwise a disable/enable cycle silently stops
     * delivering events (the boot-failure console prompt hit exactly this on its second
     * pass: the fd was never re-armed and typed characters were never seen). */
    if (rc < 0 && op == EPOLL_CTL_ADD && errno == EEXIST) {
        rc = epoll_ctl(loop->epoll_fd, EPOLL_CTL_MOD, e->fd, &ev);
    }
    if (rc == 0) {
        e->active = true;
        e->events = events;
    }
}

dinit_timer_watcher_t dinit_event_loop_add_timer(dinit_event_loop_t *loop,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user)
{
    if (!deadline || !cb) return DINIT_WATCHER_INVALID;

    int id = timer_entry_alloc(loop);
    if (id < 0) return DINIT_WATCHER_INVALID;

    struct timer_entry *e = &loop->timers[loop->timer_count++];
    e->id = id;
    e->deadline = *deadline;
    e->cb = cb;
    e->user = user;

    timer_heap_sift_up(loop, loop->timer_count - 1);
    timer_arm(loop);
    return id;
}

void dinit_event_loop_remove_timer(dinit_event_loop_t *loop, dinit_timer_watcher_t watcher)
{
    for (size_t i = 0; i < loop->timer_count; ++i) {
        if (loop->timers[i].id == watcher) {
            loop->timers[i] = loop->timers[--loop->timer_count];
            if (i < loop->timer_count) {
                /* The element moved into the hole can be earlier or later than its new parent.
                 * Sifting only downwards leaves it in place when it is earlier, which breaks
                 * the heap order for every later deadline comparison. */
                if (i > 0 && dinit_timeval_compare(&loop->timers[i].deadline,
                            &loop->timers[(i - 1) / 2].deadline) < 0) {
                    timer_heap_sift_up(loop, i);
                }
                else {
                    timer_heap_sift_down(loop, i);
                }
            }
            timer_arm(loop);
            return;
        }
    }
}

dinit_child_watcher_t dinit_event_loop_add_child(dinit_event_loop_t *loop, pid_t pid,
        dinit_child_cb_t cb, void *user)
{
    if (pid <= 0 || !cb) return DINIT_WATCHER_INVALID;

    if (loop->child_count == loop->child_capacity) {
        size_t new_cap = loop->child_capacity ? loop->child_capacity * 2
                                              : EVENT_LOOP_INITIAL_CHILD_CAPACITY;
        struct child_entry *new_children = realloc(loop->children, new_cap * sizeof(*new_children));
        if (!new_children) return DINIT_WATCHER_INVALID;
        loop->children = new_children;
        loop->child_capacity = new_cap;
    }

    int id = loop->child_next_id++;
    if (id == DINIT_WATCHER_INVALID) id = loop->child_next_id++;

    struct child_entry *e = &loop->children[loop->child_count++];
    e->id = id;
    e->pid = pid;
    e->cb = cb;
    e->user = user;

    /* Ensure SIGCHLD is in the signalfd mask. Without it this watcher would never be
     * notified, so report the failure instead of handing back a watcher that never fires. */
    if (!sigismember(&loop->signal_mask, SIGCHLD)) {
        /* previous is the thread's real mask, which is what a rollback must restore:
         * loop->signal_mask only lists the signals the loop manages, so setting the mask
         * back to it would also unblock anything blocked before the loop was created. */
        sigset_t previous;
        sigaddset(&loop->signal_mask, SIGCHLD);
        if (sigprocmask(SIG_BLOCK, &loop->signal_mask, &previous) < 0) {
            sigdelset(&loop->signal_mask, SIGCHLD);
            loop->child_count--;
            return DINIT_WATCHER_INVALID;
        }
        if (signalfd(loop->signalfd_fd, &loop->signal_mask, 0) < 0) {
            sigdelset(&loop->signal_mask, SIGCHLD);
            sigprocmask(SIG_SETMASK, &previous, nullptr);
            loop->child_count--;
            return DINIT_WATCHER_INVALID;
        }
    }

    return id;
}

void dinit_event_loop_remove_child(dinit_event_loop_t *loop, dinit_child_watcher_t watcher)
{
    for (size_t i = 0; i < loop->child_count; ++i) {
        if (loop->children[i].id == watcher) {
            loop->children[i] = loop->children[--loop->child_count];
            return;
        }
    }
}

dinit_signal_watcher_t dinit_event_loop_add_signal(dinit_event_loop_t *loop, int signo,
        dinit_signal_cb_t cb, void *user)
{
    if (signo <= 0 || !cb) return DINIT_WATCHER_INVALID;

    if (loop->signal_count == loop->signal_capacity) {
        size_t new_cap = loop->signal_capacity ? loop->signal_capacity * 2
                                               : EVENT_LOOP_INITIAL_SIGNAL_CAPACITY;
        struct signal_entry *new_signals = realloc(loop->signals, new_cap * sizeof(*new_signals));
        if (!new_signals) return DINIT_WATCHER_INVALID;
        loop->signals = new_signals;
        loop->signal_capacity = new_cap;
    }

    int id = loop->signal_next_id++;
    if (id == DINIT_WATCHER_INVALID) id = loop->signal_next_id++;

    struct signal_entry *e = &loop->signals[loop->signal_count++];
    e->id = id;
    e->signo = signo;
    e->cb = cb;
    e->user = user;

    if (!sigismember(&loop->signal_mask, signo)) {
        sigset_t previous;
        sigaddset(&loop->signal_mask, signo);
        if (sigprocmask(SIG_BLOCK, &loop->signal_mask, &previous) < 0) {
            sigdelset(&loop->signal_mask, signo);
            loop->signal_count--;
            return DINIT_WATCHER_INVALID;
        }
        if (signalfd(loop->signalfd_fd, &loop->signal_mask, 0) < 0) {
            sigdelset(&loop->signal_mask, signo);
            sigprocmask(SIG_SETMASK, &previous, nullptr);
            loop->signal_count--;
            return DINIT_WATCHER_INVALID;
        }
    }

    return id;
}

void dinit_event_loop_remove_signal(dinit_event_loop_t *loop, dinit_signal_watcher_t watcher)
{
    for (size_t i = 0; i < loop->signal_count; ++i) {
        if (loop->signals[i].id == watcher) {
            loop->signals[i] = loop->signals[--loop->signal_count];
            return;
        }
    }
}

void dinit_event_loop_get_time(dinit_event_loop_t *loop, dinit_timeval_t *tv)
{
    (void)loop;
    dinit_timeval_now(tv);
}


