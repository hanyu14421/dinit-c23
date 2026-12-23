/* failalloc.c - LD_PRELOAD allocation-failure injector for the OOM tests.
 *
 * The daemon has no allocator hook, and adding one would mean routing every
 * malloc/strdup call in the tree through a wrapper. Instead this shim interposes
 * malloc/calloc/realloc/strdup/strndup for the test process only:
 *
 *     LD_PRELOAD=./libfailalloc.so ./oom-tests
 *
 * The test arms the shim immediately before the operation under test:
 *
 *     failalloc_arm(23)   -> the 23rd allocation from now returns NULL, once
 *     failalloc_disarm()  -> stop failing (also happens automatically)
 *     failalloc_count()   -> allocations since the last arm
 *
 * Exactly one allocation fails, so the caller's recovery path runs with a working
 * allocator afterwards - which is what makes "did it roll back cleanly?" testable:
 * the operation may fail, but the object graph must still be usable.
 *
 * Not glibc-specific. glibc exports `__libc_malloc` for the window before dlsym() can be used;
 * everywhere else (musl, and therefore Chimera Linux) that window is served by a small static
 * arena, so the injector -- and with it the whole OOM suite -- runs there too instead of being
 * skipped. The stack dump is optional and comes from backtrace-compat.h.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include "fn-symbol.h"

/* Public shim API. The tests resolve these by name with dlsym(), so nothing includes this as a
 * header; the prototypes exist so the definitions are checked against something. */
void failalloc_trace(int on);
void failalloc_arm(long n);
void failalloc_arm2(long a, long b);
void failalloc_disarm(void);
long failalloc_count(void);

#include "../backtrace-compat.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* glibc exports its allocator under these names, which is what makes it possible to allocate
 * from inside malloc() before dlsym() has resolved -- dlsym itself allocates. No other libc
 * exports them (musl keeps its allocator private), so everywhere else the same early window is
 * served by a small static arena below. The arena is deliberately not used on glibc: memory it
 * hands out is not heap memory, and a later free() of it would be worse than the problem. */
#ifdef __GLIBC__
extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
#  define FAILALLOC_EARLY_MALLOC(n) __libc_malloc(n)
#  define FAILALLOC_EARLY_CALLOC(n, sz) __libc_calloc(n, sz)
#  define FAILALLOC_EARLY_REALLOC(p, n) __libc_realloc(p, n)
#else
/* Bump arena for the handful of allocations the dynamic loader and dlsym make before the real
 * allocator is resolved. Never handed back to the libc (nothing frees it), so it cannot confuse
 * the heap; sized so that this early window cannot exhaust it. */
static _Alignas(16) unsigned char early_arena[64 * 1024];
static size_t early_arena_used;

static void *early_arena_alloc(size_t n)
{
    size_t aligned = (n + 15u) & ~(size_t)15u;
    if (aligned < n || early_arena_used + aligned > sizeof early_arena) return NULL;
    void *p = early_arena + early_arena_used;
    early_arena_used += aligned;
    return p;
}

#  define FAILALLOC_EARLY_MALLOC(n) early_arena_alloc(n)
#  define FAILALLOC_EARLY_CALLOC(n, sz) \
    (((n) != 0 && (sz) > (size_t)-1 / (n)) ? NULL : early_arena_alloc((n) * (sz)))
#  define FAILALLOC_EARLY_REALLOC(p, n) ((void)(p), (void)(n), (void *)NULL)
#endif

static void *(*real_malloc)(size_t);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);
static char *(*real_strdup)(const char *);

/* state: armed means "count allocations, fail the one at fail_at". A second slot
 * (fail_at_b) exists so that a caller can require two consecutive failures -- the "the
 * allocator is still exhausted when the recovery path retries" case, which a one-shot
 * injector cannot express. */
static long fail_at;
static long fail_at_b;
static long count;
static int trace_on;

void failalloc_trace(int on)
{
    trace_on = on;
}

__attribute__((constructor))
static void failalloc_init(void)
{
    (void)fn_symbol_resolve(&real_malloc, sizeof real_malloc, RTLD_NEXT, "malloc");
    (void)fn_symbol_resolve(&real_calloc, sizeof real_calloc, RTLD_NEXT, "calloc");
    (void)fn_symbol_resolve(&real_realloc, sizeof real_realloc, RTLD_NEXT, "realloc");
    (void)fn_symbol_resolve(&real_strdup, sizeof real_strdup, RTLD_NEXT, "strdup");
}

/* Returns true when this allocation must fail. */
static int fail_this(void)
{
    count++;
    if (fail_at <= 0 && fail_at_b <= 0) return 0;
    int hit = 0;
    if (fail_at > 0 && count == fail_at) { fail_at = 0; hit = 1; }
    else if (fail_at_b > 0 && count == fail_at_b) { fail_at_b = 0; hit = 1; }
    if (!hit) return 0;
    {
        if (trace_on && real_malloc != NULL) {
            /* Report the failure with write(2) and a hand-rolled hex formatter: every
             * stdio call allocates, which would shift the very allocation count that
             * names the injection point and make "arm 400 failed at X" a lie. */
            void *bt[32];
            int n = dinit_backtrace(bt, 32);
            char buf[24];
            ssize_t w = write(2, "failalloc: failed\n", 19);
            (void)w;
            for (int i = 1; i < n; i++) {
                uintptr_t v = (uintptr_t)bt[i];
                int k = 0;
                buf[k++] = '#'; buf[k++] = (char)('0' + (i % 10)); buf[k++] = ' ';
                buf[k++] = '0'; buf[k++] = 'x';
                int shift = (int)(sizeof(uintptr_t) * 8) - 4;
                for (; shift >= 0; shift -= 4) {
                    unsigned d = (unsigned)((v >> shift) & 0xf);
                    buf[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
                }
                buf[k++] = '\n';
                w = write(2, buf, (size_t)k);
                (void)w;
            }
        }
        return 1;
    }
}

void failalloc_arm(long n)
{
    if (real_malloc == NULL) failalloc_init();
    fail_at = n;
    fail_at_b = 0;
    count = 0;
}

/* Fail two allocation points, e.g. an allocation and the retry made right after it. */
void failalloc_arm2(long a, long b)
{
    if (real_malloc == NULL) failalloc_init();
    fail_at = a;
    fail_at_b = b;
    count = 0;
}

void failalloc_disarm(void)
{
    fail_at = 0;
    fail_at_b = 0;
}

long failalloc_count(void)
{
    return count;
}

void *malloc(size_t n)
{
    if (fail_this()) return NULL;
    if (real_malloc == NULL) failalloc_init();
    return real_malloc ? real_malloc(n) : FAILALLOC_EARLY_MALLOC(n);
}

void *calloc(size_t n, size_t sz)
{
    if (fail_this()) return NULL;
    if (real_calloc == NULL) failalloc_init();
    return real_calloc ? real_calloc(n, sz) : FAILALLOC_EARLY_CALLOC(n, sz);
}

void *realloc(void *p, size_t n)
{
    if (fail_this()) return NULL;
    if (real_realloc == NULL) failalloc_init();
    return real_realloc ? real_realloc(p, n) : FAILALLOC_EARLY_REALLOC(p, n);
}

char *strdup(const char *s)
{
    if (fail_this()) return NULL;
    if (real_strdup == NULL) failalloc_init();
    if (real_strdup != NULL) return real_strdup(s);
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d != NULL) memcpy(d, s, n);
    return d;
}

char *strndup(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n] != '\0') n++;
    char *d = (char *)malloc(n + 1);
    if (d == NULL) return NULL;
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}
