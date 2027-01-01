/* event-loop-tests.c - epoll event tagging and watcher lifetime during dispatch.
 *
 * Two things the loop gets wrong if it is written the obvious way:
 *
 *  1. The epoll data word. The tag carries both the descriptor and the watcher id, and the
 *     first version split them 16/16. A descriptor is only bounded by RLIMIT_NOFILE and a
 *     watcher id is a wrapping counter, so both fields overflow; the descriptor then comes
 *     back wrong and fd_dispatch_id()'s "entry->fd != fd" check drops the event. The watcher
 *     is not told, it simply never fires again. The tag now uses the full 64 bits, 32 per
 *     field, and a tag of literally zero (fd 0, id 0) is no longer confused with the
 *     "already dispatched as signalfd" tombstone.
 *
 *  2. The signal watcher vector is compacted by swap-with-last, so a callback that removes a
 *     watcher while the loop is walking the vector moves an unvisited watcher into a slot the
 *     loop has already passed. Dispatch now scans by increasing registration order (a 64-bit
 *     sequence, not the watcher id - ids wrap), which removal cannot disturb.
 *
 *  3. The watcher-id counters were plain `int` incremented with `++`: once one reached INT_MAX
 *     the increment was signed overflow, i.e. undefined behaviour. They are unsigned now and
 *     masked to 31 bits, and an id that is still live after the counter wraps is skipped, so a
 *     wrapped id can neither go negative nor alias an existing watcher.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "core/event-loop.h"
#include "core/dinit-log.h"

static int checks = 0;
static int failures = 0;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

/* A regression here means the loop never comes back (the event it waits for is dropped), so
 * every phase runs under a watchdog instead of hanging the test suite. */
static void watchdog_expired(int signo)
{
    (void)signo;
    static const char msg[] = "FAIL: event never delivered, watchdog expired\n";
    (void)!write(STDOUT_FILENO, msg, sizeof(msg) - 1);
    _exit(2);
}

static void watchdog(unsigned seconds)
{
    alarm(seconds);
}

static void watchdog_off(void)
{
    alarm(0);
}

static int drain_pending_signal(int signo)
{
    /* A signal left pending by an earlier phase would otherwise be read from the next phase's
     * signalfd and show up as a delivery that phase never asked for. */
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, signo);
    if (sigprocmask(SIG_BLOCK, &set, &old) < 0) return -1;
    struct timespec zero = {0, 0};
    int drained = 0;
    while (sigtimedwait(&set, nullptr, &zero) >= 0) drained++;
    sigprocmask(SIG_SETMASK, &old, nullptr);
    return drained;
}

static int raise_nofile(int want)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0) return -1;
    if (rl.rlim_cur >= (rlim_t)want) return 0;
    if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < (rlim_t)want) {
        /* The hard limit is the cap; asking for more is refused with EPERM.
         * Returning -1 here without touching errno made the caller print
         * whatever stale value happened to be in it - on musl that reads as
         * "No error information", which says nothing about the real cause. */
        errno = EPERM;
        return -1;
    }
    rl.rlim_cur = (rlim_t)want;
    return setrlimit(RLIMIT_NOFILE, &rl);
}

/* ------------------------------------------------------------------ */
/* 1. epoll tag covers descriptors and ids past 65535                 */
/* ------------------------------------------------------------------ */

static void case_tag_roundtrip(void)
{
    CHECK(dinit_event_loop_fd_tag_roundtrips(0, 0),
            "tag (fd 0, id 0) must round-trip");
    CHECK(dinit_event_loop_fd_tag_roundtrips(65535, 65535),
            "tag (fd 65535, id 65535) must round-trip");
    CHECK(dinit_event_loop_fd_tag_roundtrips(65536, 65536),
            "tag (fd 65536, id 65536) must round-trip");
    CHECK(dinit_event_loop_fd_tag_roundtrips(70000, 100000),
            "tag (fd 70000, id 100000) must round-trip");
    CHECK(dinit_event_loop_fd_tag_roundtrips(524288, 2147483647),
            "tag (fd 524288, id INT_MAX) must round-trip");
    /* Distinct pairs must not collide - that is what a narrower field would allow. */
    CHECK(dinit_event_loop_fd_tag_roundtrips(1, 2) &&
          dinit_event_loop_fd_tag_roundtrips(2, 1),
            "tag (1,2) and (2,1) must be distinct");
}

/* ------------------------------------------------------------------ */
/* 2. a watcher on a descriptor above 65535 actually receives events  */
/* ------------------------------------------------------------------ */

struct fd_state {
    dinit_event_loop_t *loop;
    int fired;
    int seen_fd;
};

static dinit_rearm_t fd_count_cb(int fd, unsigned revents, void *user)
{
    struct fd_state *st = (struct fd_state *)user;
    (void)revents;
    st->fired++;
    st->seen_fd = fd;
    return DINIT_REARM_REARM;
}

static void run_high_fd_case(int fd_number, const char *what)
{
    int p[2] = { -1, -1 };
    if (pipe(p) < 0) {
        CHECK(false, "%s: pipe: %s", what, strerror(errno));
        return;
    }
    if (fd_number != p[0]) {
        if (dup2(p[0], fd_number) < 0) {
            printf("SKIP %s: cannot move a descriptor to %d: %s\n",
                    what, fd_number, strerror(errno));
            close(p[0]);
            close(p[1]);
            return;
        }
        close(p[0]);
    }

    dinit_event_loop_t *loop = dinit_event_loop_new();
    struct fd_state st = {loop, 0, -1};
    dinit_fd_watcher_t w = dinit_event_loop_add_fd(loop, fd_number, DINIT_EV_READ,
            fd_count_cb, &st);
    CHECK(w != DINIT_WATCHER_INVALID, "%s: add_fd on %d failed", what, fd_number);

    ssize_t wr = write(p[1], "x", 1);
    CHECK(wr == 1, "%s: write to pipe failed", what);

    watchdog(5);
    dinit_event_loop_run(loop);
    watchdog_off();

    CHECK(st.fired == 1, "%s: callback fired %d times for fd %d, expected 1",
            what, st.fired, fd_number);
    CHECK(st.seen_fd == fd_number, "%s: callback saw fd %d, expected %d",
            what, st.seen_fd, fd_number);

    dinit_event_loop_free(loop);
    close(fd_number);
    close(p[1]);
}

static void case_high_fd(void)
{
    const int high = 70000; /* above the old 16-bit field, below the usual hard limit */
    struct rlimit rl;

    /* The descriptor number is bounded by the hard limit, and that is not
     * something this test can talk its way around: on a host whose
     * RLIMIT_NOFILE hard cap is 32768 (Android, and some hardened images) no
     * descriptor above 65535 can exist at all, so "past the 16-bit field"
     * cannot be exercised with a live descriptor there. State that instead of
     * dressing it up as a soft failure. The encoding itself is covered by
     * case_tag_roundtrip(), which needs no real descriptor. */
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0) {
        printf("SKIP high-fd: getrlimit: %s\n", strerror(errno));
        return;
    }
    if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < (rlim_t)high + 16) {
        printf("SKIP high-fd: hard RLIMIT_NOFILE is %llu, so no descriptor above "
               "65535 can exist here; tag encoding is covered by "
               "case_tag_roundtrip()\n", (unsigned long long)rl.rlim_max);
        return;
    }
    if (raise_nofile(high + 16) < 0) {
        printf("SKIP high-fd: cannot raise RLIMIT_NOFILE to %d: %s\n", high + 16,
                strerror(errno));
        return;
    }
    run_high_fd_case(high, "high-fd");
}

/* fd 0 with watcher id 0 used to encode to the zero tombstone and be swallowed.
 * It needs no high descriptor number, so it stays verifiable even where the
 * hard limit forbids the case above. */
static void case_fd_zero(void)
{
    run_high_fd_case(0, "fd-zero");
}

/* ------------------------------------------------------------------ */
/* 3. signal dispatch while watchers are removed                      */
/* ------------------------------------------------------------------ */

enum { SIG_TEST = SIGUSR1 };

struct sig_state {
    int fired;
    dinit_event_loop_t *loop;
    dinit_signal_watcher_t self;
    dinit_signal_watcher_t victim;
    dinit_signal_watcher_t added;
    bool remove_self;
    bool remove_victim;
    bool add_new;
};

static void sig_count_cb(int signo, void *user)
{
    struct sig_state *st = (struct sig_state *)user;
    (void)signo;
    st->fired++;
    if (st->remove_self) {
        st->remove_self = false;
        dinit_event_loop_remove_signal(st->loop, st->self);
    }
    if (st->remove_victim) {
        st->remove_victim = false;
        dinit_event_loop_remove_signal(st->loop, st->victim);
    }
    if (st->add_new) {
        st->add_new = false;
        st->added = dinit_event_loop_add_signal(st->loop, SIG_TEST, sig_count_cb, st);
    }
}

static void deliver(int signo)
{
    watchdog(5);
    raise(signo);
}

/* First watcher removes itself: the second must still be told about the signal. */
static void case_self_removal(void)
{
    drain_pending_signal(SIG_TEST);

    dinit_event_loop_t *loop = dinit_event_loop_new();
    struct sig_state a = {0}, b = {0};
    a.loop = b.loop = loop;

    a.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &a);
    b.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &b);
    CHECK(a.self != DINIT_WATCHER_INVALID && b.self != DINIT_WATCHER_INVALID,
            "signal watchers must register");
    a.remove_self = true;

    deliver(SIG_TEST);
    dinit_event_loop_run(loop);
    watchdog_off();

    CHECK(a.fired == 1, "removing watcher fired %d times, expected 1", a.fired);
    CHECK(b.fired == 1,
            "watcher behind a self-removing one fired %d times, expected 1 "
            "(swap-with-last moved it into the visited slot)", b.fired);

    dinit_event_loop_free(loop);
    drain_pending_signal(SIG_TEST);
}

/* Middle watcher removes a later one: the third must not be told (and the first, already
 * delivered by the time the removal happens, must not be re-delivered or lost). */
static void case_middle_removes_later(void)
{
    drain_pending_signal(SIG_TEST);

    dinit_event_loop_t *loop = dinit_event_loop_new();
    struct sig_state a = {0}, b = {0}, c = {0};
    a.loop = b.loop = c.loop = loop;

    a.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &a);
    b.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &b);
    c.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &c);
    CHECK(a.self != DINIT_WATCHER_INVALID && b.self != DINIT_WATCHER_INVALID &&
          c.self != DINIT_WATCHER_INVALID, "signal watchers must register");
    b.remove_victim = true;
    b.victim = c.self;

    deliver(SIG_TEST);
    dinit_event_loop_run(loop);
    watchdog_off();

    CHECK(a.fired == 1, "watcher ahead of the remover fired %d times, expected 1", a.fired);
    CHECK(b.fired == 1, "removing watcher fired %d times, expected 1", b.fired);
    CHECK(c.fired == 0,
            "watcher removed before delivery fired %d times, expected 0", c.fired);

    dinit_event_loop_free(loop);
    drain_pending_signal(SIG_TEST);
}

/* A watcher added from inside a callback must not see the delivery that is in progress, but
 * must see the next one. */
static void case_add_during_dispatch(void)
{
    drain_pending_signal(SIG_TEST);

    dinit_event_loop_t *loop = dinit_event_loop_new();
    struct sig_state a = {0}, later = {0};
    a.loop = later.loop = loop;

    a.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &a);
    CHECK(a.self != DINIT_WATCHER_INVALID, "signal watcher must register");
    a.add_new = true;

    deliver(SIG_TEST);
    dinit_event_loop_run(loop);
    watchdog_off();

    CHECK(a.fired == 1, "adding watcher fired %d times, expected 1", a.fired);
    CHECK(a.added != DINIT_WATCHER_INVALID, "watcher added from a callback must register");
    /* sig_count_cb is the same function for the new watcher, but its `user` is the same
     * struct only because the new watcher is the one that was added - count via a.fired. */
    CHECK(a.fired == 1,
            "watcher added during dispatch fired early (%d deliveries in one round)", a.fired);

    /* Second delivery: now both should fire. */
    deliver(SIG_TEST);
    dinit_event_loop_run(loop);
    watchdog_off();

    CHECK(a.fired == 3, "after the second signal the two watchers saw %d deliveries, expected 3",
            a.fired);

    dinit_event_loop_free(loop);
    drain_pending_signal(SIG_TEST);
}

/* The same signal twice, one round each: every watcher sees it twice. */
static void case_repeat(void)
{
    drain_pending_signal(SIG_TEST);

    dinit_event_loop_t *loop = dinit_event_loop_new();
    struct sig_state a = {0};
    a.loop = loop;
    a.self = dinit_event_loop_add_signal(loop, SIG_TEST, sig_count_cb, &a);
    CHECK(a.self != DINIT_WATCHER_INVALID, "signal watcher must register");

    for (int round = 0; round < 2; round++) {
        deliver(SIG_TEST);
        dinit_event_loop_run(loop);
        watchdog_off();
        CHECK(a.fired == round + 1, "after %d deliveries watcher fired %d times",
                round + 1, a.fired);
    }

    dinit_event_loop_free(loop);
    drain_pending_signal(SIG_TEST);
}

/* ------------------------------------------------------------------ */
/* 4. timer callbacks: remove another timer, add a new one            */
/* ------------------------------------------------------------------ */

struct timer_state {
    dinit_event_loop_t *loop;
    dinit_timer_watcher_t victim;
    int victim_fired;
    int removed_cb_fired;
    int added_fired;
    int added_watcher;
};

static void timer_victim_cb(void *user)
{
    struct timer_state *st = (struct timer_state *)user;
    st->victim_fired++;
}

static void timer_added_cb(void *user)
{
    struct timer_state *st = (struct timer_state *)user;
    st->added_fired++;
}

static void timer_reenter_cb(void *user)
{
    struct timer_state *st = (struct timer_state *)user;
    st->removed_cb_fired++;

    dinit_event_loop_remove_timer(st->loop, st->victim);

    dinit_timeval_t now;
    dinit_event_loop_get_time(st->loop, &now);
    now.nsec += 20000000; /* 20 ms */
    if (now.nsec >= 1000000000) { now.nsec -= 1000000000; now.sec++; }
    st->added_watcher = dinit_event_loop_add_timer(st->loop, &now, timer_added_cb, st);
}

static void case_timer_reentry(void)
{
    dinit_event_loop_t *loop = dinit_event_loop_new();
    struct timer_state st = {0};
    st.loop = loop;

    dinit_timeval_t now;
    dinit_event_loop_get_time(loop, &now);

    dinit_timeval_t victim_dl = now;
    victim_dl.nsec += 400000000; /* 400 ms: must be gone before it comes due */
    st.victim = dinit_event_loop_add_timer(loop, &victim_dl, timer_victim_cb, &st);

    dinit_timeval_t reenter_dl = now;
    reenter_dl.nsec += 10000000; /* 10 ms */
    dinit_timer_watcher_t reenter = dinit_event_loop_add_timer(loop, &reenter_dl,
            timer_reenter_cb, &st);
    CHECK(st.victim != DINIT_WATCHER_INVALID && reenter != DINIT_WATCHER_INVALID,
            "timers must register");

    watchdog(5);
    dinit_event_loop_run(loop); /* fires the 10 ms callback */
    watchdog(1);
    dinit_event_loop_run(loop); /* fires the timer added from that callback */
    watchdog_off();

    CHECK(st.removed_cb_fired == 1, "re-entrant timer fired %d times, expected 1",
            st.removed_cb_fired);
    CHECK(st.victim_fired == 0,
            "timer removed from another timer's callback fired %d times, expected 0",
            st.victim_fired);
    CHECK(st.added_watcher != DINIT_WATCHER_INVALID,
            "timer added from a callback must register");
    CHECK(st.added_fired == 1, "timer added from a callback fired %d times, expected 1",
            st.added_fired);
    CHECK(dinit_event_loop_timer_heap_is_valid(loop), "timer heap must stay ordered");

    dinit_event_loop_free(loop);
}

/* ---- watcher id allocation ---- */

struct taken_set {
    int ids[8];
    int count;
};

static bool taken_lookup(void *ctx, int id)
{
    struct taken_set *set = (struct taken_set *)ctx;
    for (int i = 0; i < set->count; ++i) {
        if (set->ids[i] == id) return true;
    }
    return false;
}

static void case_id_counter_wrap(void)
{
    /* The counter is the unsigned value 0x80000000 here, i.e. what `int_max + 1` looks like.
     * Masking makes the next id a small positive number instead of a negative one, and the
     * increment itself is unsigned so it cannot overflow. */
    unsigned next = 0x7fffffffu;
    int first = dinit_event_loop_alloc_watcher_id(&next, 0, nullptr, nullptr);
    CHECK(first == 0x7fffffff, "id before the wrap is %d, expected 2147483647", first);

    int second = dinit_event_loop_alloc_watcher_id(&next, 0, nullptr, nullptr);
    CHECK(second == 1, "id after the wrap is %d, expected 1 (0 is never handed out)", second);

    /* No negative ids, ever. */
    unsigned near_max = 0xffffffffu;
    for (int i = 0; i < 8; ++i) {
        int id = dinit_event_loop_alloc_watcher_id(&near_max, 0, nullptr, nullptr);
        CHECK(id > 0, "allocated id %d from counter 0x%x is not positive", id, near_max);
    }

    /* Ids that are still live are skipped after the wrap: with 1 and 2 live, the wrapped id 1
     * must not be handed out again. */
    struct taken_set set = { .ids = { 1, 2 }, .count = 2 };
    unsigned wrapped = 0x80000000u;
    int fresh = dinit_event_loop_alloc_watcher_id(&wrapped, 2, taken_lookup, &set);
    CHECK(fresh == 3, "wrapped allocation returned %d, expected 3 (1 and 2 are live)", fresh);

    /* The counter itself is allowed to grow past INT_MAX (it is unsigned); what must not
     * happen is a wraparound that is not masked on use. */
    unsigned big = 0xfffffff0u;
    for (int i = 0; i < 32; ++i) {
        int id = dinit_event_loop_alloc_watcher_id(&big, 0, nullptr, nullptr);
        CHECK(id > 0, "id %d allocated from a counter past 2^31 is not positive", id);
    }

    /* An inconsistent caller (more taken ids than live watchers) is reported instead of
     * looping forever. */
    struct taken_set full = { .ids = { 1, 2, 3 }, .count = 3 };
    unsigned stuck = 0x80000000u;
    CHECK(dinit_event_loop_alloc_watcher_id(&stuck, 1, taken_lookup, &full)
            == DINIT_WATCHER_INVALID,
            "allocation must report exhaustion instead of spinning");
}

/* 5. a broken timerfd must not turn deadlines into "whenever something else wakes us"     */
/* -------------------------------------------------------------------------------------- */

static int degraded_fired;

static void degraded_timer_cb(void *user)
{
    (void)user;
    degraded_fired++;
}

/* The loop's own error paths end a message with no trailing part as log_msg_end(nullptr):
 * "timerfd_settime failed (...): <strerror>" has its last part in log_msg_part(). log_msg_end()
 * used to pass its argument straight to strlen(), so the first failed timerfd_settime -- or any
 * of the other three log_msg_end(nullptr) call sites -- took the daemon down with SIGSEGV while
 * it was in the middle of reporting a recoverable error. */
/* Issue #5: the four array-growth sites (fd entries, timer entries, child watchers, signal
 * watchers) doubled their capacity and multiplied by the element size without checking for
 * size_t overflow. A wrap there requests a small allocation and then writes past it -- heap
 * corruption instead of a clean allocation failure, at exactly the capacity where nothing else
 * is left to notice. All four now share dinit_grow_capacity(), which is checked here at the
 * boundaries; allocating arrays that big is not necessary to test the arithmetic. */
static void case_growth_overflow(void)
{
    size_t cap;
    const size_t sentinel = 0x5a5a5a5a5a5a5a5au;

    cap = sentinel;
    CHECK(dinit_grow_capacity(0, 16, 8, &cap) && cap == 16, "empty array grows to the initial cap");
    cap = sentinel;
    CHECK(dinit_grow_capacity(16, 16, 8, &cap) && cap == 32, "full array doubles");

    /* The largest cap that can still be doubled without wrapping. */
    cap = sentinel;
    CHECK(dinit_grow_capacity(SIZE_MAX / 2, 16, 1, &cap) && cap == SIZE_MAX - 1,
            "SIZE_MAX/2 is still doubleable");

    /* Doubling wraps here: one past the largest doubleable capacity. */
    cap = sentinel;
    CHECK(!dinit_grow_capacity(SIZE_MAX / 2 + 1, 16, 1, &cap), "SIZE_MAX/2+1 must not double");
    CHECK(cap == sentinel, "a refused growth must not write the output capacity");
    cap = sentinel;
    CHECK(!dinit_grow_capacity(SIZE_MAX, 16, 1, &cap), "SIZE_MAX must not double");
    CHECK(cap == sentinel, "a refused growth must not write the output capacity");

    /* The element multiplication wraps even though the doubling itself does not. */
    cap = sentinel;
    CHECK(!dinit_grow_capacity(0, 16, SIZE_MAX / 16 + 1, &cap),
            "initial 16 entries of HUGE_ELEM must not fit");
    CHECK(cap == sentinel, "a refused growth must not write the output capacity");
    cap = sentinel;
    CHECK(!dinit_grow_capacity(4, 16, SIZE_MAX / 4, &cap),
            "8 entries of SIZE_MAX/4 bytes must not fit");
    CHECK(cap == sentinel, "a refused growth must not write the output capacity");

    /* elem_size 0 cannot overflow; the helper must not divide by it. */
    cap = sentinel;
    CHECK(dinit_grow_capacity(0, 16, 0, &cap) && cap == 16, "elem_size 0 skips the multiply check");

    /* dinit_checked_add: the plain arithmetic must not be performed when it would wrap. */
    size_t sum = sentinel;
    CHECK(dinit_checked_add(1, 2, &sum) && sum == 3, "checked_add adds small values");
    sum = sentinel;
    CHECK(dinit_checked_add(0, 0, &sum) && sum == 0, "checked_add accepts an empty sum");
    sum = sentinel;
    CHECK(dinit_checked_add(SIZE_MAX - 1, 1, &sum) && sum == SIZE_MAX,
            "checked_add accepts an exact-SIZE_MAX sum");
    sum = sentinel;
    CHECK(!dinit_checked_add(SIZE_MAX, 1, &sum), "checked_add refuses SIZE_MAX + 1");
    CHECK(sum == sentinel, "a refused checked_add must not write the output sum");
    sum = sentinel;
    CHECK(!dinit_checked_add(1, SIZE_MAX, &sum), "checked_add refuses 1 + SIZE_MAX");
    CHECK(sum == sentinel, "a refused checked_add must not write the output sum");

    /* dinit_grow_capacity_to: doubling until it reaches `needed`, without wrapping. */
    cap = sentinel;
    CHECK(dinit_grow_capacity_to(0, 4, 8, 1, &cap) && cap == 4,
            "grow_to starts at the initial capacity");
    cap = sentinel;
    CHECK(dinit_grow_capacity_to(4, 4, 8, 4, &cap) && cap == 4,
            "grow_to needs no growth when capacity already suffices");
    cap = sentinel;
    CHECK(dinit_grow_capacity_to(4, 4, 8, 5, &cap) && cap == 8, "grow_to doubles once");
    cap = sentinel;
    CHECK(dinit_grow_capacity_to(4, 4, 8, 9, &cap) && cap == 16,
            "grow_to keeps doubling until it covers `needed`");
    cap = sentinel;
    CHECK(dinit_grow_capacity_to(0, 16, 1, 1000, &cap) && cap >= 1000,
            "grow_to covers a large request");
    /* The loop must terminate (not spin) when `needed` cannot be reached. */
    cap = sentinel;
    CHECK(!dinit_grow_capacity_to(4, 4, 8, SIZE_MAX, &cap),
            "grow_to refuses an unreachable `needed` instead of looping forever");
    CHECK(cap == sentinel, "a refused grow_to must not write the output capacity");
    cap = sentinel;
    CHECK(!dinit_grow_capacity_to(SIZE_MAX / 2, 4, 1, SIZE_MAX, &cap),
            "grow_to refuses when the next double would wrap");
    CHECK(cap == sentinel, "a refused grow_to must not write the output capacity");

    /* dvec_resize to SIZE_MAX would previously spin in `while (new_cap < new_count) new_cap *= 2`. */
    dinit_vector_t v;
    dvec_init(&v, 1);
    CHECK(!dvec_resize(&v, SIZE_MAX), "dvec_resize(SIZE_MAX) fails instead of looping");
    CHECK(v.count == 0 && v.capacity == 0, "a failed dvec_resize leaves the vector untouched");
    dvec_free(&v);

    /* Same for a resize that is too large to double into. The element size is 8 on purpose:
     * with 1 the count SIZE_MAX/2 + 1 passes the byte-count check and the request really does
     * reach the allocator, and then the result is a property of the allocator rather than of
     * this code -- ASan aborts on the 8 EiB request (allocation-size-too-big) instead of
     * returning NULL, so the case would pass only on allocators that say no. What belongs in a
     * unit test is the arithmetic guard, which refuses the request before any allocation. */
    dinit_vector_t v2;
    dvec_init(&v2, 8);
    CHECK(dvec_resize(&v2, 4), "small dvec_resize succeeds");
    CHECK(!dvec_resize(&v2, SIZE_MAX / 8 + 1), "dvec_resize past the addressable range fails");
    CHECK(v2.count == 4, "the failed growth kept the previous count");
    dvec_free(&v2);
}

static void case_log_null_tail(void)
{
    dc23_log_msg_begin(DLOG_ERROR, "log_msg_end(NULL) probe");
    dc23_log_msg_end(NULL);
    CHECK(1, "log_msg_end(NULL) must not crash");
}

static int realtime_fired;

static void realtime_timer_cb(void *user)
{
    (void)user;
    realtime_fired++;
}

/* The wall-clock queue is armed against the absolute deadline, so the kernel follows the clock.
 * A relative arming would ask for the distance from now to the epoch - about 1.8e9 seconds - and
 * the only thing that would wake the loop in time is its one-second cap, which makes the timer
 * fire roughly a second late. The accepted window separates those two behaviours. */
static void case_realtime_timer_deadline(void)
{
    dinit_event_loop_t *loop = dinit_event_loop_new();
    CHECK(loop != nullptr, "loop must be created");
    if (loop == nullptr) return;

    struct timespec now_rt;
    clock_gettime(CLOCK_REALTIME, &now_rt);

    dinit_timeval_t deadline;
    deadline.sec = (int64_t)now_rt.tv_sec;
    deadline.nsec = (int32_t)now_rt.tv_nsec + 40000000; /* 40 ms from now */
    if (deadline.nsec >= 1000000000) {
        deadline.nsec -= 1000000000;
        deadline.sec += 1;
    }

    dinit_timer_watcher_t t = dinit_event_loop_add_timer_system(loop, &deadline,
            realtime_timer_cb, loop);
    CHECK(t != DINIT_WATCHER_INVALID, "a system timer must register");

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    watchdog(5);
    CHECK(dinit_event_loop_run(loop) == 0, "loop run must succeed");
    watchdog_off();

    clock_gettime(CLOCK_MONOTONIC, &t1);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;

    CHECK(realtime_fired == 1, "system timer fired %d times, expected 1", realtime_fired);
    CHECK(elapsed_ms >= 35 && elapsed_ms < 400,
            "system timer fired after %ld ms (expected ~40 ms; arming the absolute deadline as "
            "a relative timeout waits for the one-second cap)", elapsed_ms);

    dinit_event_loop_free(loop);
}

static void case_timerfd_degraded(void)
{
    dinit_event_loop_t *loop = dinit_event_loop_new();
    CHECK(loop != nullptr, "loop must be created");
    if (loop == nullptr) return;

    dinit_timeval_t now;
    dinit_event_loop_get_time(loop, &now);

    dinit_timeval_t deadline = now;
    deadline.nsec += 40000000; /* 40 ms */
    if (deadline.nsec >= 1000000000) { deadline.nsec -= 1000000000; deadline.sec++; }

    dinit_timer_watcher_t t = dinit_event_loop_add_timer(loop, &deadline, degraded_timer_cb,
            nullptr);
    CHECK(t != DINIT_WATCHER_INVALID, "timer must register");
    CHECK(!dinit_event_loop_timers_degraded(loop), "a fresh loop is not degraded");

    /* Break the timerfds: every later timerfd_settime() fails with EBADF, exactly like any
     * other arming failure. The deadline is now the only thing that can wake the loop on time. */
    dinit_event_loop_break_timerfds(loop);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    watchdog(5);
    /* One round is enough: the timeout must already be the deadline, not the 1-second cap. */
    CHECK(dinit_event_loop_run(loop) == 0, "loop run must succeed with a broken timerfd");
    watchdog_off();

    clock_gettime(CLOCK_MONOTONIC, &t1);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;

    CHECK(degraded_fired == 1, "timer fired %d times with a broken timerfd, expected 1",
            degraded_fired);
    CHECK(dinit_event_loop_timers_degraded(loop),
            "the loop must record that it fell back to deadline-based wakeups");
    /* 40 ms deadline: allowing 400 ms still fails the un-fixed version, which waits the full
     * 1-second cap before noticing. */
    CHECK(elapsed_ms >= 35 && elapsed_ms < 400,
            "timer fired after %ld ms with a broken timerfd (expected ~40 ms, the un-fixed "
            "loop waits 1000 ms)", elapsed_ms);

    dinit_event_loop_free(loop);
}

/* A service that double-forks leaves an orphan, and dinit is a subreaper
 * (prctl(PR_SET_CHILD_SUBREAPER) in src/daemon/dinit.c), so that orphan becomes dinit's child
 * without any watcher registered for it. A loop that reaps only the registered pids leaves it
 * as a zombie for the life of the daemon -- one per start of every daemonising service.
 *
 * This case reproduces the shape exactly: we become a subreaper, fork a middle child, that child
 * forks a grandchild and exits. The middle child is watched and must still be dispatched
 * normally; the grandchild has no watcher and must still be reaped. The proof that it was reaped
 * by us and not merely that it has not exited yet is waitid(P_PID, orphan, ...) returning ECHILD:
 * a zombie would still be our child and would be returned.
 */
struct orphan_state {
    dinit_event_loop_t *loop;
    int middle_reaped;
    int middle_exit;
    pid_t orphan;
};

static void orphan_middle_cb(pid_t pid, const dinit_proc_status_t *ps, void *user)
{
    struct orphan_state *st = (struct orphan_state *)user;
    (void)pid;
    st->middle_reaped++;
    st->middle_exit = ps->dc23_did_exit ? ps->dc23_exit_phase : -1;
    dinit_event_loop_exit(st->loop);
}

static void orphan_timer_cb(void *user)
{
    dinit_event_loop_exit((dinit_event_loop_t *)user);
}

static void case_orphan_reap(void)
{
    int old_subreaper = 0;
    if (prctl(PR_GET_CHILD_SUBREAPER, &old_subreaper, 0, 0, 0) != 0) {
        printf("SKIP orphan_reap: PR_GET_CHILD_SUBREAPER: %s\n", strerror(errno));
        return;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0) {
        printf("SKIP orphan_reap: PR_SET_CHILD_SUBREAPER: %s\n", strerror(errno));
        return;
    }

    int p[2] = { -1, -1 };
    CHECK(pipe(p) == 0, "orphan_reap: pipe: %s", strerror(errno));

    pid_t middle = fork();
    if (middle == 0) {
        /* middle child: fork the grandchild, hand its pid to the test, then exit at once so the
         * grandchild is orphaned while we are still running. */
        close(p[0]);
        pid_t grand = fork();
        if (grand == 0) {
            /* grandchild: report itself, then outlive the middle child by a little. */
            pid_t me = getpid();
            ssize_t wr = write(p[1], &me, sizeof(me));
            close(p[1]);
            (void)wr;
            usleep(60000);
            _exit(3);
        }
        close(p[1]);
        _exit(0);
    }
    CHECK(middle > 0, "orphan_reap: fork: %s", strerror(errno));
    close(p[1]);

    struct orphan_state st = {0};
    dinit_event_loop_t *loop = dinit_event_loop_new();
    st.loop = loop;

    pid_t grand = 0;
    ssize_t rd = read(p[0], &grand, sizeof(grand));
    close(p[0]);
    CHECK(rd == (ssize_t)sizeof(grand) && grand > 0,
            "orphan_reap: grandchild did not report its pid (read %zd)", rd);
    st.orphan = grand;

    dinit_child_watcher_t w = dinit_event_loop_add_child(loop, middle, orphan_middle_cb, &st);
    CHECK(w != DINIT_WATCHER_INVALID, "orphan_reap: add_child failed");

    /* Round 1: the middle child's own exit must still be dispatched. */
    dinit_timeval_t now;
    dinit_event_loop_get_time(loop, &now);
    dinit_timeval_t dl = now;
    dl.sec += 5;
    dinit_event_loop_add_timer(loop, &dl, orphan_timer_cb, loop);

    watchdog(10);
    dinit_event_loop_run(loop);
    watchdog_off();
    CHECK(st.middle_reaped == 1, "orphan_reap: middle child dispatched %d times, expected 1",
            st.middle_reaped);
    CHECK(st.middle_exit == 0, "orphan_reap: middle child exit status %d, expected 0",
            st.middle_exit);

    /* Round 2: the grandchild exits during this round; its SIGCHLD must reap it even though no
     * watcher exists for it. The round ends on the timer, not on a callback. */
    dinit_event_loop_get_time(loop, &now);
    dinit_timeval_t dl2 = now;
    dl2.nsec += 250000000;
    if (dl2.nsec >= 1000000000) { dl2.sec += dl2.nsec / 1000000000; dl2.nsec %= 1000000000; }
    dinit_event_loop_add_timer(loop, &dl2, orphan_timer_cb, loop);

    watchdog(10);
    dinit_event_loop_run(loop);
    watchdog_off();

    siginfo_t info;
    memset(&info, 0, sizeof(info));
    int r = waitid(P_PID, (id_t)st.orphan, &info, WEXITED | WNOHANG);
    CHECK(r == -1 && errno == ECHILD,
            "orphan_reap: the orphan (pid %d) is still a child (r=%d si_pid=%d, errno=%s): "
            "it was left unreaped as a zombie", (int)st.orphan, r, (int)info.si_pid,
            strerror(errno));

    dinit_event_loop_free(loop);
    if (!old_subreaper) prctl(PR_SET_CHILD_SUBREAPER, 0, 0, 0, 0);
}

/* A regular file cannot be polled: epoll_ctl(EPOLL_CTL_ADD) returns EPERM. The loop does not
 * reject such a watch: dinit_event_loop_add_fd() marks the entry emulated instead, and the run
 * loop dispatches emulated entries once per iteration until the callback reports removal. That
 * is how dinit keeps a log file on the event loop: the file is written in slices by the loop,
 * not by a blocking write from the caller. Falling back to a synchronous write when epoll says
 * EPERM - which is what a plain "return INVALID" forces on the caller - is a different program,
 * and the difference only shows up on a slow or full file system. */
static dinit_fd_watcher_t emu_self = DINIT_WATCHER_INVALID;
static int emu_calls = 0;
static dinit_event_loop_t *emu_loop = nullptr;

/* Whether this kernel lets epoll_ctl() add a regular file. Linux returns EPERM, and the loop
 * turns that into an emulated watch; some kernels (6.18.5 was seen doing it) accept the
 * descriptor, in which case the watch is an ordinary one and the emulation branch has nothing
 * to do. Ask the kernel rather than assume, so the test fails for a real regression and not
 * for a different kernel. */
static bool epoll_polls_regular_files(void)
{
    const char *path = "/tmp/dinit-epoll-probe.log";
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    unlink(path);

    int ep = epoll_create1(0);
    if (ep < 0) {
        close(fd);
        return false;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLOUT;
    bool accepted = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) == 0;
    close(ep);
    close(fd);
    return accepted;
}

static dinit_rearm_t emu_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)user;
    emu_calls++;
    CHECK(revents == DINIT_EV_WRITE,
            "emulated callback got revents 0x%x, expected the registered write set", revents);
    if (emu_calls >= 3) {
        dinit_event_loop_remove_fd(emu_loop, emu_self);
        emu_self = DINIT_WATCHER_INVALID;
        return DINIT_REARM_NONE;
    }
    return DINIT_REARM_REARM;
}

static void case_regular_file_emulated(void)
{
    const char *path = "/tmp/dinit-emu-test.log";
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0, "could not create %s: %s", path, strerror(errno));
    if (fd < 0) return;
    unlink(path);

    dinit_event_loop_t *loop = dinit_event_loop_new();
    emu_calls = 0;
    emu_loop = loop;

    emu_self = dinit_event_loop_add_fd(loop, fd, DINIT_EV_WRITE, emu_cb, nullptr);
    CHECK(emu_self != DINIT_WATCHER_INVALID,
            "a regular-file watch must be accepted (epoll refuses it with EPERM)");
    CHECK(epoll_polls_regular_files()
            ? !dinit_event_loop_fd_is_emulated(loop, emu_self)
            : dinit_event_loop_fd_is_emulated(loop, emu_self),
            epoll_polls_regular_files()
                    ? "this kernel polls regular files, so the watch must be a real one"
                    : "a regular-file watch must be marked as emulated");
    if (emu_self == DINIT_WATCHER_INVALID) {
        close(fd);
        emu_loop = nullptr;
        dinit_event_loop_free(loop);
        return;
    }

    /* Three iterations, one dispatch each: the callback re-arms twice and removes on the third.
     * If the timeout were allowed to block, the watchdog would end the test instead. */
    for (int i = 0; i < 3; ++i) {
        watchdog(5);
        dinit_event_loop_run(loop);
        watchdog_off();
    }
    CHECK(emu_calls == 3, "emulated watcher fired %d times over three iterations, expected 3",
            emu_calls);
    CHECK(emu_self == DINIT_WATCHER_INVALID, "the callback's removal did not take effect");

    close(fd);
    emu_loop = nullptr;
    dinit_event_loop_free(loop);
}

/* A disabled emulated watcher must stop being dispatched, and a re-enabled one must start again.
 * Neither path may call epoll_ctl(): the descriptor was never added to the epoll set (the add
 * failed with EPERM). Before the fix, disable issued EPOLL_CTL_MOD, which failed with ENOENT and
 * left the entry active, so the watch kept running; enable issued EPOLL_CTL_ADD, which failed the
 * same way, so a watcher disabled for real could never come back. */
static int emu_toggle_calls = 0;

static dinit_rearm_t emu_toggle_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)user;
    CHECK(revents == DINIT_EV_WRITE,
            "emulated watcher got revents 0x%x, expected the registered write set", revents);
    emu_toggle_calls++;
    return DINIT_REARM_REARM;
}

static void emu_toggle_timer_cb(void *user)
{
    (void)user;
}

static void case_emulated_disable_enable(void)
{
    const char *path = "/tmp/dinit-emu-toggle.log";
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0, "could not create %s: %s", path, strerror(errno));
    if (fd < 0) return;
    unlink(path);

    dinit_event_loop_t *loop = dinit_event_loop_new();
    dinit_fd_watcher_t w = dinit_event_loop_add_fd(loop, fd, DINIT_EV_WRITE, emu_toggle_cb,
            nullptr);
    CHECK(w != DINIT_WATCHER_INVALID, "a regular-file watch must be accepted");
    if (w == DINIT_WATCHER_INVALID || !dinit_event_loop_fd_is_emulated(loop, w)) {
        /* This kernel polls regular files, so there is no emulated watcher to toggle. */
        close(fd);
        dinit_event_loop_free(loop);
        return;
    }

    emu_toggle_calls = 0;
    watchdog(5);
    dinit_event_loop_run(loop);
    CHECK(emu_toggle_calls == 1, "an active emulated watcher ran %d times, expected 1",
            emu_toggle_calls);

    /* A timer bounds the next run: with the only emulated watcher disabled nothing forces the
     * zero timeout that emulation needs, so the loop would otherwise block in epoll_wait(). */
    dinit_timeval_t now;
    dinit_event_loop_get_time(loop, &now);
    dinit_timeval_t deadline = now;
    deadline.nsec += 40000000; /* 40 ms */
    if (deadline.nsec >= 1000000000) { deadline.nsec -= 1000000000; deadline.sec++; }
    CHECK(dinit_event_loop_add_timer(loop, &deadline, emu_toggle_timer_cb, nullptr)
            != DINIT_WATCHER_INVALID, "the bounding timer must register");

    dinit_event_loop_disable_fd(loop, w);
    dinit_event_loop_run(loop);
    CHECK(emu_toggle_calls == 1, "a disabled emulated watcher ran %d times, expected 1",
            emu_toggle_calls);

    dinit_event_loop_enable_fd(loop, w, DINIT_EV_WRITE);
    dinit_event_loop_run(loop);
    CHECK(emu_toggle_calls == 2, "a re-enabled emulated watcher ran %d times, expected 2",
            emu_toggle_calls);
    watchdog_off();

    close(fd);
    dinit_event_loop_free(loop);
}

/* The converse: a descriptor epoll does accept must stay a real watch. If the EPERM branch were
 * taken on any failure, a pipe would be polled at zero timeout forever. */
static int pipe_calls = 0;

static dinit_rearm_t pipe_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)user;
    pipe_calls++;
    CHECK(revents == DINIT_EV_READ, "pipe callback got revents 0x%x, expected read", revents);
    return DINIT_REARM_NONE;
}

static void case_pipe_not_emulated(void)
{
    int p[2] = { -1, -1 };
    CHECK(pipe(p) == 0, "pipe: %s", strerror(errno));
    if (p[0] < 0) return;

    dinit_event_loop_t *loop = dinit_event_loop_new();
    pipe_calls = 0;
    dinit_fd_watcher_t w = dinit_event_loop_add_fd(loop, p[0], DINIT_EV_READ, pipe_cb, nullptr);
    CHECK(w != DINIT_WATCHER_INVALID, "pipe watcher must register");
    CHECK(!dinit_event_loop_fd_is_emulated(loop, w),
            "a pipe must stay a real epoll watch, not an emulated one");

    CHECK(write(p[1], "x", 1) == 1, "pipe write: %s", strerror(errno));
    watchdog(5);
    dinit_event_loop_run(loop);
    watchdog_off();
    CHECK(pipe_calls == 1, "pipe watcher fired %d times, expected 1", pipe_calls);

    close(p[0]);
    close(p[1]);
    dinit_event_loop_free(loop);
}

/* The log file must be written by the event loop, not inside log_msg_end(). That is the
 * property the "epoll refuses regular files" review put in question: if EPERM were reported as a
 * registration failure, the daemon would have nowhere to go but a synchronous write, and a slow
 * or full file system would stall the main loop. Here the write must be deferred to run(),
 * which only holds if the descriptor is accepted as an emulated watch. */
static int lg_fd = -1;
static int lg_dup = -1;
static dinit_event_loop_t *lg_loop = nullptr;
static dinit_fd_watcher_t lg_w = DINIT_WATCHER_INVALID;
static int lg_drains = 0;

static void lg_disarm(void);

static dinit_rearm_t lg_write_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    (void)user;
    lg_drains++;
    if (log_main_drain()) {
        lg_disarm();
        log_main_mark_disarmed();
        return DINIT_REARM_NONE;
    }
    return DINIT_REARM_REARM;
}

static void lg_arm(int fd)
{
    if (lg_dup < 0) lg_dup = dup(fd);
    if (lg_dup < 0) return;
    lg_w = dinit_event_loop_add_fd(lg_loop, lg_dup, DINIT_EV_WRITE, lg_write_cb, nullptr);
}

static void lg_disarm(void)
{
    if (lg_w != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(lg_loop, lg_w);
        lg_w = DINIT_WATCHER_INVALID;
    }
    if (lg_dup >= 0) {
        close(lg_dup);
        lg_dup = -1;
    }
}

/* An emulated watcher that never finishes (a callback that always re-arms, i.e. a log stream
 * whose buffer never empties) must not delay the descriptors and timers that share the loop.
 * The zero timeout that emulation forces exists to keep the file watch progressing; if it came
 * at the cost of starving epoll events or timers, the daemon would stop reacting to everything
 * else while a log line trickles out. */
static int st_emu_calls = 0;
static int st_pipe_hits = 0;
static int st_timer_hits = 0;
static dinit_event_loop_t *st_loop = nullptr;
static dinit_fd_watcher_t st_emu = DINIT_WATCHER_INVALID;
static dinit_fd_watcher_t st_pipe = DINIT_WATCHER_INVALID;

static dinit_rearm_t st_emu_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    (void)user;
    st_emu_calls++;
    return st_emu_calls >= 3 ? DINIT_REARM_NONE : DINIT_REARM_REARM;
}

static dinit_rearm_t st_pipe_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    (void)user;
    st_pipe_hits++;
    return DINIT_REARM_REARM;
}

static void st_timer_cb(void *user)
{
    (void)user;
    st_timer_hits++;
}

static void case_emulated_does_not_starve(void)
{
    const char *path = "/tmp/dinit-emu-starve.log";
    int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(file >= 0, "open %s: %s", path, strerror(errno));
    if (file < 0) return;
    unlink(path);

    int p[2] = { -1, -1 };
    CHECK(pipe(p) == 0, "pipe: %s", strerror(errno));
    if (p[0] < 0) { close(file); return; }

    st_loop = dinit_event_loop_new();
    st_emu_calls = st_pipe_hits = st_timer_hits = 0;

    st_emu = dinit_event_loop_add_fd(st_loop, file, DINIT_EV_WRITE, st_emu_cb, nullptr);
    st_pipe = dinit_event_loop_add_fd(st_loop, p[0], DINIT_EV_READ, st_pipe_cb, nullptr);
    CHECK(st_emu != DINIT_WATCHER_INVALID && st_pipe != DINIT_WATCHER_INVALID,
            "watchers must register");

    CHECK(write(p[1], "x", 1) == 1, "pipe write: %s", strerror(errno));
    dinit_timeval_t now;
    dinit_event_loop_get_time(st_loop, &now);
    dinit_event_loop_add_timer(st_loop, &now, st_timer_cb, nullptr);

    watchdog(5);
    dinit_event_loop_run(st_loop);
    watchdog_off();

    CHECK(st_emu_calls == 1, "emulated watcher ran %d times in one iteration, expected 1",
            st_emu_calls);
    CHECK(st_pipe_hits == 1,
            "the pipe was dispatched %d times while an emulated watcher re-armed: epoll events "
            "were starved", st_pipe_hits);
    CHECK(st_timer_hits == 1,
            "the expired timer fired %d times while an emulated watcher re-armed: timers were "
            "starved", st_timer_hits);

    dinit_event_loop_remove_fd(st_loop, st_emu);
    dinit_event_loop_remove_fd(st_loop, st_pipe);
    close(file);
    close(p[0]);
    close(p[1]);
    dinit_event_loop_free(st_loop);
    st_loop = nullptr;
}

/* Two emulated watchers advance together: each runs once per iteration, and neither is starved
 * by the other. A callback that adds a third emulated watcher must not be able to extend the
 * current iteration: the new one is dispatched on the next pass, so the loop stays bounded even
 * though a callback can add watchers while it runs. */
static int fr_calls[2];
static int fr_added_calls = 0;
static dinit_event_loop_t *fr_loop = nullptr;
static dinit_fd_watcher_t fr_w[2] = {DINIT_WATCHER_INVALID, DINIT_WATCHER_INVALID};
static int fr_file = -1;
static int fr_file2 = -1;
static int fr_added_fd = -1;

static dinit_rearm_t fr_added_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    (void)user;
    fr_added_calls++;
    return DINIT_REARM_REARM;
}

static dinit_rearm_t fr_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    int which = (int)(intptr_t)user;
    fr_calls[which]++;
    /* The first watcher adds a third exactly once, on its first call. */
    if (which == 0 && fr_calls[0] == 1) {
        /* A third descriptor: registering on fr_file would hit add_fd()'s same-fd cleanup and
         * drop this very watcher. */
        fr_added_fd = dup(fr_file);
        if (fr_added_fd >= 0) {
            dinit_event_loop_add_fd(fr_loop, fr_added_fd, DINIT_EV_WRITE, fr_added_cb, nullptr);
        }
    }
    return DINIT_REARM_REARM;
}

static void case_emulated_fair_and_bounded(void)
{
    const char *path = "/tmp/dinit-emu-fair.log";
    fr_file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fr_file >= 0, "open %s: %s", path, strerror(errno));
    if (fr_file < 0) return;
    unlink(path);

    fr_loop = dinit_event_loop_new();
    fr_calls[0] = fr_calls[1] = fr_added_calls = 0;

    fr_w[0] = dinit_event_loop_add_fd(fr_loop, fr_file, DINIT_EV_WRITE, fr_cb,
            (void *)(intptr_t)0);
    /* Two watchers need two descriptors: add_fd() drops a stale entry for the same fd, and
     * the loop likewise allows only one watcher per descriptor. */
    fr_file2 = dup(fr_file);
    CHECK(fr_file2 >= 0, "dup: %s", strerror(errno));
    if (fr_file2 < 0) { close(fr_file); fr_file = -1; dinit_event_loop_free(fr_loop); fr_loop = nullptr; return; }
    fr_w[1] = dinit_event_loop_add_fd(fr_loop, fr_file2, DINIT_EV_WRITE, fr_cb,
            (void *)(intptr_t)1);
    CHECK(fr_w[0] != DINIT_WATCHER_INVALID && fr_w[1] != DINIT_WATCHER_INVALID,
            "both emulated watchers must register");

    for (int round = 0; round < 3; ++round) {
        watchdog(5);
        dinit_event_loop_run(fr_loop);
        watchdog_off();
        CHECK(fr_calls[0] == round + 1 && fr_calls[1] == round + 1,
                "after %d iterations the two emulated watchers ran %d/%d times, expected equal "
                "progress", round + 1, fr_calls[0], fr_calls[1]);
        /* The third watcher starts on the pass after the one that added it, then once a pass. */
        int expected = round;
        CHECK(fr_added_calls == expected,
                "after %d iterations the watcher added during dispatch ran %d times, expected "
                "%d (it must not extend the iteration that added it)", round + 1,
                fr_added_calls, expected);
    }

    /* Removing a watcher outside dispatch stops it: no further callback. */
    dinit_event_loop_remove_fd(fr_loop, fr_w[1]);
    int before = fr_calls[1];
    watchdog(5);
    dinit_event_loop_run(fr_loop);
    watchdog_off();
    CHECK(fr_calls[1] == before, "a removed emulated watcher still ran %d more time(s)",
            fr_calls[1] - before);

    close(fr_file);
    close(fr_file2);
    if (fr_added_fd >= 0) close(fr_added_fd);
    fr_file = -1;
    fr_file2 = -1;
    fr_added_fd = -1;
    dinit_event_loop_free(fr_loop);
    fr_loop = nullptr;
}

static void case_log_file_deferred(void)
{
    const char *path = "/tmp/dinit-log-deferred.log";
    lg_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NONBLOCK | O_CLOEXEC, 0600);
    CHECK(lg_fd >= 0, "open %s: %s", path, strerror(errno));
    if (lg_fd < 0) return;

    log_flush_all();
    lg_loop = dinit_event_loop_new();
    lg_drains = 0;
    log_set_main_write_hooks(lg_arm, lg_disarm);
    dc23_setup_main_log(lg_fd);

    dc23_loglevel_t saved_cons = dc23_log_level[DLOG_CONS];
    dc23_log_level[DLOG_CONS] = DLOG_ZERO; /* keep this test's own output clean */

    dc23_log_msg_begin(DLOG_WARN, "deferred line");
    dc23_log_msg_end(nullptr);

    struct stat st;
    memset(&st, 0, sizeof(st));
    fstat(lg_fd, &st);
    CHECK(st.st_size == 0,
            "the log line reached the file (%lld bytes) before the loop ran: the write was "
            "synchronous", (long long)st.st_size);
    CHECK(lg_w != DINIT_WATCHER_INVALID
            && (epoll_polls_regular_files() || dinit_event_loop_fd_is_emulated(lg_loop, lg_w)),
            "the log-file watcher must be registered (emulated when epoll refuses regular files)");

    watchdog(5);
    dinit_event_loop_run(lg_loop);
    watchdog_off();

    fstat(lg_fd, &st);
    CHECK(st.st_size > 0, "the loop did not write the log line (%lld bytes)",
            (long long)st.st_size);
    CHECK(lg_drains == 1, "the log drain ran %d times, expected 1", lg_drains);
    CHECK(lg_w == DINIT_WATCHER_INVALID, "the log watcher must remove itself once drained");

    dc23_log_level[DLOG_CONS] = saved_cons;
    log_set_main_write_hooks(nullptr, nullptr);
    dc23_close_log(); /* closes lg_fd (log_stream[DLOG_MAIN].fd) */
    lg_fd = -1;
    unlink(path);
    dinit_event_loop_free(lg_loop);
    lg_loop = nullptr;
}

int main(void)
{
    struct sigaction sa = {0};
    sa.sa_handler = watchdog_expired;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, nullptr);

    case_tag_roundtrip();
    case_high_fd();
    case_fd_zero();
    case_self_removal();
    case_middle_removes_later();
    case_add_during_dispatch();
    case_repeat();
    case_timer_reentry();
    case_growth_overflow();
    case_log_null_tail();
    case_realtime_timer_deadline();
    case_timerfd_degraded();
    case_regular_file_emulated();
    case_emulated_disable_enable();
    case_pipe_not_emulated();
    case_emulated_does_not_starve();
    case_emulated_fair_and_bounded();
    case_log_file_deferred();
    case_id_counter_wrap();
    case_orphan_reap();

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
