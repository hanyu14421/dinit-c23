/* oom-inject.c - LD_PRELOAD helper that makes the Nth allocation fail.
 *
 *   OOM_GATE_FILE=<path>  start counting only once this file exists. Without it the
 *                         counter runs from the first allocation, which for dinit means
 *                         the allocator of the startup path, not the one under test.
 *   OOM_FAIL_AT=<n>       the Nth counted allocation returns NULL.
 *   OOM_FAIL_REPEAT=<k>   how many consecutive allocations fail from there on (default 1,
 *                         0 = every allocation from there on, until the process exits).
 *   OOM_VERBOSE=1         also announce the failure on stderr.
 *   OOM_BACKTRACE=1       dump a backtrace of the failing allocation on stderr.
 *
 * Build:  cc -shared -fPIC -O1 -g -o /tmp/liboom.so tests/oom-inject.c -ldl
 * Use:    LD_PRELOAD=/tmp/liboom.so OOM_FAIL_AT=7 OOM_GATE_FILE=/tmp/gate \
 *             dinit -d svc-dir -p sock -u
 *
 * tests/oom-scan.sh drives a full sweep over OOM_FAIL_AT.
 *
 * The counters are process-local; there is no locking, because dinit's loader and
 * state machine run on the main thread and we only care about that thread's order.
 * Nothing in here may call malloc: it would recurse into the hook.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include "backtrace-compat.h"

static void *(*real_malloc)(size_t);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);

static int fail_at = -1;
static int fail_repeat = 1;
static const char *gate_file = NULL;
static long counter = 0;
static int armed = 0;
static int failed_times = 0;

__attribute__((constructor))
static void oom_init(void)
{
    real_malloc = (void *(*)(size_t))dlsym(RTLD_NEXT, "malloc");
    real_calloc = (void *(*)(size_t, size_t))dlsym(RTLD_NEXT, "calloc");
    real_realloc = (void *(*)(void *, size_t))dlsym(RTLD_NEXT, "realloc");

    const char *s = getenv("OOM_FAIL_AT");
    if (s != NULL) {
        fail_at = atoi(s);
    }
    s = getenv("OOM_FAIL_REPEAT");
    if (s != NULL) {
        fail_repeat = atoi(s);
    }
    gate_file = getenv("OOM_GATE_FILE");
}

static int oom_should_fail(void)
{
    if (fail_at <= 0) {
        return 0;
    }
    if (fail_repeat > 0 && failed_times >= fail_repeat) {
        return 0;
    }
    if (!armed) {
        if (gate_file == NULL) {
            armed = 1;
        }
        else if (access(gate_file, F_OK) == 0) {
            armed = 1;
        }
        else {
            return 0;
        }
    }
    counter++;
    if (counter >= fail_at) {
        failed_times++;
        if (failed_times == 1 && getenv("OOM_BACKTRACE") != NULL) {
            void *bt[16];
            int n = dinit_backtrace(bt, 16);
            dinit_backtrace_print(bt, n, 2);
        }
        if (failed_times == 1 && getenv("OOM_VERBOSE") != NULL) {
            char buf[64];
            int n = snprintf(buf, sizeof buf, "[oom] failing allocation #%d\n", fail_at);
            ssize_t ignored = write(2, buf, (size_t)n);
            (void)ignored;
        }
        return 1;
    }
    return 0;
}

void *malloc(size_t size)
{
    if (oom_should_fail()) {
        return NULL;
    }
    if (real_malloc == NULL) {
        real_malloc = (void *(*)(size_t))dlsym(RTLD_NEXT, "malloc");
        if (real_malloc == NULL) {
            return NULL;
        }
    }
    return real_malloc(size);
}

void *calloc(size_t n, size_t size)
{
    if (oom_should_fail()) {
        return NULL;
    }
    if (real_calloc == NULL) {
        real_calloc = (void *(*)(size_t, size_t))dlsym(RTLD_NEXT, "calloc");
        if (real_calloc == NULL) {
            return NULL;
        }
    }
    return real_calloc(n, size);
}

void *realloc(void *ptr, size_t size)
{
    if (oom_should_fail()) {
        return NULL;
    }
    if (real_realloc == NULL) {
        real_realloc = (void *(*)(void *, size_t))dlsym(RTLD_NEXT, "realloc");
        if (real_realloc == NULL) {
            return NULL;
        }
    }
    return real_realloc(ptr, size);
}
