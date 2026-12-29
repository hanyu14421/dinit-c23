/* timer-heap-tests.c - removal of an arbitrary timer must keep the heap ordered.
 *
 * The heap is ordered by deadline; the event loop arms timerfd from the root. Removing a
 * timer moves the last element into its slot. That element can be either later or earlier
 * than its new parent, so the repair has to pick sift_up or sift_down accordingly. Only
 * sifting down leaves the heap unordered when the element is earlier, and a later timer can
 * then be armed ahead of an earlier one.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include "core/event-loop.h"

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

#define TIMER_COUNT 8

static int fired[TIMER_COUNT];
static long fired_at[TIMER_COUNT];
static long start_ms;

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void timer_cb(void *user)
{
    int idx = (int)(long)user;
    fired[idx]++;
    if (fired_at[idx] == 0) {
        fired_at[idx] = now_ms() - start_ms;
    }
}

/* Deadlines chosen so that the heap after insertion is
 *   [10, 11, 100, 12, 13, 101, 102, 14]
 * which is a valid heap: idx7 (14) >= its parent idx3 (12). Removing idx5 (101) moves 14
 * into idx5, whose parent is idx2 (100). 14 < 100, so the heap is only ordered again if the
 * replacement is sifted up. Sifting down leaves 14 behind 100. */
static const long deadlines[TIMER_COUNT] = { 10, 11, 100, 12, 13, 101, 102, 14 };

int main(void)
{
    dinit_event_loop_t *loop = dinit_event_loop_new();
    CHECK(loop != nullptr, "event loop creation");
    if (loop == nullptr) {
        return 1;
    }

    start_ms = now_ms();

    dinit_timer_watcher_t ids[TIMER_COUNT];
    dinit_timeval_t base;
    dinit_event_loop_get_time(loop, &base);

    for (int i = 0; i < TIMER_COUNT; i++) {
        dinit_timeval_t deadline = base;
        deadline.sec += deadlines[i] / 1000;
        deadline.nsec += (int32_t)((deadlines[i] % 1000) * 1000000L);
        if (deadline.nsec >= 1000000000L) {
            deadline.nsec -= 1000000000L;
            deadline.sec++;
        }
        ids[i] = dinit_event_loop_add_timer(loop, &deadline, timer_cb, (void *)(long)i);
        CHECK(ids[i] != DINIT_WATCHER_INVALID, "add timer %d", i);
        CHECK(dinit_event_loop_timer_heap_is_valid(loop), "heap ordered after adding timer %d", i);
    }

    /* Remove the node that makes the last element move ahead of its new parent. */
    dinit_event_loop_remove_timer(loop, ids[5]);

    /* Assert the invariant itself, not just the timers that eventually fire: the ordering bug
     * this test targets is invisible in firing order on a single-threaded loop, because the
     * next root pop repairs the heap before any timer can be armed out of order. */
    CHECK(dinit_event_loop_timer_heap_is_valid(loop),
            "heap must stay ordered after removing non-root timer 5");

    /* Drive the loop until everything has fired, with a hard stop well past the last deadline. */
    while (now_ms() - start_ms < 600) {
        int pending = 0;
        for (int i = 0; i < TIMER_COUNT; i++) {
            if (i != 5 && fired[i] == 0) {
                pending++;
            }
        }
        if (pending == 0) {
            break;
        }
        dinit_event_loop_run(loop);
    }

    CHECK(fired[5] == 0, "removed timer must not fire (fired %d)", fired[5]);

    for (int i = 0; i < TIMER_COUNT; i++) {
        if (i == 5) {
            continue;
        }
        CHECK(fired[i] == 1, "timer %d fired %d times", i, fired[i]);
            }

    /* The 14 ms timer must not be delayed behind the 100 ms one. */
    CHECK(fired[7] > 0 && fired[7] < 60,
            "14 ms timer fired at %d ms, expected before 60 ms", (int)fired[7]);

    /* And nothing may fire before its own deadline. */
    for (int i = 0; i < TIMER_COUNT; i++) {
        if (i == 5 || fired[i] == 0) {
            continue;
        }
        CHECK(fired_at[i] >= deadlines[i] - 1,
                "timer %d fired at %ld ms, before its %ld ms deadline",
                i, fired_at[i], deadlines[i]);
    }

    /* GitHub issue #6: dinit_timeval_t.sec is int64_t, so a monotonic reading past INT32_MAX
     * seconds must keep its value. The truncated conversion wrapped there (after ~68 years of
     * uptime) and handed every deadline derived from it a time in the past. */
    {
        struct timespec wide;
        wide.tv_sec = (time_t)((int64_t)INT32_MAX + 12345);
        wide.tv_nsec = 999999999;

        dinit_timeval_t tv;
        dinit_timeval_from_timespec(&tv, &wide);
        CHECK(tv.sec == (int64_t)((int64_t)INT32_MAX + 12345),
                "wide seconds preserved (%lld)", (long long)tv.sec);
        CHECK(tv.nsec == 999999999, "nanoseconds preserved (%ld)", (long)tv.nsec);

        /* The clock path must hand out the same width, not narrow again on the way. */
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        dinit_timeval_now(&tv);
        CHECK(tv.sec == (int64_t)now_ts.tv_sec || tv.sec == (int64_t)now_ts.tv_sec + 1,
                "CLOCK_MONOTONIC seconds carried across at full width (%lld vs %lld)",
                (long long)tv.sec, (long long)now_ts.tv_sec);
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
