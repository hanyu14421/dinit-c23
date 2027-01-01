/* Process-based services implementation.
 *
 * The service types (base process / process / bgprocess / scripted) are plain structs that
 * share a service_record and a service_record_vtable_t.
 *
 * Process spawning uses POSIX fork/exec/pipe/signal calls directly, through the bp_sys
 * function pointer table and inline wrappers in baseproc-sys.h.
 *
 * Watchers are the Linux-specific event-loop implementation in event-loop.c
 * (epoll/signalfd/timerfd).
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <time.h>
#include <assert.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>

#include <daemon/dinit.h>
#include <core/dinit-util.h>
#include <core/event-loop.h>
#include <core/dinit-log.h>
#include <service/proc-service.h>

/* The resource-id argument of getrlimit()/setrlimit().
 *
 * glibc declares that parameter as an enum (`__rlimit_resource_t`), while the port stores the id
 * as an int -- the RLIMIT_* constants are int, and the same field is compared and copied by code
 * that has no business knowing about a libc-specific enum. Converting int to that enum is a
 * change of signedness as far as clang's -Wsign-conversion is concerned, and it is right: the
 * enum's underlying type is not the caller's business. The conversion at this boundary is exact
 * because the values are the very constants the enum was built from; naming it here keeps the
 * cast at the two places where the ABI demands it instead of scattering casts through the
 * settings code. */
#if defined(__GLIBC__)
static inline __rlimit_resource_t rlimit_arg(int dc23_resource_id)
{
    return (__rlimit_resource_t)dc23_resource_id;
}
#else
static inline int rlimit_arg(int dc23_resource_id)
{
    return dc23_resource_id;
}
#endif

#if SUPPORT_CAPABILITIES
#include <sys/capability.h>
#include <sys/prctl.h>
#include <linux/securebits.h>
#endif

#if SUPPORT_IOPRIO
#include <sys/syscall.h>
#endif

#if USE_INITGROUPS
#include <grp.h>
#endif

#if USE_UTMPX
#include "daemon/dinit-utmp.h"
#endif

#if SUPPORT_CGROUPS
#include "service/cgroups-state.h"
#endif

extern sigset_t dc23_orig_signal_mask;

extern void service_record_started(service_record_t *svc);
extern void service_record_stopped(service_record_t *svc);
extern void service_record_failed_to_start(service_record_t *svc, bool dc23_prereq_broken,
        bool dc23_immediate_stop);
static void process_service_kill_stop_and_main(process_service_t *ps);
static void base_process_service_fail_start(base_process_service_t *bps);
extern void service_record_unrecoverable_stop(service_record_t *svc);
extern void service_record_do_stop(service_record_t *svc, bool dc23_with_reboot);
extern bool service_record_stop_check_dependents(service_record_t *svc);
extern dc23_unit_state_t service_record_get_state(const service_record_t *svc);
extern dc23_unit_state_t service_record_get_target_state(const service_record_t *svc);
extern const char *service_record_get_name(const service_record_t *svc);

extern dc23_cmd_link_t *control_conn_create(dinit_event_loop_t *loop, dc23_unit_set_t *dc23_services, int fd);
extern void control_conn_free(dc23_cmd_link_t *conn);

/* Event-loop integration callbacks.  The watcher structs carry both the event
 * loop handle and the owning service pointer, so no extra parameters are needed. */

static void exec_status_pipe_event(base_process_service_t *sr, int fd);
static void stop_status_pipe_event(process_service_t *sr, int fd);
static dinit_rearm_t ready_notify_event(process_service_t *dc23_service, int fd);
static void log_output_event(base_process_service_t *dc23_service, int fd);
static void service_child_status_change(base_process_service_t *sr, dc23_task_phase_t status);
static void stop_child_status_change(process_service_t *sr, dc23_task_phase_t status);

static void process_timer_callback(void *user)
{
    base_process_service_t *bps = (base_process_service_t *)user;
    /* The loop takes a timer out of its queue before dispatching, so this id is dead by the time
     * the callback runs. Leaving it in the timer object makes a later arm or stop pass a stale id
     * to the loop, and timer ids are reused after the 31-bit space wraps: that call would then
     * cancel whatever timer now holds the number. */
    bps->dc23_task_timer.id = DINIT_WATCHER_INVALID;
    base_process_service_timer_expired(bps);
}

static void process_child_callback([[maybe_unused]] pid_t pid,
        const dinit_proc_status_t *status, void *user)
{
    base_process_service_t *bps = (base_process_service_t *)user;
    dc23_task_phase_t ps;
    proc_status_init_empty(&ps);
    if (status->dc23_did_exit) {
        ps.dc23_did_exit = true;
        ps.dc23_exit_phase = status->dc23_exit_phase;
    }
    else if (status->did_term) {
        ps.dc23_was_signalled = true;
        ps.signal_num = status->dc23_term_signal;
    }
    service_child_status_change(bps, ps);
}

static void stop_child_callback([[maybe_unused]] pid_t pid,
        const dinit_proc_status_t *status, void *user)
{
    process_service_t *ps = (process_service_t *)user;
    dc23_task_phase_t pst;
    proc_status_init_empty(&pst);
    if (status->dc23_did_exit) {
        pst.dc23_did_exit = true;
        pst.dc23_exit_phase = status->dc23_exit_phase;
    }
    else if (status->did_term) {
        pst.dc23_was_signalled = true;
        pst.signal_num = status->dc23_term_signal;
    }
    stop_child_status_change(ps, pst);
}

static dinit_rearm_t log_output_fd_callback(int fd, [[maybe_unused]] unsigned revents,
        void *user)
{
    base_process_service_t *bps = (base_process_service_t *)user;
    log_output_event(bps, fd);
    return DINIT_REARM_REARM;
}

static dinit_rearm_t readiness_fd_callback(int fd, [[maybe_unused]] unsigned revents,
        void *user)
{
    /* The interest in this descriptor ends when the notification pipe does: the callback says so
     * by returning NONE, which the loop reads as "remove the watcher" (the descriptor itself stays
     * with the service, which closes it). */
    return ready_notify_event((process_service_t *)user, fd);
}

static dinit_rearm_t stop_pipe_fd_callback(int fd, [[maybe_unused]] unsigned revents,
        void *user)
{
    stop_status_pipe_event((process_service_t *)user, fd);
    return DINIT_REARM_REARM;
}

static dinit_rearm_t child_status_fd_callback(int fd, [[maybe_unused]] unsigned revents,
        void *user)
{
    exec_status_pipe_event((base_process_service_t *)user, fd);
    return DINIT_REARM_REARM;
}

static void proc_timer_add(proc_timer_t *timer)
{
    timer->id = DINIT_WATCHER_INVALID;
}

/* Arms `timer` to fire `timeout` from now. Returns false when the event loop could not
 * register the timer (out of memory): the timeout will never fire, so the caller has to move
 * the state machine on by itself instead of waiting for a callback that cannot come. */
static bool proc_timer_arm_rel(proc_timer_t *timer, const dinit_timeval_t *dc23_timeout)
{
    base_process_service_t *bps = (base_process_service_t *)timer->dc23_service;
    dinit_timeval_t deadline;
    dinit_event_loop_get_time(dinit_event_loop, &deadline);
    deadline.sec += dc23_timeout->sec;
    deadline.nsec += dc23_timeout->nsec;
    if (deadline.nsec >= 1000000000) {
        deadline.nsec -= 1000000000;
        deadline.sec += 1;
    }
    if (timer->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_timer(dinit_event_loop, timer->id);
    }
    timer->id = dinit_event_loop_add_timer(dinit_event_loop, &deadline,
            process_timer_callback, bps);
    return timer->id != DINIT_WATCHER_INVALID;
}

static void proc_timer_stop(proc_timer_t *timer)
{
    if (timer->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_timer(dinit_event_loop, timer->id);
        timer->id = DINIT_WATCHER_INVALID;
    }
}

/* Returns false when the event loop could not take the watcher: the caller then owns a child
 * whose exit it will never be notified of and must deal with it itself. */
static bool proc_child_watch_add_cb(proc_child_watcher_t *dc23_watcher, pid_t pid,
        dinit_child_cb_t cb, void *user)
{
    if (dc23_watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_child(dinit_event_loop, dc23_watcher->id);
    }
    dc23_watcher->id = dinit_event_loop_add_child(dinit_event_loop, pid, cb, user);
    return dc23_watcher->id != DINIT_WATCHER_INVALID;
}

static bool proc_child_watch_add(proc_child_watcher_t *dc23_watcher, pid_t pid)
{
    base_process_service_t *bps = (base_process_service_t *)dc23_watcher->dc23_service;
    return proc_child_watch_add_cb(dc23_watcher, pid, process_child_callback, bps);
}

static void proc_child_watch_stop(proc_child_watcher_t *dc23_watcher)
{
    if (dc23_watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_child(dinit_event_loop, dc23_watcher->id);
        dc23_watcher->id = DINIT_WATCHER_INVALID;
    }
}

static void proc_child_watch_deregister(proc_child_watcher_t *dc23_watcher)
{
    proc_child_watch_stop(dc23_watcher);
}

/* Register a watcher for fd. Returns false when the event loop refused the descriptor: the
 * watcher is then left unregistered rather than holding DINIT_WATCHER_INVALID as if it worked. */
static bool proc_fd_watch_add(proc_fd_watcher_t *dc23_watcher, int fd, int events)
{
    if (dc23_watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dinit_event_loop, dc23_watcher->id);
    }
    unsigned ev = 0;
    if (events == 0 || (events & 1)) ev |= DINIT_EV_READ;
    dc23_watcher->id = dinit_event_loop_add_fd(dinit_event_loop, fd, ev, dc23_watcher->cb, dc23_watcher->dc23_service);
    return dc23_watcher->id != DINIT_WATCHER_INVALID;
}

static void proc_fd_watch_set_enabled(proc_fd_watcher_t *dc23_watcher, bool enabled)
{
    if (dc23_watcher->id == DINIT_WATCHER_INVALID) return;
    if (enabled) {
        dinit_event_loop_enable_fd(dinit_event_loop, dc23_watcher->id, DINIT_EV_READ);
    }
    else {
        dinit_event_loop_disable_fd(dinit_event_loop, dc23_watcher->id);
    }
}

static void proc_fd_watch_deregister(proc_fd_watcher_t *dc23_watcher)
{
    if (dc23_watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dinit_event_loop, dc23_watcher->id);
        dc23_watcher->id = DINIT_WATCHER_INVALID;
    }
}

static void event_loop_get_time_monotonic(dinit_timeval_t *tv)
{
    dinit_event_loop_get_time(dinit_event_loop, tv);
}

/* Time arithmetic helpers. */
static void dinit_timeval_sub(const dinit_timeval_t *a, const dinit_timeval_t *b,
        dinit_timeval_t *out)
{
    out->sec = a->sec - b->sec;
    out->nsec = a->nsec - b->nsec;
    if (out->nsec < 0) {
        out->nsec += 1000000000;
        out->sec -= 1;
    }
}

static bool dinit_timeval_is_zero(const dinit_timeval_t *tv)
{
    return tv->sec == 0 && tv->nsec == 0;
}

static bool dinit_timeval_leq(const dinit_timeval_t *a, const dinit_timeval_t *b)
{
    return dinit_timeval_compare(a, b) <= 0;
}

/* Strict comparison, for the places where the boundary itself belongs to the new state rather
 * than the old one (the restart rate-limit interval: upstream starts a fresh interval at exactly
 * `restart-interval`, so an elapsed time equal to it must not be counted as "still inside"). */
static bool dinit_timeval_lt(const dinit_timeval_t *a, const dinit_timeval_t *b)
{
    return dinit_timeval_compare(a, b) < 0;
}

/* ========================================================================
 * Argument separation
 * ======================================================================== */

const char **dc23_disjoin_args(ha_string_t *s, const setting_part_position_t *dc23_arg_indices)
{
    size_t count = 0;
    const setting_part_position_t *p = dc23_arg_indices;
    while (p != nullptr) {
        count++;
        p = p->next;
    }
    size_t nargs, bytes;
    if (ckd_add(&nargs, count, 1) || ckd_mul(&bytes, nargs, sizeof(const char *))) return nullptr;
    const char **r = (const char **)malloc(bytes);
    if (r == nullptr) return nullptr;

    /* A cleared command owns no buffer, and there is then nothing to terminate: the recorded
     * offsets can only be read from. Keeping a separate read base preserves exactly what the
     * old (honest-about-nothing) accessor produced for that case, without ever writing through
     * a pointer that may be NULL. */
    char *cstr = s->dc23_str_data;
    const char *base = (cstr != nullptr) ? cstr : "";

    /* NUL-terminate every split segment first. */
    p = dc23_arg_indices;
    while (cstr != nullptr && p != nullptr) {
        if (p->end < s->dc23_str_len) {
            cstr[p->end] = 0;
        }
        p = p->next;
    }

    /* Now store offsets into the C string. */
    size_t i = 0;
    p = dc23_arg_indices;
    while (p != nullptr) {
        r[i++] = base + p->start;
        p = p->next;
    }
    r[i] = nullptr;
    return r;
}

/* ========================================================================
 * Internal dispatch for process-service virtuals
 * ======================================================================== */

static void bps_exec_succeeded(base_process_service_t *bps)
{
    switch (bps->base.dc23_entry_type) {
    case ST_PROCESS:
        process_service_exec_succeeded((process_service_t *)bps);
        break;
    case ST_BGPROCESS:
        bgproc_service_exec_succeeded((bgproc_service_t *)bps);
        break;
    case ST_SCRIPTED:
        scripted_service_exec_succeeded((scripted_service_t *)bps);
        break;
    default:
        break;
    }
}

static void bps_exec_failed(base_process_service_t *bps, run_proc_err_t dc23_errcode)
{
    switch (bps->base.dc23_entry_type) {
    case ST_PROCESS:
        process_service_exec_failed((process_service_t *)bps, dc23_errcode);
        break;
    case ST_BGPROCESS:
        bgproc_service_exec_failed((bgproc_service_t *)bps, dc23_errcode);
        break;
    case ST_SCRIPTED:
        scripted_service_exec_failed((scripted_service_t *)bps, dc23_errcode);
        break;
    default:
        break;
    }
}

static void bps_handle_exit_status(base_process_service_t *bps)
{
    switch (bps->base.dc23_entry_type) {
    case ST_PROCESS:
        process_service_handle_exit_status((process_service_t *)bps);
        break;
    case ST_BGPROCESS:
        bgproc_service_handle_exit_status((bgproc_service_t *)bps);
        break;
    case ST_SCRIPTED:
        scripted_service_handle_exit_status((scripted_service_t *)bps);
        break;
    default:
        break;
    }
}

/* ========================================================================
 * Watcher callbacks
 * ======================================================================== */

/* The child's exec-status pipe became readable. */
static void exec_status_pipe_event(base_process_service_t *sr, int fd)
{
    sr->base.dc23_waiting_for_execstat = false;

    run_proc_err_t dc23_exec_phase;
    memset(&dc23_exec_phase, 0, sizeof dc23_exec_phase);
    /* This is a single fixed-size record, but one read() is not guaranteed to return all of
     * it: a short read or -1/EINTR used to look like success (r == 0) or like a complete
     * record with uninitialised bytes (0 < r < size). Read until full, retry on EINTR, and
     * let EOF alone mean "no error report". */
    int r = 0;
    for (;;) {
        int got = (int)bp_read(fd, (char *)&dc23_exec_phase + r, sizeof(dc23_exec_phase) - (size_t)r);
        if (got > 0) {
            r += got;
            if ((size_t)r == sizeof(dc23_exec_phase)) break;
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        break;
    }
    proc_fd_watch_deregister(&sr->dc23_child_phase_watcher);
    bp_close(fd);

    if (r > 0) {
        if (sr->pid != -1) {
            proc_child_watch_deregister(&sr->dc23_child_watcher);
            sr->dc23_reserved_child_watch = false;
            if (sr->dc23_waiting_stopstart_timer) {
                proc_timer_stop(&sr->dc23_task_timer);
                sr->dc23_waiting_stopstart_timer = false;
            }
        }
        sr->pid = -1;
        sr->dc23_exec_err_info = dc23_exec_phase;
        bps_exec_failed(sr, dc23_exec_phase);
    }
    else {
        bps_exec_succeeded(sr);

        if (sr->pid == -1) {
            bps_handle_exit_status(sr);
        }
    }

    service_set_process_queues(sr->base.dc23_services);
}

/* The stop command's status pipe became readable. */
static void stop_status_pipe_event(process_service_t *sr, int fd)
{
    sr->base.base.dc23_waiting_for_execstat = false;

    run_proc_err_t dc23_exec_phase;
    memset(&dc23_exec_phase, 0, sizeof dc23_exec_phase);
    /* This is a single fixed-size record, but one read() is not guaranteed to return all of
     * it: a short read or -1/EINTR used to look like success (r == 0) or like a complete
     * record with uninitialised bytes (0 < r < size). Read until full, retry on EINTR, and
     * let EOF alone mean "no error report". */
    int r = 0;
    for (;;) {
        int got = (int)bp_read(fd, (char *)&dc23_exec_phase + r, sizeof(dc23_exec_phase) - (size_t)r);
        if (got > 0) {
            r += got;
            if ((size_t)r == sizeof(dc23_exec_phase)) break;
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        break;
    }
    proc_fd_watch_deregister(&sr->dc23_stop_pipe_watcher);
    bp_close(fd);

    if (r > 0) {
        if (sr->dc23_stop_pid != -1) {
            dc23_log_parts(DLOG_ERROR, "Service ", service_record_get_name(&sr->base.base),
                    ": could not fork for stop command: ",
                    dc23_exec_stage_descriptions[(int)dc23_exec_phase.stage], ": ",
                    strerror(dc23_exec_phase.dc23_st_errno), nullptr);

            proc_child_watch_deregister(&sr->dc23_stop_watcher);
            sr->dc23_reserved_stop_watch = false;
            sr->dc23_stop_pid = -1;
            if (sr->base.pid != -1) {
                if (sr->base.base.dc23_term_signal != 0) {
                    base_process_service_kill_pg(&sr->base, sr->base.base.dc23_term_signal);
                }
                if (!sr->base.dc23_tracking_child) {
                    sr->dc23_stop_issued = false;
                    service_record_stopped(&sr->base.base);
                }
            }
        }
    }
    else {
        if (sr->dc23_stop_pid == -1) {
            process_service_handle_stop_exit(sr);
        }
    }

    service_set_process_queues(sr->base.base.dc23_services);
}

/* The readiness notification descriptor became readable. */
static dinit_rearm_t ready_notify_event(process_service_t *dc23_service, int fd)
{
    char buf[128];
    if (service_record_get_state(&dc23_service->base.base) == SS_STARTING
            || dc23_service->dc23_doing_smooth_recovery) {
        int r = (int)bp_read(fd, buf, sizeof(buf));
        if (r > 0) {
            if (memchr(buf, '\n', (size_t)r) != nullptr) {
                if (dc23_service->base.dc23_waiting_stopstart_timer) {
                    proc_timer_stop(&dc23_service->base.dc23_task_timer);
                    dc23_service->base.dc23_waiting_stopstart_timer = false;
                }
                dc23_service->dc23_doing_smooth_recovery = false;
                service_record_started(&dc23_service->base.base);
            }
        }
        else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
            /* r == 0 is EOF: the child exited without ever sending the notification. That is
             * not an error in itself - the child-exit path reports the failure - and upstream
             * never reaches this branch at all, because its SIGCHLD dispatch runs before the
             * readiness fd event. Logging here would add a line that upstream does not print,
             * so only genuine read errors are reported. */
            if (r != 0) {
                dc23_log_parts(DLOG_ERROR, "Service ", service_record_get_name(&dc23_service->base.base),
                        ": readiness pipe not readable: ", strerror(errno), nullptr);
            }
            /* The pipe closes when the child exits, but SIGCHLD may not have been
             * dispatched yet, so exit_status is still empty at this point and the
             * SERVICEEVENT that failed_to_start() is about to send would carry an
             * empty si_code/si_status ("unknown reason" instead of "exited - status N").
             * Reap the child non-blockingly here so the failure report carries the real
             * status; the dispatch that would have done this is cancelled by stopping
             * the child watcher.
             *
             * Reaping here cannot leave a stale entry behind for the SIGCHLD reaper: the watcher
             * is cancelled on the next line, and cancelling removes the pid from the event loop's
             * child table outright (dinit_event_loop_remove_child), so a later reap finds nothing
             * to dispatch. If the child has not exited yet (si_pid == 0) nothing is touched and
             * the ordinary dispatch handles it. The other two waitpid() calls in this file reap a
             * child whose watcher was never registered (proc_child_watch_add failed), so they have
             * no entry to leave behind either. */
            if (dc23_service->base.pid != -1) {
                siginfo_t info;
                memset(&info, 0, sizeof(info));
                if (waitid(P_PID, (id_t)dc23_service->base.pid, &info, WEXITED | WNOHANG) == 0
                        && info.si_pid != 0) {
                    dc23_task_phase_t ps;
                    memset(&ps, 0, sizeof(ps));
                    if (info.si_code == CLD_EXITED) {
                        ps.dc23_did_exit = true;
                        ps.dc23_exit_phase = info.si_status;
                    }
                    else if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
                        ps.dc23_was_signalled = true;
                        ps.signal_num = info.si_status;
                    }
                    dc23_service->base.dc23_exit_phase = ps;
                    dc23_service->base.pid = -1;
                    proc_child_watch_stop(&dc23_service->base.dc23_child_watcher);
                }
            }
            if (dc23_service->base.dc23_waiting_stopstart_timer) {
                proc_timer_stop(&dc23_service->base.dc23_task_timer);
                dc23_service->base.dc23_waiting_stopstart_timer = false;
            }
            if (dc23_service->dc23_doing_smooth_recovery) {
                dc23_service->dc23_doing_smooth_recovery = false;
                base_process_service_hard_failure(&dc23_service->base);
            }
            else {
                dc23_service->base.base.dc23_stop_reason = SRD_FAILED;
                service_record_failed_to_start(&dc23_service->base.base, false, false);
                process_service_bring_down(&dc23_service->base.base);
            }
        }
        service_set_process_queues(dc23_service->base.base.dc23_services);
    }
    else {
        int r = (int)bp_read(fd, buf, sizeof(buf));
        if (r == 0) {
            /* EOF after the service has left STARTING: the process closed the notification pipe
             * on its own and may well still be running, so this descriptor has no further use and
             * must not stay watched. Closing it alone is not enough - the descriptor number can be
             * handed to another service, and a watcher left registered against it would then
             * dispatch that service's readiness events here. Upstream returns rearm::DISARM at
             * this point; NONE is the C spelling of that. */
            bp_close(fd);
            dc23_service->base.dc23_alert_fd = -1;
            return DINIT_REARM_NONE;
        }
    }
    return DINIT_REARM_REARM;
}

/* The pid of a stop command that is still running, or -1. Scripted services have no stop
 * command; process and bgprocess records keep theirs in the process_service part. */
static pid_t bps_pending_stop_pid(base_process_service_t *bps)
{
    if (bps->base.dc23_entry_type == ST_PROCESS || bps->base.dc23_entry_type == ST_BGPROCESS) {
        return ((process_service_t *)bps)->dc23_stop_pid;
    }
    return -1;
}

/* The service's child terminated. */
static void service_child_status_change(base_process_service_t *sr, dc23_task_phase_t status)
{
    sr->pid = -1;
    sr->dc23_exit_phase = status;

    proc_child_watch_stop(&sr->dc23_child_watcher);

    if (sr->base.dc23_waiting_for_execstat) {
        /* The process is gone but its exec() status has not been read yet, and that pending
         * status is what decides whether the start succeeded; there is nothing left for the
         * start timer to measure. Upstream stops this timer inside handle_exit_status()
         * (6d715d4, guarded by stop_pid == -1 so a running stop command keeps its stop
         * timeout), but that code does not run when the early return below is taken. Left
         * armed, an expiry in the gap sees pid == -1 with the record still STARTING and
         * launches the process again - running a scripted service's script a second time. */
        if (sr->dc23_waiting_stopstart_timer && bps_pending_stop_pid(sr) == -1) {
            proc_timer_stop(&sr->dc23_task_timer);
            sr->dc23_waiting_stopstart_timer = false;
        }
        return;
    }

    bps_handle_exit_status(sr);
    service_set_process_queues(sr->base.dc23_services);
}

/* The stop command's child terminated. */
static void stop_child_status_change(process_service_t *sr, dc23_task_phase_t status)
{
    sr->dc23_stop_pid = -1;
    sr->dc23_stop_phase = status;
    proc_child_watch_stop(&sr->dc23_stop_watcher);

    if (sr->base.base.dc23_waiting_for_execstat) {
        return;
    }

    process_service_handle_stop_exit(sr);
    service_set_process_queues(sr->base.base.dc23_services);
}

/* Close and deregister the log output pipe shared by the failure paths below. */
static void log_output_close(base_process_service_t *dc23_service, int fd)
{
    proc_fd_watch_deregister(&dc23_service->dc23_log_output_watcher);
    bp_close(fd);
    bp_close(dc23_service->dc23_log_output_fd);
    dc23_service->dc23_log_input_fd = -1;
    dc23_service->dc23_log_output_fd = -1;
}

/* The service's log output pipe became readable. */
static void log_output_event(base_process_service_t *dc23_service, int fd)
{
    if (dc23_service->dc23_log_buf_size >= dc23_service->dc23_log_buf_max) {
        char buf[1024];
        int r = (int)bp_read(fd, buf, 1024);
        if (r == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }
            dc23_log_parts(DLOG_WARN, "Service ", service_record_get_name(&dc23_service->base),
                    " output not readable: ", strerror(errno), nullptr);
            log_output_close(dc23_service, fd);
            return;
        }
        if (r == 0) {
            log_output_close(dc23_service, fd);
            return;
        }
        return;
    }

    size_t dc23_max_read = DINIT_MAX(dc23_service->dc23_log_buf_max / 8, 256u);
    if (dc23_max_read > dc23_service->dc23_log_buf_max - dc23_service->dc23_log_buf_size) {
        dc23_max_read = dc23_service->dc23_log_buf_max - dc23_service->dc23_log_buf_size;
    }

    unsigned dc23_new_size = dc23_service->dc23_log_buf_size + (unsigned)dc23_max_read;
    if (!base_process_service_ensure_log_buffer_backing(dc23_service, dc23_new_size)) {
        proc_fd_watch_deregister(&dc23_service->dc23_log_output_watcher);
        bp_close(fd);
        bp_close(dc23_service->dc23_log_output_fd);
        dc23_service->dc23_log_input_fd = -1;
        dc23_service->dc23_log_output_fd = -1;
        return;
    }

    dc23_max_read = dc23_service->dc23_log_buf.count - dc23_service->dc23_log_buf_size;

    int r = (int)bp_read(fd, (char *)dc23_service->dc23_log_buf.data + dc23_service->dc23_log_buf_size, dc23_max_read);
    if (r == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return;
        }
        dc23_log_parts(DLOG_WARN, "Service ", service_record_get_name(&dc23_service->base),
                " output not readable: ", strerror(errno), nullptr);
        log_output_close(dc23_service, fd);
        return;
    }

    if (r == 0) {
        log_output_close(dc23_service, fd);
        return;
    }

    dc23_service->dc23_log_buf_size += (unsigned)r;
}

/* ========================================================================
 * base_process_service implementation
 * ======================================================================== */

bool base_process_service_init(base_process_service_t *bps, dc23_unit_set_t *sset, const char *name,
        dc23_unit_type_t dc23_entry_type, ha_string_t *dc23_command,
        const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_deplist, size_t deplist_count)
{
    /* A record without its dependencies would start before the services it depends on; a record
     * without its name cannot be looked up at all. Neither is recoverable later, so fail here and
     * let the loader drop the service (and report it) instead of building a half-record. */
    if (!service_record_init_with_deps(&bps->base, sset, name, dc23_entry_type, dc23_deplist, deplist_count)) {
        /* Nothing else in bps is initialised yet, so the caller may only free() the shell; it
         * must not run the destructor (see the note in create_service_from_settings()). */
        return false;
    }
    bps->base.vtable = &base_process_service_vtable;

    ha_string_init(&bps->dc23_prog_name);
    bps->dc23_exec_arg_parts = nullptr;
    ha_string_init(&bps->dc23_stop_verb);
    bps->dc23_stop_arg_parts = nullptr;
    bps->dc23_working_dir = nullptr;
    bps->dc23_env_file = nullptr;
    bps->setup_incomplete = false;

    bps->dc23_log_type = LT_NONE;
    bps->dc23_logfile = nullptr;
    bps->dc23_logfile_perms = 0;
    bps->dc23_logfile_uid = (uid_t)-1;
    bps->dc23_logfile_gid = (gid_t)-1;
    bps->dc23_log_buf_max = 0;
    bps->dc23_log_buf_size = 0;
    dvec_init(&bps->dc23_log_buf, 1);

    bps->dc23_nice_is_set = false;
    bps->nice = 0;

#if SUPPORT_IOPRIO
    bps->dc23_ioprio = -1;
#endif

#if SUPPORT_OOM_ADJ
    bps->dc23_oom_adj_is_set = false;
    bps->dc23_oom_adj = 0;
#endif

    dvec_init(&bps->dc23_rlimits, sizeof(service_rlimits_t));

#if SUPPORT_CAPABILITIES
    bps->cap_iab = nullptr;
    bps->dc23_secbits = 0;
#endif
    bps->base.dc23_onstart_flags.dc23_no_new_privs = false;

#if SUPPORT_CGROUPS
    bps->dc23_run_in_cgroup = nullptr;
#endif

    bps->dc23_child_watcher.id = DINIT_WATCHER_INVALID;
    bps->dc23_child_watcher.dc23_service = bps;
    bps->dc23_child_phase_watcher.id = DINIT_WATCHER_INVALID;
    bps->dc23_child_phase_watcher.dc23_service = bps;
    bps->dc23_child_phase_watcher.cb = child_status_fd_callback;
    bps->dc23_task_timer.id = DINIT_WATCHER_INVALID;
    bps->dc23_task_timer.dc23_service = bps;
    bps->dc23_log_output_watcher.id = DINIT_WATCHER_INVALID;
    bps->dc23_log_output_watcher.dc23_service = bps;
    bps->dc23_log_output_watcher.cb = log_output_fd_callback;
    dinit_timeval_set(&bps->dc23_last_start_time, 0, 0);

    dinit_timeval_set(&bps->dc23_reboot_period_time, 0, 0);
    bps->dc23_reboot_period_cnt = 0;

    dinit_timeval_set(&bps->dc23_reboot_period, 10, 0);
    bps->dc23_max_reboot_period_cnt = 3;
    dinit_timeval_set(&bps->dc23_reboot_delay, 0, 0);

    dinit_timeval_set(&bps->dc23_stop_deadline, 10, 0);
    dinit_timeval_set(&bps->dc23_start_deadline, 60, 0);

    bps->dc23_run_as_uid = (uid_t)-1;
    bps->dc23_run_as_gid = (gid_t)-1;
    bps->dc23_force_alert_fd = -1;
    bps->dc23_alert_var = nullptr;

    bps->pid = -1;
    proc_status_init_empty(&bps->dc23_exit_phase);
    bps->dc23_sock_fd = -1;
    bps->dc23_alert_fd = -1;
    bps->dc23_log_output_fd = -1;
    bps->dc23_log_input_fd = -1;

    bps->dc23_waiting_reboot_timer = false;
    bps->dc23_waiting_stopstart_timer = false;
    bps->dc23_reserved_child_watch = false;
    bps->dc23_tracking_child = false;

    bps->dc23_exec_err_info.stage = ES_ARRANGE_FDS;
    bps->dc23_exec_err_info.dc23_st_errno = 0;

    if (dc23_command != nullptr) {
        /* setup_incomplete is what the loader turns into an out-of-memory load failure, so a
         * missing argv is reported there instead of surfacing as a child that dies before
         * exec'ing. The setter itself cannot fail, so the failure of separate_args() is the
         * only thing to check here. */
        const char **cmd_parts = dc23_disjoin_args(dc23_command, dc23_verb_offsets);
        if (cmd_parts == nullptr) {
            bps->setup_incomplete = true;
        }
        else {
            base_process_service_set_command(bps, dc23_command, cmd_parts);
        }
    }

    proc_timer_add(&bps->dc23_task_timer);
    return true;
}

void base_process_service_destroy(base_process_service_t *bps)
{
    if (bps->dc23_reserved_child_watch) {
        proc_child_watch_deregister(&bps->dc23_child_watcher);
    }
    proc_timer_stop(&bps->dc23_task_timer);
    base_process_service_set_log_mode(bps, LT_NONE);

    ha_string_free(&bps->dc23_prog_name);
    free(bps->dc23_exec_arg_parts);
    ha_string_free(&bps->dc23_stop_verb);
    free(bps->dc23_stop_arg_parts);
    free(bps->dc23_working_dir);
    free(bps->dc23_env_file);
    free(bps->dc23_logfile);
    dvec_free(&bps->dc23_log_buf);
    dvec_free(&bps->dc23_rlimits);
#if SUPPORT_CAPABILITIES
    if (bps->cap_iab) cap_free(bps->cap_iab);
#endif
#if SUPPORT_CGROUPS
    free(bps->dc23_run_in_cgroup);
#endif
    free(bps->dc23_alert_var);

    service_record_destroy(&bps->base);
}

/* Cannot fail: the argument vector is already built, and the record keeps its previous one
 * until the assignment below. A null array means the caller ignored a separate_args()
 * failure, so nothing is committed - the record keeps a argv that still works instead of
 * being left with NULL. This is a plain "do nothing" rather than an assert: an init system
 * that aborts is worse than one that drops a caller's mistake on the floor, and the caller
 * contract ("build the vector first, then hand it over") is stated in the header. */
void base_process_service_set_command(base_process_service_t *bps, ha_string_t *dc23_command,
        const char **dc23_verb_parts)
{
    if (dc23_verb_parts == nullptr) {
        return;
    }
    ha_string_free(&bps->dc23_prog_name);
    bps->dc23_prog_name = *dc23_command;
    ha_string_init(dc23_command);

    free(bps->dc23_exec_arg_parts);
    bps->dc23_exec_arg_parts = dc23_verb_parts;
}

/* Same contract as set_command(): build the vector first (separate_args(), at the call site),
 * then hand it over; nothing here can fail. */
void base_process_service_set_stop_command(base_process_service_t *bps, ha_string_t *dc23_command,
        const char **stop_command_parts)
{
    ha_string_free(&bps->dc23_stop_verb);
    free(bps->dc23_stop_arg_parts);
    bps->dc23_stop_arg_parts = stop_command_parts;
    if (stop_command_parts == nullptr) {
        /* No stop command: the service is stopped with the termination signal alone. Clearing
         * here (rather than returning) is what lets a reload of a description that dropped
         * `stop-command` actually drop it. */
        if (dc23_command != nullptr) {
            ha_string_init(dc23_command);
        }
        return;
    }
    bps->dc23_stop_verb = *dc23_command;
    ha_string_init(dc23_command);
}

void base_process_service_set_logfile_details(base_process_service_t *bps, char *dc23_logfile,
        int dc23_logfile_perms, uid_t dc23_logfile_uid, gid_t dc23_logfile_gid)
{
    free(bps->dc23_logfile);
    bps->dc23_logfile = dc23_logfile;
    bps->dc23_logfile_perms = dc23_logfile_perms;
    bps->dc23_logfile_uid = dc23_logfile_uid;
    bps->dc23_logfile_gid = dc23_logfile_gid;
}

void base_process_service_set_log_mode(base_process_service_t *bps, log_type_id_t dc23_log_type)
{
    if (bps->dc23_log_type == dc23_log_type) return;

    if (bps->dc23_log_output_fd != -1) {
        if (bps->dc23_log_type == LT_BUFFER) {
            proc_fd_watch_deregister(&bps->dc23_log_output_watcher);
        }
        if (dc23_log_type != LT_BUFFER && dc23_log_type != LT_PIPE) {
            bp_close(bps->dc23_log_output_fd);
            bp_close(bps->dc23_log_input_fd);
            bps->dc23_log_output_fd = -1;
            bps->dc23_log_input_fd = -1;
        }
    }
    bps->dc23_log_type = dc23_log_type;
}

log_type_id_t base_process_service_get_log_mode(const base_process_service_t *bps)
{
    return bps->dc23_log_type;
}

void base_process_service_set_output_pipe_fds(base_process_service_t *bps, int read_fd, int write_fd)
{
    bps->dc23_log_input_fd = read_fd;
    bps->dc23_log_output_fd = write_fd;
}

void base_process_service_transfer_output_pipe(base_process_service_t *bps, int *read_fd, int *write_fd)
{
    *read_fd = bps->dc23_log_input_fd;
    *write_fd = bps->dc23_log_output_fd;
    if (bps->dc23_log_type == LT_BUFFER && bps->dc23_log_output_fd != -1) {
        proc_fd_watch_deregister(&bps->dc23_log_output_watcher);
    }
    bps->dc23_log_input_fd = -1;
    bps->dc23_log_output_fd = -1;
}

void base_process_service_transfer_output_pipe_vt(service_record_t *svc, int *read_fd, int *write_fd)
{
    base_process_service_transfer_output_pipe((base_process_service_t *)svc, read_fd, write_fd);
}

int base_process_service_get_output_pipe_fd(base_process_service_t *bps)
{
    if (bps->dc23_log_input_fd != -1) {
        return bps->dc23_log_input_fd;
    }

    int dc23_pipefds[2];
    if (bp_sys_pipe2(dc23_pipefds, O_CLOEXEC) == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": Can't open output pipe: ", strerror(errno), nullptr);
        return -1;
    }
    bps->dc23_log_input_fd = dc23_pipefds[0];
    bps->dc23_log_output_fd = dc23_pipefds[1];
    return bps->dc23_log_input_fd;
}

int base_process_service_get_output_pipe_fd_vt(service_record_t *svc)
{
    return base_process_service_get_output_pipe_fd((base_process_service_t *)svc);
}

void base_process_service_get_log_buffer(base_process_service_t *bps, const char **out_data,
        unsigned *out_len)
{
    *out_data = (const char *)bps->dc23_log_buf.data;
    *out_len = bps->dc23_log_buf_size;
}

void base_process_service_clear_log_buffer(base_process_service_t *bps)
{
    dvec_free(&bps->dc23_log_buf);
    dvec_init(&bps->dc23_log_buf, 1);
    bps->dc23_log_buf_size = 0;
}

void base_process_service_set_env_file(base_process_service_t *bps, char *dc23_env_file_p)
{
    /* Takes ownership of the path, like every other string setting here (working-dir,
     * notification-var, logfile, run-in-cgroup). The loader hands over the string it parsed, so
     * this performs no allocation - which is what makes a reload unable to fail here. The
     * previous version copied, and a failed copy left the record with no env-file at all while
     * the reload that caused it still reported success. A NULL argument clears the setting: a
     * reload of a description that dropped `env-file` has to drop the old path too. */
    free(bps->dc23_env_file);
    bps->dc23_env_file = dc23_env_file_p;
}

#if SUPPORT_CGROUPS
void base_process_service_set_cgroup(base_process_service_t *bps, char *dc23_run_in_cgroup_p)
{
    free(bps->dc23_run_in_cgroup);
    bps->dc23_run_in_cgroup = dc23_run_in_cgroup_p;
}
#endif

#if SUPPORT_CAPABILITIES
void base_process_service_set_cap(base_process_service_t *bps, cap_iab_t iab,
        unsigned int sbits)
{
    if (bps->cap_iab) cap_free(bps->cap_iab);
    bps->cap_iab = iab;
    bps->dc23_secbits = sbits;
}
#endif

void base_process_service_set_nice(base_process_service_t *bps, int dc23_nice_v, bool dc23_is_set)
{
    bps->dc23_nice_is_set = dc23_is_set;
    bps->nice = dc23_nice_v;
}

#if SUPPORT_IOPRIO
#endif

#if SUPPORT_OOM_ADJ
void base_process_service_set_oom_adj(base_process_service_t *bps, short dc23_oom_adj_v, bool dc23_is_set)
{
    bps->dc23_oom_adj_is_set = dc23_is_set;
    bps->dc23_oom_adj = dc23_oom_adj_v;
}
#endif

void base_process_service_set_rlimits(base_process_service_t *bps, dinit_vector_t *dc23_rlimits_p)
{
    dvec_free(&bps->dc23_rlimits);
    bps->dc23_rlimits = *dc23_rlimits_p;
    dvec_init(dc23_rlimits_p, sizeof(service_rlimits_t));
}

void base_process_service_set_restart_interval(base_process_service_t *bps,
        const struct timespec *interval, int dc23_max_restarts)
{
    dinit_timeval_from_timespec(&bps->dc23_reboot_period, interval);
    bps->dc23_max_reboot_period_cnt = dc23_max_restarts;
}

void base_process_service_set_restart_delay(base_process_service_t *bps,
        const struct timespec *delay)
{
    dinit_timeval_from_timespec(&bps->dc23_reboot_delay, delay);
}

void base_process_service_set_stop_timeout(base_process_service_t *bps,
        const struct timespec *dc23_timeout)
{
    dinit_timeval_from_timespec(&bps->dc23_stop_deadline, dc23_timeout);
}

void base_process_service_set_start_timeout(base_process_service_t *bps,
        const struct timespec *dc23_timeout)
{
    dinit_timeval_from_timespec(&bps->dc23_start_deadline, dc23_timeout);
}

void base_process_service_set_working_dir(base_process_service_t *bps, char *dc23_working_dir_p)
{
    free(bps->dc23_working_dir);
    bps->dc23_working_dir = dc23_working_dir_p;
}

void base_process_service_set_notification_fd(base_process_service_t *bps, int fd)
{
    bps->dc23_force_alert_fd = fd;
}

void base_process_service_set_notification_var(base_process_service_t *bps, char *dc23_varname)
{
    free(bps->dc23_alert_var);
    bps->dc23_alert_var = dc23_varname;
}

const char *const *base_process_service_get_exec_arg_parts(const base_process_service_t *bps)
{
    return bps->dc23_exec_arg_parts;
}

run_proc_err_t base_process_service_get_exec_err_info(const base_process_service_t *bps)
{
    return bps->dc23_exec_err_info;
}

bool base_process_service_ensure_log_buffer_backing(base_process_service_t *bps, unsigned dc23_new_size)
{
    if (bps->dc23_log_buf.count < dc23_new_size) {
        if (bps->dc23_log_buf.capacity < dc23_new_size) {
            /* Doubling was done in `unsigned`, so a capacity above UINT_MAX/2 wrapped to a tiny
             * value; do it in size_t with the shared checked helper and fall back to the
             * requested size if it cannot be doubled. */
            size_t dc23_new_cap = dc23_new_size;
            size_t doubled;
            if (dinit_grow_capacity(bps->dc23_log_buf.capacity, 1, 1, &doubled)
                    && doubled > dc23_new_cap) {
                dc23_new_cap = doubled;
            }
            if (dc23_new_cap > bps->dc23_log_buf_max) dc23_new_cap = bps->dc23_log_buf_max;
            if (!dvec_reserve(&bps->dc23_log_buf, dc23_new_cap)) {
                dc23_log_parts(DLOG_WARN, service_record_get_name(&bps->base),
                        ": cannot increase log buffer; out-of-memory", nullptr);
                return false;
            }
        }
        if (!dvec_resize(&bps->dc23_log_buf, dc23_new_size)) {
            dc23_log_parts(DLOG_WARN, service_record_get_name(&bps->base),
                    ": cannot increase log buffer; out-of-memory", nullptr);
            return false;
        }
    }
    return true;
}

bool base_process_service_open_socket(base_process_service_t *bps)
{
    if (bps->base.dc23_sock_path == nullptr || bps->base.dc23_sock_path[0] == '\0'
            || bps->dc23_sock_fd != -1) {
        return true;
    }

    const char *dc23_saddrname = bps->base.dc23_sock_path;

    struct stat dc23_stat_buf;
    if (stat(dc23_saddrname, &dc23_stat_buf) == 0) {
        if ((dc23_stat_buf.st_mode & S_IFSOCK) == 0) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": activation socket file exists (and is not a socket)", nullptr);
            return false;
        }
    }
    else if (errno != ENOENT) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error checking activation socket: ", strerror(errno), nullptr);
        return false;
    }

    unlink(dc23_saddrname);

    size_t dc23_sockaddr_size = offsetof(struct sockaddr_un, sun_path) + strlen(dc23_saddrname) + 1;
    _cleanup_free_ struct sockaddr_un *name = (struct sockaddr_un *)malloc(dc23_sockaddr_size);
    if (name == nullptr) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": opening activation socket: out of memory", nullptr);
        return false;
    }

    name->sun_family = AF_UNIX;
    strcpy(name->sun_path, dc23_saddrname);

    _cleanup_bp_fd_ int dc23_sockfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (dc23_sockfd == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error creating activation socket: ", strerror(errno), nullptr);
        return false;
    }

    if (bind(dc23_sockfd, (struct sockaddr *)name, (socklen_t)dc23_sockaddr_size) == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error binding activation socket: ", strerror(errno), nullptr);
        return false;
    }

    if (chown(dc23_saddrname, bps->base.dc23_sock_uid, bps->base.dc23_sock_gid)) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error setting activation socket owner/group: ", strerror(errno), nullptr);
        return false;
    }

    if (chmod(dc23_saddrname, (mode_t)bps->base.dc23_sock_perms) == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": Error setting activation socket permissions: ", strerror(errno), nullptr);
        return false;
    }

    if (listen(dc23_sockfd, 128) == -1) {
        dc23_log_parts(DLOG_ERROR, ": error listening on activation socket: ", strerror(errno), nullptr);
        return false;
    }

    bps->dc23_sock_fd = dc23_sockfd;
    dc23_sockfd = -1;   /* ownership transferred to bps->socket_fd */
    return true;
}

/* Ask the kernel to kill every process in the service's own cgroup. Unlike kill(-pgid) this
 * also reaches descendants that called setsid() or changed their process group, which upstream
 * lists as an open item in its TODO.
 *
 * Only the per-service group created below the configured one is targeted. The configured path
 * names a group the service is merely attached to, and other workloads may share it; killing it
 * would terminate them too. When the per-service group could not be created at launch, the
 * child attached to the configured group instead, no <rel>/dinit-<name>/cgroup.kill exists, and
 * this returns without touching anything - which is the safe outcome, not a silent failure: the
 * process-group signal below still applies. */
static void cgroup_kill_all([[maybe_unused]] base_process_service_t *bps)
{
#if SUPPORT_CGROUPS
    if (bps->dc23_run_in_cgroup == nullptr || bps->dc23_run_in_cgroup[0] == '\0') return;

    char cg_rel[PATH_MAX];
    char cg_sub[PATH_MAX];
    char path[PATH_MAX];
    if (!cgroup_rel_path_resolve(bps->dc23_run_in_cgroup, cgroup_base(), cg_rel, sizeof cg_rel)) return;
    if (!cgroup_service_subpath(cg_rel, service_record_get_name(&bps->base), cg_sub, sizeof cg_sub))
        return;

    /* Same resolution as the child-side entry, including a relative path resolved against the
     * daemon's own cgroup and an absolute one taken from the cgroup root. */
    int n = snprintf(path, sizeof path, "/sys/fs/cgroup/%s/cgroup.kill", cg_sub);
    if (n < 0 || (size_t)n >= sizeof path) return;

    /* Kernels before 5.14 have no cgroup.kill; failing here is expected and
     * harmless, the process-group signal below still applies. */
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, "1", 1) < 0) { /* ignore */ }
    close(fd);
#endif
}

void base_process_service_kill_pg(base_process_service_t *bps, int signo)
{
    if (signo == SIGKILL) {
        cgroup_kill_all(bps);
    }

    /* pid == -1 means the child has already been reaped. Deriving a process
     * group from it would give pgid 1, and bp_kill(-pgid) would then signal
     * PID 1; with pid 0 it would signal the daemon's own group. Refuse to do
     * either. Callers that legitimately race with exit rely on this guard. */
    if (bps->pid <= 0) {
        return;
    }
    if (bps->base.dc23_onstart_flags.dc23_signal_task_only) {
        bp_kill(bps->pid, signo);
    }
    else {
        pid_t pgid = bp_getpgid(bps->pid);
        if (pgid == -1) {
            pgid = bps->pid;
        }
        /* A child that has not run its own setpgid() yet is still in the daemon's group, so
         * getpgid() names that group and signalling -pgid would reach the daemon and every
         * sibling. Signal the process alone instead; it gets its own group a moment later. */
        if (pgid == getpgrp()) {
            bp_kill(bps->pid, signo);
        }
        else {
            bp_kill(-pgid, signo);
        }
    }
}

void base_process_service_kill_with_fire(base_process_service_t *bps)
{
    if (bps->pid != -1) {
        {
            const char *msg_parts[] = { "Service ", service_record_get_name(&bps->base),
                    " with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        log_msg_part_int(bps->pid);
        dc23_log_msg_end(" exceeded allowed stop time; killing.");
        base_process_service_kill_pg(bps, SIGKILL);
    }
}

bool process_service_get_input_fd(base_process_service_t *bps, int *dc23_input_fd);

bool base_process_service_get_input_fd(base_process_service_t *bps, int *dc23_input_fd)
{
    /* A process-backed service which is the log consumer of another service reads its stdin
     * from that service's output pipe. BGPROCESS embeds process_service_t and has the same
     * `consumer_for` field and the same stdin wiring, which is why upstream applies the
     * relationship to both types. */
    if (service_record_can_consume(&bps->base)) {
        return process_service_get_input_fd(bps, dc23_input_fd);
    }
    *dc23_input_fd = -1;
    return true;
}

/* Parent-side resources acquired while starting a process service. The destructor
 * mirrors the original out_cs_h ladder; `armed` is set once the status pipe exists
 * (the point after which every failure path must undo partial setup) and cleared on
 * success, when the surviving descriptors and watchers belong to the service. */
typedef struct {
    base_process_service_t *bps;
    bool armed;
    bool dc23_child_phase_registered;
    bool dc23_ready_watcher_registered;
    int dc23_pipefd[2];
    int dc23_cmd_sock[2];
    int dc23_notify_pipe[2];
    dc23_cmd_link_t *dc23_cmd_link;
} start_ps_ctx_t;

static void start_ps_ctx_cleanup(void *p)
{
    start_ps_ctx_t *ctx = (start_ps_ctx_t *)p;
    if (!ctx->armed) return;
    base_process_service_t *bps = ctx->bps;

    if (ctx->dc23_child_phase_registered) {
        proc_fd_watch_deregister(&bps->dc23_child_phase_watcher);
    }
    if (ctx->dc23_ready_watcher_registered) {
        proc_fd_watch_deregister(&((process_service_t *)bps)->dc23_readiness_watcher);
    }
    if (ctx->dc23_notify_pipe[0] != -1) bp_close(ctx->dc23_notify_pipe[0]);
    if (ctx->dc23_notify_pipe[1] != -1) bp_close(ctx->dc23_notify_pipe[1]);

    if (bps->base.dc23_onstart_flags.dc23_pass_cs_fd) {
        control_conn_free(ctx->dc23_cmd_link);
        if (ctx->dc23_cmd_sock[0] != -1) bp_close(ctx->dc23_cmd_sock[0]);
        if (ctx->dc23_cmd_sock[1] != -1) bp_close(ctx->dc23_cmd_sock[1]);
    }

    if (bps->dc23_log_input_fd != -1) {
        proc_fd_watch_deregister(&bps->dc23_log_output_watcher);
        bp_close(bps->dc23_log_input_fd);
        bp_close(bps->dc23_log_output_fd);
        bps->dc23_log_input_fd = -1;
        bps->dc23_log_output_fd = -1;
    }

    if (ctx->dc23_pipefd[0] != -1) bp_close(ctx->dc23_pipefd[0]);
    if (ctx->dc23_pipefd[1] != -1) bp_close(ctx->dc23_pipefd[1]);
}
#define _cleanup_start_ps_ctx_ c23_cleanup(start_ps_ctx_cleanup) __attribute__((unused))

bool base_process_service_start_ps_process(base_process_service_t *bps, const char *const *args,
        bool dc23_on_term)
{
    /* A null argument vector is not "run it with no arguments": it means the argv could not
     * be built (separate_args ran out of memory), and exec'ing with a null argv would run
     * the program with argc == 0 -- looking like success, with the configured arguments
     * silently gone. Refuse the start instead; the caller turns this into a failed start. */
    if (args == nullptr) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't build argument vector (out of memory)", nullptr);
        return false;
    }
    if (bps->setup_incomplete) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": service description could not be fully applied (out of memory)", nullptr);
        return false;
    }

    event_loop_get_time_monotonic(&bps->dc23_last_start_time);

    _cleanup_start_ps_ctx_ start_ps_ctx_t ctx = {
        .bps = bps,
        .armed = false,
        .dc23_child_phase_registered = false,
        .dc23_ready_watcher_registered = false,
        .dc23_pipefd = {-1, -1},
        .dc23_cmd_sock = {-1, -1},
        .dc23_notify_pipe = {-1, -1},
        .dc23_cmd_link = nullptr,
    };

    if (bp_sys_pipe2(ctx.dc23_pipefd, O_CLOEXEC) != 0) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't create status check pipe: ", strerror(errno), nullptr);
        return false;
    }
    ctx.armed = true;

    int dc23_input_fd;
    if (!base_process_service_get_input_fd(bps, &dc23_input_fd)) {
        return false;
    }

    const char *dc23_logfile = bps->dc23_logfile;
    if (bps->dc23_log_type == LT_LOGFILE || bps->dc23_log_type == LT_NONE) {
        if (dc23_logfile == nullptr || dc23_logfile[0] == '\0') {
            dc23_logfile = "/dev/null";
        }
    }
    else {
        if (bps->dc23_log_output_fd == -1) {
            int logfd[2];
            if (bp_sys_pipe2(logfd, O_CLOEXEC) != 0) {
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't create output pipe: ", strerror(errno), nullptr);
                return false;
            }
            bps->dc23_log_input_fd = logfd[0];
            bps->dc23_log_output_fd = logfd[1];
            if (bps->dc23_log_type == LT_BUFFER
                    && !proc_fd_watch_add(&bps->dc23_log_output_watcher, logfd[0], 0 /* IN_EVENTS */)) {
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't watch output pipe: ", strerror(errno), nullptr);
                return false;
            }
        }
    }

    bool dc23_have_notify = (bps->dc23_alert_var != nullptr && bps->dc23_alert_var[0] != '\0')
            || bps->dc23_force_alert_fd != -1;

    if (bps->base.dc23_onstart_flags.dc23_pass_cs_fd) {
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, ctx.dc23_cmd_sock) != 0) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't create control socket: ", strerror(errno), nullptr);
            return false;
        }

        if (!bp_set_cloexec(ctx.dc23_cmd_sock[0])) {
            /* Do not start the service with a descriptor that would survive exec: the child
             * inheriting the daemon's end of the control socket is worse than not starting. */
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't set close-on-exec on the control socket: ", strerror(errno), nullptr);
            return false;
        }

        ctx.dc23_cmd_link = control_conn_create(dinit_event_loop, bps->base.dc23_services, ctx.dc23_cmd_sock[0]);
        if (ctx.dc23_cmd_link == nullptr) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't launch process; out of memory", nullptr);
            return false;
        }
    }

    if (dc23_have_notify) {
        if (bp_sys_pipe2(ctx.dc23_notify_pipe, 0) != 0) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't create notification pipe: ", strerror(errno), nullptr);
            return false;
        }

        if (!bp_set_cloexec(ctx.dc23_notify_pipe[0])) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't set close-on-exec on the notification pipe: ", strerror(errno), nullptr);
            return false;
        }

        if (bps->base.dc23_entry_type == ST_PROCESS) {
            process_service_t *ps = (process_service_t *)bps;
            if (!proc_fd_watch_add(&ps->dc23_readiness_watcher, ctx.dc23_notify_pipe[0], 0 /* IN_EVENTS */)) {
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't watch notification pipe: ", strerror(errno), nullptr);
                return false;
            }
            ctx.dc23_ready_watcher_registered = true;
        }
    }

    if (bps->dc23_log_type == LT_BUFFER) {
        bool enable_log_watch = true;
        if (bps->dc23_log_buf_size > 0) {
            const char *dc23_restarting_msg = "\n(dinit: note: service restarted)\n";
            size_t dc23_restarting_msg_len = strlen(dc23_restarting_msg);
            bool dc23_trailing_nl = ((char *)bps->dc23_log_buf.data)[bps->dc23_log_buf_size - 1] == '\n';
            if (dc23_trailing_nl) {
                dc23_restarting_msg++;
                dc23_restarting_msg_len--;
            }
            if (bps->dc23_log_buf_size + dc23_restarting_msg_len >= bps->dc23_log_buf_max
                    || !base_process_service_ensure_log_buffer_backing(bps,
                            bps->dc23_log_buf_size + (unsigned)dc23_restarting_msg_len)) {
                enable_log_watch = false;
            }
            else {
                memcpy((char *)bps->dc23_log_buf.data + bps->dc23_log_buf_size, dc23_restarting_msg,
                        dc23_restarting_msg_len);
                bps->dc23_log_buf_size += (unsigned)dc23_restarting_msg_len;
            }
        }
        if (enable_log_watch) {
            proc_fd_watch_set_enabled(&bps->dc23_log_output_watcher, true);
        }
    }

    if (!proc_fd_watch_add(&bps->dc23_child_phase_watcher, ctx.dc23_pipefd[0], 0 /* IN_EVENTS */)) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't watch status pipe: ", strerror(errno), nullptr);
        return false;
    }
    ctx.dc23_child_phase_registered = true;

    pid_t dc23_forkpid = bp_fork();
    if (dc23_forkpid == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": could not fork: ", strerror(errno), nullptr);
        return false;
    }

    if (dc23_forkpid == 0) {
        const char *dc23_working_dir_c = bps->base.dc23_unit_dsc_dir;
        if (bps->dc23_working_dir != nullptr && bps->dc23_working_dir[0] != '\0') {
            dc23_working_dir_c = bps->dc23_working_dir;
        }

        run_proc_params_t dc23_run_params;
        memset(&dc23_run_params, 0, sizeof(dc23_run_params));
        dc23_run_params.args = args;
        dc23_run_params.dc23_working_dir = dc23_working_dir_c;
        dc23_run_params.dc23_logfile = dc23_logfile;
        dc23_run_params.dc23_wpipefd = ctx.dc23_pipefd[1];
        dc23_run_params.uid = bps->dc23_run_as_uid;
        dc23_run_params.gid = bps->dc23_run_as_gid;
        dc23_run_params.dc23_rlimits = (const service_rlimits_t *)bps->dc23_rlimits.data;
        dc23_run_params.rlimits_count = bps->dc23_rlimits.count;
        dc23_run_params.dc23_on_term = dc23_on_term;
        dc23_run_params.dc23_in_foreground = !bps->base.dc23_onstart_flags.dc23_shares_term;
        dc23_run_params.dc23_unmask_sigint = bps->base.dc23_onstart_flags.dc23_unmask_intr;
        dc23_run_params.csfd = ctx.dc23_cmd_sock[1];
        dc23_run_params.dc23_sock_fd = bps->dc23_sock_fd;
        dc23_run_params.dc23_notify_fd = ctx.dc23_notify_pipe[1];
        dc23_run_params.dc23_force_notify_fd = bps->dc23_force_alert_fd;
        dc23_run_params.dc23_notify_var = bps->dc23_alert_var;
        dc23_run_params.dc23_env_file = bps->dc23_env_file;
        dc23_run_params.dc23_output_fd = bps->dc23_log_output_fd;
        dc23_run_params.dc23_input_fd = dc23_input_fd;
        dc23_run_params.dc23_nice_is_set = bps->dc23_nice_is_set;
        dc23_run_params.nice = bps->nice;
#if SUPPORT_CGROUPS
        dc23_run_params.dc23_run_in_cgroup = bps->dc23_run_in_cgroup;
#endif
#if SUPPORT_CAPABILITIES
        dc23_run_params.cap_iab = bps->cap_iab;
        dc23_run_params.dc23_secbits = bps->dc23_secbits;
        dc23_run_params.dc23_no_new_privs = bps->base.dc23_onstart_flags.dc23_no_new_privs;
#endif
#if SUPPORT_IOPRIO
        dc23_run_params.dc23_ioprio = bps->dc23_ioprio;
#endif
#if SUPPORT_OOM_ADJ
        dc23_run_params.dc23_oom_adj_is_set = bps->dc23_oom_adj_is_set;
        dc23_run_params.dc23_oom_adj = bps->dc23_oom_adj;
#endif
        base_process_service_run_child_proc(bps, &dc23_run_params);
        _exit(0);
    }
    else {
        bps->pid = dc23_forkpid;
        /* Set the group here as well as in the child (see run_child_proc): between fork and the
         * child's own setpgid(), getpgid() reports the daemon's group, and a kill_pg() issued in
         * that window would signal the daemon and its siblings instead of the service. */
        (void) setpgid(dc23_forkpid, dc23_forkpid);

        /* Supervise the child: SIGCHLD delivery is turned into a status callback. */
        if (!proc_child_watch_add(&bps->dc23_child_watcher, bps->pid)) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't watch child process: ", strerror(errno), nullptr);
            /* The child is already running and we would never learn it exited: terminate it
             * here rather than leave an unreaped process behind an untracked service. */
            kill(bps->pid, SIGKILL);
            while (waitpid(bps->pid, nullptr, 0) < 0 && errno == EINTR) {
            }
            bps->pid = -1;
            return false;
        }
        bps->dc23_reserved_child_watch = true;
        bps->dc23_tracking_child = true;

#if USE_UTMPX
        /* Record the new child in the utmp database -- in the parent, and only once the child
         * is being watched.
         *
         * Two deliberate differences from the reference implementation, which calls
         * process_service::after_fork() in the child between fork() and exec():
         *
         *  - The utmp functions are not async-signal-safe. In the child they run after fork()
         *    with whatever locks the parent held at that moment still held; that is survivable
         *    only because dinit is single-threaded today. Writing from the parent removes the
         *    constraint instead of depending on it.
         *  - Ordering: the record is written after the watcher is registered, so a child we
         *    are about to kill (registration failed) never gets an entry. Upstream cannot hit
         *    that case, since its fork and registration are one operation.
         *
         * The pid is the same either way, and the entry exists before we return to the event
         * loop -- long before the child's exit can be observed. */
        if (bps->base.dc23_entry_type == ST_PROCESS) {
            process_service_t *ps = (process_service_t *)bps;
            if ((ps->dc23_inittab_id != nullptr && ps->dc23_inittab_id[0] != '\0')
                    || (ps->dc23_inittab_line != nullptr && ps->dc23_inittab_line[0] != '\0')) {
                dc23_create_utmp_entry(ps->dc23_inittab_id != nullptr ? ps->dc23_inittab_id : "",
                        ps->dc23_inittab_line != nullptr ? ps->dc23_inittab_line : "", bps->pid);
            }
        }
#endif
        if (bps->base.dc23_entry_type == ST_BGPROCESS) {
            ((bgproc_service_t *)bps)->monitoring_daemon = false;
        }

        bp_close(ctx.dc23_pipefd[1]);
        if (ctx.dc23_cmd_sock[1] != -1) bp_close(ctx.dc23_cmd_sock[1]);
        if (ctx.dc23_notify_pipe[1] != -1) bp_close(ctx.dc23_notify_pipe[1]);
        bps->dc23_alert_fd = ctx.dc23_notify_pipe[0];
        bps->base.dc23_waiting_for_execstat = true;
        /* Transfer the surviving descriptors, watchers and control connection to the
         * service: disarm the cleanup context so it does not undo them. */
        ctx.armed = false;
        return true;
    }
}

bool base_process_service_launch_process(base_process_service_t *bps)
{
    if (!base_process_service_start_ps_process(bps, bps->dc23_exec_arg_parts,
            bps->base.dc23_have_term || bps->base.dc23_onstart_flags.dc23_shares_term)) {
        return false;
    }

    if (!dinit_timeval_is_zero(&bps->dc23_start_deadline)) {
        if (!proc_timer_arm_rel(&bps->dc23_task_timer, &bps->dc23_start_deadline)) {
            /* The child is running but its start timeout does not exist, so a service that
             * never signals readiness would stay in STARTING forever. The caller only records
             * the failure -- it does not stop the process -- so kill it here, or the service
             * would be reported stopped while its process keeps running unmanaged. */
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": cannot arm the start timeout; out-of-memory", nullptr);
            base_process_service_kill_pg(bps, SIGKILL);
            return false;
        }
        bps->dc23_waiting_stopstart_timer = true;
    }

    return true;
}

bool base_process_service_restart_ps_process(base_process_service_t *bps)
{
    bps->dc23_reboot_period_cnt++;

    dinit_timeval_t dc23_current_time;
    event_loop_get_time_monotonic(&dc23_current_time);

    dinit_timeval_t tdiff;
    dinit_timeval_sub(&dc23_current_time, &bps->dc23_last_start_time, &tdiff);

    if (dinit_timeval_leq(&bps->dc23_reboot_delay, &tdiff)) {
        return base_process_service_launch_process(bps);
    }
    else {
        dinit_timeval_t dc23_timeout;
        dinit_timeval_sub(&bps->dc23_reboot_delay, &tdiff, &dc23_timeout);
        if (!proc_timer_arm_rel(&bps->dc23_task_timer, &dc23_timeout)) {
            /* Without the timer the restart never happens and the service would sit in
             * STARTING. Refuse the restart: the caller treats it as a start failure. */
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": cannot arm the restart delay; out-of-memory", nullptr);
            return false;
        }
        bps->dc23_waiting_reboot_timer = true;
    }
    return true;
}

/* Report a failed start without publishing STOPPED while the child may still be alive.
 *
 * service_record_failed_to_start(..., true) ends by calling service_record_stopped(), which
 * asserts the process is gone. That is wrong whenever the failure came after the fork: the
 * SIGKILL is only queued, the child watcher stays armed and bps->pid is still set, so the record
 * would read STOPPED with a live child behind it and a rapid restart would reuse the same watcher
 * and pid fields while the old exit is still pending. Passing immediate_stop == false keeps the
 * transition asynchronous - bring_down() escalates, the child watcher completes the stop - which
 * is what the start-timeout path already does. */
static void base_process_service_fail_start(base_process_service_t *bps)
{
    if (bps->base.dc23_stop_reason == SRD_NORMAL) {
        bps->base.dc23_stop_reason = SRD_FAILED;
    }

    if (bps->pid != -1) {
        service_record_failed_to_start(&bps->base, false, false);
        bps->base.vtable->dc23_bring_down(&bps->base);
    }
    else {
        service_record_failed_to_start(&bps->base, false, true);
    }
}

bool base_process_service_bring_up(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;

    bool dc23_start_ok;
    if (!base_process_service_open_socket(bps)) {
        dc23_start_ok = false;
    }
    else if (bps->base.start_kind == SVC_START_AUTO_RESTART) {
        dc23_start_ok = base_process_service_restart_ps_process(bps);
        if (!dc23_start_ok) {
            base_process_service_fail_start(bps);
        }
    }
    else {
        bps->dc23_reboot_period_cnt = 0;
        dc23_start_ok = base_process_service_launch_process(bps);
        bps->dc23_reboot_period_time = bps->dc23_last_start_time;
    }

    /* bring_up() is the last step of the start sequence and its caller ignores the result, so a
     * failure has to be reported here or the service would stay in STARTING forever (and a
     * dinitctl start would wait for an event that never comes). The auto-restart branch above
     * already reported its own failure, which moved the state out of STARTING. */
    if (!dc23_start_ok && bps->base.dc23_unit_state == SS_STARTING) {
        base_process_service_fail_start(bps);
    }

    return dc23_start_ok;
}

void base_process_service_bring_down(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;

    if (bps->pid != -1) {
        if (bps->base.dc23_term_signal != 0) {
            base_process_service_kill_pg(bps, bps->base.dc23_term_signal);
        }
        else {
            base_process_service_kill_pg(bps, SIGKILL);
        }
    }
    else {
        service_record_stopped(svc);
    }
}

bool base_process_service_can_interrupt_start(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;
    return bps->dc23_waiting_reboot_timer || bps->base.dc23_onstart_flags.dc23_start_interruptible;
}

bool base_process_service_issue_start_interrupt(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;

    if (bps->dc23_waiting_reboot_timer) {
        proc_timer_stop(&bps->dc23_task_timer);
        bps->dc23_waiting_reboot_timer = false;
        return true;
    }
    else {
        {
            const char *msg_parts[] = { "Interrupting start of service ",
                    service_record_get_name(svc), " with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        log_msg_part_int(bps->pid);
        dc23_log_msg_end(" (with SIGINT).");
        base_process_service_kill_pg(bps, SIGINT);

        if (!dinit_timeval_is_zero(&bps->dc23_stop_deadline)) {
            if (!proc_timer_arm_rel(&bps->dc23_task_timer, &bps->dc23_stop_deadline)) {
                /* No timer means the stop would never escalate. Do what the timeout would
                 * have done, now: the child's exit still arrives through the child watcher,
                 * so the state machine keeps moving. */
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": cannot arm the stop timeout; out-of-memory", nullptr);
                base_process_service_kill_pg(bps, SIGKILL);
            }
            else {
                bps->dc23_waiting_stopstart_timer = true;
            }
        }
        else if (bps->dc23_waiting_stopstart_timer) {
            proc_timer_stop(&bps->dc23_task_timer);
            bps->dc23_waiting_stopstart_timer = false;
        }

        service_set_state(svc, SS_STOPPING);
        return false;
    }
}

void base_process_service_becoming_inactive(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;
    if (bps->dc23_sock_fd != -1) {
        bp_close(bps->dc23_sock_fd);
        bps->dc23_sock_fd = -1;
    }
}

pid_t base_process_service_get_pid(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;
    return bps->pid;
}

void base_process_service_destroy_vt(service_record_t *svc)
{
    base_process_service_destroy((base_process_service_t *)svc);
    free(svc);
}

void base_process_service_hard_failure(base_process_service_t *bps)
{
    bps->base.dc23_stop_reason = SRD_FAILED;
    service_record_unrecoverable_stop(&bps->base);
    if (bps->base.dc23_waiting_for_prereqs && !bps->base.dc23_pinned_running) {
        bps->base.dc23_waiting_for_prereqs = false;
        service_set_add_transition_queue(bps->base.dc23_services, &bps->base);
    }
}

void base_process_service_timer_expired(base_process_service_t *bps)
{
    bps->dc23_waiting_stopstart_timer = false;
    bps->dc23_waiting_reboot_timer = false;

    if (service_record_get_state(&bps->base) == SS_STOPPING) {
        /* A process service kills its stop command as well as the main process. */
        if (bps->base.dc23_entry_type == ST_PROCESS || bps->base.dc23_entry_type == ST_BGPROCESS) {
            process_service_kill_with_fire(bps);
        }
        else {
            base_process_service_kill_with_fire(bps);
        }
    }
    else if (bps->pid != -1) {
        {
            const char *msg_parts[] = { "Process for service ", service_record_get_name(&bps->base),
                    " with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        log_msg_part_int(bps->pid);
        dc23_log_msg_end(" exceeded allowed start time; cancelling.");

        /* process_service overrides start_timed_out(): a start timeout during smooth recovery is
         * an unrecoverable failure rather than an ordinary start failure. */
        if (bps->base.dc23_entry_type == ST_PROCESS) {
            process_service_t *ps = (process_service_t *)bps;
            if (ps->dc23_doing_smooth_recovery) {
                ps->dc23_doing_smooth_recovery = false;
                base_process_service_hard_failure(bps);
                service_set_process_queues(bps->base.dc23_services);
                return;
            }
        }

        base_process_service_start_timed_out(bps);
    }
    else {
        if (!base_process_service_launch_process(bps)) {
            if (service_record_get_state(&bps->base) == SS_STARTING) {
                base_process_service_fail_start(bps);
            }
            else {
                base_process_service_hard_failure(bps);
            }
        }
    }
    service_set_process_queues(bps->base.dc23_services);
}

void base_process_service_start_timed_out(base_process_service_t *bps)
{
    base_process_service_issue_start_interrupt(&bps->base);
    bps->base.dc23_stop_reason = SRD_TIMEDOUT;
    service_record_failed_to_start(&bps->base, false, false);
}

/* ========================================================================
 * run_child_proc - runs in the forked child
 * ======================================================================== */

static int dc23_move_reserved_fd(int *fd, int dc23_min_fd)
{
    int dc23_new_fd = fcntl(*fd, F_DUPFD_CLOEXEC, dc23_min_fd);
    if (dc23_new_fd != -1) {
        close(*fd);
        *fd = dc23_new_fd;
    }
    return dc23_new_fd;
}

/* Report a setup/exec failure in the forked child over the status pipe and leave
 * immediately. _exit() never runs cleanup handlers, so this is a plain function
 * rather than a cleanup scope: it must not touch any parent-side state. */
static _Noreturn void child_failure_exit(int dc23_wpipefd, const run_proc_err_t *err)
{
    run_proc_err_t msg = *err;
    msg.dc23_st_errno = errno;   /* first statement: preserve the caller's errno */
    if (write(dc23_wpipefd, &msg, sizeof(msg)) < 0) {
        /* best effort: the parent will see EOF instead of the error code */
    }
    _exit(0);
}

void base_process_service_run_child_proc(base_process_service_t *bps,
        const run_proc_params_t *dc23_params)
{
    const char *const *args = dc23_params->args;
    const char *dc23_working_dir = dc23_params->dc23_working_dir;
    const char *dc23_logfile = dc23_params->dc23_logfile;
    bool dc23_on_term = dc23_params->dc23_on_term;
    bool dc23_nice_is_set = dc23_params->dc23_nice_is_set;
    int nice = dc23_params->nice;
    int dc23_wpipefd = dc23_params->dc23_wpipefd;
    int csfd = dc23_params->csfd;
    int dc23_notify_fd = dc23_params->dc23_notify_fd;
    int dc23_force_notify_fd = dc23_params->dc23_force_notify_fd;
    const char *dc23_notify_var = dc23_params->dc23_notify_var;
    uid_t uid = dc23_params->uid;
    gid_t gid = dc23_params->gid;
    const service_rlimits_t *dc23_rlimits = dc23_params->dc23_rlimits;
    size_t rlimits_count = dc23_params->rlimits_count;
    int dc23_output_fd = dc23_params->dc23_output_fd;
#if SUPPORT_CAPABILITIES
    cap_iab_t cap_iab = dc23_params->cap_iab;
    unsigned int dc23_secbits = (unsigned int)dc23_params->dc23_secbits;
    bool dc23_no_new_privs = dc23_params->dc23_no_new_privs;
#endif
#if SUPPORT_IOPRIO
    int dc23_ioprio = dc23_params->dc23_ioprio;
#endif
#if SUPPORT_OOM_ADJ
    bool dc23_oom_adj_is_set = dc23_params->dc23_oom_adj_is_set;
    short dc23_oom_adj = dc23_params->dc23_oom_adj;
#endif

    bool dc23_do_set_ctty = dc23_on_term && (tcgetsid(0) == -1);

    sigset_t dc23_sigall_set;
    sigfillset(&dc23_sigall_set);
    sigprocmask(SIG_SETMASK, &dc23_sigall_set, nullptr);

    char nbuf[32];
    char dc23_csenvbuf[32];

    env_map_t dc23_task_env_map;
    env_map_init(&dc23_task_env_map);

    run_proc_err_t err;
    err.stage = ES_ARRANGE_FDS;

    int minfd = (bps->dc23_sock_fd == -1) ? 3 : 4;

    if (dc23_params->dc23_input_fd != -1) {
        if (bp_move_fd(dc23_params->dc23_input_fd, STDIN_FILENO) != 0) child_failure_exit(dc23_wpipefd, &err);
    }

    if (dc23_force_notify_fd != -1) {
        if (dc23_wpipefd == dc23_force_notify_fd) {
            if (dc23_move_reserved_fd(&dc23_wpipefd, minfd) == -1) child_failure_exit(dc23_wpipefd, &err);
        }
        if (csfd == dc23_force_notify_fd) {
            if (dc23_move_reserved_fd(&csfd, minfd) == -1) child_failure_exit(dc23_wpipefd, &err);
        }
        if (bps->dc23_sock_fd == dc23_force_notify_fd) {
            if (dc23_move_reserved_fd(&bps->dc23_sock_fd, 0) == -1) child_failure_exit(dc23_wpipefd, &err);
        }
        /* The logging pipe's write end is used after this block, when stdout/stderr are wired
         * up. dup2() below closes whatever sits on the target number, so a force_notify_fd that
         * lands on output_fd silently turns the service's log output into notification data.
         * Move it out of the way first; the local variable is what the later setup reads. */
        if (dc23_output_fd == dc23_force_notify_fd) {
            if (dc23_move_reserved_fd(&dc23_output_fd, minfd) == -1) child_failure_exit(dc23_wpipefd, &err);
        }

        /* -1 used to fall through to dup2(-1, force_notify_fd), which fails with EBADF and
         * ends up in the same place; say it here so "no notification pipe but a required fd
         * number" reads as the configuration error it is.
         *
         * errno is set explicitly because `child_failure_exit` reports it to the parent: a branch
         * that fails without a failing system call would otherwise publish whatever errno the
         * child inherited from the parent's own last call, and the parent would log a start
         * failure naming an unrelated error. Upstream reaches this state through dup2(), which
         * sets EBADF, so the reported code is EBADF. (This branch is currently unreachable:
         * force_notification_fd != -1 makes have_notify true, so a notification pipe is always
         * created above. It is kept because it documents the configuration error, and because
         * `notify_pipe` becoming conditional again would silently resurrect the stale errno.) */
        if (dc23_notify_fd == -1) {
            errno = EBADF;
            child_failure_exit(dc23_wpipefd, &err);
        }
        if (dc23_notify_fd != dc23_force_notify_fd) {
            if (dup2(dc23_notify_fd, dc23_force_notify_fd) == -1) child_failure_exit(dc23_wpipefd, &err);
            close(dc23_notify_fd);
            dc23_notify_fd = dc23_force_notify_fd;
        }
    }

    if (dc23_wpipefd < minfd) {
        /* Keep the original descriptor intact until the duplicate succeeds: if fcntl()
         * fails, child_failure_exit() still needs a valid wpipefd to report the error. */
        int new_wpipe = fcntl(dc23_wpipefd, F_DUPFD_CLOEXEC, minfd);
        if (new_wpipe == -1) child_failure_exit(dc23_wpipefd, &err);
        close(dc23_wpipefd);
        dc23_wpipefd = new_wpipe;
    }

    if (csfd != -1 && csfd < minfd) {
        csfd = fcntl(csfd, F_DUPFD, minfd);
        if (csfd == -1) child_failure_exit(dc23_wpipefd, &err);
    }

    if (dc23_notify_fd < minfd && dc23_notify_fd != dc23_force_notify_fd) {
        dc23_notify_fd = fcntl(dc23_notify_fd, F_DUPFD, minfd);
        if (dc23_notify_fd == -1) child_failure_exit(dc23_wpipefd, &err);
    }

    if (dc23_notify_var != nullptr && dc23_notify_var[0] != '\0') {
        err.stage = ES_SET_NOTIFYFD_VAR;
        int dc23_req_sz = (int)strlen(dc23_notify_var) + 1 + 12 + 1;
        _cleanup_free_ char *dc23_var_str = (char *)malloc((size_t)dc23_req_sz);
        if (dc23_var_str == nullptr) child_failure_exit(dc23_wpipefd, &err);
        char *bp = dc23_var_str;
        bp = buf_print_str(bp, dc23_notify_var);
        bp = buf_print_char(bp, '=');
        bp = buf_print_int(bp, dc23_notify_fd);
        (void)bp;
        /* The variable is how the child reports readiness; a service that starts without
         * it would never be considered ready (or would use a stale fd number). */
        bool var_ok = environment_set_var(&bps->base.dc23_unit_env, dc23_var_str, false);
        if (!var_ok) {
            /* Not a failing system call: environment_set_var() reports allocation failure by
             * returning false, and free() is not obliged to leave errno alone. */
            errno = ENOMEM;
            child_failure_exit(dc23_wpipefd, &err);
        }
    }

    if (bps->dc23_sock_fd != -1) {
        err.stage = ES_SETUP_ACTIVATION_SOCKET;
        if (bps->dc23_sock_fd == 3) {
            /* dup2(3, 3) is a no-op and would leave the socket close-on-exec. */
            if (bp_clear_cloexec(3) == -1) child_failure_exit(dc23_wpipefd, &err);
        }
        else {
            if (dup2(bps->dc23_sock_fd, 3) == -1) child_failure_exit(dc23_wpipefd, &err);
            close(bps->dc23_sock_fd);
        }
        char *np = buf_print_str(nbuf, "LISTEN_PID=");
        np = buf_print_int(np, getpid());
        (void)np;
        /* Without these the child either ignores fd 3 or trusts a socket it should not:
         * fail the exec rather than start it with half an activation environment. */
        if (!environment_set_var(&bps->base.dc23_unit_env, "LISTEN_FDS=1", false)
                || !environment_set_var(&bps->base.dc23_unit_env, nbuf, false)) {
            errno = ENOMEM;
            child_failure_exit(dc23_wpipefd, &err);
        }
    }

    if (csfd != -1) {
        err.stage = ES_SETUP_CONTROL_SOCKET;
        char *bp = buf_print_str(dc23_csenvbuf, "DINIT_CS_FD=");
        bp = buf_print_int(bp, csfd);
        (void)bp;
        if (!environment_set_var(&bps->base.dc23_unit_env, dc23_csenvbuf, false)) {
            errno = ENOMEM;
            child_failure_exit(dc23_wpipefd, &err);
        }
    }

    err.stage = ES_READ_ENV_FILE;
    dc23_task_env_map = environment_build_from_parent(&bps->base.dc23_unit_env, &dc23_main_env);
    /* A failed build is not an empty environment: exec'ing with it would drop the service's
     * whole configured environment (or, worse, keep a variable it excluded). */
    if (env_map_failed(&dc23_task_env_map)) {
        errno = ENOMEM;
        child_failure_exit(dc23_wpipefd, &err);
    }

    if (dc23_working_dir != nullptr && dc23_working_dir[0] != '\0') {
        err.stage = ES_CHDIR;
        if (chdir(dc23_working_dir) == -1) child_failure_exit(dc23_wpipefd, &err);
    }

    if (!dc23_on_term) {
        int begin = (dc23_params->dc23_input_fd == -1) ? 0 : 1;
        for (int i = begin; i < 3; i++) {
            if (i != dc23_force_notify_fd) close(i);
        }

        err.stage = ES_SETUP_STDINOUTERR;
        if (dc23_notify_fd != 0 && dc23_params->dc23_input_fd == -1
                && bp_move_fd(open("/dev/null", O_RDONLY), 0) != 0) {
            child_failure_exit(dc23_wpipefd, &err);
        }

        if (dc23_output_fd == -1) {
            dc23_output_fd = open(dc23_logfile, O_WRONLY | O_CREAT | O_APPEND, S_IRUSR | S_IWUSR);
            if (dc23_output_fd == -1) {
                if (bps->dc23_log_type == LT_LOGFILE) err.stage = ES_OPEN_LOGFILE;
                child_failure_exit(dc23_wpipefd, &err);
            }
            if (bps->dc23_log_type == LT_LOGFILE) {
                if (fchown(dc23_output_fd, bps->dc23_logfile_uid, bps->dc23_logfile_gid) == -1) child_failure_exit(dc23_wpipefd, &err);
                if (fchmod(dc23_output_fd, (mode_t)bps->dc23_logfile_perms) == -1) child_failure_exit(dc23_wpipefd, &err);
            }
        }
        if (dc23_notify_fd != 1) {
            if (bp_move_fd(dc23_output_fd, 1) != 0) child_failure_exit(dc23_wpipefd, &err);
            if (dc23_notify_fd != 2 && dup2(1, 2) != 2) child_failure_exit(dc23_wpipefd, &err);
        }
        else if (bp_move_fd(dc23_output_fd, 2) != 0) {
            child_failure_exit(dc23_wpipefd, &err);
        }

        setsid();
    }
    else {
        if (dc23_do_set_ctty) {
            setsid();
            ioctl(0, TIOCSCTTY, 0);
        }
        setpgid(0, 0);
        if (dc23_params->dc23_in_foreground) {
            tcsetpgrp(0, getpgrp());
        }
    }

    err.stage = ES_SET_RLIMITS;
    for (size_t i = 0; i < rlimits_count; i++) {
        const service_rlimits_t *limit = &dc23_rlimits[i];
        struct rlimit dc23_setlimits;
        if (!limit->dc23_hard_set || !limit->dc23_soft_set) {
            if (getrlimit(rlimit_arg(limit->dc23_resource_id), &dc23_setlimits) != 0) child_failure_exit(dc23_wpipefd, &err);
        }
        if (limit->dc23_hard_set) dc23_setlimits.rlim_max = limit->limits.rlim_max;
        if (limit->dc23_soft_set) dc23_setlimits.rlim_cur = limit->limits.rlim_cur;
        if (setrlimit(rlimit_arg(limit->dc23_resource_id), &dc23_setlimits) != 0) child_failure_exit(dc23_wpipefd, &err);
    }

    if (dc23_nice_is_set) {
        err.stage = ES_SET_PRIO;
        if (nice > 19) nice = 19;
        if (nice < -20) nice = -20;
        if (setpriority(PRIO_PROCESS, (id_t)getpid(), nice) != 0) child_failure_exit(dc23_wpipefd, &err);

        int ag_fd = open("/proc/self/autogroup", O_WRONLY);
        if (ag_fd != -1) {
            char dc23_nice_out_buf[16];
            char *dc23_end_ptr = buf_print_int(dc23_nice_out_buf, nice);
            *dc23_end_ptr++ = '\n';
            if (write(ag_fd, dc23_nice_out_buf, (size_t)(dc23_end_ptr - dc23_nice_out_buf)) < 0) {
                /* Nothing sensible to do here; the child is about to exec/fail. */
            }
            close(ag_fd);
        }
        else if (errno != ENOENT) child_failure_exit(dc23_wpipefd, &err);
    }

#if SUPPORT_IOPRIO
    if (dc23_ioprio >= 0) {
        err.stage = ES_SET_PRIO;
        if (syscall(__NR_ioprio_set, 1, (int)getpid(), dc23_ioprio) != 0) child_failure_exit(dc23_wpipefd, &err);
    }
#endif

#if SUPPORT_OOM_ADJ
    if (dc23_oom_adj_is_set) {
        err.stage = ES_SET_PRIO;
        int fd = open("/proc/self/oom_score_adj", O_WRONLY);
        if (fd < 0) child_failure_exit(dc23_wpipefd, &err);
        char dc23_val_str[16];
        char *dc23_end_ptr = buf_print_int(dc23_val_str, dc23_oom_adj);
        *dc23_end_ptr++ = '\n';
        int dc23_num_chars = (int)(dc23_end_ptr - dc23_val_str);
        if (write(fd, dc23_val_str, (size_t)dc23_num_chars) < 0) {
            close(fd);
            child_failure_exit(dc23_wpipefd, &err);
        }
        close(fd);
    }
#endif

#if SUPPORT_CGROUPS
    if (dc23_params->dc23_run_in_cgroup != nullptr && dc23_params->dc23_run_in_cgroup[0] != '\0') {
        err.stage = ES_ENTER_CGROUP;

        /* Resolve through the shared helper rather than openat()-ing the configured string:
         * cgroup_kill_all() resolves the same value and the two must land on the same cgroup.
         * This also refuses a ".." component here instead of only at cleanup time. */
        char cg_rel[PATH_MAX];
        char cg_sub[PATH_MAX];
        if (!cgroup_rel_path_resolve(dc23_params->dc23_run_in_cgroup, cgroup_base(), cg_rel, sizeof cg_rel)
                || !cgroup_service_subpath(cg_rel, service_record_get_name(&bps->base), cg_sub,
                        sizeof cg_sub)) {
            errno = EINVAL;
            child_failure_exit(dc23_wpipefd, &err);
        }

        int dc23_sys_fs_cgroup_fd = open("/sys/fs/cgroup", O_RDONLY | O_DIRECTORY | O_PATH);
        if (dc23_sys_fs_cgroup_fd == -1) child_failure_exit(dc23_wpipefd, &err);

        /* Give the service a cgroup of its own below the configured one. The configured group is
         * just where the service is attached, so writing to its cgroup.kill would also terminate
         * every other workload placed there; a group of our own can be killed without that. If
         * the parent does not allow creating one (permissions, read-only hierarchy), fall back
         * to the configured group and leave cgroup_kill_all() with no group of ours to kill. */
        const char *target = cg_rel;
        if (mkdirat(dc23_sys_fs_cgroup_fd, cg_sub, 0755) == 0 || errno == EEXIST) {
            target = cg_sub;
        }

        int dc23_cgroup_dir_fd = openat(dc23_sys_fs_cgroup_fd, target,
                O_RDONLY | O_DIRECTORY | O_PATH);
        if (dc23_cgroup_dir_fd == -1) child_failure_exit(dc23_wpipefd, &err);
        close(dc23_sys_fs_cgroup_fd);

        int dc23_cgroup_procs_fd = openat(dc23_cgroup_dir_fd, "cgroup.procs", O_WRONLY);
        if (dc23_cgroup_procs_fd == -1) child_failure_exit(dc23_wpipefd, &err);
        close(dc23_cgroup_dir_fd);

        char dc23_pidbuf[32];
        char *dc23_end_ptr = buf_print_int(dc23_pidbuf, getpid());
        *dc23_end_ptr++ = '\n';
        int dc23_num_chars = (int)(dc23_end_ptr - dc23_pidbuf);
        if (write(dc23_cgroup_procs_fd, dc23_pidbuf, (size_t)dc23_num_chars) == -1) child_failure_exit(dc23_wpipefd, &err);
        close(dc23_cgroup_procs_fd);
    }
#endif

    if (uid != (uid_t)-1) {
        err.stage = ES_SET_UIDGID;

#if USE_INITGROUPS
        if (gid != (gid_t)-1) {
            if (setgroups(0, nullptr)) child_failure_exit(dc23_wpipefd, &err);
            if (setregid(gid, gid) != 0) child_failure_exit(dc23_wpipefd, &err);
        }
        else {
            errno = 0;
            struct passwd *pw = getpwuid(uid);
            if (pw) {
                if (setregid(pw->pw_gid, pw->pw_gid) != 0) child_failure_exit(dc23_wpipefd, &err);
                if (initgroups(pw->pw_name, pw->pw_gid) != 0) child_failure_exit(dc23_wpipefd, &err);
            }
            else {
                if (errno == 0) errno = ENOENT;
                child_failure_exit(dc23_wpipefd, &err);
            }
        }
#else
        if (gid != (gid_t)-1) {
            if (setregid(gid, gid) != 0) child_failure_exit(dc23_wpipefd, &err);
        }
#endif

#if SUPPORT_CAPABILITIES
        if (cap_setuid(uid) != 0) child_failure_exit(dc23_wpipefd, &err);
#else
        if (setreuid(uid, uid) != 0) child_failure_exit(dc23_wpipefd, &err);
#endif
    }

#if SUPPORT_CAPABILITIES
    if (cap_iab) {
        err.stage = ES_SET_CAPS;
        if (cap_iab_set_proc(cap_iab) != 0) child_failure_exit(dc23_wpipefd, &err);
    }
    if (dc23_secbits) {
        err.stage = ES_SET_CAPS;
        if (cap_set_secbits(dc23_secbits) < 0) child_failure_exit(dc23_wpipefd, &err);
    }
    if (dc23_no_new_privs) {
        err.stage = ES_SET_CAPS;
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) child_failure_exit(dc23_wpipefd, &err);
    }
#endif

    {
        sigset_t dc23_sigwait_set = dc23_orig_signal_mask;
        sigdelset(&dc23_sigwait_set, SIGCHLD);
        sigdelset(&dc23_sigwait_set, SIGTERM);
        if (dc23_on_term && dc23_params->dc23_in_foreground) {
            if (dc23_params->dc23_unmask_sigint) {
                sigdelset(&dc23_sigwait_set, SIGINT);
            }
            else {
                sigaddset(&dc23_sigwait_set, SIGINT);
            }
            sigaddset(&dc23_sigwait_set, SIGQUIT);
            sigaddset(&dc23_sigwait_set, SIGTSTP);
            sigaddset(&dc23_sigwait_set, SIGTTIN);
            sigaddset(&dc23_sigwait_set, SIGTTOU);
        }
        sigprocmask(SIG_SETMASK, &dc23_sigwait_set, nullptr);
    }

    err.stage = ES_DO_EXEC;
    extern char **environ;
    /* Both POSIX prototypes take non-const pointer arrays although they never write through
     * them; the env list and argv here are const-qualified. Round-trip via uintptr_t. */
    environ = (char **)(uintptr_t)dc23_task_env_map.dc23_env_list;
    execvp(args[0], (char *const *)(uintptr_t)args);
    /* execvp only returns on failure (ES_DO_EXEC). */
    child_failure_exit(dc23_wpipefd, &err);
}

/* ========================================================================
 * process_service implementation
 * ======================================================================== */

bool process_service_init(process_service_t *ps, dc23_unit_set_t *sset, const char *name,
        dc23_unit_type_t dc23_s_type, ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count)
{
    if (!base_process_service_init(&ps->base, sset, name, dc23_s_type, dc23_command, dc23_verb_offsets,
            dc23_depends_p, depends_count)) {
        return false;
    }
    /* bgprocess and process behave the same way throughout; only record_type tells them
     * apart, so they share one table. */
    ps->base.base.vtable = &process_service_vtable;

    ps->dc23_reserved_stop_watch = false;
    ps->dc23_stop_issued = false;
    ps->dc23_stop_pid = -1;
    proc_status_init_empty(&ps->dc23_stop_phase);
    ps->dc23_readiness_watcher.id = DINIT_WATCHER_INVALID;
    ps->dc23_readiness_watcher.dc23_service = ps;
    ps->dc23_readiness_watcher.cb = readiness_fd_callback;
    ps->dc23_stop_watcher.id = DINIT_WATCHER_INVALID;
    ps->dc23_stop_watcher.dc23_service = ps;
    ps->dc23_stop_pipe_watcher.id = DINIT_WATCHER_INVALID;
    ps->dc23_stop_pipe_watcher.dc23_service = ps;
    ps->dc23_stop_pipe_watcher.cb = stop_pipe_fd_callback;
    ps->dc23_doing_smooth_recovery = false;
    ps->dc23_consumer_for = nullptr;
#if USE_UTMPX
    ps->dc23_inittab_id = nullptr;
    ps->dc23_inittab_line = nullptr;
#endif
    return true;
}

bool process_service_init_default(process_service_t *ps, dc23_unit_set_t *sset, const char *name,
        ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count)
{
    return process_service_init(ps, sset, name, ST_PROCESS, dc23_command, dc23_verb_offsets,
            dc23_depends_p, depends_count);
}

void process_service_destroy(process_service_t *ps)
{
    if (ps->dc23_reserved_stop_watch) {
        proc_child_watch_deregister(&ps->dc23_stop_watcher);
    }
    if (ps->dc23_consumer_for != nullptr) {
        service_record_set_log_consumer(ps->dc23_consumer_for, nullptr);
    }
#if USE_UTMPX
    free(ps->dc23_inittab_id);
    free(ps->dc23_inittab_line);
#endif
    base_process_service_destroy(&ps->base);
}

void process_service_destroy_vt(service_record_t *svc)
{
    process_service_destroy((process_service_t *)svc);
    free(svc);
}

void process_service_exec_succeeded(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;
    bps->dc23_tracking_child = true;

    dc23_unit_state_t state = service_record_get_state(&bps->base);
    if (state == SS_STARTING) {
        if (bps->dc23_force_alert_fd != -1
                || (bps->dc23_alert_var != nullptr && bps->dc23_alert_var[0] != '\0')) {
            proc_fd_watch_set_enabled(&ps->dc23_readiness_watcher, true);
        }
        else {
            if (bps->dc23_waiting_stopstart_timer) {
                proc_timer_stop(&bps->dc23_task_timer);
                bps->dc23_waiting_stopstart_timer = false;
            }
            service_record_started(&bps->base);
        }
    }
    else if (state == SS_STARTED) {
        if (bps->dc23_alert_fd == -1) {
            if (bps->dc23_waiting_stopstart_timer) {
                proc_timer_stop(&bps->dc23_task_timer);
                bps->dc23_waiting_stopstart_timer = false;
            }
            ps->dc23_doing_smooth_recovery = false;
        }
    }
    else if (state == SS_STOPPING) {
        if (service_record_stop_check_dependents(&bps->base)) {
            process_service_bring_down(&bps->base);
        }
    }
}

void process_service_handle_unexpected_termination(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    bps->base.dc23_stop_reason = SRD_TERMINATED;

    if (bps->base.dc23_fault_conditions == FC_PROCESS_TERMINATES) {
        bps->base.dc23_stop_reason = SRD_TERMINATED_FAILED;
    }
    else if (bps->base.dc23_fault_conditions == FC_PROCESS_ERR) {
        if (bps->dc23_exit_phase.dc23_was_signalled) {
            int sig = bps->dc23_exit_phase.signal_num;
            if (sig != SIGHUP && sig != SIGINT && sig != SIGUSR1 && sig != SIGUSR2 && sig != SIGTERM) {
                bps->base.dc23_stop_reason = SRD_TERMINATED_FAILED;
            }
        }
        else {
            if (bps->dc23_exit_phase.dc23_exit_phase != 0) {
                bps->base.dc23_stop_reason = SRD_TERMINATED_FAILED;
            }
        }
    }

    if (!process_service_check_restart(ps)) {
        bps->base.dc23_want_state = SS_STOPPED;
    }

    /* Honour chain-to before the stop propagates. Doing it afterwards lets a
     * dependency shared with the new target be torn down and re-executed
     * (upstream issue #603). */
    /* Chain only when this exit will not lead to a restart. Testing
     * auto_restart == ARM_NEVER alone is too narrow: with restart=on-failure a
     * clean exit also ends the service, and the late chain-to in
     * service_record_stopped() then runs after the dependency was released
     * (upstream #603 again). Mirror the decision do_stop() makes. */
    bool dc23_will_reboot = bps->base.dc23_want_state == SS_STARTED
            && !bps->base.dc23_pinned_halted
            && (bps->base.dc23_auto_reboot == ARM_ALWAYS
                || (bps->base.dc23_auto_reboot == ARM_ON_FAILURE
                    && (bps->base.dc23_stop_reason == SRD_FAILED
                        || bps->base.dc23_stop_reason == SRD_DEPFAILED
                        || bps->base.dc23_stop_reason == SRD_TERMINATED_FAILED)));

    if (!dc23_will_reboot && !bps->base.chain_to_issued
            && bps->base.dc23_start_on_completion != nullptr
            && bps->base.dc23_start_on_completion[0] != '\0'
            && (bps->base.dc23_onstart_flags.dc23_always_chain
                    || (bps->base.vtable->dc23_did_exit_clean(&bps->base)))
            && !service_set_is_shutting_down(bps->base.dc23_services)) {
        bps->base.chain_to_issued = true;
        service_record_t *dc23_chain_to = service_set_load_service(bps->base.dc23_services,
                bps->base.dc23_start_on_completion);
        if (dc23_chain_to != nullptr) {
            service_record_start(dc23_chain_to);
        }
        else {
            dc23_log_parts(DLOG_ERROR, "Couldn't chain to service ",
                    bps->base.dc23_start_on_completion, ": couldn't load", nullptr);
        }
    }

    bps->base.dc23_force_stop = true;
    service_record_do_stop(&bps->base, false);
    service_set_process_queues(bps->base.dc23_services);

    if (service_record_get_state(&bps->base) == SS_STOPPING) {
        if (service_record_get_target_state(&bps->base) == SS_STARTED && !bps->base.dc23_pinned_halted) {
            service_record_stopped(&bps->base);
            service_set_process_queues(bps->base.dc23_services);
        }
    }
}

void process_service_do_smooth_recovery(process_service_t *ps)
{
    ps->dc23_doing_smooth_recovery = true;
    if (!base_process_service_restart_ps_process(&ps->base)) {
        ps->dc23_doing_smooth_recovery = false;
        base_process_service_hard_failure(&ps->base);
    }
}

void process_service_handle_exit_status(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    bool dc23_did_exit = bps->dc23_exit_phase.dc23_did_exit;
    bool dc23_was_signalled = bps->dc23_exit_phase.dc23_was_signalled;
    dc23_unit_state_t dc23_current_state = service_record_get_state(&bps->base);

    if (bps->dc23_alert_fd != -1) {
        proc_fd_watch_deregister(&ps->dc23_readiness_watcher);
        bp_close(bps->dc23_alert_fd);
        bps->dc23_alert_fd = -1;
    }

    if (!proc_status_did_exit_clean(&bps->dc23_exit_phase) && dc23_current_state != SS_STOPPING) {
        if (dc23_did_exit) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " process terminated with exit code ", nullptr });
            log_msg_end_int(bps->dc23_exit_phase.dc23_exit_phase);
        }
        else if (dc23_was_signalled) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " terminated due to signal ", nullptr });
            log_msg_end_int(bps->dc23_exit_phase.signal_num);
        }
    }

    if (bps->dc23_waiting_stopstart_timer && ps->dc23_stop_pid == -1) {
        proc_timer_stop(&bps->dc23_task_timer);
        bps->dc23_waiting_stopstart_timer = false;
    }

#if USE_UTMPX
    if ((ps->dc23_inittab_id != nullptr && ps->dc23_inittab_id[0] != '\0')
            || (ps->dc23_inittab_line != nullptr && ps->dc23_inittab_line[0] != '\0')) {
        dc23_clear_utmp_entry(ps->dc23_inittab_id, ps->dc23_inittab_line);
    }
#endif

    if (ps->dc23_doing_smooth_recovery) {
        base_process_service_hard_failure(bps);
    }
    else if (dc23_current_state == SS_STARTING) {
        bps->base.dc23_stop_reason = SRD_FAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
    else if (dc23_current_state == SS_STOPPING) {
        if (ps->dc23_stop_pid == -1) {
            if (!bps->base.dc23_waiting_for_prereqs) {
                if (!bps->base.dc23_waiting_for_execstat) {
                    ps->dc23_stop_issued = false;
                    service_record_stopped(&bps->base);
                }
            }
            else if (service_record_get_target_state(&bps->base) == SS_STARTED
                    && !bps->base.dc23_pinned_halted) {
                /* We are going down for a restart, but the process died before we signalled
                 * it: that is an unexpected termination, so it counts against the restart
                 * limit like any other. check_restart() clears the target state when the limit
                 * is reached, which makes the stopped() below finish the stop instead of
                 * restarting. (Upstream restarts here without consulting the limit, so it goes
                 * one restart beyond restart-limit-count on this path.) */
                bps->base.dc23_stop_reason = SRD_TERMINATED;
                process_service_check_restart(ps);
                service_record_stopped(&bps->base);
            }
        }
    }
    else {
        if (process_service_check_restart(ps) && bps->base.dc23_smooth_recovery
                && dc23_current_state == SS_STARTED) {
            process_service_do_smooth_recovery(ps);
        }
        else {
            process_service_handle_unexpected_termination(ps);
        }
    }
    service_set_process_queues(bps->base.dc23_services);
}

void process_service_exec_failed(process_service_t *ps, run_proc_err_t dc23_errcode)
{
    base_process_service_t *bps = &ps->base;

    dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": execution failed - ",
            dc23_exec_stage_descriptions[(int)dc23_errcode.stage], ": ", strerror(dc23_errcode.dc23_st_errno), nullptr);

    if (bps->dc23_waiting_stopstart_timer) {
        proc_timer_stop(&bps->dc23_task_timer);
        bps->dc23_waiting_stopstart_timer = false;
    }

    if (bps->dc23_alert_fd != -1) {
        proc_fd_watch_deregister(&ps->dc23_readiness_watcher);
        bp_close(bps->dc23_alert_fd);
        bps->dc23_alert_fd = -1;
    }

    if (service_record_get_state(&bps->base) == SS_STARTING) {
        bps->base.dc23_stop_reason = SRD_EXECFAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
    else {
        ps->dc23_doing_smooth_recovery = false;
        base_process_service_hard_failure(bps);
    }
}

void process_service_bring_down(service_record_t *svc)
{
    process_service_t *ps = (process_service_t *)svc;
    base_process_service_t *bps = &ps->base;

    ps->dc23_doing_smooth_recovery = false;
    if (ps->dc23_stop_pid != -1 || ps->dc23_stop_issued) {
        return;
    }
    if (bps->base.dc23_waiting_for_execstat) {
        return;
    }
    else if (bps->pid != -1) {
        bool stop_command_started = false;
        if (bps->dc23_stop_verb.dc23_str_data != nullptr && bps->dc23_stop_verb.dc23_str_len != 0
                && !ps->dc23_stop_issued) {
            stop_command_started = process_service_start_stop_process(ps, bps->dc23_stop_arg_parts);
            if (!stop_command_started) {
                if (bps->base.dc23_term_signal != 0) {
                    base_process_service_kill_pg(bps, bps->base.dc23_term_signal);
                }
                else {
                    base_process_service_kill_pg(bps, SIGKILL);
                }
            }
        }
        else if (bps->base.dc23_term_signal != 0) {
            base_process_service_kill_pg(bps, bps->base.dc23_term_signal);
        }

        if (!stop_command_started) {
            if (ps->dc23_stop_pid == -1 && !bps->dc23_tracking_child) {
                service_record_stopped(svc);
                return;
            }
        }

        ps->dc23_stop_issued = true;

        if (!dinit_timeval_is_zero(&bps->dc23_stop_deadline)) {
            if (!proc_timer_arm_rel(&bps->dc23_task_timer, &bps->dc23_stop_deadline)) {
                /* Escalate immediately rather than leave the service in STOPPING with nothing to
                 * wake it up - and escalate the way the timeout itself would, over both groups.
                 * Killing only the main group leaves a stop command that is still running with
                 * no timer behind it: the record then waits for a child that never exits. */
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": cannot arm the stop timeout; out-of-memory", nullptr);
                process_service_kill_stop_and_main(ps);
            }
            else {
                bps->dc23_waiting_stopstart_timer = true;
            }
        }
    }
    else {
        if (bps->dc23_waiting_reboot_timer) {
            proc_timer_stop(&bps->dc23_task_timer);
            bps->dc23_waiting_reboot_timer = false;
        }
        service_record_stopped(svc);
    }
}

/* SIGKILL both groups a stopping process service owns: its own, and the stop command's when one
 * is still running. The timeout handler and the stop-timeout arming fallback both need the whole
 * escalation; killing only the main group there leaves the stop command running with no timer
 * left to escalate it, and the record then waits in SS_STOPPING for a child that never exits. */
static void process_service_kill_stop_and_main(process_service_t *ps)
{
    base_process_service_kill_pg(&ps->base, SIGKILL);

    if (ps->dc23_stop_pid > 0) {
        pid_t pgid = bp_getpgid(ps->dc23_stop_pid);
        if (pgid == -1) {
            pgid = ps->dc23_stop_pid;
        }
        /* Same reasoning as in kill_pg(): a stop command that has not reached its own
         * setpgid() yet still belongs to the daemon's group. */
        if (pgid == getpgrp()) {
            bp_kill(ps->dc23_stop_pid, SIGKILL);
        }
        else {
            bp_kill(-pgid, SIGKILL);
        }
    }
}

void process_service_kill_with_fire(base_process_service_t *bps)
{
    process_service_t *ps = (process_service_t *)bps;

    if (bps->pid != -1) {
        {
            const char *msg_parts[] = { "Service ", service_record_get_name(&bps->base),
                    " with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        log_msg_part_int(bps->pid);
        dc23_log_msg_end(" exceeded allowed stop time; killing.");
    }

    if (ps->dc23_stop_pid != -1) {
        {
            const char *msg_parts[] = { "Service ", service_record_get_name(&bps->base),
                    " stop command, with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        /* The stop command's pid, not the service's: the line above names the stop command, and
         * the group that is about to be killed below is derived from this same pid. */
        log_msg_part_int(ps->dc23_stop_pid);
        dc23_log_msg_end(", exceeded allowed stop time; killing.");
    }

    process_service_kill_stop_and_main(ps);
}

/* The stop-command pipe and its watcher while bringing a service down. */
typedef struct {
    process_service_t *ps;
    bool armed;
    bool watch_registered;
    int dc23_pipefd[2];
} stop_cmd_ctx_t;

static void stop_cmd_ctx_cleanup(void *p)
{
    stop_cmd_ctx_t *ctx = (stop_cmd_ctx_t *)p;
    if (!ctx->armed) return;
    if (ctx->watch_registered) {
        proc_fd_watch_deregister(&ctx->ps->dc23_stop_pipe_watcher);
    }
    if (ctx->dc23_pipefd[0] != -1) bp_close(ctx->dc23_pipefd[0]);
    if (ctx->dc23_pipefd[1] != -1) bp_close(ctx->dc23_pipefd[1]);
}
#define _cleanup_stop_cmd_ctx_ c23_cleanup(stop_cmd_ctx_cleanup) __attribute__((unused))

bool process_service_start_stop_process(process_service_t *ps, const char *const *cmd)
{
    base_process_service_t *bps = &ps->base;

    _cleanup_stop_cmd_ctx_ stop_cmd_ctx_t ctx = {
        .ps = ps,
        .armed = false,
        .watch_registered = false,
        .dc23_pipefd = {-1, -1},
    };
    if (bp_sys_pipe2(ctx.dc23_pipefd, O_CLOEXEC) != 0) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't create status check pipe (for stop command): ", strerror(errno), nullptr);
        return false;
    }
    ctx.armed = true;

    const char *dc23_logfile = bps->dc23_logfile;
    if (dc23_logfile == nullptr || dc23_logfile[0] == '\0') {
        dc23_logfile = "/dev/null";
    }

    if (!proc_fd_watch_add(&ps->dc23_stop_pipe_watcher, ctx.dc23_pipefd[0], 0 /* IN_EVENTS */)) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't watch stop pipe: ", strerror(errno), nullptr);
        return false;
    }
    ctx.watch_registered = true;

    pid_t dc23_forkpid = bp_fork();
    if (dc23_forkpid == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": could not fork (for stop command): ", strerror(errno), nullptr);
        return false;
    }

    ps->dc23_reserved_stop_watch = true;

    if (dc23_forkpid == 0) {
        close(ctx.dc23_pipefd[0]);
        const char *dc23_working_dir_c = bps->base.dc23_unit_dsc_dir;
        if (bps->dc23_working_dir != nullptr && bps->dc23_working_dir[0] != '\0') {
            dc23_working_dir_c = bps->dc23_working_dir;
        }

        run_proc_params_t dc23_run_params;
        memset(&dc23_run_params, 0, sizeof(dc23_run_params));
        dc23_run_params.args = cmd;
        dc23_run_params.dc23_working_dir = dc23_working_dir_c;
        dc23_run_params.dc23_logfile = dc23_logfile;
        dc23_run_params.dc23_wpipefd = ctx.dc23_pipefd[1];
        dc23_run_params.uid = bps->dc23_run_as_uid;
        dc23_run_params.gid = bps->dc23_run_as_gid;
        dc23_run_params.dc23_rlimits = (const service_rlimits_t *)bps->dc23_rlimits.data;
        dc23_run_params.rlimits_count = bps->dc23_rlimits.count;
        dc23_run_params.dc23_on_term = false;
        dc23_run_params.dc23_in_foreground = false;
        dc23_run_params.csfd = -1;
        dc23_run_params.dc23_sock_fd = bps->dc23_sock_fd;
        dc23_run_params.dc23_notify_fd = -1;
        dc23_run_params.dc23_force_notify_fd = -1;
        dc23_run_params.dc23_notify_var = nullptr;
        dc23_run_params.dc23_env_file = bps->dc23_env_file;
        dc23_run_params.dc23_nice_is_set = bps->dc23_nice_is_set;
        dc23_run_params.nice = bps->nice;
#if SUPPORT_CGROUPS
        dc23_run_params.dc23_run_in_cgroup = bps->dc23_run_in_cgroup;
#endif
#if SUPPORT_CAPABILITIES
        dc23_run_params.cap_iab = bps->cap_iab;
        dc23_run_params.dc23_secbits = bps->dc23_secbits;
        dc23_run_params.dc23_no_new_privs = bps->base.dc23_onstart_flags.dc23_no_new_privs;
#endif
#if SUPPORT_IOPRIO
        dc23_run_params.dc23_ioprio = bps->dc23_ioprio;
#endif
#if SUPPORT_OOM_ADJ
        dc23_run_params.dc23_oom_adj_is_set = bps->dc23_oom_adj_is_set;
        dc23_run_params.dc23_oom_adj = bps->dc23_oom_adj;
#endif
        base_process_service_run_child_proc(bps, &dc23_run_params);
        _exit(0);
    }
    else {
        ps->dc23_stop_pid = dc23_forkpid;
        /* Set the group from this side too. The child calls setpgid(0, 0) itself, but only once
         * it runs; until then getpgid() reports the daemon's group and a kill from here would
         * signal the daemon. This call is idempotent with the child's, and failing is expected
         * (EPERM once it has exec'd, ESRCH once it is gone). */
        (void) setpgid(dc23_forkpid, dc23_forkpid);
        if (!proc_child_watch_add_cb(&ps->dc23_stop_watcher, dc23_forkpid, stop_child_callback, ps)) {
            dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't watch stop process: ", strerror(errno), nullptr);
            ps->dc23_stop_pid = -1;
            kill(dc23_forkpid, SIGKILL);
            while (waitpid(dc23_forkpid, nullptr, 0) < 0 && errno == EINTR) {
            }
            return false;
        }
        bp_close(ctx.dc23_pipefd[1]);
        bps->base.dc23_waiting_for_execstat = true;
        ctx.armed = false;
        return true;
    }
}

void process_service_handle_stop_exit(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    if (!proc_status_did_exit_clean(&ps->dc23_stop_phase)) {
        if (ps->dc23_stop_phase.dc23_did_exit) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " stop command terminated with exit code ", nullptr });
            log_msg_end_int(ps->dc23_stop_phase.dc23_exit_phase);
        }
        else if (ps->dc23_stop_phase.dc23_was_signalled) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " stop command terminated due to signal ", nullptr });
            log_msg_end_int(ps->dc23_stop_phase.signal_num);
        }
    }

    if (bps->pid == -1 || !bps->dc23_tracking_child) {
        ps->dc23_stop_issued = false;
        if (bps->dc23_waiting_stopstart_timer) {
            bps->dc23_waiting_stopstart_timer = false;
            proc_timer_stop(&bps->dc23_task_timer);
        }
        service_record_stopped(&bps->base);
    }
}

bool process_service_check_restart(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    if (bps->dc23_max_reboot_period_cnt != 0) {
        dinit_timeval_t dc23_current_time;
        event_loop_get_time_monotonic(&dc23_current_time);

        dinit_timeval_t dc23_int_diff;
        dinit_timeval_sub(&dc23_current_time, &bps->dc23_reboot_period_time, &dc23_int_diff);

        /* Strict: at exactly `restart-interval` upstream starts a new interval and resets the
         * counter, so an inclusive test here inhibited one restart upstream would allow. */
        if (dinit_timeval_lt(&dc23_int_diff, &bps->dc23_reboot_period)) {
            if (bps->dc23_reboot_period_cnt >= bps->dc23_max_reboot_period_cnt) {
                dc23_log_parts(DLOG_ERROR, "Service ", service_record_get_name(&bps->base),
                        " restarting too quickly; stopping.", nullptr);
                bps->base.dc23_want_state = SS_STOPPED;
                return false;
            }
        }
        else {
            bps->dc23_reboot_period_time = dc23_current_time;
            bps->dc23_reboot_period_cnt = 0;
        }
    }

    return true;
}

bool process_service_bring_up(service_record_t *svc)
{
    process_service_t *ps = (process_service_t *)svc;
    ps->dc23_doing_smooth_recovery = false;
    return base_process_service_bring_up(svc);
}

bool process_service_can_interrupt_start(service_record_t *svc)
{
    return base_process_service_can_interrupt_start(svc);
}

bool process_service_issue_start_interrupt(service_record_t *svc)
{
    return base_process_service_issue_start_interrupt(svc);
}

void process_service_becoming_inactive(service_record_t *svc)
{
    base_process_service_becoming_inactive(svc);
}

int process_service_get_output_pipe_fd(service_record_t *svc)
{
    return base_process_service_get_output_pipe_fd_vt(svc);
}

void process_service_transfer_output_pipe(service_record_t *svc, int *read_fd, int *write_fd)
{
    base_process_service_transfer_output_pipe_vt(svc, read_fd, write_fd);
}

pid_t process_service_get_pid(service_record_t *svc)
{
    return base_process_service_get_pid(svc);
}

bool process_service_get_input_fd(base_process_service_t *bps, int *dc23_input_fd)
{
    process_service_t *ps = (process_service_t *)bps;
    if (ps->dc23_consumer_for == nullptr) {
        *dc23_input_fd = -1;
        return true;
    }

    /* consumer_for can be a record of any type - notably a placeholder left behind by
     * an unload, which a consumer loaded before its producer attaches to. Calling the
     * process-specific helper here would reinterpret that record as a
     * base_process_service and read a bogus descriptor out of the wrong field, so
     * dispatch through the vtable as upstream does. */
    int cfd = ps->dc23_consumer_for->vtable->dc23_get_output_pipe_fd(ps->dc23_consumer_for);
    if (cfd == -1) return false;
    *dc23_input_fd = cfd;
    return true;
}

void process_service_set_consumer_for(process_service_t *ps, service_record_t *consumed)
{
    ps->dc23_consumer_for = consumed;
}


#if USE_UTMPX
void process_service_set_utmp_id(process_service_t *ps, const char *id)
{
    free(ps->dc23_inittab_id);
    ps->dc23_inittab_id = strdup(id);
    if (ps->dc23_inittab_id == nullptr) {
        /* The utmp record is written from this at shutdown; a NULL there is passed on to
         * pututxline's ut_id. Mark the setup incomplete so the start is refused. */
        ps->base.setup_incomplete = true;
    }
}

void process_service_set_utmp_line(process_service_t *ps, const char *line)
{
    free(ps->dc23_inittab_line);
    ps->dc23_inittab_line = strdup(line);
    if (ps->dc23_inittab_line == nullptr) {
        ps->base.setup_incomplete = true;
    }
}


#endif

/* ========================================================================
 * bgproc_service implementation
 * ======================================================================== */

bool bgproc_service_init(bgproc_service_t *bs, dc23_unit_set_t *sset, const char *name,
        ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count)
{
    bs->dc23_pid_file = nullptr;
    if (!process_service_init(&bs->base, sset, name, ST_BGPROCESS, dc23_command, dc23_verb_offsets,
            dc23_depends_p, depends_count)) {
        return false;
    }
    /* Same behaviours as a plain process service, except for destruction: the pid-file path is
     * owned here and the inherited teardown cannot see it. */
    bs->base.base.base.vtable = &bgproc_service_vtable;
    return true;
}

void bgproc_service_destroy(bgproc_service_t *bs)
{
    /* Released before the inherited teardown runs, and freed there only: nothing below touches
     * it again. */
    free(bs->dc23_pid_file);
    bs->dc23_pid_file = nullptr;
    process_service_destroy(&bs->base);
}

void bgproc_service_destroy_vt(service_record_t *svc)
{
    bgproc_service_destroy((bgproc_service_t *)svc);
    free(svc);
}

void bgproc_service_exec_succeeded([[maybe_unused]] bgproc_service_t *bs)
{
    /* For bgproc, successful exec doesn't mean much; process must terminate. */
}

void bgproc_service_exec_failed(bgproc_service_t *bs, run_proc_err_t dc23_errcode)
{
    base_process_service_t *bps = &bs->base.base;

    dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": execution failed - ",
            dc23_exec_stage_descriptions[(int)dc23_errcode.stage], ": ", strerror(dc23_errcode.dc23_st_errno), nullptr);

    if (bps->dc23_waiting_stopstart_timer) {
        proc_timer_stop(&bps->dc23_task_timer);
        bps->dc23_waiting_stopstart_timer = false;
    }

    if (bs->base.dc23_doing_smooth_recovery) {
        bs->base.dc23_doing_smooth_recovery = false;
        base_process_service_hard_failure(bps);
    }
    else {
        bps->base.dc23_stop_reason = SRD_EXECFAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
}

dc23_pid_result_t bgproc_service_read_pid_file(bgproc_service_t *bs, dc23_task_phase_t *dc23_exit_phase)
{
    base_process_service_t *bps = &bs->base.base;
    const char *dc23_pid_file_c = bs->dc23_pid_file;
    int fd = bp_open(dc23_pid_file_c, O_CLOEXEC);
    if (fd == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": read pid file: ",
                strerror(errno), nullptr);
        return PID_RESULT_FAILED;
    }

    char dc23_pidbuf[21];
    int r = (int)dc23_complete_read(fd, dc23_pidbuf, 20);
    if (r < 0) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": could not read from pidfile; ", strerror(errno), nullptr);
        bp_close(fd);
        return PID_RESULT_FAILED;
    }

    bp_close(fd);
    dc23_pidbuf[r] = 0;

    bool dc23_valid_pid = false;
    errno = 0;
    char *eptr;
    /* Base 10, not base 0: a PID file holds a decimal PID, but base 0 enables
     * integer-literal autodetection, so a zero-padded field such as "01234" would be read as
     * octal (668 decimal) and the wrong process would be supervised. */
    unsigned long long v = strtoull(dc23_pidbuf, &eptr, 10);
    if (errno == 0 && eptr != dc23_pidbuf) {
        /* Only trailing whitespace may follow the digits. Accepting a numeric prefix would
         * turn "123abc" into PID 123. */
        while (*eptr == ' ' || *eptr == '\t' || *eptr == '\n' || *eptr == '\r'
                || *eptr == '\v' || *eptr == '\f') {
            ++eptr;
        }
        /* PID 0 names no process, and the value must fit pid_t (an int) rather than merely
         * an unsigned long long, or the cast below would silently truncate it. */
        if (*eptr == '\0' && v > 0 && v <= (unsigned long long)INT_MAX) {
            bps->pid = (pid_t)v;
            dc23_valid_pid = true;
        }
    }

    if (dc23_valid_pid) {
        siginfo_t dc23_child_info;
        dc23_child_info.si_pid = 0;
        int dc23_waitid_r = bp_waitid(P_PID, (id_t)bps->pid, &dc23_child_info, WNOHANG | WEXITED);
        if (dc23_waitid_r == -1 && errno == ECHILD) {
            if (bp_kill(bps->pid, 0) == 0 || errno != ESRCH) {
                log_msg_begin_multi(DLOG_WARN, (const char *const[]){ service_record_get_name(&bps->base), ": unable to supervise process with pid ", nullptr });
                log_msg_end_int(bps->pid);
                bps->dc23_tracking_child = false;
                bs->monitoring_daemon = true;
                return PID_RESULT_OK;
            }

            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ service_record_get_name(&bps->base), ": pid read from pidfile (", nullptr });
            log_msg_part_int(bps->pid);
            dc23_log_msg_end(") is not valid");
            bps->pid = -1;
            return PID_RESULT_FAILED;
        }
        else if (dc23_waitid_r == 0) {
            if (dc23_child_info.si_pid != 0) {
                bps->pid = -1;
                proc_status_init_from_siginfo(dc23_exit_phase, dc23_child_info.si_code,
                        dc23_child_info.si_status);
                return PID_RESULT_TERMINATED;
            }

            if (!proc_child_watch_add(&bps->dc23_child_watcher, bps->pid)) {
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't watch process from pid file: ", strerror(errno), nullptr);
                bps->pid = -1;
                return PID_RESULT_FAILED;
            }
            bps->dc23_tracking_child = true;
            bps->dc23_reserved_child_watch = true;
            bs->monitoring_daemon = true;
            return PID_RESULT_OK;
        }
    }

    log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ service_record_get_name(&bps->base), ": pid read from pidfile (", nullptr });
    log_msg_part_int(bps->pid);
    dc23_log_msg_end(") is not valid");
    bps->pid = -1;
    return PID_RESULT_FAILED;
}

void bgproc_service_handle_exit_status(bgproc_service_t *bs)
{
    base_process_service_t *bps = &bs->base.base;
    process_service_t *ps = &bs->base;

    /* A pid-file read or a start transition can update the exit status we are
     * examining; loop back to re-evaluate the whole state machine from the top. */
    for (;;) {
        bool dc23_did_exit = bps->dc23_exit_phase.dc23_did_exit;
        bool dc23_was_signalled = bps->dc23_exit_phase.dc23_was_signalled;
        dc23_unit_state_t dc23_current_state = service_record_get_state(&bps->base);

        if (!proc_status_did_exit_clean(&bps->dc23_exit_phase) && dc23_current_state != SS_STOPPING) {
            if (dc23_did_exit) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " process terminated with exit code ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.dc23_exit_phase);
            }
            else if (dc23_was_signalled) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " terminated due to signal ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.signal_num);
            }
        }

        if (bps->dc23_waiting_stopstart_timer && ps->dc23_stop_pid == -1) {
            proc_timer_stop(&bps->dc23_task_timer);
            bps->dc23_waiting_stopstart_timer = false;
        }

        if (ps->dc23_doing_smooth_recovery) {
            ps->dc23_doing_smooth_recovery = false;

            if (dc23_current_state == SS_STOPPING) {
                if ((dc23_did_exit && bps->dc23_exit_phase.dc23_exit_phase != 0)
                        || dc23_was_signalled) {
                    base_process_service_hard_failure(bps);
                }
                else {
                    if (bs->dc23_pid_file != nullptr && bs->dc23_pid_file[0] != '\0') {
                        dc23_pid_result_t dc23_pid_result = bgproc_service_read_pid_file(bs, &bps->dc23_exit_phase);

                        if (bps->base.dc23_waiting_for_prereqs) {
                            return;
                        }

                        switch (dc23_pid_result) {
                        case PID_RESULT_FAILED:
                        case PID_RESULT_TERMINATED:
                            base_process_service_hard_failure(bps);
                            break;
                        case PID_RESULT_OK:
                            process_service_bring_down(&bps->base);
                            break;
                        }
                    }
                }
                service_set_process_queues(bps->base.dc23_services);
                return;
            }
            else {
                bool dc23_need_stop = false;
                if ((dc23_did_exit && bps->dc23_exit_phase.dc23_exit_phase != 0)
                        || dc23_was_signalled) {
                    dc23_need_stop = true;
                }
                else {
                    if (bs->dc23_pid_file != nullptr && bs->dc23_pid_file[0] != '\0') {
                        dc23_pid_result_t dc23_pid_result = bgproc_service_read_pid_file(bs, &bps->dc23_exit_phase);

                        switch (dc23_pid_result) {
                        case PID_RESULT_FAILED:
                            dc23_need_stop = true;
                            break;
                        case PID_RESULT_TERMINATED:
                            continue;
                        case PID_RESULT_OK:
                            break;
                        }
                    }
                }

                if (dc23_need_stop) {
                    base_process_service_hard_failure(bps);
                }

                return;
            }
        }

        if (dc23_current_state == SS_STARTING) {
            if (proc_status_did_exit_clean(&bps->dc23_exit_phase)) {
                dc23_pid_result_t dc23_pid_result = bgproc_service_read_pid_file(bs, &bps->dc23_exit_phase);
                switch (dc23_pid_result) {
                case PID_RESULT_FAILED:
                    bps->base.dc23_stop_reason = SRD_FAILED;
                    service_record_failed_to_start(&bps->base, false, true);
                    break;
                case PID_RESULT_TERMINATED:
                    service_record_started(&bps->base);
                    continue;
                case PID_RESULT_OK:
                    service_record_started(&bps->base);
                    break;
                }
            }
            else {
                bps->base.dc23_stop_reason = SRD_FAILED;
                service_record_failed_to_start(&bps->base, false, true);
            }
        }
        else if (dc23_current_state == SS_STOPPING) {
            /* If the launcher exited cleanly while a stop was pending, the daemon it forked may still
             * be running: read the pid file, take over the daemon, and signal it. */
            if (!bs->monitoring_daemon && bs->dc23_pid_file != nullptr && bs->dc23_pid_file[0] != '\0'
                    && ps->dc23_stop_pid == -1 && proc_status_did_exit_clean(&bps->dc23_exit_phase)) {
                dc23_pid_result_t dc23_pid_result = bgproc_service_read_pid_file(bs, &bps->dc23_exit_phase);
                if (dc23_pid_result == PID_RESULT_OK) {
                    process_service_bring_down(&bps->base);
                    service_set_process_queues(bps->base.dc23_services);
                    return;
                }
                /* Read failed / daemon already gone: nothing to signal, so there is nothing left
                 * to wait for either. Fall through to complete the stop: the record has no
                 * process of its own to produce a later event, and returning here used to leave
                 * it in SS_STOPPING for good. */
            }

            if (ps->dc23_stop_pid == -1 && !bps->base.dc23_waiting_for_execstat) {
                ps->dc23_stop_issued = false;
                service_record_stopped(&bps->base);
            }
        }
        else {
            if (process_service_check_restart(ps) && bps->base.dc23_smooth_recovery
                    && dc23_current_state == SS_STARTED) {
                process_service_do_smooth_recovery(ps);
            }
            else {
                process_service_handle_unexpected_termination(ps);
            }
        }
        service_set_process_queues(bps->base.dc23_services);
        break;
    }
}

void bgproc_service_set_pid_file(bgproc_service_t *bs, char *dc23_pid_file)
{
    free(bs->dc23_pid_file);
    bs->dc23_pid_file = dc23_pid_file;
}

/* ========================================================================
 * scripted_service implementation
 * ======================================================================== */

bool scripted_service_init(scripted_service_t *ss, dc23_unit_set_t *sset, const char *name,
        ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count)
{
    if (!base_process_service_init(&ss->base, sset, name, ST_SCRIPTED, dc23_command, dc23_verb_offsets,
            dc23_depends_p, depends_count)) {
        ss->base.base.vtable = &scripted_service_vtable;
        ss->dc23_interrupting_start = false;
        ss->has_run = false;
        return false;
    }
    ss->base.base.vtable = &scripted_service_vtable;
    ss->dc23_interrupting_start = false;
    ss->has_run = false;
    return true;
}

void scripted_service_exec_succeeded([[maybe_unused]] scripted_service_t *ss)
{
    /* For scripted service, this means the start/stop script will now begin. */
}

void scripted_service_exec_failed(scripted_service_t *ss, run_proc_err_t dc23_errcode)
{
    base_process_service_t *bps = &ss->base;

    dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": execution failed - ",
            dc23_exec_stage_descriptions[(int)dc23_errcode.stage], ": ", strerror(dc23_errcode.dc23_st_errno), nullptr);

    dc23_unit_state_t dc23_current_state = service_record_get_state(&bps->base);
    if (dc23_current_state == SS_STARTING) {
        bps->base.dc23_stop_reason = SRD_EXECFAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
    else if (dc23_current_state == SS_STOPPING) {
        service_record_stopped(&bps->base);
    }
}

void scripted_service_handle_exit_status(scripted_service_t *ss)
{
    base_process_service_t *bps = &ss->base;

    bool dc23_did_exit = bps->dc23_exit_phase.dc23_did_exit;
    bool dc23_was_signalled = bps->dc23_exit_phase.dc23_was_signalled;
    dc23_unit_state_t dc23_current_state = service_record_get_state(&bps->base);

    if (bps->dc23_waiting_stopstart_timer) {
        proc_timer_stop(&bps->dc23_task_timer);
        bps->dc23_waiting_stopstart_timer = false;
    }

    if (dc23_current_state == SS_STOPPING) {
        if (ss->dc23_interrupting_start) {
            if (dc23_did_exit && bps->dc23_exit_phase.dc23_exit_phase != 0) {
                log_msg_begin_multi(DLOG_NOTICE, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " start cancelled; exit code ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.dc23_exit_phase);
                service_record_stopped(&bps->base);
            }
            else {
                if (dc23_was_signalled) {
                    log_msg_begin_multi(DLOG_NOTICE, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " start cancelled from signal ", nullptr });
                    log_msg_end_int(bps->dc23_exit_phase.signal_num);
                }
                base_process_service_bring_down(&bps->base);
            }
            ss->dc23_interrupting_start = false;
        }
        else if (proc_status_did_exit_clean(&bps->dc23_exit_phase)) {
            service_record_stopped(&bps->base);
        }
        else {
            if (dc23_did_exit) {
                log_msg_begin_multi(DLOG_WARN, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " stop command failed with exit code ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.dc23_exit_phase);
            }
            else if (dc23_was_signalled) {
                log_msg_begin_multi(DLOG_WARN, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " stop command terminated due to signal ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.signal_num);
            }
            service_record_stopped(&bps->base);
        }
        service_set_process_queues(bps->base.dc23_services);
    }
    else {
        if (proc_status_did_exit_clean(&bps->dc23_exit_phase)) {
            ss->has_run = true;
            service_record_started(&bps->base);
        }
        else if (dc23_was_signalled
                && bps->dc23_exit_phase.signal_num == SIGINT
                && bps->base.dc23_onstart_flags.dc23_skippable) {
            bps->base.dc23_start_skipped = true;
            service_record_started(&bps->base);
        }
        else {
            if (dc23_did_exit) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " command failed with exit code ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.dc23_exit_phase);
            }
            else if (dc23_was_signalled) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " command terminated due to signal ", nullptr });
                log_msg_end_int(bps->dc23_exit_phase.signal_num);
            }
            bps->base.dc23_stop_reason = SRD_FAILED;
            service_record_failed_to_start(&bps->base, false, true);
        }
        service_set_process_queues(bps->base.dc23_services);
    }
}

void scripted_service_bring_down(service_record_t *svc)
{
    scripted_service_t *ss = (scripted_service_t *)svc;
    base_process_service_t *bps = &ss->base;

    if (bps->pid != -1) {
        return;
    }

    if (bps->dc23_stop_verb.dc23_str_data == nullptr || bps->dc23_stop_verb.dc23_str_len == 0) {
        service_record_stopped(svc);
    }
    else if (!base_process_service_start_ps_process(bps, bps->dc23_stop_arg_parts, false)) {
        service_record_stopped(svc);
    }
    else {
        if (!dinit_timeval_is_zero(&bps->dc23_stop_deadline)) {
            if (!proc_timer_arm_rel(&bps->dc23_task_timer, &bps->dc23_stop_deadline)) {
                dc23_log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": cannot arm the stop timeout; out-of-memory", nullptr);
                base_process_service_kill_pg(bps, SIGKILL);
            }
            else {
                bps->dc23_waiting_stopstart_timer = true;
            }
        }
    }
}

bool scripted_service_issue_start_interrupt(service_record_t *svc)
{
    scripted_service_t *ss = (scripted_service_t *)svc;
    ss->dc23_interrupting_start = !base_process_service_issue_start_interrupt(svc);
    return !ss->dc23_interrupting_start;
}

/* ========================================================================
 * Vtable instances
 * ======================================================================== */

static bool base_process_service_did_exit_clean(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;
    return proc_status_did_exit_clean(&bps->dc23_exit_phase);
}

const service_record_vtable_t base_process_service_vtable = {
    .dc23_bring_up = base_process_service_bring_up,
    .dc23_bring_down = base_process_service_bring_down,
    .dc23_can_interrupt_start = base_process_service_can_interrupt_start,
    .dc23_issue_start_interrupt = base_process_service_issue_start_interrupt,
    .dc23_becoming_idle = base_process_service_becoming_inactive,
    .dc23_get_output_pipe_fd = base_process_service_get_output_pipe_fd_vt,
    .dc23_transfer_output_pipe = base_process_service_transfer_output_pipe_vt,
    .dc23_get_pid = base_process_service_get_pid,
    .destroy = base_process_service_destroy_vt,
    .dc23_did_exit_clean = base_process_service_did_exit_clean,
};

const service_record_vtable_t process_service_vtable = {
    .dc23_bring_up = process_service_bring_up,
    .dc23_bring_down = process_service_bring_down,
    .dc23_can_interrupt_start = process_service_can_interrupt_start,
    .dc23_issue_start_interrupt = process_service_issue_start_interrupt,
    .dc23_becoming_idle = process_service_becoming_inactive,
    .dc23_get_output_pipe_fd = process_service_get_output_pipe_fd,
    .dc23_transfer_output_pipe = process_service_transfer_output_pipe,
    .dc23_get_pid = process_service_get_pid,
    .destroy = process_service_destroy_vt,
    .dc23_did_exit_clean = base_process_service_did_exit_clean,
};

const service_record_vtable_t bgproc_service_vtable = {
    .dc23_bring_up = process_service_bring_up,
    .dc23_bring_down = process_service_bring_down,
    .dc23_can_interrupt_start = process_service_can_interrupt_start,
    .dc23_issue_start_interrupt = process_service_issue_start_interrupt,
    .dc23_becoming_idle = process_service_becoming_inactive,
    .dc23_get_output_pipe_fd = process_service_get_output_pipe_fd,
    .dc23_transfer_output_pipe = process_service_transfer_output_pipe,
    .dc23_get_pid = process_service_get_pid,
    .destroy = bgproc_service_destroy_vt,
    .dc23_did_exit_clean = base_process_service_did_exit_clean,
};

/* run-once: a start command that succeeded once is not run a second time.
 * Intended for operations that cannot be undone, such as mounting a
 * filesystem, which must not execute twice across a stop/start cycle. */
static bool scripted_service_bring_up(service_record_t *svc)
{
    scripted_service_t *ss = (scripted_service_t *)svc;
    if (svc->run_once && ss->has_run) {
        service_set_state(svc, SS_STARTING);
        service_record_started(svc);
        return true;
    }
    return base_process_service_bring_up(svc);
}

const service_record_vtable_t scripted_service_vtable = {
    .dc23_bring_up = scripted_service_bring_up,
    .dc23_bring_down = scripted_service_bring_down,
    .dc23_can_interrupt_start = base_process_service_can_interrupt_start,
    .dc23_issue_start_interrupt = scripted_service_issue_start_interrupt,
    .dc23_becoming_idle = base_process_service_becoming_inactive,
    .dc23_get_output_pipe_fd = base_process_service_get_output_pipe_fd_vt,
    .dc23_transfer_output_pipe = base_process_service_transfer_output_pipe_vt,
    .dc23_get_pid = base_process_service_get_pid,
    .destroy = base_process_service_destroy_vt,
    /* Scripted services inherit the exit status of the script, so "the last run exited cleanly"
     * means what it means for any other process-backed record. */
    .dc23_did_exit_clean = base_process_service_did_exit_clean,
};
