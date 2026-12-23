#ifndef DINIT_H_INCLUDED
#define DINIT_H_INCLUDED 1

/* General Dinit definitions (C23 version).
 *
 * The original C++ version depends on dasynq for the event loop. This header
 * provides a minimal C23 facade: event_loop is an opaque pointer to a Linux
 * epoll/signalfd/timerfd-based loop implemented in event-loop.c.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dinit_event_loop;
typedef struct dinit_event_loop dinit_event_loop_t;

extern dinit_event_loop_t *dinit_event_loop;

/* Time value used for timers and timeouts. */
typedef struct dinit_timeval {
    int64_t sec;
    int32_t nsec;
} dinit_timeval_t;

static inline void dinit_timeval_set(dinit_timeval_t *tv, int64_t sec, int32_t nsec)
{
    tv->sec = sec;
    tv->nsec = nsec;
}

static inline int dinit_timeval_compare(const dinit_timeval_t *a, const dinit_timeval_t *b)
{
    if (a->sec != b->sec) {
        return a->sec < b->sec ? -1 : 1;
    }
    if (a->nsec != b->nsec) {
        return a->nsec < b->nsec ? -1 : 1;
    }
    return 0;
}

void rootfs_is_rw(void);
void setup_external_log(void);
/* Entry point of the daemon proper (called by dinit-main.c after the PID-1 shims). */
int dinit_main(int argc, char **argv);
/* Entry point of the daemon proper (called by dinit-main.c after the PID-1 shims). */
int dinit_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif
