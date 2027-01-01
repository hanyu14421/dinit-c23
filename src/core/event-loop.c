/* Linux epoll/signalfd/timerfd event loop implementation for dinit-c23.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

#include "core/c23_ext.h"
#include "core/dinit-log.h"
#include "core/event-loop.h"
#include "core/dinit-ll.h"

#define EVENT_LOOP_INITIAL_FD_CAPACITY 16
#define EVENT_LOOP_INITIAL_TIMER_CAPACITY 8
#define EVENT_LOOP_INITIAL_CHILD_CAPACITY 8
#define EVENT_LOOP_INITIAL_SIGNAL_CAPACITY 4
#define EVENT_LOOP_MAX_EVENTS 64

/* One queue per clock, each driven by its own timerfd. A CLOCK_MONOTONIC and a
 * CLOCK_REALTIME descriptor are created per loop and kept registered for the loop's
 * lifetime, whether or not anything is armed on the system clock, so the descriptor
 * budget does not depend on what the caller arms. */
struct timer_entry {
    int id;
    dinit_timeval_t deadline;
    dinit_timer_cb_t cb;
    void *user;
};

typedef struct timer_queue {
    struct timer_entry *entries;
    size_t count;
    size_t capacity;
    int fd;
    clockid_t clock;
    /* The timerfd is an accuracy optimisation, not the source of truth: timers are also
     * dispatched from the deadline itself after every epoll_wait(). This flag records that the
     * tunable side is not trusted (timerfd_settime() failed, or reading the fd failed), so the
     * loop can fall back to computing an exact epoll timeout instead of the usual 1-second
     * cap. Without it, a daemon whose timerfd stopped working would still fire every timer --
     * just up to a second late, which for a 100 ms start timeout is a different program. */
    bool degraded;
    /* Whether the timerfd is currently armed, and for which deadline. timer_queue_arm() runs
     * after every dispatch and every loop pass; with this cached, re-arming for the same
     * earliest deadline is free (no timerfd_settime). The flag is cleared when the one-shot
     * timerfd fires and is read. */
    bool armed;
    dinit_timeval_t armed_deadline;
} timer_queue_t;

struct dinit_event_loop {
    int epoll_fd;
    bool running;
    bool exit_requested;

    timer_queue_t timers_mono;   /* CLOCK_MONOTONIC: every deadline the daemon uses */
    timer_queue_t timers_sys;    /* CLOCK_REALTIME: wall-clock deadlines */
    unsigned timer_next_id;
    dinit_fd_watcher_t timer_fd_watcher;
    dinit_fd_watcher_t sys_timer_fd_watcher;

    /* FD watchers indexed by watcher id. */
    struct fd_entry {
        int id;
        int fd;
        unsigned events;
        bool active;        /* registered in epoll, or emulated? */
        bool emulated;      /* epoll refused the fd (EPERM); dispatched each iteration */
        bool emulated_sent; /* already dispatched in the current run() */
        bool pending_remove;
        dinit_fd_cb_t cb;
        void *user;
    } *fds;
    size_t fd_count;
    size_t fd_capacity;
    unsigned fd_next_id;

    /* Child watchers. */
    struct child_entry {
        int id;
        pid_t pid;
        dinit_child_cb_t cb;
        void *user;
    } *children;
    size_t child_count;
    size_t child_capacity;
    unsigned child_next_id;

    /* Signal watchers. */
    struct signal_entry {
        int id;
        /* Delivery order and the "was this watcher registered when the signal arrived" bound
         * are taken from this counter, not from `id`: ids wrap (see next_watcher_id()) and a
         * wrapped id would otherwise compare as "older" than the watchers live at the time.
         * 64 bits never wraps in practice. */
        unsigned long long seq;
        int signo;
        dinit_signal_cb_t cb;
        void *user;
    } *signals;
    size_t signal_count;
    size_t signal_capacity;
    unsigned signal_next_id;
    unsigned long long signal_next_seq;
    int signalfd_fd;
    dinit_fd_watcher_t signalfd_watcher;
    sigset_t signal_mask;
};

/* ---------- epoll event tagging ---------- */

/* epoll hands back one 64-bit data word per event. Keep the descriptor and the watcher id
 * in separate 32-bit halves: descriptors are only limited by RLIMIT_NOFILE (1065536 on a
 * default Linux box, and systemd raises it to 524288), and fd watcher ids come from a
 * monotonic counter that wraps at 2^31, so neither fits a 16-bit field. The previous
 * 16/16 split truncated both; an event whose descriptor came back wrong was then dropped
 * by the "entry->fd != fd" check in fd_dispatch_id(), which loses it entirely - the
 * watcher simply never fires again. */
static inline uint64_t fd_event_tag(int fd, int id)
{
    return ((uint64_t)(uint32_t)fd << 32) | (uint64_t)(uint32_t)id;
}

static inline int fd_event_tag_fd(uint64_t tag)
{
    return (int)(uint32_t)(tag >> 32);
}

static inline int fd_event_tag_id(uint64_t tag)
{
    return (int)(uint32_t)(tag & 0xffffffffu);
}

/* ---------- watcher ids ---------- */

/* Watcher ids are handed out by a per-kind counter. Two properties matter:
 *
 *   - the counter is unsigned and masked, so handing out ids never overflows a signed int
 *     (which would be undefined behaviour) no matter how long the loop runs;
 *   - an id that is still in use after the counter wraps is skipped, so a wrapped id cannot
 *     alias an existing watcher. Id 0 is skipped too, so the window covers the live ids plus
 *     the skipped zero; returning DINIT_WATCHER_INVALID means the input was inconsistent
 *     (more ids marked taken than `live` watchers exist) and every id in reach was taken.
 *
 * Id 0 is never handed out (it is what a zeroed entry holds), and the counter starts at 1.
 */
#define DINIT_WATCHER_ID_MASK 0x7fffffffu

int dinit_event_loop_alloc_watcher_id(unsigned *next, size_t live, dinit_id_taken_fn taken,
        void *ctx)
{
    for (size_t tries = 0; tries < live + 2; ++tries) {
        int id = (int)((*next)++ & DINIT_WATCHER_ID_MASK);
        if (id == 0) continue;
        if (taken == nullptr || !taken(ctx, id)) return id;
    }
    return DINIT_WATCHER_INVALID;
}

/* ---------- fd watcher vector ---------- */

static struct fd_entry *fd_entry_by_id(dinit_event_loop_t *loop, int id)
{
    for (size_t i = 0; i < loop->fd_count; ++i) {
        if (loop->fds[i].id == id) return &loop->fds[i];
    }
    return nullptr;
}

static bool fd_id_taken(void *ctx, int id)
{
    return fd_entry_by_id((dinit_event_loop_t *)ctx, id) != nullptr;
}

static int fd_entry_alloc(dinit_event_loop_t *loop)
{
    if (loop->fd_count == loop->fd_capacity &&
            c23_unlikely(!c23_array_grow(loop->fds, loop->fd_capacity,
                    EVENT_LOOP_INITIAL_FD_CAPACITY))) {
        return -1;
    }
    int id = dinit_event_loop_alloc_watcher_id(&loop->fd_next_id, loop->fd_count,
            fd_id_taken, loop);
    if (id == DINIT_WATCHER_INVALID) return -1;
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

/* ---------- timer queues ---------- */

static void timer_heap_swap(struct timer_entry *a, struct timer_entry *b)
{
    struct timer_entry t = *a; *a = *b; *b = t;
}

static void timer_sift_up(struct timer_entry *heap, size_t idx)
{
    while (idx > 0) {
        size_t parent = (idx - 1) / 2;
        if (dinit_timeval_compare(&heap[idx].deadline, &heap[parent].deadline) >= 0) break;
        timer_heap_swap(&heap[idx], &heap[parent]);
        idx = parent;
    }
}

static void timer_sift_down(struct timer_entry *heap, size_t count, size_t idx)
{
    for (;;) {
        size_t left = idx * 2 + 1;
        size_t right = left + 1;
        size_t smallest = idx;
        if (left < count &&
            dinit_timeval_compare(&heap[left].deadline, &heap[smallest].deadline) < 0)
            smallest = left;
        if (right < count &&
            dinit_timeval_compare(&heap[right].deadline, &heap[smallest].deadline) < 0)
            smallest = right;
        if (smallest == idx) break;
        timer_heap_swap(&heap[idx], &heap[smallest]);
        idx = smallest;
    }
}

/* Verification hook: the epoll tag must reproduce both halves exactly. The 16/16 split it
 * replaced passed every test that never used a descriptor or watcher id past 65535. */
bool dinit_event_loop_fd_tag_roundtrips(int fd, int id)
{
    uint64_t tag = fd_event_tag(fd, id);
    return fd_event_tag_fd(tag) == fd && fd_event_tag_id(tag) == id;
}

bool dinit_event_loop_fd_is_emulated(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher)
{
    struct fd_entry *e = fd_entry_by_id(loop, watcher);
    return e != nullptr && e->emulated;
}

/* Verification hook: true when every node in the monotonic timer heap is no later than its
 * children. The heap order is an internal invariant; a unit test cannot observe it through
 * timers firing (a single-threaded loop repairs the order on the next root pop), so it checks
 * this instead. */
bool dinit_event_loop_timer_heap_is_valid(const dinit_event_loop_t *loop)
{
    for (size_t i = 1; i < loop->timers_mono.count; i++) {
        size_t parent = (i - 1) / 2;
        if (dinit_timeval_compare(&loop->timers_mono.entries[i].deadline,
                                  &loop->timers_mono.entries[parent].deadline) < 0) {
            return false;
        }
    }
    return true;
}

static bool timer_id_taken(void *ctx, int id)
{
    dinit_event_loop_t *loop = (dinit_event_loop_t *)ctx;
    timer_queue_t *queues[2] = { &loop->timers_mono, &loop->timers_sys };
    for (int q = 0; q < 2; ++q) {
        for (size_t i = 0; i < queues[q]->count; ++i) {
            if (queues[q]->entries[i].id == id) return true;
        }
    }
    return false;
}

static int timer_entry_next_id(dinit_event_loop_t *loop)
{
    size_t live = loop->timers_mono.count + loop->timers_sys.count;
    return dinit_event_loop_alloc_watcher_id(&loop->timer_next_id, live, timer_id_taken, loop);
}

static bool timer_queue_reserve(timer_queue_t *q)
{
    if (q->count < q->capacity) return true;
    return c23_array_grow(q->entries, q->capacity, EVENT_LOOP_INITIAL_TIMER_CAPACITY);
}

/* Arm q's timerfd for the earliest deadline on its clock. */
static void timer_queue_arm(timer_queue_t *q)
{
    struct itimerspec its = {0};

    /* Already disarmed and nothing to arm: skip the syscall. */
    if (q->count == 0 && !q->armed) return;

    if (q->count > 0) {
        const dinit_timeval_t *deadline = &q->entries[0].deadline;
        if (q->armed && dinit_timeval_compare(deadline, &q->armed_deadline) == 0) {
            return;   /* already set for this exact deadline */
        }
        /* Absolute on both queues: CLOCK_MONOTONIC cannot be stepped, so an absolute deadline
         * and the relative countdown used before denote the same instant, and the absolute
         * form does not have to read the clock first. A deadline already in the past is
         * expressed as an absolute time too - timerfd reports that as readable immediately. */
        its.it_value.tv_sec = (time_t)deadline->sec;
        its.it_value.tv_nsec = deadline->nsec;
    }
    if (timerfd_settime(q->fd, TFD_TIMER_ABSTIME, &its, nullptr) < 0) {
        /* Report the transition, not every re-arm: the queue is re-armed after each dispatch,
         * so a permanently failing fd would otherwise write one log line per timer per round. */
        q->armed = false;
        if (!q->degraded) {
            q->degraded = true;
            log_msg_begin(DLOG_ERROR, "timerfd_settime failed (falling back to deadline-based "
                    "wakeups): ");
            log_msg_part(strerror(errno));
            log_msg_end(nullptr);
        }
        return;
    }
    if (q->degraded) {
        /* The fd works again; say so once and go back to the cheap 1-second cap. */
        q->degraded = false;
        log_msg_begin(DLOG_NOTICE, "timerfd_settime works again (restoring timerfd wakeups)");
        log_msg_end(nullptr);
    }
    if (q->count > 0) {
        q->armed = true;
        q->armed_deadline = q->entries[0].deadline;
    }
    else {
        q->armed = false;
    }
}

/* Drain the timerfd when its watcher fired (fd_ready), then fire every expired deadline.
 * The end-of-pass check passes fd_ready=false: the log-flush watch keeps a timer armed almost
 * all the time, and reading the timerfd on every pass would add a syscall to every loop
 * iteration while there is nothing to read. */
static void timer_queue_dispatch(timer_queue_t *q, bool fd_ready)
{
    uint64_t exp;
    ssize_t r = 0;
    if (fd_ready) {
        r = read(q->fd, &exp, sizeof(exp));
        if (r >= 0) {
            /* The timerfd is one-shot: once read, the kernel timer is disarmed until set again. */
            q->armed = false;
        }
    }
    if (r < 0 && errno != EAGAIN && errno != EINTR) {
        /* The fd is gone (EBADF) or otherwise unusable. Stop trusting it: waking up on the
         * deadline below still works, and the loop will compute a precise timeout from now on.
         * Read errors used to be discarded entirely, which meant a broken timerfd silently
         * turned every deadline into "whenever something else wakes the loop". */
        if (!q->degraded) {
            q->degraded = true;
            log_msg_begin(DLOG_ERROR, "timerfd read failed (falling back to deadline-based "
                    "wakeups): ");
            log_msg_part(strerror(errno));
            log_msg_end(nullptr);
        }
    }

    struct timespec now_ts;
    clock_gettime(q->clock, &now_ts);
    dinit_timeval_t now;
    dinit_timeval_from_timespec(&now, &now_ts);

    while (q->count > 0 && dinit_timeval_compare(&q->entries[0].deadline, &now) <= 0) {
        struct timer_entry e = q->entries[0];
        /* remove from heap */
        q->entries[0] = q->entries[--q->count];
        if (q->count > 0) timer_sift_down(q->entries, q->count, 0);
        timer_queue_arm(q);
        if (e.cb) e.cb(e.user);
    }
    timer_queue_arm(q);
}

static dinit_rearm_t timer_fd_callback([[maybe_unused]] int fd,
        [[maybe_unused]] unsigned revents, void *user)
{
    dinit_event_loop_t *loop = (dinit_event_loop_t *)user;
    timer_queue_dispatch(&loop->timers_mono, true);
    return DINIT_REARM_REARM;
}

static dinit_rearm_t sys_timer_fd_callback([[maybe_unused]] int fd,
        [[maybe_unused]] unsigned revents, void *user)
{
    dinit_event_loop_t *loop = (dinit_event_loop_t *)user;
    timer_queue_dispatch(&loop->timers_sys, true);
    return DINIT_REARM_REARM;
}

/* ---------- signal handling ---------- */

/* Deliver `signo` to every watcher that was registered when the signal arrived.
 *
 * The watcher vector is compacted by swap-with-last on removal, so walking it with a plain
 * "for (i = 0; i < count; i++)" while callbacks run lets a callback that removes itself (or
 * an earlier watcher) pull an unvisited watcher down into the slot the loop already passed:
 * that watcher is then silently skipped for this delivery. Scanning by increasing watcher id
 * instead makes removal harmless - ids are never reused, so the cursor simply goes on to the
 * next surviving watcher - and bounding the scan at the id counter captured on entry keeps a
 * watcher added from inside a callback from seeing a signal that arrived before it existed.
 * Removal, add and realloc are all safe here because nothing is held across the call. */
static void signal_dispatch(dinit_event_loop_t *loop, int signo)
{
    const unsigned long long seq_limit = loop->signal_next_seq;
    unsigned long long last_seq = 0;

    for (;;) {
        struct signal_entry *next = nullptr;
        for (size_t i = 0; i < loop->signal_count; ++i) {
            struct signal_entry *c = &loop->signals[i];
            if (c->signo != signo || !c->cb) continue;
            if (c->seq <= last_seq || c->seq >= seq_limit) continue;
            if (!next || c->seq < next->seq) next = c;
        }
        if (!next) break;

        /* Copy out before calling: the callback may realloc loop->signals or remove entries,
         * which invalidates `next`. */
        last_seq = next->seq;
        dinit_signal_cb_t cb = next->cb;
        void *cb_user = next->user;
        cb(signo, cb_user);
    }
}

/* Reap every child that has exited, not only the registered ones.
 *
 * dinit marks itself a subreaper (prctl(PR_SET_CHILD_SUBREAPER) in src/daemon/dinit.c), so a
 * service that double-forks hands its orphaned grandchild to us: that process becomes our
 * child, but no child watcher was ever registered for it. Reaping only the registered pids left
 * such an orphan as a zombie for the whole life of the daemon -- one per start of every
 * daemonising service, which is how pid exhaustion happens on a long-lived init. Hence
 * waitid(P_ALL, ...) rather than a pass over the registered pids.
 *
 * waitid(P_ALL) returns the registered pids as well, so this replaces the per-pid loop instead
 * of running alongside it: two loops would compete for the same status, and the loser would see
 * ECHILD and leave its watcher entry behind.
 */
static void reap_exited_children(dinit_event_loop_t *loop)
{
    for (;;) {
        siginfo_t info;
        memset(&info, 0, sizeof(info));
        if (waitid(P_ALL, (id_t)0, &info, WEXITED | WNOHANG) != 0) {
            if (errno == EINTR) continue;
            /* ECHILD: no children left. This is the normal way the loop ends. */
            break;
        }
        if (info.si_pid == 0) break;    /* children exist, but none has exited */

        dinit_proc_status_t ps = {0};
        if (info.si_code == CLD_EXITED) {
            ps.did_exit = true;
            ps.exit_status = info.si_status;
        }
        else if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
            ps.did_term = true;
            ps.term_signal = info.si_status;
            if (info.si_code == CLD_DUMPED) ps.did_fail = true;
        }

        size_t i = 0;
        while (i < loop->child_count && loop->children[i].pid != info.si_pid) ++i;
        if (i == loop->child_count) {
            /* Nobody is waiting for this one -- an orphan that reparented to us. Reaping it is
             * the whole point of the call; there is no callback to run. */
            continue;
        }

        dinit_child_cb_t cb = loop->children[i].cb;
        pid_t pid = loop->children[i].pid;
        void *cu = loop->children[i].user;
        /* remove before calling: the callback may add or remove watchers */
        loop->children[i] = loop->children[--loop->child_count];
        if (cb) cb(pid, &ps, cu);
    }
}

static dinit_rearm_t signalfd_callback([[maybe_unused]] int fd,
        [[maybe_unused]] unsigned revents, void *user)
{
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
        signal_dispatch(loop, signo);
        if (signo == SIGCHLD) {
            reap_exited_children(loop);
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

/* ---------- public API ---------- */

/* Destructor for a local dinit_event_loop_t* under c23_cleanup: on any early
 * return the whole loop (fds + arrays) is torn down exactly as dinit_event_loop_free
 * does; on success we clear the pointer to transfer ownership to the caller. */
static void event_loop_ptr_cleanup(void *p)
{
    dinit_event_loop_t **lp = (dinit_event_loop_t **)p;
    dinit_event_loop_free(*lp);
    *lp = nullptr;
}
#define _cleanup_event_loop_ c23_cleanup(event_loop_ptr_cleanup) __attribute__((unused))

dinit_event_loop_t *dinit_event_loop_new(void)
{
    _cleanup_event_loop_ dinit_event_loop_t *loop = calloc(1, sizeof(*loop));
    if (!loop) return nullptr;

    loop->epoll_fd = -1;
    loop->timers_mono.fd = -1;
    loop->timers_mono.clock = CLOCK_MONOTONIC;
    loop->timers_sys.fd = -1;
    loop->timers_sys.clock = CLOCK_REALTIME;
    loop->signalfd_fd = -1;
    loop->fd_next_id = 1;
    loop->timer_next_id = 1;
    loop->child_next_id = 1;
    loop->signal_next_id = 1;
    loop->signal_next_seq = 1;

    loop->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epoll_fd < 0) return nullptr;

    loop->timers_mono.fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (loop->timers_mono.fd < 0) return nullptr;

    loop->timers_sys.fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (loop->timers_sys.fd < 0) return nullptr;

    sigemptyset(&loop->signal_mask);

    loop->signalfd_fd = signalfd(-1, &loop->signal_mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (loop->signalfd_fd < 0) return nullptr;

    /* Internal watchers for the two timerfds and signalfd. */
    loop->timer_fd_watcher = dinit_event_loop_add_fd(loop, loop->timers_mono.fd,
            DINIT_EV_READ, timer_fd_callback, loop);
    if (loop->timer_fd_watcher == DINIT_WATCHER_INVALID) return nullptr;

    loop->sys_timer_fd_watcher = dinit_event_loop_add_fd(loop, loop->timers_sys.fd,
            DINIT_EV_READ, sys_timer_fd_callback, loop);
    if (loop->sys_timer_fd_watcher == DINIT_WATCHER_INVALID) return nullptr;

    loop->signalfd_watcher = dinit_event_loop_add_fd(loop, loop->signalfd_fd,
            DINIT_EV_READ, signalfd_callback, loop);
    if (loop->signalfd_watcher == DINIT_WATCHER_INVALID) return nullptr;

    dinit_event_loop_t *result = loop;
    loop = nullptr;   /* ownership transferred; cleanup becomes a no-op */
    return result;
}

void dinit_event_loop_free(dinit_event_loop_t *loop)
{
    if (!loop) return;
    if (loop->epoll_fd >= 0) close(loop->epoll_fd);
    if (loop->timers_mono.fd >= 0) close(loop->timers_mono.fd);
    if (loop->timers_sys.fd >= 0) close(loop->timers_sys.fd);
    if (loop->signalfd_fd >= 0) close(loop->signalfd_fd);
    free(loop->fds);
    free(loop->timers_mono.entries);
    free(loop->timers_sys.entries);
    free(loop->children);
    free(loop->signals);
    free(loop);
}

/* --------------------------------------------------------------------------
 * Test hook: simulate a timerfd that cannot be armed.
 *
 * Closing the fds makes every later timerfd_settime() fail with EBADF, which is the same code
 * path as any other arming failure. The point of the hook is that the timer must still fire on
 * time, because the loop's epoll timeout falls back to the earliest deadline. Tests use it to
 * distinguish "timers still work, up to a second late" from "timers still work, on time".
 * Not used by the daemon.
 * -------------------------------------------------------------------------- */
void dinit_event_loop_break_timerfds(dinit_event_loop_t *loop)
{
    if (loop->timers_mono.fd >= 0) {
        close(loop->timers_mono.fd);
        loop->timers_mono.fd = -1;
    }
    if (loop->timers_sys.fd >= 0) {
        close(loop->timers_sys.fd);
        loop->timers_sys.fd = -1;
    }
}

bool dinit_event_loop_timers_degraded(const dinit_event_loop_t *loop)
{
    return loop->timers_mono.degraded || loop->timers_sys.degraded;
}

/* Milliseconds until q's earliest deadline, clamped to [0, cap_ms]. Used as the epoll timeout:
 * as a 1-second safety net in the normal case, and as the actual wakeup mechanism when the
 * timerfd is degraded. Returns -1 when the queue is empty. */
static int timer_queue_timeout_ms(const timer_queue_t *q, int cap_ms)
{
    if (q->count == 0) return -1;

    struct timespec now_ts;
    clock_gettime(q->clock, &now_ts);
    dinit_timeval_t now;
    dinit_timeval_from_timespec(&now, &now_ts);

    const dinit_timeval_t *deadline = &q->entries[0].deadline;
    if (dinit_timeval_compare(deadline, &now) <= 0) return 0;

    /* Clamp in seconds first: a deadline far enough away overflows the nanoseconds
     * multiplication, and the wrapped value can come out non-positive and spin. */
    long long diff_sec = (long long)(deadline->sec - now.sec);
    long long cap_sec = (long long)(cap_ms / 1000) + 2;
    if (diff_sec > cap_sec) return cap_ms;

    long long diff_ns = diff_sec * 1000000000LL + (long long)(deadline->nsec - now.nsec);
    if (diff_ns <= 0) return 0;
    /* Round up: returning 0 would spin, returning a truncated value would fire early. */
    long long ms = (diff_ns + 999999LL) / 1000000LL;
    if (ms > cap_ms) ms = cap_ms;
    if (ms < 0) ms = 0;
    return (int)ms;
}

int dinit_event_loop_run(dinit_event_loop_t *loop)
{
    /* Process one batch of events and return.  Callers that want to keep running
     * (dinit main loop, shutdown) loop around this; that keeps the "run until no
     * more active services / until terminated" decision in the caller. */
    loop->running = true;
    loop->exit_requested = false;

    struct epoll_event events[EVENT_LOOP_MAX_EVENTS];
    int timeout = -1;

    /* Timers are the reason to wake up early: normally the timerfd does that precisely and the
     * 1-second timeout only bounds how long a child-exit or a lost wakeup can go unnoticed. If a
     * timerfd is degraded, nothing else will wake us on the deadline, so the timeout itself has
     * to be the deadline (still capped at a second so pending children keep being polled). */
    if (loop->timers_mono.count > 0 || loop->timers_sys.count > 0 || loop->child_count > 0) {
        timeout = 1000;
    }
    /* A queue whose fd is gone is treated the same as a degraded one, so that a descriptor
     * closed behind the loop's back cannot silently cost a second of accuracy. */
    if (loop->timers_mono.degraded || loop->timers_mono.fd < 0) {
        int t = timer_queue_timeout_ms(&loop->timers_mono, 1000);
        if (t >= 0 && (timeout < 0 || t < timeout)) timeout = t;
    }
    if (loop->timers_sys.degraded || loop->timers_sys.fd < 0) {
        int t = timer_queue_timeout_ms(&loop->timers_sys, 1000);
        if (t >= 0 && (timeout < 0 || t < timeout)) timeout = t;
    }

    /* An emulated watcher can never make the descriptor pollable, so the loop must not block
     * while one is active: use a zero timeout and dispatch it below. */
    for (size_t i = 0; i < loop->fd_count; ++i) {
        if (loop->fds[i].emulated && loop->fds[i].active) { timeout = 0; break; }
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
     * and the SERVICEEVENT would carry an empty si_code/si_status - so SIGCHLD is
     * dispatched ahead of the readiness fd and the event always carries the status.
     * Marking the entry as handled keeps the loop below from dispatching it twice.
     * (Was a "data.u32 = 0" tombstone; with the 32/32 tag, fd 0 + id 0 also encodes to
     * zero - a watcher on stdin would have been swallowed as "already handled".) */
    bool handled[EVENT_LOOP_MAX_EVENTS];
    memset(handled, 0, sizeof(handled));
    if (loop->signalfd_fd >= 0) {
        for (int i = 0; i < n; ++i) {
            if (fd_event_tag_fd(events[i].data.u64) == loop->signalfd_fd) {
                fd_dispatch_id(loop, fd_event_tag_id(events[i].data.u64),
                        loop->signalfd_fd, DINIT_EV_READ);
                handled[i] = true;
            }
        }
    }

    for (int i = 0; i < n; ++i) {
        if (handled[i]) continue;
        int fd = fd_event_tag_fd(events[i].data.u64);
        int ev_id = fd_event_tag_id(events[i].data.u64);
        unsigned revents = 0;
        if (events[i].events & EPOLLIN) revents |= DINIT_EV_READ;
        if (events[i].events & EPOLLOUT) revents |= DINIT_EV_WRITE;
        if (events[i].events & EPOLLERR) revents |= DINIT_EV_ERROR;
        if (events[i].events & EPOLLHUP) revents |= DINIT_EV_HUP;
        fd_dispatch_id(loop, ev_id, fd, revents);
        if (loop->exit_requested) break;
    }

    /* Emulated watchers have no readiness to report, so the callback gets the set it registered
     * for. A callback returning REARM stays active and runs again next iteration (which is why
     * the timeout above is zero); returning NONE removes itself, ending the busy polling.
     *
     * Each emulated watcher is dispatched at most once per iteration. The budget is the number
     * active when the iteration starts, not a count that grows as callbacks add more: a callback
     * that adds a new emulated watcher every time it runs would otherwise spin this loop forever
     * within one run(). An unbounded loop would mean run() never returns; dispatching the new
     * watcher on the next iteration costs one extra pass and keeps the loop bounded. */
    if (!loop->exit_requested) {
        size_t budget = 0;
        for (size_t i = 0; i < loop->fd_count; ++i) {
            struct fd_entry *e = &loop->fds[i];
            if (e->emulated && e->active && !e->pending_remove && e->cb) budget++;
        }
        for (size_t dispatched = 0; dispatched < budget; ++dispatched) {
            struct fd_entry *next = nullptr;
            for (size_t i = 0; i < loop->fd_count; ++i) {
                struct fd_entry *e = &loop->fds[i];
                if (e->emulated && e->active && !e->emulated_sent &&
                        !e->pending_remove && e->cb) {
                    next = e;
                    break;
                }
            }
            if (next == nullptr) break;
            int id = next->id;
            int efd = next->fd;
            unsigned evs = next->events;
            next->emulated_sent = true;
            fd_dispatch_id(loop, id, efd, evs);
            if (loop->exit_requested) break;
        }
        for (size_t i = 0; i < loop->fd_count; ++i) loop->fds[i].emulated_sent = false;
    }

    /* Fire any expired timers even if epoll returned early. */
    if (!loop->exit_requested) {
        if (loop->timers_mono.count > 0) {
            timer_queue_dispatch(&loop->timers_mono, false);
        }
        if (loop->timers_sys.count > 0) {
            timer_queue_dispatch(&loop->timers_sys, false);
        }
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
            if (!loop->fds[i].emulated) {
                epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
            }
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
    ev.data.u64 = fd_event_tag(fd, id);

    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        /* epoll rejects regular files and some other descriptors with EPERM. Such a watch is
         * still usable: mark the watcher emulated, so the callback runs once per loop iteration
         * and re-arms until it reports removal. That is what keeps a log file on the event
         * loop -- the file is written in slices by the loop, never by a blocking write from the
         * caller. Do that instead of handing the caller a failure it can only answer with a
         * synchronous write. */
        if (errno != EPERM) {
            e->active = false;
            fd_entry_remove_at(loop, loop->fd_count - 1);
            return DINIT_WATCHER_INVALID;
        }
        e->emulated = true;
    }

    return id;
}

void dinit_event_loop_remove_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher)
{
    for (size_t i = 0; i < loop->fd_count; ++i) {
        struct fd_entry *e = &loop->fds[i];
        if (e->id != watcher) continue;
        /* Not gated on e->active: disabling parks the entry with EPOLL_CTL_MOD(events=0),
         * which keeps it in the set. Skipping the DEL there left the registration behind,
         * so a later add for the same descriptor failed with EEXIST. */
        if (!e->emulated) {
            epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, e->fd, nullptr);
        }
        /* The descriptor is left open: the watcher only borrows it, and callers that own
         * the fd close it themselves. */
        fd_entry_remove_at(loop, i);
        return;
    }
}

void dinit_event_loop_disable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher)
{
    struct fd_entry *e = fd_entry_by_id(loop, watcher);
    if (!e || !e->active) return;
    /* An emulated watcher was never added to the epoll set, so EPOLL_CTL_MOD fails with ENOENT
     * and the entry would stay active (and keep being dispatched). Disabling it is purely a
     * flag change. */
    if (e->emulated) {
        e->active = false;
        return;
    }
    struct epoll_event ev = {0};
    ev.events = 0; /* disabled */
    ev.data.u64 = fd_event_tag(e->fd, e->id);
    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_MOD, e->fd, &ev) == 0) {
        e->active = false;
    }
}

void dinit_event_loop_enable_fd(dinit_event_loop_t *loop, dinit_fd_watcher_t watcher,
        unsigned events)
{
    struct fd_entry *e = fd_entry_by_id(loop, watcher);
    if (!e) return;

    /* Same reason as in disable: there is no epoll registration to add or modify. Re-enabling
     * restores the flag and the event mask the loop reports to the callback. */
    if (e->emulated) {
        e->active = true;
        e->events = events;
        return;
    }

    /* Callers re-assert their watch mask after every packet and every callback. If the
     * watcher is already active with this exact mask, the kernel registration is unchanged:
     * skip the syscall (the control path alone re-asserted it ~9 times per dinitctl call). */
    if (e->active && e->events == events) {
        return;
    }

    struct epoll_event ev = {0};
    ev.events = 0;
    if (events & DINIT_EV_READ) ev.events |= EPOLLIN;
    if (events & DINIT_EV_WRITE) ev.events |= EPOLLOUT;
    ev.data.u64 = fd_event_tag(e->fd, e->id);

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

static dinit_timer_watcher_t timer_queue_add(dinit_event_loop_t *loop, timer_queue_t *q,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user)
{
    if (!timer_queue_reserve(q)) return DINIT_WATCHER_INVALID;

    int id = timer_entry_next_id(loop);
    if (id < 0) return DINIT_WATCHER_INVALID;

    struct timer_entry *e = &q->entries[q->count++];
    e->id = id;
    e->deadline = *deadline;
    e->cb = cb;
    e->user = user;

    timer_sift_up(q->entries, q->count - 1);
    timer_queue_arm(q);
    return id;
}

dinit_timer_watcher_t dinit_event_loop_add_timer(dinit_event_loop_t *loop,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user)
{
    if (!deadline || !cb) return DINIT_WATCHER_INVALID;
    return timer_queue_add(loop, &loop->timers_mono, deadline, cb, user);
}

dinit_timer_watcher_t dinit_event_loop_add_timer_system(dinit_event_loop_t *loop,
        const dinit_timeval_t *deadline, dinit_timer_cb_t cb, void *user)
{
    if (!deadline || !cb) return DINIT_WATCHER_INVALID;
    return timer_queue_add(loop, &loop->timers_sys, deadline, cb, user);
}

static bool timer_queue_remove(timer_queue_t *q, dinit_timer_watcher_t watcher)
{
    for (size_t i = 0; i < q->count; ++i) {
        if (q->entries[i].id == watcher) {
            q->entries[i] = q->entries[--q->count];
            if (i < q->count) {
                /* The element moved into the hole can be earlier or later than its new parent.
                 * Sifting only downwards leaves it in place when it is earlier, which breaks
                 * the heap order for every later deadline comparison. */
                if (i > 0 && dinit_timeval_compare(&q->entries[i].deadline,
                            &q->entries[(i - 1) / 2].deadline) < 0) {
                    timer_sift_up(q->entries, i);
                }
                else {
                    timer_sift_down(q->entries, q->count, i);
                }
            }
            timer_queue_arm(q);
            return true;
        }
    }
    return false;
}

void dinit_event_loop_remove_timer(dinit_event_loop_t *loop, dinit_timer_watcher_t watcher)
{
    if (timer_queue_remove(&loop->timers_mono, watcher)) return;
    timer_queue_remove(&loop->timers_sys, watcher);
}

static bool child_id_taken(void *ctx, int id)
{
    dinit_event_loop_t *loop = (dinit_event_loop_t *)ctx;
    for (size_t i = 0; i < loop->child_count; ++i) {
        if (loop->children[i].id == id) return true;
    }
    return false;
}

dinit_child_watcher_t dinit_event_loop_add_child(dinit_event_loop_t *loop, pid_t pid,
        dinit_child_cb_t cb, void *user)
{
    if (pid <= 0 || !cb) return DINIT_WATCHER_INVALID;

    if (loop->child_count == loop->child_capacity &&
            c23_unlikely(!c23_array_grow(loop->children, loop->child_capacity,
                    EVENT_LOOP_INITIAL_CHILD_CAPACITY))) {
        return DINIT_WATCHER_INVALID;
    }

    int id = dinit_event_loop_alloc_watcher_id(&loop->child_next_id, loop->child_count,
            child_id_taken, loop);
    if (id == DINIT_WATCHER_INVALID) return DINIT_WATCHER_INVALID;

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

static bool signal_id_taken(void *ctx, int id)
{
    dinit_event_loop_t *loop = (dinit_event_loop_t *)ctx;
    for (size_t i = 0; i < loop->signal_count; ++i) {
        if (loop->signals[i].id == id) return true;
    }
    return false;
}

dinit_signal_watcher_t dinit_event_loop_add_signal(dinit_event_loop_t *loop, int signo,
        dinit_signal_cb_t cb, void *user)
{
    if (signo <= 0 || !cb) return DINIT_WATCHER_INVALID;

    if (loop->signal_count == loop->signal_capacity &&
            c23_unlikely(!c23_array_grow(loop->signals, loop->signal_capacity,
                    EVENT_LOOP_INITIAL_SIGNAL_CAPACITY))) {
        return DINIT_WATCHER_INVALID;
    }

    int id = dinit_event_loop_alloc_watcher_id(&loop->signal_next_id, loop->signal_count,
            signal_id_taken, loop);
    if (id == DINIT_WATCHER_INVALID) return DINIT_WATCHER_INVALID;

    struct signal_entry *e = &loop->signals[loop->signal_count++];
    e->id = id;
    e->seq = loop->signal_next_seq++;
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

void dinit_event_loop_get_time([[maybe_unused]] dinit_event_loop_t *loop, dinit_timeval_t *tv)
{
    dinit_timeval_now(tv);
}


