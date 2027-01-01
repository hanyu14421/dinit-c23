/* state-tests.c - white-box tests for the service state machine.
 *
 * Each case drives service_record and service_set directly, with a test service whose
 * bring_up()/bring_down() only record that they were called, so the assertions are
 * about state transitions, dependency propagation, pinning and restart semantics -
 * not about processes.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "service/service.h"
#include "core/dinit-ll.h"
#include "core/dinit-log.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "core/dinit-util.h"

/* --------------------------------------------------------------------------
 * Harness
 * -------------------------------------------------------------------------- */

static int checks_run;
static int checks_failed;
static const char *current_case = "";

#define CHECK(cond) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL [%s] %s:%d: %s\n", current_case, __FILE__, __LINE__, #cond); \
    } \
} while (0)

static const char *state_name(service_state_t st)
{
    switch (st) {
    case SS_STOPPED: return "STOPPED";
    case SS_STARTING: return "STARTING";
    case SS_STARTED: return "STARTED";
    case SS_STOPPING: return "STOPPING";
    default: return "?";
    }
}

static void check_state_at(service_record_t *svc, service_state_t expected, int line)
{
    checks_run++;
    if (svc->service_state != expected) {
        checks_failed++;
        printf("FAIL [%s] line %d: %s state is %s, expected %s\n", current_case, line,
                svc->service_name ? svc->service_name : "?", state_name(svc->service_state),
                state_name(expected));
    }
}

static void check_target_at(service_record_t *svc, service_state_t expected, int line)
{
    checks_run++;
    if (svc->desired_state != expected) {
        checks_failed++;
        printf("FAIL [%s] line %d: %s target is %s, expected %s\n", current_case, line,
                svc->service_name ? svc->service_name : "?", state_name(svc->desired_state),
                state_name(expected));
    }
}

#define STATE(svc, st) check_state_at((svc), (st), __LINE__)
#define TARGET(svc, st) check_target_at((svc), (st), __LINE__)

static const char *reason_name(stopped_reason_t r)
{
    switch (r) {
    case SRD_NORMAL: return "NORMAL";
    case SRD_DEPRESTART: return "DEPRESTART";
    case SRD_DEPFAILED: return "DEPFAILED";
    case SRD_FAILED: return "FAILED";
    case SRD_EXECFAILED: return "EXECFAILED";
    case SRD_TIMEDOUT: return "TIMEDOUT";
    case SRD_TERMINATED: return "TERMINATED";
    case SRD_TERMINATED_FAILED: return "TERMINATED_FAILED";
    default: return "?";
    }
}

static void check_reason_at(service_record_t *svc, stopped_reason_t expected, int line)
{
    checks_run++;
    if (svc->stop_reason != expected) {
        checks_failed++;
        printf("FAIL [%s] line %d: %s stop reason is %s, expected %s\n", current_case, line,
                svc->service_name ? svc->service_name : "?", reason_name(svc->stop_reason),
                reason_name(expected));
    }
}

#define REASON(svc, r) check_reason_at((svc), (r), __LINE__)

/* --------------------------------------------------------------------------
 * test_service: bring_up()/bring_down() only record that they were called
 * -------------------------------------------------------------------------- */

typedef struct test_service {
    service_record_t base;
    int bring_up_count;  /* how many times bring_up() ran: a restart shows up here */
    bool bring_up_reqd;
    bool bring_down_reqd;
    bool start_interruptible;
    bool auto_stop;      /* call stopped() immediately from bring_down() */
    /* Sampling hook for ordering tests: when bring_up() runs, record the state of
     * another record. This is how "the prepared-by restart must see us stopped" is
     * checked from the outside, without reading the implementation. */
    service_record_t *observe;
    service_state_t observed;          /* sampled when bring_up() runs */
    service_state_t observed_bring_down; /* sampled when bring_down() runs */
    bool exit_dirty;                   /* did_exit_clean() answers false */
} test_service_t;

static bool ts_bring_up(service_record_t *svc)
{
    test_service_t *ts = (test_service_t *)svc;
    if (ts->observe != NULL) {
        ts->observed = ts->observe->service_state;
    }
    ts->bring_up_count++;
    ts->bring_up_reqd = true;
    return true;
}

static void ts_bring_down(service_record_t *svc)
{
    test_service_t *ts = (test_service_t *)svc;
    if (ts->observe != NULL) {
        ts->observed_bring_down = ts->observe->service_state;
    }
    ts->bring_down_reqd = true;
    if (ts->auto_stop) {
        service_record_stopped(svc);
        ts->bring_down_reqd = false;
    }
}

static bool ts_did_exit_clean(service_record_t *svc)
{
    return !((test_service_t *)svc)->exit_dirty;
}

static bool ts_can_interrupt_start(service_record_t *svc)
{
    return ((test_service_t *)svc)->start_interruptible;
}

static bool ts_issue_start_interrupt(service_record_t *svc)
{
    (void)svc;
    return true;
}

static pid_t ts_get_pid(service_record_t *svc)
{
    (void)svc;
    return -1;
}

static void ts_destroy(service_record_t *svc)
{
    (void)svc;
}

static const service_record_vtable_t test_service_vtable = {
    .did_exit_clean = ts_did_exit_clean,
    .bring_up = ts_bring_up,
    .bring_down = ts_bring_down,
    .can_interrupt_start = ts_can_interrupt_start,
    .issue_start_interrupt = ts_issue_start_interrupt,
    .becoming_inactive = service_record_default_becoming_inactive,
    .get_output_pipe_fd = service_record_default_get_output_pipe_fd,
    .transfer_output_pipe = service_record_default_transfer_output_pipe,
    .get_pid = ts_get_pid,
    .destroy = ts_destroy,
};

/* Equipment */
static test_service_t *ts_new(service_set_t *sset, const char *name)
{
    test_service_t *ts = (test_service_t *)calloc(1, sizeof(test_service_t));
    if (ts == NULL) abort();
    service_record_init(&ts->base, sset, name);
    ts->base.record_type = ST_INTERNAL;
    ts->base.vtable = &test_service_vtable;
    ts->auto_stop = true;
    service_set_add_service(sset, &ts->base);
    return ts;
}

static service_record_t *sr_new(service_set_t *sset, const char *name)
{
    service_record_t *svc = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (svc == NULL) abort();
    service_record_init(svc, sset, name);
    svc->record_type = ST_INTERNAL;
    service_set_add_service(sset, svc);
    return svc;
}

static void dep(service_record_t *from, service_record_t *to, dependency_type_t type)
{
    if (service_record_add_dep(from, to, type) == NULL) abort();
}

/* Assertions on whether bring_up()/bring_down() have run since the last check. */
#define BU(svc) do { CHECK((svc)->bring_up_reqd); } while (0)
#define NO_BU(svc) do { CHECK(!(svc)->bring_up_reqd); } while (0)
#define BD(svc) do { CHECK((svc)->bring_down_reqd); } while (0)
#define NO_BD(svc) do { CHECK(!(svc)->bring_down_reqd); } while (0)

/* started()/stopped()/failed() equivalents of test_service */
static void ts_started(test_service_t *ts)
{
    CHECK(ts->bring_up_reqd);
    service_record_started(&ts->base);
}

static void ts_stopped(test_service_t *ts)
{
    /* all of these hold when the service is stopped */
    CHECK(ts->base.service_state != SS_STOPPED);
    CHECK(ts->bring_down_reqd);
    CHECK(!ts->base.waiting_for_deps);
    ts->bring_down_reqd = false;
    service_record_stopped(&ts->base);
}

static void ts_failed(test_service_t *ts)
{
    ts->base.stop_reason = SRD_FAILED;
    service_record_forced_stop(&ts->base);
}

static void ts_failed_to_start(test_service_t *ts)
{
    ts->base.stop_reason = SRD_FAILED;
    /* failed_to_start() uses the default immediate_stop=true */
    service_record_failed_to_start(&ts->base, false, true);
}

static void set_restart(service_record_t *svc, auto_restart_mode_t mode)
{
    svc->auto_restart = mode;
}

static int active_count(service_set_t *sset)
{
    return service_set_count_active_services(sset);
}

/* --------------------------------------------------------------------------
 * basic_test1..10
 * -------------------------------------------------------------------------- */

/* Starting a service starts dependencies; stopping it releases/stops them. */
static void basic_test1(void)
{
    current_case = "basic1";
    service_set_t sset;
    service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);

    CHECK(service_set_find_service(&sset, "test-service-1", false) == s1);
    CHECK(service_set_find_service(&sset, "test-service-2", false) == s2);
    CHECK(service_set_find_service(&sset, "test-service-3", false) == s3);

    service_set_start_service(&sset, s3);

    STATE(s1, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s3, SS_STARTED);

    service_set_stop_service(&sset, s3);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A dependency is held active while any dependent is still active. */
static void basic_test2(void)
{
    current_case = "basic2";
    service_set_t sset;
    service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    service_record_t *s4 = sr_new(&sset, "test-service-4");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    dep(s4, s2, DT_REGULAR);

    service_set_start_service(&sset, s3);
    service_set_start_service(&sset, s4);

    STATE(s1, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s3, SS_STARTED);
    STATE(s4, SS_STARTED);

    service_set_stop_service(&sset, s3);

    STATE(s4, SS_STARTED);
    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_set_stop_service(&sset, s4);

    STATE(s4, SS_STOPPED);
    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* Stopping a dependency forces its dependents to stop, with a NORMAL reason. */
static void basic_test3(void)
{
    current_case = "basic3";
    service_set_t sset;
    service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);

    service_set_start_service(&sset, s3);
    service_set_stop_service(&sset, s1);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    REASON(s1, SRD_NORMAL);
    REASON(s2, SRD_NORMAL);
    REASON(s3, SRD_NORMAL);
    CHECK(active_count(&sset) == 0);
}

/* An explicitly activated service restarts after a dependency failure, bringing the
 * dependency back with it. */
static void basic_test4(void)
{
    current_case = "basic4";
    service_set_t sset;
    service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, &s1->base, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    set_restart(s2, ARM_ALWAYS);

    service_set_start_service(&sset, s3);
    service_set_start_service(&sset, s2);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    ts_failed(s1);
    service_set_process_queues(&sset);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STARTING);
    STATE(&s1->base, SS_STARTING);
    REASON(&s1->base, SRD_FAILED);
    REASON(s2, SRD_DEPFAILED);
    REASON(s3, SRD_DEPFAILED);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STARTED);
    STATE(&s1->base, SS_STARTED);
    CHECK(active_count(&sset) == 2);
}

/* Services that do not start immediately chain the start of their dependents. */
static void basic_test5(void)
{
    current_case = "basic5";
    service_set_t sset;
    service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_REGULAR);

    service_set_start_service(&sset, &s3->base);

    STATE(&s3->base, SS_STARTING);
    STATE(&s2->base, SS_STARTING);
    STATE(&s1->base, SS_STARTING);

    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s3->base, SS_STARTING);
    STATE(&s2->base, SS_STARTING);
    STATE(&s1->base, SS_STARTED);

    ts_started(s2);
    service_set_process_queues(&sset);
    STATE(&s3->base, SS_STARTING);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    ts_started(s3);
    service_set_process_queues(&sset);
    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);
    CHECK(active_count(&sset) == 3);
}

/* stop(false) on a service still held by a dependent must not stop it. */
static void basic_test6(void)
{
    current_case = "basic6";
    service_set_t sset;
    service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_REGULAR);

    service_set_start_service(&sset, &s3->base);

    STATE(&s3->base, SS_STARTING);
    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STARTING);
    ts_started(s2);
    service_set_process_queues(&sset);
    STATE(&s3->base, SS_STARTING);
    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);
    TARGET(&s3->base, SS_STARTED);
    TARGET(&s2->base, SS_STARTED);
    TARGET(&s1->base, SS_STARTED);

    /* mark s2 active (it is already started) */
    service_record_start(&s2->base);
    service_set_process_queues(&sset);

    /* issue stop without bring-down to s1 and s2 */
    service_record_stop(&s1->base, false);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);

    service_record_stop(&s2->base, false);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STARTED);

    TARGET(&s3->base, SS_STARTED);
    TARGET(&s2->base, SS_STARTED);
    TARGET(&s1->base, SS_STARTED);
    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);
    CHECK(active_count(&sset) == 3);
}

/* An explicitly activated service with auto-restart does not restart when stopped as a
 * consequence of a manual stop (manual stop inhibits restart). */
static void basic_test7(void)
{
    current_case = "basic7";
    service_set_t sset;
    service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    set_restart(s2, ARM_ALWAYS);

    service_set_start_service(&sset, s3);
    service_set_start_service(&sset, s2);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_set_stop_service(&sset, s1);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A dependent that stops because of a dependency has target STOPPED if it will not
 * restart. */
static void basic_test8(void)
{
    current_case = "basic8";
    service_set_t sset;
    service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_REGULAR);
    s2->auto_stop = false;
    s3->auto_stop = false;

    service_set_start_service(&sset, &s3->base);
    service_set_start_service(&sset, &s2->base);

    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);
    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    /* force-stop s1; s2 and s3 must stop */
    ts_failed(s1);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);
    STATE(&s1->base, SS_STOPPING);

    TARGET(&s3->base, SS_STOPPED);
    TARGET(&s2->base, SS_STOPPED);

    ts_stopped(s3);
    service_set_process_queues(&sset);
    ts_stopped(s2);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A hard dependent restarts when a dependency is restarted; a milestone (soft) dependent
 * is left alone. */
static void basic_test9(void)
{
    current_case = "basic9";
    service_set_t sset;
    service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    test_service_t *s4 = ts_new(&sset, "test-service-4");
    dep(&s2->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_REGULAR);
    dep(&s4->base, &s1->base, DT_MILESTONE);

    service_set_start_service(&sset, &s3->base);
    service_set_start_service(&sset, &s4->base);

    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);
    ts_started(s3);
    service_set_process_queues(&sset);
    ts_started(s4);
    service_set_process_queues(&sset);

    STATE(&s4->base, SS_STARTED);
    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    service_record_restart(&s1->base);
    service_set_process_queues(&sset);

    STATE(&s4->base, SS_STARTED);
    STATE(&s3->base, SS_STARTING);
    STATE(&s2->base, SS_STARTING);
    STATE(&s1->base, SS_STARTING);

    TARGET(&s4->base, SS_STARTED);
    TARGET(&s3->base, SS_STARTED);
    TARGET(&s2->base, SS_STARTED);
    TARGET(&s1->base, SS_STARTED);

    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);
    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s4->base, SS_STARTED);
    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);
    CHECK(active_count(&sset) == 4);
}

/* Services stop in reverse dependency order. */
static void basic_test10(void)
{
    current_case = "basic10";
    service_set_t sset;
    service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_REGULAR);
    s2->auto_stop = false;

    service_set_start_service(&sset, &s2->base);

    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    service_record_stop(&s1->base, false);
    service_record_stop(&s2->base, false);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    ts_stopped(s2);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* --------------------------------------------------------------------------
 * pin1..10
 * -------------------------------------------------------------------------- */

/* A start-pinned service is not stopped when its dependency stops. */
static void test_pin1(void)
{
    current_case = "pin1";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    set_restart(s2, ARM_ALWAYS);

    service_record_pin_start(s3);
    service_set_start_service(&sset, s3);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_forced_stop(s2);
    service_record_stop(s2, true);
    service_set_process_queues(&sset);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_unpin(s3);
    service_set_process_queues(&sset);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A stop issued to a start-pinned service does not stop it or its dependencies. */
static void test_pin2(void)
{
    current_case = "pin2";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    set_restart(s2, ARM_ALWAYS);

    service_record_pin_start(s3);
    service_set_start_service(&sset, s3);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_stop(s3, true);
    service_set_process_queues(&sset);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);
    CHECK(active_count(&sset) == 3);
}

/* A stopping dependency of a pinned service stops when the pin is released. */
static void test_pin3(void)
{
    current_case = "pin3";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    set_restart(s2, ARM_ALWAYS);

    service_record_pin_start(s3);
    service_set_start_service(&sset, s3);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_stop(s2, true);
    service_record_forced_stop(s2);
    service_set_process_queues(&sset);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_start(s3);
    service_set_process_queues(&sset);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_unpin(s3);
    service_set_process_queues(&sset);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A start-pinned service that is force-stopped stays up until unpinned. */
static void test_pin4(void)
{
    current_case = "pin4";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_pin_start(s1);
    service_set_start_service(&sset, s1);

    STATE(s1, SS_STARTED);

    service_record_stop(s1, true);
    service_record_forced_stop(s1);
    service_set_process_queues(&sset);

    STATE(s1, SS_STARTED);

    service_record_unpin(s1);
    service_set_process_queues(&sset);

    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A start-pinned service is not stopped when released by a dependent. */
static void test_pin5(void)
{
    current_case = "pin5";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);

    service_record_pin_start(s2);
    service_set_start_service(&sset, s3);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_stop(s3, true);
    service_set_process_queues(&sset);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_unpin(s2);
    service_set_process_queues(&sset);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* Unpinning does not affect a soft (waits-for) dependency. */
static void test_pin6(void)
{
    current_case = "pin6";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, s1, DT_WAITS_FOR);

    service_record_pin_start(s2);
    service_set_start_service(&sset, s2);

    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_unpin(s2);

    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);
    CHECK(active_count(&sset) == 2);
}

/* A stop-pinned service does not start when unpinned. */
static void test_pin7(void)
{
    current_case = "pin7";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_pin_stop(s1);
    service_set_start_service(&sset, s1);

    STATE(s1, SS_STOPPED);

    service_record_unpin(s1);

    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* Dependents of a start-pinned service are unaffected by a transitive stop. */
static void test_pin8(void)
{
    current_case = "pin8";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);

    service_record_pin_start(s2);
    service_set_start_service(&sset, s3);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_record_stop(s1, true);
    service_set_process_queues(&sset);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);
    CHECK(active_count(&sset) == 3);
}

/* A stop-pinned service is not started via a soft dependency after unpinning. */
static void test_pin9(void)
{
    current_case = "pin9";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, s1, DT_WAITS_FOR);

    service_record_pin_stop(s1);
    service_set_start_service(&sset, s2);

    STATE(s2, SS_STARTED);
    STATE(s1, SS_STOPPED);

    service_record_unpin(s1);

    STATE(s2, SS_STARTED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 1);
}

/* Starting a service with a stop-pinned dependency fails. */
static void test_pin10(void)
{
    current_case = "pin10";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_REGULAR);
    set_restart(s2, ARM_ALWAYS);

    service_record_pin_stop(s2);
    service_set_start_service(&sset, s3);

    STATE(s3, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* --------------------------------------------------------------------------
 * softdep1..8
 * -------------------------------------------------------------------------- */

/* Stopping a waits-for dependency does not stop the dependent. */
/* --------------------------------------------------------------------------
 * The five steps of reaching the stopped state
 *
 * service_record_stopped() is one call, but five things happen in it:
 *   release the console, wake soft dependents (only when not restarting), notify
 *   dependencies, restart-or-settle, then log and chain. The order is a contract; each
 *   case below pins one edge of it.
 * -------------------------------------------------------------------------- */

/* chain-to runs after the record has settled: a clean exit with start-on-completion set
 * starts the target. An unclean exit must not. */
static void test_stopped_chain(void)
{
    current_case = "stopped-chain";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *target = ts_new(&sset, "chain-target");
    s1->auto_stop = false;

    service_record_set_chain_to(&s1->base, "chain-target");

    service_set_start_service(&sset, &s1->base);
    BU(s1);
    ts_started(s1);
    service_set_process_queues(&sset);

    service_record_stop(&s1->base, false);
    service_set_process_queues(&sset);
    /* The process exit path replaces the reason after the stop was requested. */
    s1->base.stop_reason = SRD_TERMINATED;
    ts_stopped(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    BU(target);

    /* The same shape, but the service failed instead of exiting cleanly: no chain. */
    current_case = "stopped-chain-dirty";
    service_set_t sset2; service_set_init(&sset2);
    test_service_t *s2 = ts_new(&sset2, "test-service-2");
    test_service_t *target2 = ts_new(&sset2, "chain-target-2");
    s2->auto_stop = false;
    service_record_set_chain_to(&s2->base, "chain-target-2");

    service_set_start_service(&sset2, &s2->base);
    BU(s2);
    ts_started(s2);
    service_set_process_queues(&sset2);

    service_record_stop(&s2->base, false);
    service_set_process_queues(&sset2);
    s2->base.stop_reason = SRD_TERMINATED;
    s2->exit_dirty = true;                 /* exited, but not cleanly */
    ts_stopped(s2);

    STATE(&s2->base, SS_STOPPED);
    NO_BU(target2);
}

/* A record whose start failed does not chain: the tail of service_record_stopped()
 * returns before looking at start-on-completion. */
static void test_stopped_no_chain_on_failed_start(void)
{
    current_case = "stopped-failed-no-chain";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *target = ts_new(&sset, "chain-target");
    s1->auto_stop = false;
    service_record_set_chain_to(&s1->base, "chain-target");

    service_set_start_service(&sset, &s1->base);
    BU(s1);
    ts_started(s1);
    service_set_process_queues(&sset);

    s1->base.stop_reason = SRD_FAILED;
    service_record_failed_to_start(&s1->base, false, true);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    NO_BU(target);
}

/* Stopping a record that is restarting also restarts its prepared-by dependencies, so
 * the prepare step runs again before the service comes back. The window in which the
 * record looks stopped while that happens is enforced by an assert inside the code (the
 * restart is queued, so it cannot be sampled from outside); what is checked here is that
 * the dependency really goes round again, which is what the assert protects. */
static void test_stopped_prepared_by_restart(void)
{
    current_case = "stopped-prepared-by-restart";
    service_set_t sset; service_set_init(&sset);

    test_service_t *svc = ts_new(&sset, "test-service");
    test_service_t *prep = ts_new(&sset, "prepared-by-service");
    dep(&svc->base, &prep->base, DT_PREPARED_BY);

    prep->auto_stop = true;    /* its own restart completes synchronously in the queues */
    svc->auto_stop = false;

    service_set_start_service(&sset, &svc->base);
    BU(prep);
    ts_started(prep);
    service_set_process_queues(&sset);
    BU(svc);
    ts_started(svc);
    STATE(&svc->base, SS_STARTED);
    CHECK(prep->bring_up_count == 1);

    /* A restart keeps desired_state at "started", so stopping runs the restart branch. */
    CHECK(service_record_restart(&svc->base));
    service_set_process_queues(&sset);
    STATE(&svc->base, SS_STOPPING);

    svc->base.stop_reason = SRD_DEPRESTART;
    ts_stopped(svc);
    service_set_process_queues(&sset);

    /* The prepared-by dependency was restarted, not merely left running. */
    CHECK(prep->bring_up_count == 2);
    /* ... and the record itself was put back into its start sequence. */
    STATE(&svc->base, SS_STARTING);
    BU(svc);
    ts_started(svc);
    STATE(&svc->base, SS_STARTED);
}

static void test_softdep1(void)
{
    current_case = "softdep1";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_REGULAR);
    dep(s3, s2, DT_WAITS_FOR);

    service_set_start_service(&sset, s3);
    service_set_stop_service(&sset, s1);

    STATE(s3, SS_STARTED);
    STATE(s2, SS_STOPPED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 1);
}

/* Stopping a milestone dependency does not stop the dependent. */
static void test_softdep2(void)
{
    current_case = "softdep2";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, s1, DT_MILESTONE);

    service_set_start_service(&sset, s2);

    STATE(s2, SS_STARTED);
    STATE(s1, SS_STARTED);

    service_set_stop_service(&sset, s1);

    STATE(s2, SS_STARTED);
    STATE(s1, SS_STOPPED);
    CHECK(active_count(&sset) == 1);
}

/* A failing milestone dependency makes the dependent fail. */
static void test_softdep3(void)
{
    current_case = "softdep3";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_MILESTONE);

    service_set_start_service(&sset, &s2->base);

    STATE(&s1->base, SS_STARTING);
    ts_failed_to_start(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* Cancelling a milestone dependency start stops the dependent from starting. */
static void test_softdep4(void)
{
    current_case = "softdep4";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, &s1->base, DT_MILESTONE);

    service_set_start_service(&sset, s2);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTING);
    STATE(s2, SS_STARTING);

    /* s1->stop() (bring_down=true); the test service's bring_down() is then invoked directly */
    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);
    s1->base.vtable->bring_down(&s1->base);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* Soft dependents reattach when the dependency starts again. */
static void test_softdep5(void)
{
    current_case = "softdep5";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, s1, DT_WAITS_FOR);

    service_set_start_service(&sset, s2);
    service_set_stop_service(&sset, s1);

    STATE(s1, SS_STOPPED);
    STATE(s2, SS_STARTED);

    service_set_start_service(&sset, s1);

    STATE(s1, SS_STARTED);
    STATE(s2, SS_STARTED);

    service_record_stop(s1, false);
    service_set_process_queues(&sset);

    STATE(s1, SS_STARTED);
    STATE(s2, SS_STARTED);
    CHECK(active_count(&sset) == 2);
}

/* Already-started dependencies attach correctly. */
static void test_softdep6(void)
{
    current_case = "softdep6";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s1 = sr_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    dep(s2, s1, DT_WAITS_FOR);
    dep(s3, s1, DT_WAITS_FOR);

    service_set_start_service(&sset, s2);
    service_set_start_service(&sset, s3);
    service_set_stop_service(&sset, s2);

    STATE(s1, SS_STARTED);
    STATE(s2, SS_STOPPED);
    STATE(s3, SS_STARTED);

    service_set_stop_service(&sset, s3);

    STATE(s1, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s3, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* A soft dependency with auto-restart restarts while the dependent still runs. */
static void test_softdep7(void)
{
    current_case = "softdep7";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, &s1->base, DT_WAITS_FOR);
    set_restart(&s1->base, ARM_ALWAYS);
    s1->auto_stop = false;

    service_set_start_service(&sset, s2);

    TARGET(&s1->base, SS_STARTED);
    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(s2, SS_STARTED);

    ts_failed(s1);
    service_set_process_queues(&sset);

    TARGET(&s1->base, SS_STARTED);
    STATE(&s1->base, SS_STOPPING);

    ts_stopped(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTING);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(s2, SS_STARTED);
    CHECK(active_count(&sset) == 2);
}

/* A soft dependency without auto-restart stays stopped, dependent keeps running. */
static void test_softdep8(void)
{
    current_case = "softdep8";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    s1->auto_stop = false;
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    dep(s2, &s1->base, DT_WAITS_FOR);

    service_set_start_service(&sset, s2);

    TARGET(&s1->base, SS_STARTED);
    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(s2, SS_STARTED);
    CHECK(active_count(&sset) == 2);

    ts_failed(s1);
    service_set_process_queues(&sset);

    TARGET(&s1->base, SS_STOPPED);

    ts_stopped(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(s2, SS_STARTED);
    CHECK(active_count(&sset) == 1);
}

/* --------------------------------------------------------------------------
 * other1..6
 * -------------------------------------------------------------------------- */

typedef struct test_listener {
    service_listener_t base;
    bool got_started;
    bool got_stopped;
    bool start_cancelled;
    bool stop_cancelled;
} test_listener_t;

static void tl_event(service_listener_t *listener, service_record_t *svc, service_event_t event)
{
    (void)svc;
    test_listener_t *tl = (test_listener_t *)listener;
    switch (event) {
    case SEVT_STARTED: tl->got_started = true; break;
    case SEVT_STOPPED: tl->got_stopped = true; break;
    case SEVT_STARTCANCELLED: tl->start_cancelled = true; break;
    case SEVT_STOPCANCELLED: tl->stop_cancelled = true; break;
    case SEVT_FAILEDSTART: break;
    }
}

static void tl_init(test_listener_t *tl)
{
    memset(tl, 0, sizeof(*tl));
    tl->base.service_event = tl_event;
}

/* A start cancelled while queued for the console is removed from the console queue. */
static void test_other1(void)
{
    current_case = "other1";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_REGULAR);
    s2->base.onstart_flags.starts_on_console = 1;

    /* s3 runs and starts on the console */
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    s3->base.onstart_flags.starts_on_console = 1;
    s3->base.onstart_flags.runs_on_console = 1;

    service_set_start_service(&sset, &s3->base);
    service_set_process_queues(&sset);

    /* starts-on-console: waits in the console queue until the console is handed over */
    CHECK(service_set_is_queued_for_console(&sset, &s3->base));
    service_set_pull_console_queue(&sset);
    service_set_process_queues(&sset);

    CHECK(!service_set_is_queued_for_console(&sset, &s3->base));
    CHECK(service_set_is_console_queue_empty(&sset));

    ts_started(s3);
    service_set_process_queues(&sset);

    service_set_start_service(&sset, &s2->base);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTING);
    STATE(&s2->base, SS_STARTING);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(&s2->base, SS_STARTING);
    CHECK(service_set_is_queued_for_console(&sset, &s2->base));

    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    CHECK(!service_set_is_queued_for_console(&sset, &s2->base));
    CHECK(active_count(&sset) == 1);   /* s3 still started */
}

/* Active count reaches zero when stopping a service with mixed dependency types. */
static void test_other2(void)
{
    current_case = "other2";
    service_set_t sset; service_set_init(&sset);

    service_record_t *s4 = sr_new(&sset, "test-service-4");
    service_record_t *s3 = sr_new(&sset, "test-service-3");
    service_record_t *s2 = sr_new(&sset, "test-service-2");
    service_record_t *s1 = sr_new(&sset, "test-service-1");
    dep(s1, s2, DT_WAITS_FOR);
    dep(s1, s3, DT_REGULAR);
    dep(s1, s4, DT_MILESTONE);

    service_set_start_service(&sset, s1);
    service_set_process_queues(&sset);

    STATE(s1, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s3, SS_STARTED);
    STATE(s4, SS_STARTED);

    service_record_stop(s1, true);
    service_set_process_queues(&sset);

    STATE(s1, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s3, SS_STOPPED);
    STATE(s4, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* restart() re-runs the service without disturbing dependents, and notifies listeners. */
static void test_other3(void)
{
    current_case = "other3";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_WAITS_FOR);
    dep(&s3->base, &s2->base, DT_REGULAR);

    service_set_start_service(&sset, &s3->base);
    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);
    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    test_listener_t tl;
    tl_init(&tl);
    CHECK(service_record_add_listener(&s1->base, &tl.base));

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTING);
    CHECK(!tl.got_started);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);
    CHECK(tl.got_started);
}

/* A service restarts exactly once (the restart flag does not stick). */
static void test_other4(void)
{
    current_case = "other4";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_WAITS_FOR);

    service_set_start_service(&sset, &s2->base);
    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTING);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STOPPED);   /* did not restart */
}

/* A restart in progress is cancelled when the dependent stops. */
static void test_other5(void)
{
    current_case = "other5";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_WAITS_FOR);

    service_set_start_service(&sset, &s2->base);
    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    test_listener_t tl;
    tl_init(&tl);
    CHECK(service_record_add_listener(&s1->base, &tl.base));

    s1->auto_stop = false;

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPING);
    TARGET(&s1->base, SS_STARTED);

    service_record_stop(&s2->base, true);
    service_set_process_queues(&sset);

    TARGET(&s1->base, SS_STOPPED);
    CHECK(tl.start_cancelled);

    ts_stopped(s1);
    service_set_process_queues(&sset);

    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPED);
    CHECK(!tl.got_started);
}

/* Interrupted startup: a service no longer required stops once its start completes. */
static void test_other6(void)
{
    current_case = "other6";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_WAITS_FOR);
    dep(&s3->base, &s2->base, DT_MILESTONE);

    service_set_start_service(&sset, &s3->base);

    STATE(&s1->base, SS_STARTING);
    STATE(&s2->base, SS_STARTING);
    STATE(&s3->base, SS_STARTING);

    /* s2 is waiting on s1, so its start is interruptible */
    service_record_stop(&s2->base, true);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTING);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s3->base, SS_STOPPED);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s3->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* --------------------------------------------------------------------------
 * log1..2
 * -------------------------------------------------------------------------- */

/* Output to the main log is written to the log file in syslog format. */
static void test_log1(void)
{
    current_case = "log1";
    service_set_t sset; service_set_init(&sset);

    init_log(true /* syslog format */);
    enable_console_log(false);          /* keep the test output clean */

    int fds[2] = { -1, -1 };
    CHECK(pipe(fds) == 0);
    setup_main_log(fds[1]);

    dinit_log(DLOG_ERROR, "test one");

    char buf[128];
    ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
    CHECK(n > 0);
    if (n > 0) {
        buf[n] = '\0';
        CHECK(strcmp(buf, "<27>dinit: test one\n") == 0);
        if (strcmp(buf, "<27>dinit: test one\n") != 0) {
            printf("  got: %s", buf);
        }
    }

    close_log();
    close(fds[0]);
    close(fds[1]);
}

/* A write error shuts the log down instead of retrying forever. */
static void test_log2(void)
{
    current_case = "log2";
    service_set_t sset; service_set_init(&sset);

    init_log(true);
    enable_console_log(false);

    int logfd = open("/dev/full", O_WRONLY | O_CLOEXEC);
    CHECK(logfd >= 0);
    setup_main_log(logfd);
    CHECK(external_log_open);

    dinit_log(DLOG_ERROR, "test two");

    /* The failing stream must have been closed and the flag cleared. */
    CHECK(!external_log_open);
    CHECK(fcntl(logfd, F_GETFD) == -1);

    /* Logging again must not crash or write to the dead descriptor. */
    dinit_log(DLOG_ERROR, "test three");
    CHECK(!external_log_open);

    close_log();
}

static int mock_cons_arm_calls;
static int mock_cons_disarm_calls;
static void mock_cons_arm(int fd) { (void)fd; mock_cons_arm_calls++; }
static void mock_cons_disarm(void) { mock_cons_disarm_calls++; }

/* Handing the terminal to a service must disarm the async writer and restore blocking stdout;
 * returning it within a second must not discard a console line that could not be written yet. */
static void test_log_console_handoff(void)
{
    current_case = "console-handoff";
    fflush(NULL);
    int saved_stdout = dup(STDOUT_FILENO);
    int saved_flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
    int pfd[2];
    CHECK(saved_stdout >= 0 && pipe(pfd) == 0);
    if (saved_stdout < 0 || pfd[0] < 0) return;

    dup2(pfd[1], STDOUT_FILENO);
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);   /* test-side reads never block */
    fcntl(STDOUT_FILENO, F_SETFL, O_NONBLOCK);   /* daemon's normal nonblocking stdout */

    loglevel_t saved_lvl = log_level[DLOG_CONS];
    mock_cons_arm_calls = mock_cons_disarm_calls = 0;
    init_log(true);
    log_set_write_hooks(mock_cons_arm, mock_cons_disarm);

    dinit_log(DLOG_ERROR, "queued-before-handoff");
    CHECK(mock_cons_arm_calls == 1);

    /* Fill the pipe so the flush attempt in enable_console_log(false) hits EAGAIN and has to
     * leave the line buffered. */
    char fill[4096];
    memset(fill, 'x', sizeof(fill));
    while (write(STDOUT_FILENO, fill, sizeof(fill)) > 0) {
        /* keep filling until EAGAIN */
    }
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);

    enable_console_log(false);
    CHECK(mock_cons_disarm_calls == 1);
    CHECK((fcntl(STDOUT_FILENO, F_GETFL, 0) & O_NONBLOCK) == 0);
    CHECK(!is_log_flushed());   /* line is retained, not lost */

    /* Service releases console almost immediately: empty the tty pipe and pull console queue. */
    char sink[4096];
    while (read(pfd[0], sink, sizeof(sink)) > 0) {
        /* drain */
    }
    discard_console_log_buffer();
    enable_console_log(true);
    CHECK((fcntl(STDOUT_FILENO, F_GETFL, 0) & O_NONBLOCK) != 0);
    CHECK(mock_cons_arm_calls >= 2);   /* flush re-armed for the retained tail */

    CHECK(log_console_drain());
    char out[256];
    ssize_t n = read(pfd[0], out, sizeof(out) - 1);
    CHECK(n > 0);
    if (n > 0) {
        out[n] = '\0';
        CHECK(strcmp(out, "dinit: queued-before-handoff\n") == 0);
    }

    log_set_write_hooks(nullptr, nullptr);
    log_flush_all();
    fflush(NULL);
    dup2(saved_stdout, STDOUT_FILENO);
    fcntl(STDOUT_FILENO, F_SETFL, saved_flags);
    close(saved_stdout);
    close(pfd[0]);

    init_log(true);
    log_level[DLOG_CONS] = saved_lvl;
    enable_console_log(false);   /* keep the rest of the test run quiet, as after test_log2 */
}

/* --------------------------------------------------------------------------
 * order1..4
 * -------------------------------------------------------------------------- */

/* "before" ordering is honoured among services that would start anyway. */
static void test_order1(void)
{
    current_case = "order1";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_BEFORE);
    dep(&s3->base, &s2->base, DT_REGULAR);
    dep(&s3->base, &s1->base, DT_REGULAR);
    s1->auto_stop = s2->auto_stop = s3->auto_stop = false;

    service_set_start_service(&sset, &s3->base);

    BU(s1); NO_BU(s2); NO_BU(s3);

    ts_started(s1);
    service_set_process_queues(&sset);

    BU(s2); NO_BU(s3);

    ts_started(s2);
    service_set_process_queues(&sset);

    BU(s3);

    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    service_record_stop(&s3->base, true);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);
    STATE(&s1->base, SS_STOPPING);

    TARGET(&s3->base, SS_STOPPED);
    TARGET(&s2->base, SS_STOPPED);
    TARGET(&s1->base, SS_STOPPED);

    ts_stopped(s3);
    service_set_process_queues(&sset);
    ts_stopped(s2);
    service_set_process_queues(&sset);
    ts_stopped(s1);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* "before" ordering alone does not imply a bring-up requirement. */
static void test_order2(void)
{
    current_case = "order2";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_BEFORE);
    dep(&s3->base, &s2->base, DT_REGULAR);
    s1->auto_stop = s2->auto_stop = s3->auto_stop = false;

    service_set_start_service(&sset, &s3->base);

    NO_BU(s1); BU(s2); NO_BU(s3);

    ts_started(s2);
    service_set_process_queues(&sset);

    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STOPPED);

    service_record_stop(&s3->base, true);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);
    STATE(&s1->base, SS_STOPPED);

    TARGET(&s3->base, SS_STOPPED);
    TARGET(&s2->base, SS_STOPPED);
    TARGET(&s1->base, SS_STOPPED);

    ts_stopped(s3);
    service_set_process_queues(&sset);
    ts_stopped(s2);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* "after" ordering alone does not imply a bring-up requirement. */
static void test_order3(void)
{
    current_case = "order3";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_AFTER);
    dep(&s3->base, &s2->base, DT_REGULAR);
    s1->auto_stop = s2->auto_stop = s3->auto_stop = false;

    service_set_start_service(&sset, &s3->base);

    NO_BU(s1); BU(s2); NO_BU(s3);

    ts_started(s2);
    service_set_process_queues(&sset);

    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STOPPED);

    service_record_stop(&s3->base, true);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);
    STATE(&s1->base, SS_STOPPED);

    TARGET(&s3->base, SS_STOPPED);
    TARGET(&s2->base, SS_STOPPED);
    TARGET(&s1->base, SS_STOPPED);

    ts_stopped(s3);
    service_set_process_queues(&sset);
    ts_stopped(s2);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* Soft dependencies do not interfere with stop ordering: a dependency waits for its other
 * dependents to stop before stopping itself. */
static void test_order4(void)
{
    current_case = "order4";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s2->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_WAITS_FOR);
    dep(&s3->base, &s1->base, DT_WAITS_FOR);
    s1->auto_stop = s2->auto_stop = s3->auto_stop = false;

    service_set_start_service(&sset, &s3->base);

    BU(s1); NO_BU(s2); NO_BU(s3);

    ts_started(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(&s2->base, SS_STARTING);
    STATE(&s3->base, SS_STARTING);
    BU(s2); NO_BU(s3);

    ts_started(s2);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s3->base, SS_STARTING);
    BU(s3);

    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s1->base, SS_STARTED);

    service_record_stop(&s3->base, true);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);
    STATE(&s1->base, SS_STOPPING);
    BD(s3); BD(s2); NO_BD(s1);

    ts_stopped(s3);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPING);
    STATE(&s1->base, SS_STOPPING);
    BD(s2); NO_BD(s1);

    ts_stopped(s2);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPING);
    BD(s1);

    ts_stopped(s1);
    service_set_process_queues(&sset);

    STATE(&s3->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s1->base, SS_STOPPED);
    CHECK(active_count(&sset) == 0);
}

/* An ordering-only link constrains start order and nothing else: it must not keep the ordered
 * service alive, and it must not reacquire a hold on it after it has been restarted. Upstream
 * dinit #609. */
static void test_order5(void)
{
    current_case = "order5";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_AFTER);
    s1->auto_stop = s2->auto_stop = false;

    service_set_start_service(&sset, &s1->base);
    service_set_start_service(&sset, &s2->base);
    service_set_process_queues(&sset);
    BU(s1); NO_BU(s2);

    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);
    BU(s2);

    ts_started(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STARTED);
    /* One reference: the explicit start of s1 itself. The ordering link from s2 adds none. */
    CHECK(s1->base.required_by == 1);

    /* The ordering link is not a hold: s1 stops on request while s2 stays up. */
    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    BD(s1);

    ts_stopped(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STARTED);

    /* Restarting s1 must not let s2's ordering link acquire a hold on it again. */
    service_set_start_service(&sset, &s1->base);
    service_set_process_queues(&sset);
    BU(s1);

    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);
    /* Still one reference after the restart: s2's ordering link must not reacquire a hold. */
    CHECK(s1->base.required_by == 1);

    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    BD(s1);

    ts_stopped(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STARTED);
}

/* --------------------------------------------------------------------------
 * restart_stop1..4, release_from_failed, service_failure
 * -------------------------------------------------------------------------- */

/* Stopping during the stop phase of a restart cancels the restart. */
static void test_restart_stop1(void)
{
    current_case = "restart_stop1";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    s1->auto_stop = false;

    service_set_start_service(&sset, &s1->base);
    BU(s1);
    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);

    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);

    ts_stopped(s1);
    STATE(&s1->base, SS_STOPPED);
}

/* Same, with a hard dependent that must also be restarted. */
static void test_restart_stop2(void)
{
    current_case = "restart_stop2";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_REGULAR);
    s1->auto_stop = s2->auto_stop = false;

    service_set_start_service(&sset, &s2->base);
    BU(s1); NO_BU(s2);
    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);
    BU(s2);
    ts_started(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STARTED);

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    ts_stopped(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STOPPED);
    ts_stopped(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPED);
}

/* Stopping the dependent cancels the restart of the dependency too. */
static void test_restart_stop3(void)
{
    current_case = "restart_stop3";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_REGULAR);
    s1->auto_stop = s2->auto_stop = false;

    service_set_start_service(&sset, &s2->base);
    BU(s1); NO_BU(s2);
    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);
    BU(s2);
    ts_started(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STARTED);

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    service_record_stop(&s2->base, true);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    ts_stopped(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STOPPED);
    ts_stopped(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPED);
}

/* An explicitly activated dependency still restarts after the dependent stops. */
static void test_restart_stop4(void)
{
    current_case = "restart_stop4";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    dep(&s2->base, &s1->base, DT_REGULAR);
    s1->auto_stop = s2->auto_stop = false;

    service_set_start_service(&sset, &s2->base);
    BU(s1); NO_BU(s2);
    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);
    BU(s2);
    ts_started(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STARTED);

    /* also explicitly activate s1 */
    service_record_start(&s1->base);

    CHECK(service_record_restart(&s1->base));
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    service_record_stop(&s2->base, true);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STOPPING);
    STATE(&s2->base, SS_STOPPING);

    ts_stopped(s2);
    service_set_process_queues(&sset);
    STATE(&s2->base, SS_STOPPED);

    /* when s1 stops, it restarts (it was explicitly activated) */
    ts_stopped(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTING);
    ts_started(s1);
    service_set_process_queues(&sset);
    STATE(&s1->base, SS_STARTED);

    service_record_stop(&s1->base, true);
    service_set_process_queues(&sset);
    ts_stopped(s1);
}

/* A failed start releases dependents; stop reasons are propagated correctly. */
static void test_release_from_failed(void)
{
    current_case = "release_from_failed";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s3->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_WAITS_FOR);
    s2->start_interruptible = true;

    service_set_start_service(&sset, &s3->base);
    BU(s1);

    ts_failed_to_start(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s3->base, SS_STOPPED);
    REASON(&s1->base, SRD_FAILED);
    REASON(&s2->base, SRD_NORMAL);
    REASON(&s3->base, SRD_DEPFAILED);
}

/* Dependents are stopped when a started service fails (not a start failure). */
static void test_service_failure(void)
{
    current_case = "service_failure";
    service_set_t sset; service_set_init(&sset);

    test_service_t *s1 = ts_new(&sset, "test-service-1");
    test_service_t *s2 = ts_new(&sset, "test-service-2");
    test_service_t *s3 = ts_new(&sset, "test-service-3");
    dep(&s3->base, &s1->base, DT_REGULAR);
    dep(&s3->base, &s2->base, DT_WAITS_FOR);

    service_set_start_service(&sset, &s3->base);
    BU(s1);
    ts_started(s1);
    service_set_process_queues(&sset);
    ts_started(s2);
    service_set_process_queues(&sset);
    ts_started(s3);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STARTED);
    STATE(&s2->base, SS_STARTED);
    STATE(&s3->base, SS_STARTED);

    ts_failed(s1);
    service_set_process_queues(&sset);

    STATE(&s1->base, SS_STOPPED);
    STATE(&s2->base, SS_STOPPED);
    STATE(&s3->base, SS_STOPPED);

    REASON(&s1->base, SRD_FAILED);
    REASON(&s2->base, SRD_NORMAL);
    REASON(&s3->base, SRD_DEPFAILED);
}

/* --------------------------------------------------------------------------
 * test_sll / test_dll (list primitives from dinit-ll.h)
 * -------------------------------------------------------------------------- */

typedef struct list_elem {
    int val;
    lld_node_t dnode;
    lls_node_t snode;
} list_elem_t;

#define DNODE_OFF offsetof(list_elem_t, dnode)
#define SNODE_OFF offsetof(list_elem_t, snode)

/* Singly-linked list: insert-at-front then pop_front returns LIFO order. */
static void test_sll(void)
{
    current_case = "sll";
    slist_t s;
    slist_init(&s);

    list_elem_t one = { .val = 1111 }, two = { .val = 2222 }, three = { .val = 3333 };

    CHECK(!slist_node_is_queued(&one, SNODE_OFF));
    CHECK(!slist_node_is_queued(&two, SNODE_OFF));
    CHECK(!slist_node_is_queued(&three, SNODE_OFF));

    slist_insert(&s, &one, SNODE_OFF);
    CHECK(slist_node_is_queued(&one, SNODE_OFF));
    CHECK(!slist_node_is_queued(&two, SNODE_OFF));
    CHECK(!slist_is_empty(&s));

    slist_insert(&s, &two, SNODE_OFF);
    CHECK(slist_node_is_queued(&two, SNODE_OFF));
    CHECK(!slist_is_empty(&s));

    slist_insert(&s, &three, SNODE_OFF);
    CHECK(slist_node_is_queued(&three, SNODE_OFF));
    CHECK(!slist_is_empty(&s));

    CHECK(slist_pop_front(&s, SNODE_OFF) == &three);
    CHECK(!slist_is_empty(&s));
    CHECK(slist_pop_front(&s, SNODE_OFF) == &two);
    CHECK(!slist_is_empty(&s));
    CHECK(slist_pop_front(&s, SNODE_OFF) == &one);
    CHECK(slist_is_empty(&s));
}

/* Doubly-linked list: append/pop_front/tail/unlink. */
static void test_dll(void)
{
    current_case = "dll";
    dlist_t d;
    dlist_init(&d);

    list_elem_t one = { .val = 1111 }, two = { .val = 2222 }, three = { .val = 3333 };

    CHECK(!dlist_node_is_queued(&one, DNODE_OFF));
    CHECK(!dlist_node_is_queued(&two, DNODE_OFF));
    CHECK(!dlist_node_is_queued(&three, DNODE_OFF));
    CHECK(dlist_is_empty(&d));

    dlist_append(&d, &one, DNODE_OFF);
    CHECK(dlist_node_is_queued(&one, DNODE_OFF));
    CHECK(!dlist_node_is_queued(&two, DNODE_OFF));
    CHECK(!dlist_is_empty(&d));

    dlist_append(&d, &two, DNODE_OFF);
    CHECK(dlist_node_is_queued(&two, DNODE_OFF));

    dlist_append(&d, &three, DNODE_OFF);
    CHECK(dlist_node_is_queued(&three, DNODE_OFF));
    CHECK(!dlist_is_empty(&d));

    CHECK(dlist_pop_front(&d, DNODE_OFF) == &one);
    CHECK(!dlist_node_is_queued(&one, DNODE_OFF));
    CHECK(dlist_node_is_queued(&two, DNODE_OFF));
    CHECK(dlist_node_is_queued(&three, DNODE_OFF));

    dlist_append(&d, &one, DNODE_OFF);          /* order is now [2, 3, 1] */
    CHECK(dlist_tail(&d, DNODE_OFF) == &one);

    dlist_unlink(&d, &three, DNODE_OFF);        /* [2, 1] */
    CHECK(dlist_node_is_queued(&one, DNODE_OFF));
    CHECK(dlist_node_is_queued(&two, DNODE_OFF));
    CHECK(!dlist_node_is_queued(&three, DNODE_OFF));
    CHECK(dlist_tail(&d, DNODE_OFF) == &one);

    CHECK(dlist_pop_front(&d, DNODE_OFF) == &two);  /* [1] */
    CHECK(dlist_node_is_queued(&one, DNODE_OFF));
    CHECK(!dlist_node_is_queued(&two, DNODE_OFF));
    CHECK(dlist_tail(&d, DNODE_OFF) == &one);

    CHECK(dlist_pop_front(&d, DNODE_OFF) == &one);  /* empty */
    CHECK(!dlist_node_is_queued(&one, DNODE_OFF));
    CHECK(dlist_is_empty(&d));
}

/* -------------------------------------------------------------------------- */

/* Interruptible stop: a start request on a service whose stop has not yet taken the
 * process down must not relaunch it.
 *
 * This is the shape of upstream #603 (fixed in upstream 5433c9e): B depends on A and is
 * being stopped, which puts A in STOPPING while A is still internally up (it is waiting
 * for its dependents, i.e. for B, to go down). C then starts and asks for A, which cancels
 * the pending stop. A must go straight back to STARTED and release C; going through
 * initiate_start() would enter STARTING and call bring_up() again, i.e. re-exec a process
 * that never stopped. */
static void test_stopcancel1(void)
{
    current_case = "stopcancel1";
    service_set_t sset; service_set_init(&sset);

    test_service_t *a = ts_new(&sset, "test-service-a");
    test_service_t *b = ts_new(&sset, "test-service-b");
    test_service_t *c = ts_new(&sset, "test-service-c");
    a->auto_stop = false;
    b->auto_stop = false;
    c->auto_stop = false;
    dep(&b->base, &a->base, DT_REGULAR);   /* b depends on a */
    dep(&c->base, &a->base, DT_REGULAR);   /* c depends on a */

    /* b comes up, pulling a up with it. */
    service_set_start_service(&sset, &b->base);
    service_set_process_queues(&sset);
    STATE(&a->base, SS_STARTING);
    ts_started(a);
    service_set_process_queues(&sset);
    ts_started(b);
    service_set_process_queues(&sset);
    STATE(&a->base, SS_STARTED);
    STATE(&b->base, SS_STARTED);
    CHECK(a->bring_up_count == 1);
    a->bring_up_reqd = false;

    /* b is stopped (its chain is done). a loses its only holder, starts stopping, but b
     * is still going down, so a waits: STOPPING with an interruptible stop. */
    service_record_stop(&b->base, true);
    service_set_process_queues(&sset);
    STATE(&b->base, SS_STOPPING);
    STATE(&a->base, SS_STOPPING);
    CHECK(a->base.waiting_for_deps);

    /* c now starts, which requires a. */
    service_set_start_service(&sset, &c->base);
    service_set_process_queues(&sset);

    /* The pending stop is cancelled: a is simply STARTED again, its process untouched. */
    STATE(&a->base, SS_STARTED);
    CHECK(a->bring_up_count == 1);          /* not relaunched */
    CHECK(!a->bring_down_reqd);             /* never taken down either */

    /* And c is no longer blocked on it. */
    STATE(&c->base, SS_STARTING);
    CHECK(c->bring_up_reqd);
    CHECK(!c->base.waiting_for_deps);
}

int main(void)
{
    test_sll();
    test_dll();

    basic_test1();
    basic_test2();
    basic_test3();
    basic_test4();
    basic_test5();
    basic_test6();
    basic_test7();
    basic_test8();
    basic_test9();
    basic_test10();

    test_pin1();
    test_pin2();
    test_pin3();
    test_pin4();
    test_pin5();
    test_pin6();
    test_pin7();
    test_pin8();
    test_pin9();
    test_pin10();

    test_stopped_chain();
    test_stopped_no_chain_on_failed_start();
    test_stopped_prepared_by_restart();
    test_softdep1();
    test_softdep2();
    test_softdep3();
    test_softdep4();
    test_softdep5();
    test_softdep6();
    test_softdep7();
    test_softdep8();

    test_stopcancel1();

    test_other1();
    test_other2();
    test_other3();
    test_other4();
    test_other5();
    test_other6();

    test_log1();
    test_log2();
    test_log_console_handoff();

    test_order1();
    test_order2();
    test_order3();
    test_order4();
    test_order5();

    test_restart_stop1();
    test_restart_stop2();
    test_restart_stop3();
    test_restart_stop4();
    test_release_from_failed();
    test_service_failure();

    printf("\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
