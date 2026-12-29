/* system-timer-tests.c - the event loop keeps a timerfd per clock.
 *
 * dasynq's timerfd backend creates two descriptors per loop, one CLOCK_MONOTONIC and one
 * CLOCK_REALTIME, and registers both for the loop's lifetime whether or not anything is
 * armed on the realtime queue (dasynq/timerfd.h, traits::full_timer_support). Only monotonic
 * timers are armed in practice, so the second queue is easy to leave out - it was left out
 * once, and PID 1 then held one descriptor short. This test covers both halves of that: the
 * descriptor budget (two timerfds, permanently) and the fact that the realtime queue actually
 * works when something arms it.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static int fired;
static long fired_at_ms;   /* monotonic timestamp of the last callback */
static long start_ms;
static long armed_ms;      /* monotonic timestamp when the timer under test was armed */

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void timer_cb(void *user)
{
    (void)user;
    fired++;
    if (fired_at_ms == 0) {
        fired_at_ms = now_ms();
    }
}

static void noop_cb(void *user)
{
    (void)user;
}

/* Count the timer descriptors this process holds, split by the clock they were created for
 * (/proc/self/fdinfo/<n> reports "clockid:" for a timerfd, 0 = CLOCK_REALTIME,
 * 1 = CLOCK_MONOTONIC). */
static void scan_timerfds(int *mono, int *realtime, int *total)
{
    *mono = 0;
    *realtime = 0;
    *total = 0;

    DIR *d = opendir("/proc/self/fd");
    if (d == nullptr) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char path[300];
        snprintf(path, sizeof path, "/proc/self/fdinfo/%s", de->d_name);
        FILE *f = fopen(path, "r");
        if (f == nullptr) {
            continue;
        }
        char line[128];
        int clockid = -1;
        while (fgets(line, sizeof line, f) != nullptr) {
            if (strncmp(line, "clockid:", 8) == 0) {
                clockid = (int)strtol(line + 8, NULL, 10);
                break;
            }
        }
        fclose(f);
        if (clockid < 0) {
            continue;
        }
        (*total)++;
        if (clockid == (int)CLOCK_REALTIME) {
            (*realtime)++;
        }
        else if (clockid == (int)CLOCK_MONOTONIC) {
            (*mono)++;
        }
    }
    closedir(d);
}

/* Deadline `ms` milliseconds from now on the given clock. */
static void deadline_in_ms(clockid_t clock, long ms, dinit_timeval_t *out)
{
    struct timespec ts;
    clock_gettime(clock, &ts);
    out->sec = (int64_t)ts.tv_sec;
    out->nsec = (int32_t)ts.tv_nsec + (int32_t)(ms * 1000000L);
    while (out->nsec >= 1000000000) {
        out->nsec -= 1000000000;
        out->sec += 1;
    }
}

/* Run the loop until `until_ms` of monotonic time (measured from start) has passed, or
 * `expected` timers fired. A 5 ms wakeup timer keeps the loop from blocking on an empty
 * queue, which is what it does when nothing is armed. */
static void run_until(dinit_event_loop_t *loop, long until_ms, int expected)
{
    while (now_ms() - start_ms < until_ms) {
        if (expected >= 0 && fired >= expected) {
            return;
        }
        dinit_timeval_t ping;
        deadline_in_ms(CLOCK_MONOTONIC, 5, &ping);
        dinit_timer_watcher_t w = dinit_event_loop_add_timer(loop, &ping, noop_cb, nullptr);
        dinit_event_loop_run(loop);
        dinit_event_loop_remove_timer(loop, w);
    }
}

int main(void)
{
    dinit_event_loop_t *loop = dinit_event_loop_new();
    CHECK(loop != nullptr, "event loop creation");
    if (loop == nullptr) {
        return 1;
    }

    start_ms = now_ms();

    /* 1. A fresh loop owns exactly two timer descriptors: monotonic and realtime. */
    int mono = 0, realtime = 0, total = 0;
    scan_timerfds(&mono, &realtime, &total);
    CHECK(total == 2, "expected 2 timerfds (one per clock, as dasynq), got %d", total);
    CHECK(mono == 1, "expected exactly one CLOCK_MONOTONIC timerfd, got %d", mono);
    CHECK(realtime == 1, "expected exactly one CLOCK_REALTIME timerfd, got %d", realtime);

    /* 2. A realtime deadline fires, and not before it is due. */
    dinit_timeval_t sys_deadline;
    deadline_in_ms(CLOCK_REALTIME, 50, &sys_deadline);
    fired = 0;
    fired_at_ms = 0;
    armed_ms = now_ms();
    dinit_timer_watcher_t w = dinit_event_loop_add_timer_system(loop, &sys_deadline,
            timer_cb, nullptr);
    CHECK(w != DINIT_WATCHER_INVALID, "add realtime timer");

    run_until(loop, 400, 1);
    CHECK(fired == 1, "realtime timer fired %d times, expected 1", fired);
    CHECK(fired_at_ms != 0 && fired_at_ms - armed_ms >= 45,
            "realtime timer fired %ld ms after arming, before its 50 ms deadline",
            fired_at_ms - armed_ms);

    /* 3. The realtime queue and the monotonic queue are independent: a monotonic timer must
     *    not wait for a realtime one, and removing one must not disturb the other. */
    dinit_timeval_t mono_deadline;
    deadline_in_ms(CLOCK_MONOTONIC, 20, &mono_deadline);
    fired = 0;
    fired_at_ms = 0;
    armed_ms = now_ms();
    dinit_timer_watcher_t wm = dinit_event_loop_add_timer(loop, &mono_deadline, timer_cb, nullptr);
    CHECK(wm != DINIT_WATCHER_INVALID, "add monotonic timer");
    run_until(loop, 400, 1);
    CHECK(fired == 1, "monotonic timer fired %d times, expected 1", fired);
    CHECK(fired_at_ms != 0 && fired_at_ms - armed_ms < 45,
            "monotonic timer fired %ld ms after arming, expected by 45 ms",
            fired_at_ms - armed_ms);

    /* 4. Removing a realtime timer cancels it (the removal path has to look in both queues). */
    fired = 0;
    fired_at_ms = 0;
    dinit_timeval_t cancelled;
    deadline_in_ms(CLOCK_REALTIME, 60, &cancelled);
    dinit_timer_watcher_t wc = dinit_event_loop_add_timer_system(loop, &cancelled,
            timer_cb, nullptr);
    CHECK(wc != DINIT_WATCHER_INVALID, "add realtime timer to cancel");
    dinit_event_loop_remove_timer(loop, wc);
    long wait_from = now_ms() - start_ms;
    run_until(loop, wait_from + 150, -1);
    CHECK(fired == 0, "cancelled realtime timer fired %d times, expected 0", fired);

    /* 5. The realtime queue still works after that removal. */
    fired = 0;
    fired_at_ms = 0;
    dinit_timeval_t after;
    deadline_in_ms(CLOCK_REALTIME, 10, &after);
    dinit_timer_watcher_t wa = dinit_event_loop_add_timer_system(loop, &after, timer_cb, nullptr);
    CHECK(wa != DINIT_WATCHER_INVALID, "add realtime timer after cancellation");
    run_until(loop, wait_from + 300, 1);
    CHECK(fired == 1, "realtime queue still works after a removal (fired %d)", fired);

    /* 6. Churn on the realtime queue must not open new descriptors. */
    for (int i = 0; i < 100; i++) {
        dinit_timeval_t dl;
        deadline_in_ms(CLOCK_REALTIME, 1000, &dl);
        dinit_timer_watcher_t t = dinit_event_loop_add_timer_system(loop, &dl, timer_cb, nullptr);
        CHECK(t != DINIT_WATCHER_INVALID, "churn: add %d", i);
        dinit_event_loop_remove_timer(loop, t);
    }
    mono = realtime = total = 0;
    scan_timerfds(&mono, &realtime, &total);
    CHECK(total == 2, "timerfds must stay at 2 after churn, got %d", total);

    dinit_event_loop_free(loop);
    mono = realtime = total = 0;
    scan_timerfds(&mono, &realtime, &total);
    CHECK(total == 0, "timerfds must be closed with the loop, %d left", total);

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
