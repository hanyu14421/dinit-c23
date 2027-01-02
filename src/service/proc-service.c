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
static inline __rlimit_resource_t rlimit_arg(int resource_id)
{
    return (__rlimit_resource_t)resource_id;
}
#else
static inline int rlimit_arg(int resource_id)
{
    return resource_id;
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

extern sigset_t orig_signal_mask;

extern void service_record_started(service_record_t *svc);
extern void service_record_stopped(service_record_t *svc);
extern void service_record_failed_to_start(service_record_t *svc, bool dep_failed,
        bool immediate_stop);
static void process_service_kill_stop_and_main(process_service_t *ps);
static void base_process_service_fail_start(base_process_service_t *bps);
extern void service_record_unrecoverable_stop(service_record_t *svc);
extern void service_record_do_stop(service_record_t *svc, bool with_restart);
extern bool service_record_stop_check_dependents(service_record_t *svc);
extern service_state_t service_record_get_state(const service_record_t *svc);
extern service_state_t service_record_get_target_state(const service_record_t *svc);
extern const char *service_record_get_name(const service_record_t *svc);

extern control_conn_t *control_conn_create(dinit_event_loop_t *loop, service_set_t *services, int fd);
extern void control_conn_free(control_conn_t *conn);

/* Event-loop integration callbacks.  The watcher structs carry both the event
 * loop handle and the owning service pointer, so no extra parameters are needed. */

static void exec_status_pipe_event(base_process_service_t *sr, int fd);
static void stop_status_pipe_event(process_service_t *sr, int fd);
static dinit_rearm_t ready_notify_event(process_service_t *service, int fd);
static void log_output_event(base_process_service_t *service, int fd);
static void service_child_status_change(base_process_service_t *sr, proc_status_t status);
static void stop_child_status_change(process_service_t *sr, proc_status_t status);

static void process_timer_callback(void *user)
{
    base_process_service_t *bps = (base_process_service_t *)user;
    /* The loop takes a timer out of its queue before dispatching, so this id is dead by the time
     * the callback runs. Leaving it in the timer object makes a later arm or stop pass a stale id
     * to the loop, and timer ids are reused after the 31-bit space wraps: that call would then
     * cancel whatever timer now holds the number. */
    bps->process_timer.id = DINIT_WATCHER_INVALID;
    base_process_service_timer_expired(bps);
}

static void process_child_callback([[maybe_unused]] pid_t pid,
        const dinit_proc_status_t *status, void *user)
{
    base_process_service_t *bps = (base_process_service_t *)user;
    proc_status_t ps;
    proc_status_init_empty(&ps);
    if (status->did_exit) {
        ps.did_exit = true;
        ps.exit_status = status->exit_status;
    }
    else if (status->did_term) {
        ps.was_signalled = true;
        ps.signal_num = status->term_signal;
    }
    service_child_status_change(bps, ps);
}

static void stop_child_callback([[maybe_unused]] pid_t pid,
        const dinit_proc_status_t *status, void *user)
{
    process_service_t *ps = (process_service_t *)user;
    proc_status_t pst;
    proc_status_init_empty(&pst);
    if (status->did_exit) {
        pst.did_exit = true;
        pst.exit_status = status->exit_status;
    }
    else if (status->did_term) {
        pst.was_signalled = true;
        pst.signal_num = status->term_signal;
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
static bool proc_timer_arm_rel(proc_timer_t *timer, const dinit_timeval_t *timeout)
{
    base_process_service_t *bps = (base_process_service_t *)timer->service;
    dinit_timeval_t deadline;
    dinit_event_loop_get_time(dinit_event_loop, &deadline);
    deadline.sec += timeout->sec;
    deadline.nsec += timeout->nsec;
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
static bool proc_child_watch_add_cb(proc_child_watcher_t *watcher, pid_t pid,
        dinit_child_cb_t cb, void *user)
{
    if (watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_child(dinit_event_loop, watcher->id);
    }
    watcher->id = dinit_event_loop_add_child(dinit_event_loop, pid, cb, user);
    return watcher->id != DINIT_WATCHER_INVALID;
}

static bool proc_child_watch_add(proc_child_watcher_t *watcher, pid_t pid)
{
    base_process_service_t *bps = (base_process_service_t *)watcher->service;
    return proc_child_watch_add_cb(watcher, pid, process_child_callback, bps);
}

static void proc_child_watch_stop(proc_child_watcher_t *watcher)
{
    if (watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_child(dinit_event_loop, watcher->id);
        watcher->id = DINIT_WATCHER_INVALID;
    }
}

static void proc_child_watch_deregister(proc_child_watcher_t *watcher)
{
    proc_child_watch_stop(watcher);
}

/* Register a watcher for fd. Returns false when the event loop refused the descriptor: the
 * watcher is then left unregistered rather than holding DINIT_WATCHER_INVALID as if it worked. */
static bool proc_fd_watch_add(proc_fd_watcher_t *watcher, int fd, int events)
{
    if (watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dinit_event_loop, watcher->id);
    }
    unsigned ev = 0;
    if (events == 0 || (events & 1)) ev |= DINIT_EV_READ;
    watcher->id = dinit_event_loop_add_fd(dinit_event_loop, fd, ev, watcher->cb, watcher->service);
    return watcher->id != DINIT_WATCHER_INVALID;
}

static void proc_fd_watch_set_enabled(proc_fd_watcher_t *watcher, bool enabled)
{
    if (watcher->id == DINIT_WATCHER_INVALID) return;
    if (enabled) {
        dinit_event_loop_enable_fd(dinit_event_loop, watcher->id, DINIT_EV_READ);
    }
    else {
        dinit_event_loop_disable_fd(dinit_event_loop, watcher->id);
    }
}

static void proc_fd_watch_deregister(proc_fd_watcher_t *watcher)
{
    if (watcher->id != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dinit_event_loop, watcher->id);
        watcher->id = DINIT_WATCHER_INVALID;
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

const char **separate_args(ha_string_t *s, const setting_part_position_t *arg_indices)
{
    size_t count = 0;
    const setting_part_position_t *p = arg_indices;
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
    char *cstr = s->str_data;
    const char *base = (cstr != nullptr) ? cstr : "";

    /* NUL-terminate every split segment first. */
    p = arg_indices;
    while (cstr != nullptr && p != nullptr) {
        if (p->end < s->str_len) {
            cstr[p->end] = 0;
        }
        p = p->next;
    }

    /* Now store offsets into the C string. */
    size_t i = 0;
    p = arg_indices;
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
    switch (bps->base.record_type) {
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

static void bps_exec_failed(base_process_service_t *bps, run_proc_err_t errcode)
{
    switch (bps->base.record_type) {
    case ST_PROCESS:
        process_service_exec_failed((process_service_t *)bps, errcode);
        break;
    case ST_BGPROCESS:
        bgproc_service_exec_failed((bgproc_service_t *)bps, errcode);
        break;
    case ST_SCRIPTED:
        scripted_service_exec_failed((scripted_service_t *)bps, errcode);
        break;
    default:
        break;
    }
}

static void bps_handle_exit_status(base_process_service_t *bps)
{
    switch (bps->base.record_type) {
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
    sr->base.waiting_for_execstat = false;

    run_proc_err_t exec_status;
    memset(&exec_status, 0, sizeof exec_status);
    /* This is a single fixed-size record, but one read() is not guaranteed to return all of
     * it: a short read or -1/EINTR used to look like success (r == 0) or like a complete
     * record with uninitialised bytes (0 < r < size). Read until full, retry on EINTR, and
     * let EOF alone mean "no error report". */
    int r = 0;
    for (;;) {
        int got = (int)bp_read(fd, (char *)&exec_status + r, sizeof(exec_status) - (size_t)r);
        if (got > 0) {
            r += got;
            if ((size_t)r == sizeof(exec_status)) break;
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        break;
    }
    proc_fd_watch_deregister(&sr->child_status_listener);
    bp_close(fd);

    if (r > 0) {
        if (sr->pid != -1) {
            proc_child_watch_deregister(&sr->child_listener);
            sr->reserved_child_watch = false;
            if (sr->waiting_stopstart_timer) {
                proc_timer_stop(&sr->process_timer);
                sr->waiting_stopstart_timer = false;
            }
        }
        sr->pid = -1;
        sr->exec_err_info = exec_status;
        bps_exec_failed(sr, exec_status);
    }
    else {
        bps_exec_succeeded(sr);

        if (sr->pid == -1) {
            bps_handle_exit_status(sr);
        }
    }

    service_set_process_queues(sr->base.services);
}

/* The stop command's status pipe became readable. */
static void stop_status_pipe_event(process_service_t *sr, int fd)
{
    sr->base.base.waiting_for_execstat = false;

    run_proc_err_t exec_status;
    memset(&exec_status, 0, sizeof exec_status);
    /* This is a single fixed-size record, but one read() is not guaranteed to return all of
     * it: a short read or -1/EINTR used to look like success (r == 0) or like a complete
     * record with uninitialised bytes (0 < r < size). Read until full, retry on EINTR, and
     * let EOF alone mean "no error report". */
    int r = 0;
    for (;;) {
        int got = (int)bp_read(fd, (char *)&exec_status + r, sizeof(exec_status) - (size_t)r);
        if (got > 0) {
            r += got;
            if ((size_t)r == sizeof(exec_status)) break;
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        break;
    }
    proc_fd_watch_deregister(&sr->stop_pipe_watcher);
    bp_close(fd);

    if (r > 0) {
        if (sr->stop_pid != -1) {
            log_parts(DLOG_ERROR, "Service ", service_record_get_name(&sr->base.base),
                    ": could not fork for stop command: ",
                    exec_stage_descriptions[(int)exec_status.stage], ": ",
                    strerror(exec_status.st_errno), nullptr);

            proc_child_watch_deregister(&sr->stop_watcher);
            sr->reserved_stop_watch = false;
            sr->stop_pid = -1;
            if (sr->base.pid != -1) {
                if (sr->base.base.term_signal != 0) {
                    base_process_service_kill_pg(&sr->base, sr->base.base.term_signal);
                }
                if (!sr->base.tracking_child) {
                    sr->stop_issued = false;
                    service_record_stopped(&sr->base.base);
                }
            }
        }
    }
    else {
        if (sr->stop_pid == -1) {
            process_service_handle_stop_exit(sr);
        }
    }

    service_set_process_queues(sr->base.base.services);
}

/* The readiness notification descriptor became readable. */
static dinit_rearm_t ready_notify_event(process_service_t *service, int fd)
{
    char buf[128];
    if (service_record_get_state(&service->base.base) == SS_STARTING
            || service->doing_smooth_recovery) {
        int r = (int)bp_read(fd, buf, sizeof(buf));
        if (r > 0) {
            if (memchr(buf, '\n', (size_t)r) != nullptr) {
                if (service->base.waiting_stopstart_timer) {
                    proc_timer_stop(&service->base.process_timer);
                    service->base.waiting_stopstart_timer = false;
                }
                service->doing_smooth_recovery = false;
                service_record_started(&service->base.base);
            }
        }
        else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
            /* r == 0 is EOF: the child exited without ever sending the notification. That is
             * not an error in itself - the child-exit path reports the failure - and upstream
             * never reaches this branch at all, because its SIGCHLD dispatch runs before the
             * readiness fd event. Logging here would add a line that upstream does not print,
             * so only genuine read errors are reported. */
            if (r != 0) {
                log_parts(DLOG_ERROR, "Service ", service_record_get_name(&service->base.base),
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
            if (service->base.pid != -1) {
                siginfo_t info;
                memset(&info, 0, sizeof(info));
                if (waitid(P_PID, (id_t)service->base.pid, &info, WEXITED | WNOHANG) == 0
                        && info.si_pid != 0) {
                    proc_status_t ps;
                    memset(&ps, 0, sizeof(ps));
                    if (info.si_code == CLD_EXITED) {
                        ps.did_exit = true;
                        ps.exit_status = info.si_status;
                    }
                    else if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
                        ps.was_signalled = true;
                        ps.signal_num = info.si_status;
                    }
                    service->base.exit_status = ps;
                    service->base.pid = -1;
                    proc_child_watch_stop(&service->base.child_listener);
                }
            }
            if (service->base.waiting_stopstart_timer) {
                proc_timer_stop(&service->base.process_timer);
                service->base.waiting_stopstart_timer = false;
            }
            if (service->doing_smooth_recovery) {
                service->doing_smooth_recovery = false;
                base_process_service_hard_failure(&service->base);
            }
            else {
                service->base.base.stop_reason = SRD_FAILED;
                service_record_failed_to_start(&service->base.base, false, false);
                process_service_bring_down(&service->base.base);
            }
        }
        service_set_process_queues(service->base.base.services);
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
            service->base.notification_fd = -1;
            return DINIT_REARM_NONE;
        }
    }
    return DINIT_REARM_REARM;
}

/* The pid of a stop command that is still running, or -1. Scripted services have no stop
 * command; process and bgprocess records keep theirs in the process_service part. */
static pid_t bps_pending_stop_pid(base_process_service_t *bps)
{
    if (bps->base.record_type == ST_PROCESS || bps->base.record_type == ST_BGPROCESS) {
        return ((process_service_t *)bps)->stop_pid;
    }
    return -1;
}

#if SUPPORT_CGROUPS
/* Drop the per-service group once this service's own processes are gone. Called at every exit
 * point: the removal is refused while anything is still attached (a descendant that escaped the
 * process group, a stop command still running), so an early attempt is harmless and the last one
 * to find the group empty is the one that removes it. */
static void cgroup_release_own_group(base_process_service_t *sr)
{
    if (!sr->cgroup_group_owned) return;
    if (sr->run_in_cgroup == nullptr || sr->run_in_cgroup[0] == '\0') {
        sr->cgroup_group_owned = false;
        return;
    }

    char cg_rel[PATH_MAX];
    if (cgroup_rel_path_resolve(sr->run_in_cgroup, cgroup_base(), cg_rel, sizeof cg_rel)) {
        const char *name = service_record_get_name(&sr->base);
        int left = cgroup_service_group_leave(CGROUP_FS_ROOT, cg_rel, name);
        /* Leaving the group behind is allowed (something of the service is still inside it), but
         * it is the only evidence the daemon ever gets that the group outlived the service: the
         * next start reuses it and its processes are killed with that launch on force-stop. One
         * line here is what makes that visible instead of inferred. */
        if (left > 0) {
            log_parts(DLOG_DEBUG, name, ": service cgroup kept after stop: ", strerror(left),
                    nullptr);
        }
        else if (left < 0) {
            log_parts(DLOG_DEBUG, name, ": could not remove the service cgroup: ",
                    strerror(-left), nullptr);
        }
    }
    sr->cgroup_group_owned = false;
}
#endif

/* The service's child terminated. */
static void service_child_status_change(base_process_service_t *sr, proc_status_t status)
{
    sr->pid = -1;
    sr->exit_status = status;

    proc_child_watch_stop(&sr->child_listener);

#if SUPPORT_CGROUPS
    /* The record may be restarted, which re-creates the group; between the two the directory
     * would otherwise sit there empty for the lifetime of the daemon. */
    cgroup_release_own_group(sr);
#endif

    if (sr->base.waiting_for_execstat) {
        /* The process is gone but its exec() status has not been read yet, and that pending
         * status is what decides whether the start succeeded; there is nothing left for the
         * start timer to measure. Upstream stops this timer inside handle_exit_status()
         * (6d715d4, guarded by stop_pid == -1 so a running stop command keeps its stop
         * timeout), but that code does not run when the early return below is taken. Left
         * armed, an expiry in the gap sees pid == -1 with the record still STARTING and
         * launches the process again - running a scripted service's script a second time. */
        if (sr->waiting_stopstart_timer && bps_pending_stop_pid(sr) == -1) {
            proc_timer_stop(&sr->process_timer);
            sr->waiting_stopstart_timer = false;
        }
        return;
    }

    bps_handle_exit_status(sr);
    service_set_process_queues(sr->base.services);
}

/* The stop command's child terminated. */
static void stop_child_status_change(process_service_t *sr, proc_status_t status)
{
    sr->stop_pid = -1;
    sr->stop_status = status;
    proc_child_watch_stop(&sr->stop_watcher);

#if SUPPORT_CGROUPS
    /* Last chance to drop the group: the main process may already be gone, in which case the
     * attempt at its exit found the stop command still inside. */
    if (sr->base.pid <= 0) cgroup_release_own_group(&sr->base);
#endif

    if (sr->base.base.waiting_for_execstat) {
        return;
    }

    process_service_handle_stop_exit(sr);
    service_set_process_queues(sr->base.base.services);
}

/* Close and deregister the log output pipe shared by the failure paths below. */
static void log_output_close(base_process_service_t *service, int fd)
{
    proc_fd_watch_deregister(&service->log_output_listener);
    bp_close(fd);
    bp_close(service->log_output_fd);
    service->log_input_fd = -1;
    service->log_output_fd = -1;
}

/* The service's log output pipe became readable. */
static void log_output_event(base_process_service_t *service, int fd)
{
    if (service->log_buf_size >= service->log_buf_max) {
        char buf[1024];
        int r = (int)bp_read(fd, buf, 1024);
        if (r == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }
            log_parts(DLOG_WARN, "Service ", service_record_get_name(&service->base),
                    " output not readable: ", strerror(errno), nullptr);
            log_output_close(service, fd);
            return;
        }
        if (r == 0) {
            log_output_close(service, fd);
            return;
        }
        return;
    }

    size_t max_read = DINIT_MAX(service->log_buf_max / 8, 256u);
    if (max_read > service->log_buf_max - service->log_buf_size) {
        max_read = service->log_buf_max - service->log_buf_size;
    }

    unsigned new_size = service->log_buf_size + (unsigned)max_read;
    if (!base_process_service_ensure_log_buffer_backing(service, new_size)) {
        proc_fd_watch_deregister(&service->log_output_listener);
        bp_close(fd);
        bp_close(service->log_output_fd);
        service->log_input_fd = -1;
        service->log_output_fd = -1;
        return;
    }

    max_read = service->log_buffer.count - service->log_buf_size;

    int r = (int)bp_read(fd, (char *)service->log_buffer.data + service->log_buf_size, max_read);
    if (r == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return;
        }
        log_parts(DLOG_WARN, "Service ", service_record_get_name(&service->base),
                " output not readable: ", strerror(errno), nullptr);
        log_output_close(service, fd);
        return;
    }

    if (r == 0) {
        log_output_close(service, fd);
        return;
    }

    service->log_buf_size += (unsigned)r;
}

/* ========================================================================
 * base_process_service implementation
 * ======================================================================== */

bool base_process_service_init(base_process_service_t *bps, service_set_t *sset, const char *name,
        service_type_t record_type, ha_string_t *command,
        const setting_part_position_t *command_offsets,
        const prelim_dep_t *deplist, size_t deplist_count)
{
    /* A record without its dependencies would start before the services it depends on; a record
     * without its name cannot be looked up at all. Neither is recoverable later, so fail here and
     * let the loader drop the service (and report it) instead of building a half-record. */
    if (!service_record_init_with_deps(&bps->base, sset, name, record_type, deplist, deplist_count)) {
        /* Nothing else in bps is initialised yet, so the caller may only free() the shell; it
         * must not run the destructor (see the note in create_service_from_settings()). */
        return false;
    }
    bps->base.vtable = &base_process_service_vtable;

    ha_string_init(&bps->program_name);
    bps->exec_arg_parts = nullptr;
    ha_string_init(&bps->stop_command);
    bps->stop_arg_parts = nullptr;
    bps->working_dir = nullptr;
    bps->env_file = nullptr;
    bps->setup_incomplete = false;

    bps->log_type = LT_NONE;
    bps->logfile = nullptr;
    bps->logfile_perms = 0;
    bps->logfile_uid = (uid_t)-1;
    bps->logfile_gid = (gid_t)-1;
    bps->log_buf_max = 0;
    bps->log_buf_size = 0;
    dvec_init(&bps->log_buffer, 1);

    bps->nice_is_set = false;
    bps->nice = 0;

#if SUPPORT_IOPRIO
    bps->ioprio = -1;
#endif

#if SUPPORT_OOM_ADJ
    bps->oom_adj_is_set = false;
    bps->oom_adj = 0;
#endif

    dvec_init(&bps->rlimits, sizeof(service_rlimits_t));

#if SUPPORT_CAPABILITIES
    bps->cap_iab = nullptr;
    bps->secbits = 0;
#endif
    bps->base.onstart_flags.no_new_privs = false;

#if SUPPORT_CGROUPS
    bps->run_in_cgroup = nullptr;
    bps->cgroup_group_owned = false;
#endif

    bps->child_listener.id = DINIT_WATCHER_INVALID;
    bps->child_listener.service = bps;
    bps->child_status_listener.id = DINIT_WATCHER_INVALID;
    bps->child_status_listener.service = bps;
    bps->child_status_listener.cb = child_status_fd_callback;
    bps->process_timer.id = DINIT_WATCHER_INVALID;
    bps->process_timer.service = bps;
    bps->log_output_listener.id = DINIT_WATCHER_INVALID;
    bps->log_output_listener.service = bps;
    bps->log_output_listener.cb = log_output_fd_callback;
    dinit_timeval_set(&bps->last_start_time, 0, 0);

    dinit_timeval_set(&bps->restart_interval_time, 0, 0);
    bps->restart_interval_count = 0;

    dinit_timeval_set(&bps->restart_interval, 10, 0);
    bps->max_restart_interval_count = 3;
    dinit_timeval_set(&bps->restart_delay, 0, 0);

    dinit_timeval_set(&bps->stop_timeout, 10, 0);
    dinit_timeval_set(&bps->start_timeout, 60, 0);

    bps->run_as_uid = (uid_t)-1;
    bps->run_as_gid = (gid_t)-1;
    bps->force_notification_fd = -1;
    bps->notification_var = nullptr;

    bps->pid = -1;
    proc_status_init_empty(&bps->exit_status);
    bps->socket_fd = -1;
    bps->notification_fd = -1;
    bps->log_output_fd = -1;
    bps->log_input_fd = -1;

    bps->waiting_restart_timer = false;
    bps->waiting_stopstart_timer = false;
    bps->reserved_child_watch = false;
    bps->tracking_child = false;

    bps->exec_err_info.stage = ES_ARRANGE_FDS;
    bps->exec_err_info.st_errno = 0;

    if (command != nullptr) {
        /* setup_incomplete is what the loader turns into an out-of-memory load failure, so a
         * missing argv is reported there instead of surfacing as a child that dies before
         * exec'ing. The setter itself cannot fail, so the failure of separate_args() is the
         * only thing to check here. */
        const char **cmd_parts = separate_args(command, command_offsets);
        if (cmd_parts == nullptr) {
            bps->setup_incomplete = true;
        }
        else {
            base_process_service_set_command(bps, command, cmd_parts);
        }
    }

    proc_timer_add(&bps->process_timer);
    return true;
}

void base_process_service_destroy(base_process_service_t *bps)
{
    if (bps->reserved_child_watch) {
        proc_child_watch_deregister(&bps->child_listener);
    }
    proc_timer_stop(&bps->process_timer);
    base_process_service_set_log_mode(bps, LT_NONE);

    ha_string_free(&bps->program_name);
    free(bps->exec_arg_parts);
    ha_string_free(&bps->stop_command);
    free(bps->stop_arg_parts);
    free(bps->working_dir);
    free(bps->env_file);
    free(bps->logfile);
    dvec_free(&bps->log_buffer);
    dvec_free(&bps->rlimits);
#if SUPPORT_CAPABILITIES
    if (bps->cap_iab) cap_free(bps->cap_iab);
#endif
#if SUPPORT_CGROUPS
    free(bps->run_in_cgroup);
#endif
    free(bps->notification_var);

    service_record_destroy(&bps->base);
}

/* Cannot fail: the argument vector is already built, and the record keeps its previous one
 * until the assignment below. A null array means the caller ignored a separate_args()
 * failure, so nothing is committed - the record keeps a argv that still works instead of
 * being left with NULL. This is a plain "do nothing" rather than an assert: an init system
 * that aborts is worse than one that drops a caller's mistake on the floor, and the caller
 * contract ("build the vector first, then hand it over") is stated in the header. */
void base_process_service_set_command(base_process_service_t *bps, ha_string_t *command,
        const char **command_parts)
{
    if (command_parts == nullptr) {
        return;
    }
    ha_string_free(&bps->program_name);
    bps->program_name = *command;
    ha_string_init(command);

    free(bps->exec_arg_parts);
    bps->exec_arg_parts = command_parts;
}

/* Same contract as set_command(): build the vector first (separate_args(), at the call site),
 * then hand it over; nothing here can fail. */
void base_process_service_set_stop_command(base_process_service_t *bps, ha_string_t *command,
        const char **stop_command_parts)
{
    ha_string_free(&bps->stop_command);
    free(bps->stop_arg_parts);
    bps->stop_arg_parts = stop_command_parts;
    if (stop_command_parts == nullptr) {
        /* No stop command: the service is stopped with the termination signal alone. Clearing
         * here (rather than returning) is what lets a reload of a description that dropped
         * `stop-command` actually drop it. */
        if (command != nullptr) {
            ha_string_init(command);
        }
        return;
    }
    bps->stop_command = *command;
    ha_string_init(command);
}

void base_process_service_set_logfile_details(base_process_service_t *bps, char *logfile,
        int logfile_perms, uid_t logfile_uid, gid_t logfile_gid)
{
    free(bps->logfile);
    bps->logfile = logfile;
    bps->logfile_perms = logfile_perms;
    bps->logfile_uid = logfile_uid;
    bps->logfile_gid = logfile_gid;
}

void base_process_service_set_log_mode(base_process_service_t *bps, log_type_id_t log_type)
{
    if (bps->log_type == log_type) return;

    if (bps->log_output_fd != -1) {
        if (bps->log_type == LT_BUFFER) {
            proc_fd_watch_deregister(&bps->log_output_listener);
        }
        if (log_type != LT_BUFFER && log_type != LT_PIPE) {
            bp_close(bps->log_output_fd);
            bp_close(bps->log_input_fd);
            bps->log_output_fd = -1;
            bps->log_input_fd = -1;
        }
    }
    bps->log_type = log_type;
}

log_type_id_t base_process_service_get_log_mode(const base_process_service_t *bps)
{
    return bps->log_type;
}

void base_process_service_set_output_pipe_fds(base_process_service_t *bps, int read_fd, int write_fd)
{
    bps->log_input_fd = read_fd;
    bps->log_output_fd = write_fd;
}

void base_process_service_transfer_output_pipe(base_process_service_t *bps, int *read_fd, int *write_fd)
{
    *read_fd = bps->log_input_fd;
    *write_fd = bps->log_output_fd;
    if (bps->log_type == LT_BUFFER && bps->log_output_fd != -1) {
        proc_fd_watch_deregister(&bps->log_output_listener);
    }
    bps->log_input_fd = -1;
    bps->log_output_fd = -1;
}

void base_process_service_transfer_output_pipe_vt(service_record_t *svc, int *read_fd, int *write_fd)
{
    base_process_service_transfer_output_pipe((base_process_service_t *)svc, read_fd, write_fd);
}

int base_process_service_get_output_pipe_fd(base_process_service_t *bps)
{
    if (bps->log_input_fd != -1) {
        return bps->log_input_fd;
    }

    int pipefds[2];
    if (bp_sys_pipe2(pipefds, O_CLOEXEC) == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": Can't open output pipe: ", strerror(errno), nullptr);
        return -1;
    }
    bps->log_input_fd = pipefds[0];
    bps->log_output_fd = pipefds[1];
    return bps->log_input_fd;
}

int base_process_service_get_output_pipe_fd_vt(service_record_t *svc)
{
    return base_process_service_get_output_pipe_fd((base_process_service_t *)svc);
}

void base_process_service_get_log_buffer(base_process_service_t *bps, const char **out_data,
        unsigned *out_len)
{
    *out_data = (const char *)bps->log_buffer.data;
    *out_len = bps->log_buf_size;
}

void base_process_service_clear_log_buffer(base_process_service_t *bps)
{
    dvec_free(&bps->log_buffer);
    dvec_init(&bps->log_buffer, 1);
    bps->log_buf_size = 0;
}

void base_process_service_set_env_file(base_process_service_t *bps, char *env_file_p)
{
    /* Takes ownership of the path, like every other string setting here (working-dir,
     * notification-var, logfile, run-in-cgroup). The loader hands over the string it parsed, so
     * this performs no allocation - which is what makes a reload unable to fail here. The
     * previous version copied, and a failed copy left the record with no env-file at all while
     * the reload that caused it still reported success. A NULL argument clears the setting: a
     * reload of a description that dropped `env-file` has to drop the old path too. */
    free(bps->env_file);
    bps->env_file = env_file_p;
}

#if SUPPORT_CGROUPS
void base_process_service_set_cgroup(base_process_service_t *bps, char *run_in_cgroup_p)
{
    free(bps->run_in_cgroup);
    bps->run_in_cgroup = run_in_cgroup_p;
}
#endif

#if SUPPORT_CAPABILITIES
void base_process_service_set_cap(base_process_service_t *bps, cap_iab_t iab,
        unsigned int sbits)
{
    if (bps->cap_iab) cap_free(bps->cap_iab);
    bps->cap_iab = iab;
    bps->secbits = sbits;
}
#endif

void base_process_service_set_nice(base_process_service_t *bps, int nice_v, bool is_set)
{
    bps->nice_is_set = is_set;
    bps->nice = nice_v;
}

#if SUPPORT_IOPRIO
#endif

#if SUPPORT_OOM_ADJ
void base_process_service_set_oom_adj(base_process_service_t *bps, short oom_adj_v, bool is_set)
{
    bps->oom_adj_is_set = is_set;
    bps->oom_adj = oom_adj_v;
}
#endif

void base_process_service_set_rlimits(base_process_service_t *bps, dinit_vector_t *rlimits_p)
{
    dvec_free(&bps->rlimits);
    bps->rlimits = *rlimits_p;
    dvec_init(rlimits_p, sizeof(service_rlimits_t));
}

void base_process_service_set_restart_interval(base_process_service_t *bps,
        const struct timespec *interval, int max_restarts)
{
    dinit_timeval_from_timespec(&bps->restart_interval, interval);
    bps->max_restart_interval_count = max_restarts;
}

void base_process_service_set_restart_delay(base_process_service_t *bps,
        const struct timespec *delay)
{
    dinit_timeval_from_timespec(&bps->restart_delay, delay);
}

void base_process_service_set_stop_timeout(base_process_service_t *bps,
        const struct timespec *timeout)
{
    dinit_timeval_from_timespec(&bps->stop_timeout, timeout);
}

void base_process_service_set_start_timeout(base_process_service_t *bps,
        const struct timespec *timeout)
{
    dinit_timeval_from_timespec(&bps->start_timeout, timeout);
}

void base_process_service_set_working_dir(base_process_service_t *bps, char *working_dir_p)
{
    free(bps->working_dir);
    bps->working_dir = working_dir_p;
}

void base_process_service_set_notification_fd(base_process_service_t *bps, int fd)
{
    bps->force_notification_fd = fd;
}

void base_process_service_set_notification_var(base_process_service_t *bps, char *varname)
{
    free(bps->notification_var);
    bps->notification_var = varname;
}

const char *const *base_process_service_get_exec_arg_parts(const base_process_service_t *bps)
{
    return bps->exec_arg_parts;
}

run_proc_err_t base_process_service_get_exec_err_info(const base_process_service_t *bps)
{
    return bps->exec_err_info;
}

bool base_process_service_ensure_log_buffer_backing(base_process_service_t *bps, unsigned new_size)
{
    if (bps->log_buffer.count < new_size) {
        if (bps->log_buffer.capacity < new_size) {
            /* Doubling was done in `unsigned`, so a capacity above UINT_MAX/2 wrapped to a tiny
             * value; do it in size_t with the shared checked helper and fall back to the
             * requested size if it cannot be doubled. */
            size_t new_capacity = new_size;
            size_t doubled;
            if (dinit_grow_capacity(bps->log_buffer.capacity, 1, 1, &doubled)
                    && doubled > new_capacity) {
                new_capacity = doubled;
            }
            if (new_capacity > bps->log_buf_max) new_capacity = bps->log_buf_max;
            if (!dvec_reserve(&bps->log_buffer, new_capacity)) {
                log_parts(DLOG_WARN, service_record_get_name(&bps->base),
                        ": cannot increase log buffer; out-of-memory", nullptr);
                return false;
            }
        }
        if (!dvec_resize(&bps->log_buffer, new_size)) {
            log_parts(DLOG_WARN, service_record_get_name(&bps->base),
                    ": cannot increase log buffer; out-of-memory", nullptr);
            return false;
        }
    }
    return true;
}

bool base_process_service_open_socket(base_process_service_t *bps)
{
    if (bps->base.socket_path == nullptr || bps->base.socket_path[0] == '\0'
            || bps->socket_fd != -1) {
        return true;
    }

    const char *saddrname = bps->base.socket_path;

    struct stat stat_buf;
    if (stat(saddrname, &stat_buf) == 0) {
        if ((stat_buf.st_mode & S_IFSOCK) == 0) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": activation socket file exists (and is not a socket)", nullptr);
            return false;
        }
    }
    else if (errno != ENOENT) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error checking activation socket: ", strerror(errno), nullptr);
        return false;
    }

    unlink(saddrname);

    size_t sockaddr_size = offsetof(struct sockaddr_un, sun_path) + strlen(saddrname) + 1;
    _cleanup_free_ struct sockaddr_un *name = (struct sockaddr_un *)malloc(sockaddr_size);
    if (name == nullptr) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": opening activation socket: out of memory", nullptr);
        return false;
    }

    name->sun_family = AF_UNIX;
    strcpy(name->sun_path, saddrname);

    _cleanup_bp_fd_ int sockfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sockfd == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error creating activation socket: ", strerror(errno), nullptr);
        return false;
    }

    if (bind(sockfd, (struct sockaddr *)name, (socklen_t)sockaddr_size) == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error binding activation socket: ", strerror(errno), nullptr);
        return false;
    }

    if (chown(saddrname, bps->base.socket_uid, bps->base.socket_gid)) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": error setting activation socket owner/group: ", strerror(errno), nullptr);
        return false;
    }

    if (chmod(saddrname, (mode_t)bps->base.socket_perms) == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": Error setting activation socket permissions: ", strerror(errno), nullptr);
        return false;
    }

    if (listen(sockfd, 128) == -1) {
        log_parts(DLOG_ERROR, ": error listening on activation socket: ", strerror(errno), nullptr);
        return false;
    }

    bps->socket_fd = sockfd;
    sockfd = -1;   /* ownership transferred to bps->socket_fd */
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
#if SUPPORT_CGROUPS
/* Parents whose "was this used by another dinit?" question has already been asked once in this
 * daemon's lifetime. Asking per service would repeat the same warning for every service that
 * shares a parent, and the answer only changes if a second daemon appears, which no amount of
 * asking would catch anyway. */
static char cgroup_checked_parents[16][128];

static bool cgroup_parent_already_checked(const char *rel)
{
    for (size_t i = 0; i < sizeof cgroup_checked_parents / sizeof cgroup_checked_parents[0]; i++) {
        if (cgroup_checked_parents[i][0] == '\0') return false;
        if (strcmp(cgroup_checked_parents[i], rel) == 0) return true;
    }
    /* Table full: stop recording, and stop warning. A repeated warning is worse than a missed one. */
    return true;
}

static void cgroup_parent_mark_checked(const char *rel)
{
    for (size_t i = 0; i < sizeof cgroup_checked_parents / sizeof cgroup_checked_parents[0]; i++) {
        if (cgroup_checked_parents[i][0] == '\0') {
            size_t len = strlen(rel);
            if (len >= sizeof cgroup_checked_parents[i]) len = sizeof cgroup_checked_parents[i] - 1;
            memcpy(cgroup_checked_parents[i], rel, len);
            cgroup_checked_parents[i][len] = '\0';
            return;
        }
    }
}

/* Warn once per parent group when it already holds dinit-created groups before this daemon put
 * any there. Two readings, and the message says both: a leftover from a daemon that was killed
 * outright (the groups are adopted and killed with the service, which is what we want), or a
 * second dinit sharing the parent - the configuration mistake systemd cannot make, because it
 * owns the whole hierarchy. Nothing in a cgroup directory can record an owner, so this is as far
 * as the check can go. */
static void cgroup_warn_if_parent_shared(const char *cg_rel, const char *service_name)
{
    if (cgroup_parent_already_checked(cg_rel)) return;
    cgroup_parent_mark_checked(cg_rel);

    char first[128];
    int count = cgroup_parent_dinit_groups(CGROUP_FS_ROOT, cg_rel, first, sizeof first);
    if (count <= 0) return;

    log_msg_begin(DLOG_WARN, service_name);
    log_msg_part(": the cgroup parent '");
    log_msg_part(cg_rel);
    log_msg_part("' already holds ");
    log_msg_part_int(count);
    log_msg_part(" group(s) created by a dinit, first '");
    log_msg_part(first);
    log_msg_part("'. If this is a leftover from a daemon that was killed it is adopted and removed "
            "with the service; if another dinit shares this parent group, force-stops may reach "
            "its services. Give each daemon its own parent cgroup.");
    log_msg_end(nullptr);
}

/* Resolve where this service's children attach: the per-service group when it is ours, the
 * configured group otherwise. `buf` has to outlive the params it is put in. Returns NULL when
 * the service has no cgroup setting or the value cannot be resolved, which is also what the
 * daemon-side entry decides before it forks. */
static const char *cgroup_child_target(const base_process_service_t *bps, char *buf, size_t size)
{
    if (bps->run_in_cgroup == nullptr || bps->run_in_cgroup[0] == '\0') return nullptr;

    char cg_rel[PATH_MAX];
    if (!cgroup_rel_path_resolve(bps->run_in_cgroup, cgroup_base(), cg_rel, sizeof cg_rel)) {
        return nullptr;
    }
    if (bps->cgroup_group_owned) {
        char cg_sub[PATH_MAX];
        if (cgroup_service_subpath(cg_rel, service_record_get_name(&bps->base), cg_sub,
                sizeof cg_sub)) {
            size_t len = strlen(cg_sub);
            if (len + 1 <= size) {
                memcpy(buf, cg_sub, len + 1);
                return buf;
            }
        }
    }
    size_t len = strlen(cg_rel);
    if (len + 1 > size) return nullptr;
    memcpy(buf, cg_rel, len + 1);
    return buf;
}
#endif

static void cgroup_kill_all([[maybe_unused]] base_process_service_t *bps)
{
#if SUPPORT_CGROUPS
    if (bps->run_in_cgroup == nullptr || bps->run_in_cgroup[0] == '\0') return;
    /* Only a group this daemon created is killed. The configured group may be shared with other
     * workloads; killing it would terminate them too. */
    if (!bps->cgroup_group_owned) return;

    char cg_rel[PATH_MAX];
    char cg_sub[PATH_MAX];
    char path[PATH_MAX];
    if (!cgroup_rel_path_resolve(bps->run_in_cgroup, cgroup_base(), cg_rel, sizeof cg_rel)) return;
    if (!cgroup_service_subpath(cg_rel, service_record_get_name(&bps->base), cg_sub, sizeof cg_sub))
        return;

    /* Same resolution as the child-side entry, including a relative path resolved against the
     * daemon's own cgroup and an absolute one taken from the cgroup root. */
    int n = snprintf(path, sizeof path, "%s/%s/cgroup.kill", CGROUP_FS_ROOT, cg_sub);
    if (n < 0 || (size_t)n >= sizeof path) return;

    /* Kernel 5.14 and later: one atomic write, which also catches a process that forks while the
     * kill is in flight. */
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t ignored = write(fd, "1", 1);
        (void)ignored;
        close(fd);
        return;
    }

    /* Older kernels have no cgroup.kill. systemd's cg_kill() falls back to walking the pid list
     * and signalling each entry, repeating the walk until it stops yielding new pids - a single
     * pass loses a process that forked between the read and the kill. The same shape here, bounded
     * so a fork bomb cannot keep the daemon in this loop: the process-group SIGKILL that follows
     * is the backstop, and it covers everything that has not changed its own group. */
    pid_t pids[256];
    for (int pass = 0; pass < 8; pass++) {
        int count = cgroup_service_group_pids(CGROUP_FS_ROOT, cg_rel,
                service_record_get_name(&bps->base), pids, sizeof pids / sizeof pids[0]);
        if (count <= 0) return;

        bool killed_any = false;
        for (int i = 0; i < count; i++) {
            /* Never signal ourselves, and never PID 1 (which cannot be a member of a service
             * group, but a corrupted read must not be able to aim there). */
            if (pids[i] == getpid() || pids[i] <= 1) continue;
            if (kill(pids[i], SIGKILL) == 0 || errno != ESRCH) killed_any = true;
        }
        if (!killed_any) return;
    }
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
    if (bps->base.onstart_flags.signal_process_only) {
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
        log_msg_end(" exceeded allowed stop time; killing.");
        base_process_service_kill_pg(bps, SIGKILL);
    }
}

bool process_service_get_input_fd(base_process_service_t *bps, int *input_fd);

bool base_process_service_get_input_fd(base_process_service_t *bps, int *input_fd)
{
    /* A process-backed service which is the log consumer of another service reads its stdin
     * from that service's output pipe. BGPROCESS embeds process_service_t and has the same
     * `consumer_for` field and the same stdin wiring, which is why upstream applies the
     * relationship to both types. */
    if (service_record_can_consume(&bps->base)) {
        return process_service_get_input_fd(bps, input_fd);
    }
    *input_fd = -1;
    return true;
}

/* Parent-side resources acquired while starting a process service. The destructor
 * mirrors the original out_cs_h ladder; `armed` is set once the status pipe exists
 * (the point after which every failure path must undo partial setup) and cleared on
 * success, when the surviving descriptors and watchers belong to the service. */
typedef struct {
    base_process_service_t *bps;
    bool armed;
    bool child_status_registered;
    bool ready_watcher_registered;
    int pipefd[2];
    int control_socket[2];
    int notify_pipe[2];
    control_conn_t *control_conn;
} start_ps_ctx_t;

static void start_ps_ctx_cleanup(void *p)
{
    start_ps_ctx_t *ctx = (start_ps_ctx_t *)p;
    if (!ctx->armed) return;
    base_process_service_t *bps = ctx->bps;

    if (ctx->child_status_registered) {
        proc_fd_watch_deregister(&bps->child_status_listener);
    }
    if (ctx->ready_watcher_registered) {
        proc_fd_watch_deregister(&((process_service_t *)bps)->readiness_watcher);
    }
    if (ctx->notify_pipe[0] != -1) bp_close(ctx->notify_pipe[0]);
    if (ctx->notify_pipe[1] != -1) bp_close(ctx->notify_pipe[1]);

    if (bps->base.onstart_flags.pass_cs_fd) {
        control_conn_free(ctx->control_conn);
        if (ctx->control_socket[0] != -1) bp_close(ctx->control_socket[0]);
        if (ctx->control_socket[1] != -1) bp_close(ctx->control_socket[1]);
    }

    if (bps->log_input_fd != -1) {
        proc_fd_watch_deregister(&bps->log_output_listener);
        bp_close(bps->log_input_fd);
        bp_close(bps->log_output_fd);
        bps->log_input_fd = -1;
        bps->log_output_fd = -1;
    }

    if (ctx->pipefd[0] != -1) bp_close(ctx->pipefd[0]);
    if (ctx->pipefd[1] != -1) bp_close(ctx->pipefd[1]);
}
#define _cleanup_start_ps_ctx_ c23_cleanup(start_ps_ctx_cleanup) __attribute__((unused))

bool base_process_service_start_ps_process(base_process_service_t *bps, const char *const *args,
        bool on_console)
{
    /* A null argument vector is not "run it with no arguments": it means the argv could not
     * be built (separate_args ran out of memory), and exec'ing with a null argv would run
     * the program with argc == 0 -- looking like success, with the configured arguments
     * silently gone. Refuse the start instead; the caller turns this into a failed start. */
    if (args == nullptr) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't build argument vector (out of memory)", nullptr);
        return false;
    }
    if (bps->setup_incomplete) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": service description could not be fully applied (out of memory)", nullptr);
        return false;
    }

    event_loop_get_time_monotonic(&bps->last_start_time);

    _cleanup_start_ps_ctx_ start_ps_ctx_t ctx = {
        .bps = bps,
        .armed = false,
        .child_status_registered = false,
        .ready_watcher_registered = false,
        .pipefd = {-1, -1},
        .control_socket = {-1, -1},
        .notify_pipe = {-1, -1},
        .control_conn = nullptr,
    };

    if (bp_sys_pipe2(ctx.pipefd, O_CLOEXEC) != 0) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't create status check pipe: ", strerror(errno), nullptr);
        return false;
    }
    ctx.armed = true;

    int input_fd;
    if (!base_process_service_get_input_fd(bps, &input_fd)) {
        return false;
    }

    const char *logfile = bps->logfile;
    if (bps->log_type == LT_LOGFILE || bps->log_type == LT_NONE) {
        if (logfile == nullptr || logfile[0] == '\0') {
            logfile = "/dev/null";
        }
    }
    else {
        if (bps->log_output_fd == -1) {
            int logfd[2];
            if (bp_sys_pipe2(logfd, O_CLOEXEC) != 0) {
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't create output pipe: ", strerror(errno), nullptr);
                return false;
            }
            bps->log_input_fd = logfd[0];
            bps->log_output_fd = logfd[1];
            if (bps->log_type == LT_BUFFER
                    && !proc_fd_watch_add(&bps->log_output_listener, logfd[0], 0 /* IN_EVENTS */)) {
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't watch output pipe: ", strerror(errno), nullptr);
                return false;
            }
        }
    }

    bool have_notify = (bps->notification_var != nullptr && bps->notification_var[0] != '\0')
            || bps->force_notification_fd != -1;

    if (bps->base.onstart_flags.pass_cs_fd) {
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, ctx.control_socket) != 0) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't create control socket: ", strerror(errno), nullptr);
            return false;
        }

        if (!bp_set_cloexec(ctx.control_socket[0])) {
            /* Do not start the service with a descriptor that would survive exec: the child
             * inheriting the daemon's end of the control socket is worse than not starting. */
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't set close-on-exec on the control socket: ", strerror(errno), nullptr);
            return false;
        }

        ctx.control_conn = control_conn_create(dinit_event_loop, bps->base.services, ctx.control_socket[0]);
        if (ctx.control_conn == nullptr) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't launch process; out of memory", nullptr);
            return false;
        }
    }

    if (have_notify) {
        if (bp_sys_pipe2(ctx.notify_pipe, 0) != 0) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't create notification pipe: ", strerror(errno), nullptr);
            return false;
        }

        if (!bp_set_cloexec(ctx.notify_pipe[0])) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't set close-on-exec on the notification pipe: ", strerror(errno), nullptr);
            return false;
        }

        if (bps->base.record_type == ST_PROCESS) {
            process_service_t *ps = (process_service_t *)bps;
            if (!proc_fd_watch_add(&ps->readiness_watcher, ctx.notify_pipe[0], 0 /* IN_EVENTS */)) {
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't watch notification pipe: ", strerror(errno), nullptr);
                return false;
            }
            ctx.ready_watcher_registered = true;
        }
    }

    if (bps->log_type == LT_BUFFER) {
        bool enable_log_watch = true;
        if (bps->log_buf_size > 0) {
            const char *restarting_msg = "\n(dinit: note: service restarted)\n";
            size_t restarting_msg_len = strlen(restarting_msg);
            bool trailing_nl = ((char *)bps->log_buffer.data)[bps->log_buf_size - 1] == '\n';
            if (trailing_nl) {
                restarting_msg++;
                restarting_msg_len--;
            }
            if (bps->log_buf_size + restarting_msg_len >= bps->log_buf_max
                    || !base_process_service_ensure_log_buffer_backing(bps,
                            bps->log_buf_size + (unsigned)restarting_msg_len)) {
                enable_log_watch = false;
            }
            else {
                memcpy((char *)bps->log_buffer.data + bps->log_buf_size, restarting_msg,
                        restarting_msg_len);
                bps->log_buf_size += (unsigned)restarting_msg_len;
            }
        }
        if (enable_log_watch) {
            proc_fd_watch_set_enabled(&bps->log_output_listener, true);
        }
    }

    if (!proc_fd_watch_add(&bps->child_status_listener, ctx.pipefd[0], 0 /* IN_EVENTS */)) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't watch status pipe: ", strerror(errno), nullptr);
        return false;
    }
    ctx.child_status_registered = true;

#if SUPPORT_CGROUPS
    /* Decide the group before forking, so that "this group is ours" is a recorded fact rather
     * than something the child would have to report back, and so that a parent that refuses
     * directory creation is discovered before a process is running in the wrong place. */
    char cg_rel_buf[PATH_MAX];
    char cg_target_buf[PATH_MAX];
    const char *cg_target = nullptr;
    if (bps->run_in_cgroup != nullptr && bps->run_in_cgroup[0] != '\0') {
        if (!cgroup_rel_path_resolve(bps->run_in_cgroup, cgroup_base(), cg_rel_buf,
                sizeof cg_rel_buf)) {
            /* The value names no group this daemon can reach (a ".." component, the cgroup root
             * itself, or no base to resolve a relative value against). Refusing the start here
             * is what the child used to do after the fork; doing it before keeps the reason
             * visible in the parent's log rather than as an exec-stage failure. */
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": unusable run-in-cgroup value '", bps->run_in_cgroup, "'", nullptr);
            return false;
        }
        bool preexisting = false;
        bps->cgroup_group_owned = cgroup_service_group_enter(CGROUP_FS_ROOT, cg_rel_buf,
                service_record_get_name(&bps->base), cg_target_buf, sizeof cg_target_buf,
                &preexisting);
        if (cg_target_buf[0] != '\0') cg_target = cg_target_buf;

        /* Before we put anything of ours in this parent, ask what is already in it. Only when the
         * group had to be created (nothing of this service was there) does the question make
         * sense: on a restart of the same service the group is ours and populated by definition. */
        if (!preexisting) {
            cgroup_warn_if_parent_shared(cg_rel_buf, service_record_get_name(&bps->base));
        }
        else {
            /* Reusing the group is intended (see below), but it also means the previous run's
             * group was never removed - the release path logged the errno that kept it. Say so
             * here too, so the two lines bracket the same event. */
            log_parts(DLOG_DEBUG, service_record_get_name(&bps->base),
                    ": reusing the cgroup an earlier run left behind", nullptr);
        }

        /* A group with this service's name that already has processes in it: either an orphaned
         * service from a daemon that was killed, or another dinit's service with the same name.
         * The processes are killed together with this launch on force-stop, which is the intended
         * behaviour for the first case and the documented hazard for the second. */
        if (preexisting && bps->cgroup_group_owned
                && cgroup_service_group_populated(CGROUP_FS_ROOT, cg_rel_buf,
                        service_record_get_name(&bps->base)) == 1) {
            log_parts(DLOG_WARN, service_record_get_name(&bps->base),
                    ": cgroup group '", cg_target_buf,
                    "' already exists with processes in it; they are treated as this service's",
                    nullptr);
        }
    }
#endif

    pid_t forkpid = bp_fork();
    if (forkpid == -1) {
#if SUPPORT_CGROUPS
        /* Nothing ran in the group; do not leave an empty one behind. */
        if (bps->cgroup_group_owned) {
            const char *name = service_record_get_name(&bps->base);
            int left = cgroup_service_group_leave(CGROUP_FS_ROOT, cg_rel_buf, name);
            if (left != 0) {
                log_parts(DLOG_DEBUG, name, ": cgroup after a failed fork: ", strerror(left < 0 ? -left : left),
                        nullptr);
            }
            bps->cgroup_group_owned = false;
        }
#endif
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": could not fork: ", strerror(errno), nullptr);
        return false;
    }

    if (forkpid == 0) {
        const char *working_dir_c = bps->base.service_dsc_dir;
        if (bps->working_dir != nullptr && bps->working_dir[0] != '\0') {
            working_dir_c = bps->working_dir;
        }

        run_proc_params_t run_params;
        memset(&run_params, 0, sizeof(run_params));
        run_params.args = args;
        run_params.working_dir = working_dir_c;
        run_params.logfile = logfile;
        run_params.wpipefd = ctx.pipefd[1];
        run_params.uid = bps->run_as_uid;
        run_params.gid = bps->run_as_gid;
        run_params.rlimits = (const service_rlimits_t *)bps->rlimits.data;
        run_params.rlimits_count = bps->rlimits.count;
        run_params.on_console = on_console;
        run_params.in_foreground = !bps->base.onstart_flags.shares_console;
        run_params.unmask_sigint = bps->base.onstart_flags.unmask_intr;
        run_params.csfd = ctx.control_socket[1];
        run_params.socket_fd = bps->socket_fd;
        run_params.notify_fd = ctx.notify_pipe[1];
        run_params.force_notify_fd = bps->force_notification_fd;
        run_params.notify_var = bps->notification_var;
        run_params.env_file = bps->env_file;
        run_params.output_fd = bps->log_output_fd;
        run_params.input_fd = input_fd;
        run_params.nice_is_set = bps->nice_is_set;
        run_params.nice = bps->nice;
#if SUPPORT_CGROUPS
        run_params.run_in_cgroup = bps->run_in_cgroup;
        run_params.cgroup_dir = cg_target;
#endif
#if SUPPORT_CAPABILITIES
        run_params.cap_iab = bps->cap_iab;
        run_params.secbits = bps->secbits;
        run_params.no_new_privs = bps->base.onstart_flags.no_new_privs;
#endif
#if SUPPORT_IOPRIO
        run_params.ioprio = bps->ioprio;
#endif
#if SUPPORT_OOM_ADJ
        run_params.oom_adj_is_set = bps->oom_adj_is_set;
        run_params.oom_adj = bps->oom_adj;
#endif
        base_process_service_run_child_proc(bps, &run_params);
        _exit(0);
    }
    else {
        bps->pid = forkpid;
        /* Set the group here as well as in the child (see run_child_proc): between fork and the
         * child's own setpgid(), getpgid() reports the daemon's group, and a kill_pg() issued in
         * that window would signal the daemon and its siblings instead of the service. */
        (void) setpgid(forkpid, forkpid);

        /* Supervise the child: SIGCHLD delivery is turned into a status callback. */
        if (!proc_child_watch_add(&bps->child_listener, bps->pid)) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't watch child process: ", strerror(errno), nullptr);
            /* The child is already running and we would never learn it exited: terminate it
             * here rather than leave an unreaped process behind an untracked service. */
            kill(bps->pid, SIGKILL);
            while (waitpid(bps->pid, nullptr, 0) < 0 && errno == EINTR) {
            }
            bps->pid = -1;
            return false;
        }
        bps->reserved_child_watch = true;
        bps->tracking_child = true;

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
        if (bps->base.record_type == ST_PROCESS) {
            process_service_t *ps = (process_service_t *)bps;
            if ((ps->inittab_id != nullptr && ps->inittab_id[0] != '\0')
                    || (ps->inittab_line != nullptr && ps->inittab_line[0] != '\0')) {
                create_utmp_entry(ps->inittab_id != nullptr ? ps->inittab_id : "",
                        ps->inittab_line != nullptr ? ps->inittab_line : "", bps->pid);
            }
        }
#endif
        if (bps->base.record_type == ST_BGPROCESS) {
            ((bgproc_service_t *)bps)->monitoring_daemon = false;
        }

        bp_close(ctx.pipefd[1]);
        if (ctx.control_socket[1] != -1) bp_close(ctx.control_socket[1]);
        if (ctx.notify_pipe[1] != -1) bp_close(ctx.notify_pipe[1]);
        bps->notification_fd = ctx.notify_pipe[0];
        bps->base.waiting_for_execstat = true;
        /* Transfer the surviving descriptors, watchers and control connection to the
         * service: disarm the cleanup context so it does not undo them. */
        ctx.armed = false;
        return true;
    }
}

bool base_process_service_launch_process(base_process_service_t *bps)
{
    if (!base_process_service_start_ps_process(bps, bps->exec_arg_parts,
            bps->base.have_console || bps->base.onstart_flags.shares_console)) {
        return false;
    }

    if (!dinit_timeval_is_zero(&bps->start_timeout)) {
        if (!proc_timer_arm_rel(&bps->process_timer, &bps->start_timeout)) {
            /* The child is running but its start timeout does not exist, so a service that
             * never signals readiness would stay in STARTING forever. The caller only records
             * the failure -- it does not stop the process -- so kill it here, or the service
             * would be reported stopped while its process keeps running unmanaged. */
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": cannot arm the start timeout; out-of-memory", nullptr);
            base_process_service_kill_pg(bps, SIGKILL);
            return false;
        }
        bps->waiting_stopstart_timer = true;
    }

    return true;
}

bool base_process_service_restart_ps_process(base_process_service_t *bps)
{
    bps->restart_interval_count++;

    dinit_timeval_t current_time;
    event_loop_get_time_monotonic(&current_time);

    dinit_timeval_t tdiff;
    dinit_timeval_sub(&current_time, &bps->last_start_time, &tdiff);

    if (dinit_timeval_leq(&bps->restart_delay, &tdiff)) {
        return base_process_service_launch_process(bps);
    }
    else {
        dinit_timeval_t timeout;
        dinit_timeval_sub(&bps->restart_delay, &tdiff, &timeout);
        if (!proc_timer_arm_rel(&bps->process_timer, &timeout)) {
            /* Without the timer the restart never happens and the service would sit in
             * STARTING. Refuse the restart: the caller treats it as a start failure. */
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": cannot arm the restart delay; out-of-memory", nullptr);
            return false;
        }
        bps->waiting_restart_timer = true;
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
    if (bps->base.stop_reason == SRD_NORMAL) {
        bps->base.stop_reason = SRD_FAILED;
    }

    if (bps->pid != -1) {
        service_record_failed_to_start(&bps->base, false, false);
        bps->base.vtable->bring_down(&bps->base);
    }
    else {
        service_record_failed_to_start(&bps->base, false, true);
    }
}

bool base_process_service_bring_up(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;

    bool start_success;
    if (!base_process_service_open_socket(bps)) {
        start_success = false;
    }
    else if (bps->base.start_kind == SVC_START_AUTO_RESTART) {
        start_success = base_process_service_restart_ps_process(bps);
        if (!start_success) {
            base_process_service_fail_start(bps);
        }
    }
    else {
        bps->restart_interval_count = 0;
        start_success = base_process_service_launch_process(bps);
        bps->restart_interval_time = bps->last_start_time;
    }

    /* bring_up() is the last step of the start sequence and its caller ignores the result, so a
     * failure has to be reported here or the service would stay in STARTING forever (and a
     * dinitctl start would wait for an event that never comes). The auto-restart branch above
     * already reported its own failure, which moved the state out of STARTING. */
    if (!start_success && bps->base.service_state == SS_STARTING) {
        base_process_service_fail_start(bps);
    }

    return start_success;
}

void base_process_service_bring_down(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;

    if (bps->pid != -1) {
        if (bps->base.term_signal != 0) {
            base_process_service_kill_pg(bps, bps->base.term_signal);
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
    return bps->waiting_restart_timer || bps->base.onstart_flags.start_interruptible;
}

bool base_process_service_issue_start_interrupt(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;

    if (bps->waiting_restart_timer) {
        proc_timer_stop(&bps->process_timer);
        bps->waiting_restart_timer = false;
        return true;
    }
    else {
        {
            const char *msg_parts[] = { "Interrupting start of service ",
                    service_record_get_name(svc), " with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        log_msg_part_int(bps->pid);
        log_msg_end(" (with SIGINT).");
        base_process_service_kill_pg(bps, SIGINT);

        if (!dinit_timeval_is_zero(&bps->stop_timeout)) {
            if (!proc_timer_arm_rel(&bps->process_timer, &bps->stop_timeout)) {
                /* No timer means the stop would never escalate. Do what the timeout would
                 * have done, now: the child's exit still arrives through the child watcher,
                 * so the state machine keeps moving. */
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": cannot arm the stop timeout; out-of-memory", nullptr);
                base_process_service_kill_pg(bps, SIGKILL);
            }
            else {
                bps->waiting_stopstart_timer = true;
            }
        }
        else if (bps->waiting_stopstart_timer) {
            proc_timer_stop(&bps->process_timer);
            bps->waiting_stopstart_timer = false;
        }

        service_set_state(svc, SS_STOPPING);
        return false;
    }
}

void base_process_service_becoming_inactive(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;
    if (bps->socket_fd != -1) {
        bp_close(bps->socket_fd);
        bps->socket_fd = -1;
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
    bps->base.stop_reason = SRD_FAILED;
    service_record_unrecoverable_stop(&bps->base);
    if (bps->base.waiting_for_deps && !bps->base.pinned_started) {
        bps->base.waiting_for_deps = false;
        service_set_add_transition_queue(bps->base.services, &bps->base);
    }
}

void base_process_service_timer_expired(base_process_service_t *bps)
{
    bps->waiting_stopstart_timer = false;
    bps->waiting_restart_timer = false;

    if (service_record_get_state(&bps->base) == SS_STOPPING) {
        /* A process service kills its stop command as well as the main process. */
        if (bps->base.record_type == ST_PROCESS || bps->base.record_type == ST_BGPROCESS) {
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
        log_msg_end(" exceeded allowed start time; cancelling.");

        /* process_service overrides start_timed_out(): a start timeout during smooth recovery is
         * an unrecoverable failure rather than an ordinary start failure. */
        if (bps->base.record_type == ST_PROCESS) {
            process_service_t *ps = (process_service_t *)bps;
            if (ps->doing_smooth_recovery) {
                ps->doing_smooth_recovery = false;
                base_process_service_hard_failure(bps);
                service_set_process_queues(bps->base.services);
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
    service_set_process_queues(bps->base.services);
}

void base_process_service_start_timed_out(base_process_service_t *bps)
{
    base_process_service_issue_start_interrupt(&bps->base);
    bps->base.stop_reason = SRD_TIMEDOUT;
    service_record_failed_to_start(&bps->base, false, false);
}

/* ========================================================================
 * run_child_proc - runs in the forked child
 * ======================================================================== */

static int move_reserved_fd(int *fd, int min_fd)
{
    int new_fd = fcntl(*fd, F_DUPFD_CLOEXEC, min_fd);
    if (new_fd != -1) {
        close(*fd);
        *fd = new_fd;
    }
    return new_fd;
}

/* Report a setup/exec failure in the forked child over the status pipe and leave
 * immediately. _exit() never runs cleanup handlers, so this is a plain function
 * rather than a cleanup scope: it must not touch any parent-side state. */
static _Noreturn void child_failure_exit(int wpipefd, const run_proc_err_t *err)
{
    run_proc_err_t msg = *err;
    msg.st_errno = errno;   /* first statement: preserve the caller's errno */
    if (write(wpipefd, &msg, sizeof(msg)) < 0) {
        /* best effort: the parent will see EOF instead of the error code */
    }
    _exit(0);
}

void base_process_service_run_child_proc(base_process_service_t *bps,
        const run_proc_params_t *params)
{
    const char *const *args = params->args;
    const char *working_dir = params->working_dir;
    const char *logfile = params->logfile;
    bool on_console = params->on_console;
    bool nice_is_set = params->nice_is_set;
    int nice = params->nice;
    int wpipefd = params->wpipefd;
    int csfd = params->csfd;
    int notify_fd = params->notify_fd;
    int force_notify_fd = params->force_notify_fd;
    const char *notify_var = params->notify_var;
    uid_t uid = params->uid;
    gid_t gid = params->gid;
    const service_rlimits_t *rlimits = params->rlimits;
    size_t rlimits_count = params->rlimits_count;
    int output_fd = params->output_fd;
#if SUPPORT_CAPABILITIES
    cap_iab_t cap_iab = params->cap_iab;
    unsigned int secbits = (unsigned int)params->secbits;
    bool no_new_privs = params->no_new_privs;
#endif
#if SUPPORT_IOPRIO
    int ioprio = params->ioprio;
#endif
#if SUPPORT_OOM_ADJ
    bool oom_adj_is_set = params->oom_adj_is_set;
    short oom_adj = params->oom_adj;
#endif

    bool do_set_ctty = on_console && (tcgetsid(0) == -1);

    sigset_t sigall_set;
    sigfillset(&sigall_set);
    sigprocmask(SIG_SETMASK, &sigall_set, nullptr);

    char nbuf[32];
    char csenvbuf[32];

    env_map_t proc_env_map;
    env_map_init(&proc_env_map);

    run_proc_err_t err;
    err.stage = ES_ARRANGE_FDS;

    int minfd = (bps->socket_fd == -1) ? 3 : 4;

    if (params->input_fd != -1) {
        if (bp_move_fd(params->input_fd, STDIN_FILENO) != 0) child_failure_exit(wpipefd, &err);
    }

    if (force_notify_fd != -1) {
        if (wpipefd == force_notify_fd) {
            if (move_reserved_fd(&wpipefd, minfd) == -1) child_failure_exit(wpipefd, &err);
        }
        if (csfd == force_notify_fd) {
            if (move_reserved_fd(&csfd, minfd) == -1) child_failure_exit(wpipefd, &err);
        }
        if (bps->socket_fd == force_notify_fd) {
            if (move_reserved_fd(&bps->socket_fd, 0) == -1) child_failure_exit(wpipefd, &err);
        }
        /* The logging pipe's write end is used after this block, when stdout/stderr are wired
         * up. dup2() below closes whatever sits on the target number, so a force_notify_fd that
         * lands on output_fd silently turns the service's log output into notification data.
         * Move it out of the way first; the local variable is what the later setup reads. */
        if (output_fd == force_notify_fd) {
            if (move_reserved_fd(&output_fd, minfd) == -1) child_failure_exit(wpipefd, &err);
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
        if (notify_fd == -1) {
            errno = EBADF;
            child_failure_exit(wpipefd, &err);
        }
        if (notify_fd != force_notify_fd) {
            if (dup2(notify_fd, force_notify_fd) == -1) child_failure_exit(wpipefd, &err);
            close(notify_fd);
            notify_fd = force_notify_fd;
        }
    }

    if (wpipefd < minfd) {
        /* Keep the original descriptor intact until the duplicate succeeds: if fcntl()
         * fails, child_failure_exit() still needs a valid wpipefd to report the error. */
        int new_wpipe = fcntl(wpipefd, F_DUPFD_CLOEXEC, minfd);
        if (new_wpipe == -1) child_failure_exit(wpipefd, &err);
        close(wpipefd);
        wpipefd = new_wpipe;
    }

    if (csfd != -1 && csfd < minfd) {
        csfd = fcntl(csfd, F_DUPFD, minfd);
        if (csfd == -1) child_failure_exit(wpipefd, &err);
    }

    if (notify_fd < minfd && notify_fd != force_notify_fd) {
        notify_fd = fcntl(notify_fd, F_DUPFD, minfd);
        if (notify_fd == -1) child_failure_exit(wpipefd, &err);
    }

    if (notify_var != nullptr && notify_var[0] != '\0') {
        err.stage = ES_SET_NOTIFYFD_VAR;
        int req_sz = (int)strlen(notify_var) + 1 + 12 + 1;
        _cleanup_free_ char *var_str = (char *)malloc((size_t)req_sz);
        if (var_str == nullptr) child_failure_exit(wpipefd, &err);
        char *bp = var_str;
        bp = buf_print_str(bp, notify_var);
        bp = buf_print_char(bp, '=');
        bp = buf_print_int(bp, notify_fd);
        (void)bp;
        /* The variable is how the child reports readiness; a service that starts without
         * it would never be considered ready (or would use a stale fd number). */
        bool var_ok = environment_set_var(&bps->base.service_env, var_str, false);
        if (!var_ok) {
            /* Not a failing system call: environment_set_var() reports allocation failure by
             * returning false, and free() is not obliged to leave errno alone. */
            errno = ENOMEM;
            child_failure_exit(wpipefd, &err);
        }
    }

    if (bps->socket_fd != -1) {
        err.stage = ES_SETUP_ACTIVATION_SOCKET;
        if (bps->socket_fd == 3) {
            /* dup2(3, 3) is a no-op and would leave the socket close-on-exec. */
            if (bp_clear_cloexec(3) == -1) child_failure_exit(wpipefd, &err);
        }
        else {
            if (dup2(bps->socket_fd, 3) == -1) child_failure_exit(wpipefd, &err);
            close(bps->socket_fd);
        }
        char *np = buf_print_str(nbuf, "LISTEN_PID=");
        np = buf_print_int(np, getpid());
        (void)np;
        /* Without these the child either ignores fd 3 or trusts a socket it should not:
         * fail the exec rather than start it with half an activation environment. */
        if (!environment_set_var(&bps->base.service_env, "LISTEN_FDS=1", false)
                || !environment_set_var(&bps->base.service_env, nbuf, false)) {
            errno = ENOMEM;
            child_failure_exit(wpipefd, &err);
        }
    }

    if (csfd != -1) {
        err.stage = ES_SETUP_CONTROL_SOCKET;
        char *bp = buf_print_str(csenvbuf, "DINIT_CS_FD=");
        bp = buf_print_int(bp, csfd);
        (void)bp;
        if (!environment_set_var(&bps->base.service_env, csenvbuf, false)) {
            errno = ENOMEM;
            child_failure_exit(wpipefd, &err);
        }
    }

    err.stage = ES_READ_ENV_FILE;
    proc_env_map = environment_build_from_parent(&bps->base.service_env, &main_env);
    /* A failed build is not an empty environment: exec'ing with it would drop the service's
     * whole configured environment (or, worse, keep a variable it excluded). */
    if (env_map_failed(&proc_env_map)) {
        errno = ENOMEM;
        child_failure_exit(wpipefd, &err);
    }

    if (working_dir != nullptr && working_dir[0] != '\0') {
        err.stage = ES_CHDIR;
        if (chdir(working_dir) == -1) child_failure_exit(wpipefd, &err);
    }

    if (!on_console) {
        int begin = (params->input_fd == -1) ? 0 : 1;
        for (int i = begin; i < 3; i++) {
            if (i != force_notify_fd) close(i);
        }

        err.stage = ES_SETUP_STDINOUTERR;
        if (notify_fd != 0 && params->input_fd == -1
                && bp_move_fd(open("/dev/null", O_RDONLY), 0) != 0) {
            child_failure_exit(wpipefd, &err);
        }

        if (output_fd == -1) {
            output_fd = open(logfile, O_WRONLY | O_CREAT | O_APPEND, S_IRUSR | S_IWUSR);
            if (output_fd == -1) {
                if (bps->log_type == LT_LOGFILE) err.stage = ES_OPEN_LOGFILE;
                child_failure_exit(wpipefd, &err);
            }
            if (bps->log_type == LT_LOGFILE) {
                if (fchown(output_fd, bps->logfile_uid, bps->logfile_gid) == -1) child_failure_exit(wpipefd, &err);
                if (fchmod(output_fd, (mode_t)bps->logfile_perms) == -1) child_failure_exit(wpipefd, &err);
            }
        }
        if (notify_fd != 1) {
            if (bp_move_fd(output_fd, 1) != 0) child_failure_exit(wpipefd, &err);
            if (notify_fd != 2 && dup2(1, 2) != 2) child_failure_exit(wpipefd, &err);
        }
        else if (bp_move_fd(output_fd, 2) != 0) {
            child_failure_exit(wpipefd, &err);
        }

        setsid();
    }
    else {
        if (do_set_ctty) {
            setsid();
            ioctl(0, TIOCSCTTY, 0);
        }
        setpgid(0, 0);
        if (params->in_foreground) {
            tcsetpgrp(0, getpgrp());
        }
    }

    err.stage = ES_SET_RLIMITS;
    for (size_t i = 0; i < rlimits_count; i++) {
        const service_rlimits_t *limit = &rlimits[i];
        struct rlimit setlimits;
        if (!limit->hard_set || !limit->soft_set) {
            if (getrlimit(rlimit_arg(limit->resource_id), &setlimits) != 0) child_failure_exit(wpipefd, &err);
        }
        if (limit->hard_set) setlimits.rlim_max = limit->limits.rlim_max;
        if (limit->soft_set) setlimits.rlim_cur = limit->limits.rlim_cur;
        if (setrlimit(rlimit_arg(limit->resource_id), &setlimits) != 0) child_failure_exit(wpipefd, &err);
    }

    if (nice_is_set) {
        err.stage = ES_SET_PRIO;
        if (nice > 19) nice = 19;
        if (nice < -20) nice = -20;
        if (setpriority(PRIO_PROCESS, (id_t)getpid(), nice) != 0) child_failure_exit(wpipefd, &err);

        int ag_fd = open("/proc/self/autogroup", O_WRONLY);
        if (ag_fd != -1) {
            char nice_out_buf[16];
            char *end_ptr = buf_print_int(nice_out_buf, nice);
            *end_ptr++ = '\n';
            if (write(ag_fd, nice_out_buf, (size_t)(end_ptr - nice_out_buf)) < 0) {
                /* Nothing sensible to do here; the child is about to exec/fail. */
            }
            close(ag_fd);
        }
        else if (errno != ENOENT) child_failure_exit(wpipefd, &err);
    }

#if SUPPORT_IOPRIO
    if (ioprio >= 0) {
        err.stage = ES_SET_PRIO;
        if (syscall(__NR_ioprio_set, 1, (int)getpid(), ioprio) != 0) child_failure_exit(wpipefd, &err);
    }
#endif

#if SUPPORT_OOM_ADJ
    if (oom_adj_is_set) {
        err.stage = ES_SET_PRIO;
        int fd = open("/proc/self/oom_score_adj", O_WRONLY);
        if (fd < 0) child_failure_exit(wpipefd, &err);
        char val_str[16];
        char *end_ptr = buf_print_int(val_str, oom_adj);
        *end_ptr++ = '\n';
        int num_chars = (int)(end_ptr - val_str);
        if (write(fd, val_str, (size_t)num_chars) < 0) {
            close(fd);
            child_failure_exit(wpipefd, &err);
        }
        close(fd);
    }
#endif

#if SUPPORT_CGROUPS
    if (params->run_in_cgroup != nullptr && params->run_in_cgroup[0] != '\0'
            && params->cgroup_dir != nullptr) {
        err.stage = ES_ENTER_CGROUP;

        /* The group is decided before the fork, by the shared helpers: the per-service subgroup
         * when the daemon could create it, the configured group otherwise. Creating it here would
         * mean a leftover directory could not be told apart from one this run made, and only the
         * daemon-side record decides whether cgroup.kill and the removal may touch it. The parent
         * also refuses to start a service whose value cannot be resolved, so a null target never
         * reaches an ordinary launch; for a stop command it only means "not our group to enter",
         * and not entering is the right answer. */
        const char *target = params->cgroup_dir;
        if (!cgroup_path_valid(target)) {
            errno = EINVAL;
            child_failure_exit(wpipefd, &err);
        }

        int cgroup_root_fd = open(CGROUP_FS_ROOT, O_RDONLY | O_DIRECTORY | O_PATH);
        if (cgroup_root_fd == -1) child_failure_exit(wpipefd, &err);

        int target_fd = openat(cgroup_root_fd, target, O_RDONLY | O_DIRECTORY | O_PATH);
        close(cgroup_root_fd);
        if (target_fd == -1) child_failure_exit(wpipefd, &err);

        int cgroup_procs_fd = openat(target_fd, "cgroup.procs", O_WRONLY);
        close(target_fd);
        if (cgroup_procs_fd == -1) child_failure_exit(wpipefd, &err);

        char pidbuf[32];
        char *end_ptr = buf_print_int(pidbuf, getpid());
        *end_ptr++ = '\n';
        int num_chars = (int)(end_ptr - pidbuf);
        if (write(cgroup_procs_fd, pidbuf, (size_t)num_chars) == -1) child_failure_exit(wpipefd, &err);
        close(cgroup_procs_fd);
    }
#endif

    if (uid != (uid_t)-1) {
        err.stage = ES_SET_UIDGID;

#if USE_INITGROUPS
        if (gid != (gid_t)-1) {
            if (setgroups(0, nullptr)) child_failure_exit(wpipefd, &err);
            if (setregid(gid, gid) != 0) child_failure_exit(wpipefd, &err);
        }
        else {
            errno = 0;
            struct passwd *pw = getpwuid(uid);
            if (pw) {
                if (setregid(pw->pw_gid, pw->pw_gid) != 0) child_failure_exit(wpipefd, &err);
                if (initgroups(pw->pw_name, pw->pw_gid) != 0) child_failure_exit(wpipefd, &err);
            }
            else {
                if (errno == 0) errno = ENOENT;
                child_failure_exit(wpipefd, &err);
            }
        }
#else
        if (gid != (gid_t)-1) {
            if (setregid(gid, gid) != 0) child_failure_exit(wpipefd, &err);
        }
#endif

#if SUPPORT_CAPABILITIES
        if (cap_setuid(uid) != 0) child_failure_exit(wpipefd, &err);
#else
        if (setreuid(uid, uid) != 0) child_failure_exit(wpipefd, &err);
#endif
    }

#if SUPPORT_CAPABILITIES
    if (cap_iab) {
        err.stage = ES_SET_CAPS;
        if (cap_iab_set_proc(cap_iab) != 0) child_failure_exit(wpipefd, &err);
    }
    if (secbits) {
        err.stage = ES_SET_CAPS;
        if (cap_set_secbits(secbits) < 0) child_failure_exit(wpipefd, &err);
    }
    if (no_new_privs) {
        err.stage = ES_SET_CAPS;
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) child_failure_exit(wpipefd, &err);
    }
#endif

    {
        sigset_t sigwait_set = orig_signal_mask;
        sigdelset(&sigwait_set, SIGCHLD);
        sigdelset(&sigwait_set, SIGTERM);
        if (on_console && params->in_foreground) {
            if (params->unmask_sigint) {
                sigdelset(&sigwait_set, SIGINT);
            }
            else {
                sigaddset(&sigwait_set, SIGINT);
            }
            sigaddset(&sigwait_set, SIGQUIT);
            sigaddset(&sigwait_set, SIGTSTP);
            sigaddset(&sigwait_set, SIGTTIN);
            sigaddset(&sigwait_set, SIGTTOU);
        }
        sigprocmask(SIG_SETMASK, &sigwait_set, nullptr);
    }

    err.stage = ES_DO_EXEC;
    extern char **environ;
    /* Both POSIX prototypes take non-const pointer arrays although they never write through
     * them; the env list and argv here are const-qualified. Round-trip via uintptr_t. */
    environ = (char **)(uintptr_t)proc_env_map.env_list;
    execvp(args[0], (char *const *)(uintptr_t)args);
    /* execvp only returns on failure (ES_DO_EXEC). */
    child_failure_exit(wpipefd, &err);
}

/* ========================================================================
 * process_service implementation
 * ======================================================================== */

bool process_service_init(process_service_t *ps, service_set_t *sset, const char *name,
        service_type_t s_type, ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count)
{
    if (!base_process_service_init(&ps->base, sset, name, s_type, command, command_offsets,
            depends_p, depends_count)) {
        return false;
    }
    /* bgprocess and process behave the same way throughout; only record_type tells them
     * apart, so they share one table. */
    ps->base.base.vtable = &process_service_vtable;

    ps->reserved_stop_watch = false;
    ps->stop_issued = false;
    ps->stop_pid = -1;
    proc_status_init_empty(&ps->stop_status);
    ps->readiness_watcher.id = DINIT_WATCHER_INVALID;
    ps->readiness_watcher.service = ps;
    ps->readiness_watcher.cb = readiness_fd_callback;
    ps->stop_watcher.id = DINIT_WATCHER_INVALID;
    ps->stop_watcher.service = ps;
    ps->stop_pipe_watcher.id = DINIT_WATCHER_INVALID;
    ps->stop_pipe_watcher.service = ps;
    ps->stop_pipe_watcher.cb = stop_pipe_fd_callback;
    ps->doing_smooth_recovery = false;
    ps->consumer_for = nullptr;
#if USE_UTMPX
    ps->inittab_id = nullptr;
    ps->inittab_line = nullptr;
#endif
    return true;
}

bool process_service_init_default(process_service_t *ps, service_set_t *sset, const char *name,
        ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count)
{
    return process_service_init(ps, sset, name, ST_PROCESS, command, command_offsets,
            depends_p, depends_count);
}

void process_service_destroy(process_service_t *ps)
{
    if (ps->reserved_stop_watch) {
        proc_child_watch_deregister(&ps->stop_watcher);
    }
    if (ps->consumer_for != nullptr) {
        service_record_set_log_consumer(ps->consumer_for, nullptr);
    }
#if USE_UTMPX
    free(ps->inittab_id);
    free(ps->inittab_line);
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
    bps->tracking_child = true;

    service_state_t state = service_record_get_state(&bps->base);
    if (state == SS_STARTING) {
        if (bps->force_notification_fd != -1
                || (bps->notification_var != nullptr && bps->notification_var[0] != '\0')) {
            proc_fd_watch_set_enabled(&ps->readiness_watcher, true);
        }
        else {
            if (bps->waiting_stopstart_timer) {
                proc_timer_stop(&bps->process_timer);
                bps->waiting_stopstart_timer = false;
            }
            service_record_started(&bps->base);
        }
    }
    else if (state == SS_STARTED) {
        if (bps->notification_fd == -1) {
            if (bps->waiting_stopstart_timer) {
                proc_timer_stop(&bps->process_timer);
                bps->waiting_stopstart_timer = false;
            }
            ps->doing_smooth_recovery = false;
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

    bps->base.stop_reason = SRD_TERMINATED;

    if (bps->base.failure_conditions == FC_PROCESS_TERMINATES) {
        bps->base.stop_reason = SRD_TERMINATED_FAILED;
    }
    else if (bps->base.failure_conditions == FC_PROCESS_ERR) {
        if (bps->exit_status.was_signalled) {
            int sig = bps->exit_status.signal_num;
            if (sig != SIGHUP && sig != SIGINT && sig != SIGUSR1 && sig != SIGUSR2 && sig != SIGTERM) {
                bps->base.stop_reason = SRD_TERMINATED_FAILED;
            }
        }
        else {
            if (bps->exit_status.exit_status != 0) {
                bps->base.stop_reason = SRD_TERMINATED_FAILED;
            }
        }
    }

    if (!process_service_check_restart(ps)) {
        bps->base.desired_state = SS_STOPPED;
    }

    /* Honour chain-to before the stop propagates. Doing it afterwards lets a
     * dependency shared with the new target be torn down and re-executed
     * (upstream issue #603). */
    /* Chain only when this exit will not lead to a restart. Testing
     * auto_restart == ARM_NEVER alone is too narrow: with restart=on-failure a
     * clean exit also ends the service, and the late chain-to in
     * service_record_stopped() then runs after the dependency was released
     * (upstream #603 again). Mirror the decision do_stop() makes. */
    bool will_restart = bps->base.desired_state == SS_STARTED
            && !bps->base.pinned_stopped
            && (bps->base.auto_restart == ARM_ALWAYS
                || (bps->base.auto_restart == ARM_ON_FAILURE
                    && (bps->base.stop_reason == SRD_FAILED
                        || bps->base.stop_reason == SRD_DEPFAILED
                        || bps->base.stop_reason == SRD_TERMINATED_FAILED)));

    if (!will_restart && !bps->base.chain_to_issued
            && bps->base.start_on_completion != nullptr
            && bps->base.start_on_completion[0] != '\0'
            && (bps->base.onstart_flags.always_chain
                    || (bps->base.vtable->did_exit_clean(&bps->base)))
            && !service_set_is_shutting_down(bps->base.services)) {
        bps->base.chain_to_issued = true;
        service_record_t *chain_to = service_set_load_service(bps->base.services,
                bps->base.start_on_completion);
        if (chain_to != nullptr) {
            service_record_start(chain_to);
        }
        else {
            log_parts(DLOG_ERROR, "Couldn't chain to service ",
                    bps->base.start_on_completion, ": couldn't load", nullptr);
        }
    }

    bps->base.force_stop = true;
    service_record_do_stop(&bps->base, false);
    service_set_process_queues(bps->base.services);

    if (service_record_get_state(&bps->base) == SS_STOPPING) {
        if (service_record_get_target_state(&bps->base) == SS_STARTED && !bps->base.pinned_stopped) {
            service_record_stopped(&bps->base);
            service_set_process_queues(bps->base.services);
        }
    }
}

void process_service_do_smooth_recovery(process_service_t *ps)
{
    ps->doing_smooth_recovery = true;
    if (!base_process_service_restart_ps_process(&ps->base)) {
        ps->doing_smooth_recovery = false;
        base_process_service_hard_failure(&ps->base);
    }
}

void process_service_handle_exit_status(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    bool did_exit = bps->exit_status.did_exit;
    bool was_signalled = bps->exit_status.was_signalled;
    service_state_t current_state = service_record_get_state(&bps->base);

    if (bps->notification_fd != -1) {
        proc_fd_watch_deregister(&ps->readiness_watcher);
        bp_close(bps->notification_fd);
        bps->notification_fd = -1;
    }

    if (!proc_status_did_exit_clean(&bps->exit_status) && current_state != SS_STOPPING) {
        if (did_exit) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " process terminated with exit code ", nullptr });
            log_msg_end_int(bps->exit_status.exit_status);
        }
        else if (was_signalled) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " terminated due to signal ", nullptr });
            log_msg_end_int(bps->exit_status.signal_num);
        }
    }

    if (bps->waiting_stopstart_timer && ps->stop_pid == -1) {
        proc_timer_stop(&bps->process_timer);
        bps->waiting_stopstart_timer = false;
    }

#if USE_UTMPX
    if ((ps->inittab_id != nullptr && ps->inittab_id[0] != '\0')
            || (ps->inittab_line != nullptr && ps->inittab_line[0] != '\0')) {
        clear_utmp_entry(ps->inittab_id, ps->inittab_line);
    }
#endif

    if (ps->doing_smooth_recovery) {
        base_process_service_hard_failure(bps);
    }
    else if (current_state == SS_STARTING) {
        bps->base.stop_reason = SRD_FAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
    else if (current_state == SS_STOPPING) {
        if (ps->stop_pid == -1) {
            if (!bps->base.waiting_for_deps) {
                if (!bps->base.waiting_for_execstat) {
                    ps->stop_issued = false;
                    service_record_stopped(&bps->base);
                }
            }
            else if (service_record_get_target_state(&bps->base) == SS_STARTED
                    && !bps->base.pinned_stopped) {
                /* We are going down for a restart, but the process died before we signalled
                 * it: that is an unexpected termination, so it counts against the restart
                 * limit like any other. check_restart() clears the target state when the limit
                 * is reached, which makes the stopped() below finish the stop instead of
                 * restarting. (Upstream restarts here without consulting the limit, so it goes
                 * one restart beyond restart-limit-count on this path.) */
                bps->base.stop_reason = SRD_TERMINATED;
                process_service_check_restart(ps);
                service_record_stopped(&bps->base);
            }
        }
    }
    else {
        if (process_service_check_restart(ps) && bps->base.smooth_recovery
                && current_state == SS_STARTED) {
            process_service_do_smooth_recovery(ps);
        }
        else {
            process_service_handle_unexpected_termination(ps);
        }
    }
    service_set_process_queues(bps->base.services);
}

void process_service_exec_failed(process_service_t *ps, run_proc_err_t errcode)
{
    base_process_service_t *bps = &ps->base;

    log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": execution failed - ",
            exec_stage_descriptions[(int)errcode.stage], ": ", strerror(errcode.st_errno), nullptr);

    if (bps->waiting_stopstart_timer) {
        proc_timer_stop(&bps->process_timer);
        bps->waiting_stopstart_timer = false;
    }

    if (bps->notification_fd != -1) {
        proc_fd_watch_deregister(&ps->readiness_watcher);
        bp_close(bps->notification_fd);
        bps->notification_fd = -1;
    }

    if (service_record_get_state(&bps->base) == SS_STARTING) {
        bps->base.stop_reason = SRD_EXECFAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
    else {
        ps->doing_smooth_recovery = false;
        base_process_service_hard_failure(bps);
    }
}

void process_service_bring_down(service_record_t *svc)
{
    process_service_t *ps = (process_service_t *)svc;
    base_process_service_t *bps = &ps->base;

    ps->doing_smooth_recovery = false;
    if (ps->stop_pid != -1 || ps->stop_issued) {
        return;
    }
    if (bps->base.waiting_for_execstat) {
        return;
    }
    else if (bps->pid != -1) {
        bool stop_command_started = false;
        if (bps->stop_command.str_data != nullptr && bps->stop_command.str_len != 0
                && !ps->stop_issued) {
            stop_command_started = process_service_start_stop_process(ps, bps->stop_arg_parts);
            if (!stop_command_started) {
                if (bps->base.term_signal != 0) {
                    base_process_service_kill_pg(bps, bps->base.term_signal);
                }
                else {
                    base_process_service_kill_pg(bps, SIGKILL);
                }
            }
        }
        else if (bps->base.term_signal != 0) {
            base_process_service_kill_pg(bps, bps->base.term_signal);
        }

        if (!stop_command_started) {
            if (ps->stop_pid == -1 && !bps->tracking_child) {
                service_record_stopped(svc);
                return;
            }
        }

        ps->stop_issued = true;

        if (!dinit_timeval_is_zero(&bps->stop_timeout)) {
            if (!proc_timer_arm_rel(&bps->process_timer, &bps->stop_timeout)) {
                /* Escalate immediately rather than leave the service in STOPPING with nothing to
                 * wake it up - and escalate the way the timeout itself would, over both groups.
                 * Killing only the main group leaves a stop command that is still running with
                 * no timer behind it: the record then waits for a child that never exits. */
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": cannot arm the stop timeout; out-of-memory", nullptr);
                process_service_kill_stop_and_main(ps);
            }
            else {
                bps->waiting_stopstart_timer = true;
            }
        }
    }
    else {
        if (bps->waiting_restart_timer) {
            proc_timer_stop(&bps->process_timer);
            bps->waiting_restart_timer = false;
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

    if (ps->stop_pid > 0) {
        pid_t pgid = bp_getpgid(ps->stop_pid);
        if (pgid == -1) {
            pgid = ps->stop_pid;
        }
        /* Same reasoning as in kill_pg(): a stop command that has not reached its own
         * setpgid() yet still belongs to the daemon's group. */
        if (pgid == getpgrp()) {
            bp_kill(ps->stop_pid, SIGKILL);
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
        log_msg_end(" exceeded allowed stop time; killing.");
    }

    if (ps->stop_pid != -1) {
        {
            const char *msg_parts[] = { "Service ", service_record_get_name(&bps->base),
                    " stop command, with pid ", nullptr };
            log_msg_begin_multi(DLOG_WARN, msg_parts);
        }
        /* The stop command's pid, not the service's: the line above names the stop command, and
         * the group that is about to be killed below is derived from this same pid. */
        log_msg_part_int(ps->stop_pid);
        log_msg_end(", exceeded allowed stop time; killing.");
    }

    process_service_kill_stop_and_main(ps);
}

/* The stop-command pipe and its watcher while bringing a service down. */
typedef struct {
    process_service_t *ps;
    bool armed;
    bool watch_registered;
    int pipefd[2];
} stop_cmd_ctx_t;

static void stop_cmd_ctx_cleanup(void *p)
{
    stop_cmd_ctx_t *ctx = (stop_cmd_ctx_t *)p;
    if (!ctx->armed) return;
    if (ctx->watch_registered) {
        proc_fd_watch_deregister(&ctx->ps->stop_pipe_watcher);
    }
    if (ctx->pipefd[0] != -1) bp_close(ctx->pipefd[0]);
    if (ctx->pipefd[1] != -1) bp_close(ctx->pipefd[1]);
}
#define _cleanup_stop_cmd_ctx_ c23_cleanup(stop_cmd_ctx_cleanup) __attribute__((unused))

bool process_service_start_stop_process(process_service_t *ps, const char *const *cmd)
{
    base_process_service_t *bps = &ps->base;

    _cleanup_stop_cmd_ctx_ stop_cmd_ctx_t ctx = {
        .ps = ps,
        .armed = false,
        .watch_registered = false,
        .pipefd = {-1, -1},
    };
    if (bp_sys_pipe2(ctx.pipefd, O_CLOEXEC) != 0) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't create status check pipe (for stop command): ", strerror(errno), nullptr);
        return false;
    }
    ctx.armed = true;

    const char *logfile = bps->logfile;
    if (logfile == nullptr || logfile[0] == '\0') {
        logfile = "/dev/null";
    }

    if (!proc_fd_watch_add(&ps->stop_pipe_watcher, ctx.pipefd[0], 0 /* IN_EVENTS */)) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": can't watch stop pipe: ", strerror(errno), nullptr);
        return false;
    }
    ctx.watch_registered = true;

#if SUPPORT_CGROUPS
    /* The stop command belongs to the same service, so it belongs in the same cgroup: that keeps
     * the group non-empty while it runs, which is what stops the removal in
     * service_child_status_change() from deleting a directory that is still in use. */
    char stop_cg_buf[PATH_MAX];
    const char *stop_cg_target = cgroup_child_target(bps, stop_cg_buf, sizeof stop_cg_buf);
#endif

    pid_t forkpid = bp_fork();
    if (forkpid == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": could not fork (for stop command): ", strerror(errno), nullptr);
        return false;
    }

    ps->reserved_stop_watch = true;

    if (forkpid == 0) {
        close(ctx.pipefd[0]);
        const char *working_dir_c = bps->base.service_dsc_dir;
        if (bps->working_dir != nullptr && bps->working_dir[0] != '\0') {
            working_dir_c = bps->working_dir;
        }

        run_proc_params_t run_params;
        memset(&run_params, 0, sizeof(run_params));
        run_params.args = cmd;
        run_params.working_dir = working_dir_c;
        run_params.logfile = logfile;
        run_params.wpipefd = ctx.pipefd[1];
        run_params.uid = bps->run_as_uid;
        run_params.gid = bps->run_as_gid;
        run_params.rlimits = (const service_rlimits_t *)bps->rlimits.data;
        run_params.rlimits_count = bps->rlimits.count;
        run_params.on_console = false;
        run_params.in_foreground = false;
        run_params.csfd = -1;
        run_params.socket_fd = bps->socket_fd;
        run_params.notify_fd = -1;
        run_params.force_notify_fd = -1;
        run_params.notify_var = nullptr;
        run_params.env_file = bps->env_file;
        run_params.nice_is_set = bps->nice_is_set;
        run_params.nice = bps->nice;
#if SUPPORT_CGROUPS
        run_params.run_in_cgroup = bps->run_in_cgroup;
        run_params.cgroup_dir = stop_cg_target;
#endif
#if SUPPORT_CAPABILITIES
        run_params.cap_iab = bps->cap_iab;
        run_params.secbits = bps->secbits;
        run_params.no_new_privs = bps->base.onstart_flags.no_new_privs;
#endif
#if SUPPORT_IOPRIO
        run_params.ioprio = bps->ioprio;
#endif
#if SUPPORT_OOM_ADJ
        run_params.oom_adj_is_set = bps->oom_adj_is_set;
        run_params.oom_adj = bps->oom_adj;
#endif
        base_process_service_run_child_proc(bps, &run_params);
        _exit(0);
    }
    else {
        ps->stop_pid = forkpid;
        /* Set the group from this side too. The child calls setpgid(0, 0) itself, but only once
         * it runs; until then getpgid() reports the daemon's group and a kill from here would
         * signal the daemon. This call is idempotent with the child's, and failing is expected
         * (EPERM once it has exec'd, ESRCH once it is gone). */
        (void) setpgid(forkpid, forkpid);
        if (!proc_child_watch_add_cb(&ps->stop_watcher, forkpid, stop_child_callback, ps)) {
            log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                    ": can't watch stop process: ", strerror(errno), nullptr);
            ps->stop_pid = -1;
            kill(forkpid, SIGKILL);
            while (waitpid(forkpid, nullptr, 0) < 0 && errno == EINTR) {
            }
            return false;
        }
        bp_close(ctx.pipefd[1]);
        bps->base.waiting_for_execstat = true;
        ctx.armed = false;
        return true;
    }
}

void process_service_handle_stop_exit(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    if (!proc_status_did_exit_clean(&ps->stop_status)) {
        if (ps->stop_status.did_exit) {
            /* Upstream is split here: the base/process path says ERROR "terminated with exit
             * code" (includes/proc-service.h:678) while the scripted and bgproc paths say WARN
             * "failed with exit code" (proc-service.cc:716, 3625-equivalent) -- so this site
             * keeps "terminated" at ERROR. */
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " stop command terminated with exit code ", nullptr });
            log_msg_end_int(ps->stop_status.exit_status);
        }
        else if (ps->stop_status.was_signalled) {
            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " stop command terminated due to signal ", nullptr });
            log_msg_end_int(ps->stop_status.signal_num);
        }
    }

    if (bps->pid == -1 || !bps->tracking_child) {
        ps->stop_issued = false;
        if (bps->waiting_stopstart_timer) {
            bps->waiting_stopstart_timer = false;
            proc_timer_stop(&bps->process_timer);
        }
        service_record_stopped(&bps->base);
    }
}

bool process_service_check_restart(process_service_t *ps)
{
    base_process_service_t *bps = &ps->base;

    if (bps->max_restart_interval_count != 0) {
        dinit_timeval_t current_time;
        event_loop_get_time_monotonic(&current_time);

        dinit_timeval_t int_diff;
        dinit_timeval_sub(&current_time, &bps->restart_interval_time, &int_diff);

        /* Strict: at exactly `restart-interval` upstream starts a new interval and resets the
         * counter, so an inclusive test here inhibited one restart upstream would allow. */
        if (dinit_timeval_lt(&int_diff, &bps->restart_interval)) {
            if (bps->restart_interval_count >= bps->max_restart_interval_count) {
                log_parts(DLOG_ERROR, "Service ", service_record_get_name(&bps->base),
                        " restarting too quickly; stopping.", nullptr);
                bps->base.desired_state = SS_STOPPED;
                return false;
            }
        }
        else {
            bps->restart_interval_time = current_time;
            bps->restart_interval_count = 0;
        }
    }

    return true;
}

bool process_service_bring_up(service_record_t *svc)
{
    process_service_t *ps = (process_service_t *)svc;
    ps->doing_smooth_recovery = false;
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

bool process_service_get_input_fd(base_process_service_t *bps, int *input_fd)
{
    process_service_t *ps = (process_service_t *)bps;
    if (ps->consumer_for == nullptr) {
        *input_fd = -1;
        return true;
    }

    /* consumer_for can be a record of any type - notably a placeholder left behind by
     * an unload, which a consumer loaded before its producer attaches to. Calling the
     * process-specific helper here would reinterpret that record as a
     * base_process_service and read a bogus descriptor out of the wrong field, so
     * dispatch through the vtable as upstream does. */
    int cfd = ps->consumer_for->vtable->get_output_pipe_fd(ps->consumer_for);
    if (cfd == -1) return false;
    *input_fd = cfd;
    return true;
}

void process_service_set_consumer_for(process_service_t *ps, service_record_t *consumed)
{
    ps->consumer_for = consumed;
}


#if USE_UTMPX
void process_service_set_utmp_id(process_service_t *ps, const char *id)
{
    free(ps->inittab_id);
    ps->inittab_id = strdup(id);
    if (ps->inittab_id == nullptr) {
        /* The utmp record is written from this at shutdown; a NULL there is passed on to
         * pututxline's ut_id. Mark the setup incomplete so the start is refused. */
        ps->base.setup_incomplete = true;
    }
}

void process_service_set_utmp_line(process_service_t *ps, const char *line)
{
    free(ps->inittab_line);
    ps->inittab_line = strdup(line);
    if (ps->inittab_line == nullptr) {
        ps->base.setup_incomplete = true;
    }
}


#endif

/* ========================================================================
 * bgproc_service implementation
 * ======================================================================== */

bool bgproc_service_init(bgproc_service_t *bs, service_set_t *sset, const char *name,
        ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count)
{
    bs->pid_file = nullptr;
    if (!process_service_init(&bs->base, sset, name, ST_BGPROCESS, command, command_offsets,
            depends_p, depends_count)) {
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
    free(bs->pid_file);
    bs->pid_file = nullptr;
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

void bgproc_service_exec_failed(bgproc_service_t *bs, run_proc_err_t errcode)
{
    base_process_service_t *bps = &bs->base.base;

    log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": execution failed - ",
            exec_stage_descriptions[(int)errcode.stage], ": ", strerror(errcode.st_errno), nullptr);

    if (bps->waiting_stopstart_timer) {
        proc_timer_stop(&bps->process_timer);
        bps->waiting_stopstart_timer = false;
    }

    if (bs->base.doing_smooth_recovery) {
        bs->base.doing_smooth_recovery = false;
        base_process_service_hard_failure(bps);
    }
    else {
        bps->base.stop_reason = SRD_EXECFAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
}

pid_result_t bgproc_service_read_pid_file(bgproc_service_t *bs, proc_status_t *exit_status)
{
    base_process_service_t *bps = &bs->base.base;
    const char *pid_file_c = bs->pid_file;
    int fd = bp_open(pid_file_c, O_CLOEXEC);
    if (fd == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": read pid file: ",
                strerror(errno), nullptr);
        return PID_RESULT_FAILED;
    }

    char pidbuf[21];
    int r = (int)complete_read(fd, pidbuf, 20);
    if (r < 0) {
        log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                ": could not read from pidfile; ", strerror(errno), nullptr);
        bp_close(fd);
        return PID_RESULT_FAILED;
    }

    bp_close(fd);
    pidbuf[r] = 0;

    bool valid_pid = false;
    errno = 0;
    char *eptr;
    /* Base 10, not base 0: a PID file holds a decimal PID, but base 0 enables
     * integer-literal autodetection, so a zero-padded field such as "01234" would be read as
     * octal (668 decimal) and the wrong process would be supervised. */
    unsigned long long v = strtoull(pidbuf, &eptr, 10);
    if (errno == 0 && eptr != pidbuf) {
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
            valid_pid = true;
        }
    }

    if (valid_pid) {
        siginfo_t child_info;
        child_info.si_pid = 0;
        int waitid_r = bp_waitid(P_PID, (id_t)bps->pid, &child_info, WNOHANG | WEXITED);
        if (waitid_r == -1 && errno == ECHILD) {
            if (bp_kill(bps->pid, 0) == 0 || errno != ESRCH) {
                log_msg_begin_multi(DLOG_WARN, (const char *const[]){ service_record_get_name(&bps->base), ": unable to supervise process with pid ", nullptr });
                log_msg_end_int(bps->pid);
                bps->tracking_child = false;
                bs->monitoring_daemon = true;
                return PID_RESULT_OK;
            }

            log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ service_record_get_name(&bps->base), ": pid read from pidfile (", nullptr });
            log_msg_part_int(bps->pid);
            log_msg_end(") is not valid");
            bps->pid = -1;
            return PID_RESULT_FAILED;
        }
        else if (waitid_r == 0) {
            if (child_info.si_pid != 0) {
                bps->pid = -1;
                proc_status_init_from_siginfo(exit_status, child_info.si_code,
                        child_info.si_status);
                return PID_RESULT_TERMINATED;
            }

            if (!proc_child_watch_add(&bps->child_listener, bps->pid)) {
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": can't watch process from pid file: ", strerror(errno), nullptr);
                bps->pid = -1;
                return PID_RESULT_FAILED;
            }
            bps->tracking_child = true;
            bps->reserved_child_watch = true;
            bs->monitoring_daemon = true;
            return PID_RESULT_OK;
        }
    }

    log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ service_record_get_name(&bps->base), ": pid read from pidfile (", nullptr });
    log_msg_part_int(bps->pid);
    log_msg_end(") is not valid");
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
        bool did_exit = bps->exit_status.did_exit;
        bool was_signalled = bps->exit_status.was_signalled;
        service_state_t current_state = service_record_get_state(&bps->base);

        if (!proc_status_did_exit_clean(&bps->exit_status) && current_state != SS_STOPPING) {
            if (did_exit) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " process terminated with exit code ", nullptr });
                log_msg_end_int(bps->exit_status.exit_status);
            }
            else if (was_signalled) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " terminated due to signal ", nullptr });
                log_msg_end_int(bps->exit_status.signal_num);
            }
        }

        if (bps->waiting_stopstart_timer && ps->stop_pid == -1) {
            proc_timer_stop(&bps->process_timer);
            bps->waiting_stopstart_timer = false;
        }

        if (ps->doing_smooth_recovery) {
            ps->doing_smooth_recovery = false;

            if (current_state == SS_STOPPING) {
                if ((did_exit && bps->exit_status.exit_status != 0)
                        || was_signalled) {
                    base_process_service_hard_failure(bps);
                }
                else {
                    if (bs->pid_file != nullptr && bs->pid_file[0] != '\0') {
                        pid_result_t pid_result = bgproc_service_read_pid_file(bs, &bps->exit_status);

                        if (bps->base.waiting_for_deps) {
                            return;
                        }

                        switch (pid_result) {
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
                service_set_process_queues(bps->base.services);
                return;
            }
            else {
                bool need_stop = false;
                if ((did_exit && bps->exit_status.exit_status != 0)
                        || was_signalled) {
                    need_stop = true;
                }
                else {
                    if (bs->pid_file != nullptr && bs->pid_file[0] != '\0') {
                        pid_result_t pid_result = bgproc_service_read_pid_file(bs, &bps->exit_status);

                        switch (pid_result) {
                        case PID_RESULT_FAILED:
                            need_stop = true;
                            break;
                        case PID_RESULT_TERMINATED:
                            continue;
                        case PID_RESULT_OK:
                            break;
                        }
                    }
                }

                if (need_stop) {
                    base_process_service_hard_failure(bps);
                }

                return;
            }
        }

        if (current_state == SS_STARTING) {
            if (proc_status_did_exit_clean(&bps->exit_status)) {
                pid_result_t pid_result = bgproc_service_read_pid_file(bs, &bps->exit_status);
                switch (pid_result) {
                case PID_RESULT_FAILED:
                    bps->base.stop_reason = SRD_FAILED;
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
                bps->base.stop_reason = SRD_FAILED;
                service_record_failed_to_start(&bps->base, false, true);
            }
        }
        else if (current_state == SS_STOPPING) {
            /* If the launcher exited cleanly while a stop was pending, the daemon it forked may still
             * be running: read the pid file, take over the daemon, and signal it. */
            if (!bs->monitoring_daemon && bs->pid_file != nullptr && bs->pid_file[0] != '\0'
                    && ps->stop_pid == -1 && proc_status_did_exit_clean(&bps->exit_status)) {
                pid_result_t pid_result = bgproc_service_read_pid_file(bs, &bps->exit_status);
                if (pid_result == PID_RESULT_OK) {
                    process_service_bring_down(&bps->base);
                    service_set_process_queues(bps->base.services);
                    return;
                }
                /* Read failed / daemon already gone: nothing to signal, so there is nothing left
                 * to wait for either. Fall through to complete the stop: the record has no
                 * process of its own to produce a later event, and returning here used to leave
                 * it in SS_STOPPING for good. */
            }

            if (ps->stop_pid == -1 && !bps->base.waiting_for_execstat) {
                ps->stop_issued = false;
                service_record_stopped(&bps->base);
            }
        }
        else {
            if (process_service_check_restart(ps) && bps->base.smooth_recovery
                    && current_state == SS_STARTED) {
                process_service_do_smooth_recovery(ps);
            }
            else {
                process_service_handle_unexpected_termination(ps);
            }
        }
        service_set_process_queues(bps->base.services);
        break;
    }
}

void bgproc_service_set_pid_file(bgproc_service_t *bs, char *pid_file)
{
    free(bs->pid_file);
    bs->pid_file = pid_file;
}

/* ========================================================================
 * scripted_service implementation
 * ======================================================================== */

bool scripted_service_init(scripted_service_t *ss, service_set_t *sset, const char *name,
        ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count)
{
    if (!base_process_service_init(&ss->base, sset, name, ST_SCRIPTED, command, command_offsets,
            depends_p, depends_count)) {
        ss->base.base.vtable = &scripted_service_vtable;
        ss->interrupting_start = false;
        ss->has_run = false;
        return false;
    }
    ss->base.base.vtable = &scripted_service_vtable;
    ss->interrupting_start = false;
    ss->has_run = false;
    return true;
}

void scripted_service_exec_succeeded([[maybe_unused]] scripted_service_t *ss)
{
    /* For scripted service, this means the start/stop script will now begin. */
}

void scripted_service_exec_failed(scripted_service_t *ss, run_proc_err_t errcode)
{
    base_process_service_t *bps = &ss->base;

    log_parts(DLOG_ERROR, service_record_get_name(&bps->base), ": execution failed - ",
            exec_stage_descriptions[(int)errcode.stage], ": ", strerror(errcode.st_errno), nullptr);

    service_state_t current_state = service_record_get_state(&bps->base);
    if (current_state == SS_STARTING) {
        bps->base.stop_reason = SRD_EXECFAILED;
        service_record_failed_to_start(&bps->base, false, true);
    }
    else if (current_state == SS_STOPPING) {
        service_record_stopped(&bps->base);
    }
}

void scripted_service_handle_exit_status(scripted_service_t *ss)
{
    base_process_service_t *bps = &ss->base;

    bool did_exit = bps->exit_status.did_exit;
    bool was_signalled = bps->exit_status.was_signalled;
    service_state_t current_state = service_record_get_state(&bps->base);

    if (bps->waiting_stopstart_timer) {
        proc_timer_stop(&bps->process_timer);
        bps->waiting_stopstart_timer = false;
    }

    if (current_state == SS_STOPPING) {
        if (ss->interrupting_start) {
            if (did_exit && bps->exit_status.exit_status != 0) {
                log_msg_begin_multi(DLOG_NOTICE, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " start cancelled; exit code ", nullptr });
                log_msg_end_int(bps->exit_status.exit_status);
                service_record_stopped(&bps->base);
            }
            else {
                if (was_signalled) {
                    log_msg_begin_multi(DLOG_NOTICE, (const char *const[]){ "Service ", service_record_get_name(&bps->base), " start cancelled from signal ", nullptr });
                    log_msg_end_int(bps->exit_status.signal_num);
                }
                base_process_service_bring_down(&bps->base);
            }
            ss->interrupting_start = false;
        }
        else if (proc_status_did_exit_clean(&bps->exit_status)) {
            service_record_stopped(&bps->base);
        }
        else {
            if (did_exit) {
                log_msg_begin_multi(DLOG_WARN, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " stop command failed with exit code ", nullptr });
                log_msg_end_int(bps->exit_status.exit_status);
            }
            else if (was_signalled) {
                log_msg_begin_multi(DLOG_WARN, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " stop command terminated due to signal ", nullptr });
                log_msg_end_int(bps->exit_status.signal_num);
            }
            service_record_stopped(&bps->base);
        }
        service_set_process_queues(bps->base.services);
    }
    else {
        if (proc_status_did_exit_clean(&bps->exit_status)) {
            ss->has_run = true;
            service_record_started(&bps->base);
        }
        else if (was_signalled
                && bps->exit_status.signal_num == SIGINT
                && bps->base.onstart_flags.skippable) {
            bps->base.start_skipped = true;
            service_record_started(&bps->base);
        }
        else {
            if (did_exit) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " command failed with exit code ", nullptr });
                log_msg_end_int(bps->exit_status.exit_status);
            }
            else if (was_signalled) {
                log_msg_begin_multi(DLOG_ERROR, (const char *const[]){ "Service ",
                        service_record_get_name(&bps->base),
                        " command terminated due to signal ", nullptr });
                log_msg_end_int(bps->exit_status.signal_num);
            }
            bps->base.stop_reason = SRD_FAILED;
            service_record_failed_to_start(&bps->base, false, true);
        }
        service_set_process_queues(bps->base.services);
    }
}

void scripted_service_bring_down(service_record_t *svc)
{
    scripted_service_t *ss = (scripted_service_t *)svc;
    base_process_service_t *bps = &ss->base;

    if (bps->pid != -1) {
        return;
    }

    if (bps->stop_command.str_data == nullptr || bps->stop_command.str_len == 0) {
        service_record_stopped(svc);
    }
    else if (!base_process_service_start_ps_process(bps, bps->stop_arg_parts, false)) {
        service_record_stopped(svc);
    }
    else {
        if (!dinit_timeval_is_zero(&bps->stop_timeout)) {
            if (!proc_timer_arm_rel(&bps->process_timer, &bps->stop_timeout)) {
                log_parts(DLOG_ERROR, service_record_get_name(&bps->base),
                        ": cannot arm the stop timeout; out-of-memory", nullptr);
                base_process_service_kill_pg(bps, SIGKILL);
            }
            else {
                bps->waiting_stopstart_timer = true;
            }
        }
    }
}

bool scripted_service_issue_start_interrupt(service_record_t *svc)
{
    scripted_service_t *ss = (scripted_service_t *)svc;
    ss->interrupting_start = !base_process_service_issue_start_interrupt(svc);
    return !ss->interrupting_start;
}

/* ========================================================================
 * Vtable instances
 * ======================================================================== */

static bool base_process_service_did_exit_clean(service_record_t *svc)
{
    base_process_service_t *bps = (base_process_service_t *)svc;
    return proc_status_did_exit_clean(&bps->exit_status);
}

const service_record_vtable_t base_process_service_vtable = {
    .bring_up = base_process_service_bring_up,
    .bring_down = base_process_service_bring_down,
    .can_interrupt_start = base_process_service_can_interrupt_start,
    .issue_start_interrupt = base_process_service_issue_start_interrupt,
    .becoming_inactive = base_process_service_becoming_inactive,
    .get_output_pipe_fd = base_process_service_get_output_pipe_fd_vt,
    .transfer_output_pipe = base_process_service_transfer_output_pipe_vt,
    .get_pid = base_process_service_get_pid,
    .destroy = base_process_service_destroy_vt,
    .did_exit_clean = base_process_service_did_exit_clean,
};

const service_record_vtable_t process_service_vtable = {
    .bring_up = process_service_bring_up,
    .bring_down = process_service_bring_down,
    .can_interrupt_start = process_service_can_interrupt_start,
    .issue_start_interrupt = process_service_issue_start_interrupt,
    .becoming_inactive = process_service_becoming_inactive,
    .get_output_pipe_fd = process_service_get_output_pipe_fd,
    .transfer_output_pipe = process_service_transfer_output_pipe,
    .get_pid = process_service_get_pid,
    .destroy = process_service_destroy_vt,
    .did_exit_clean = base_process_service_did_exit_clean,
};

const service_record_vtable_t bgproc_service_vtable = {
    .bring_up = process_service_bring_up,
    .bring_down = process_service_bring_down,
    .can_interrupt_start = process_service_can_interrupt_start,
    .issue_start_interrupt = process_service_issue_start_interrupt,
    .becoming_inactive = process_service_becoming_inactive,
    .get_output_pipe_fd = process_service_get_output_pipe_fd,
    .transfer_output_pipe = process_service_transfer_output_pipe,
    .get_pid = process_service_get_pid,
    .destroy = bgproc_service_destroy_vt,
    .did_exit_clean = base_process_service_did_exit_clean,
};

const service_record_vtable_t scripted_service_vtable = {
    .bring_up = base_process_service_bring_up,
    .bring_down = scripted_service_bring_down,
    .can_interrupt_start = base_process_service_can_interrupt_start,
    .issue_start_interrupt = scripted_service_issue_start_interrupt,
    .becoming_inactive = base_process_service_becoming_inactive,
    .get_output_pipe_fd = base_process_service_get_output_pipe_fd_vt,
    .transfer_output_pipe = base_process_service_transfer_output_pipe_vt,
    .get_pid = base_process_service_get_pid,
    .destroy = base_process_service_destroy_vt,
    /* Scripted services inherit the exit status of the script, so "the last run exited cleanly"
     * means what it means for any other process-backed record. */
    .did_exit_clean = base_process_service_did_exit_clean,
};
