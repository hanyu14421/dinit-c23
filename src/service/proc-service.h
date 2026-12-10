#ifndef PROC_SERVICE_H
#define PROC_SERVICE_H 1

/* Process-based service records declarations (C23 version).
 *
 * Replaces the C++ base_process_service, process_service, bgproc_service and
 * scripted_service classes from the original proc-service.h / proc-service.cc /
 * baseproc-service.cc / run-child-proc.cc.
 *
 * The shared structs (base_process_service, process_service, etc.) and
 * proc_status_t are defined in service.h.  This header declares constructors,
 * accessors, internal methods and vtable instances.
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted to C23 for the dinit-c23 project.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>

#include <service/service.h>
#include <service/load-service.h>
#include <core/dinit-util.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Argument separation helper
 * ======================================================================== */

/* Given a string and a list of [start,end) pairs for each argument, store a
 * null terminator for each part and return a nullptr-terminated array of
 * pointers to the beginning of each argument.  The returned array is
 * heap-allocated and must be freed by the caller; the pointed-to strings are
 * owned by the ha_string and are invalidated if it is modified. */
const char **separate_args(ha_string_t *s, const setting_part_position_t *arg_indices);

/* ========================================================================
 * base_process_service methods
 * ======================================================================== */

void base_process_service_init(base_process_service_t *bps, service_set_t *sset, const char *name,
        service_type_t record_type, ha_string_t *command,
        const setting_part_position_t *command_offsets,
        const prelim_dep_t *deplist, size_t deplist_count);
void base_process_service_destroy(base_process_service_t *bps);

/* Setters. */
void base_process_service_set_command(base_process_service_t *bps, ha_string_t *command,
        const char **command_parts);
void base_process_service_set_stop_command(base_process_service_t *bps, ha_string_t *command,
        const setting_part_position_t *stop_command_offsets);
void base_process_service_set_stop_command_parts(base_process_service_t *bps, ha_string_t *command,
        const char **stop_command_parts);
void base_process_service_set_logfile_details(base_process_service_t *bps, char *logfile,
        int logfile_perms, uid_t logfile_uid, gid_t logfile_gid);
void base_process_service_set_log_buf_max(base_process_service_t *bps, unsigned max_size);
void base_process_service_set_log_mode(base_process_service_t *bps, log_type_id_t log_type);
log_type_id_t base_process_service_get_log_mode(const base_process_service_t *bps);
void base_process_service_set_output_pipe_fds(base_process_service_t *bps, int read_fd, int write_fd);
void base_process_service_transfer_output_pipe(base_process_service_t *bps, int *read_fd, int *write_fd);
int base_process_service_get_output_pipe_fd(base_process_service_t *bps);
void base_process_service_get_log_buffer(base_process_service_t *bps, const char **out_data,
        unsigned *out_len);
void base_process_service_clear_log_buffer(base_process_service_t *bps);
void base_process_service_set_env_file(base_process_service_t *bps, const char *env_file_p);
#if SUPPORT_CGROUPS
void base_process_service_set_cgroup(base_process_service_t *bps, char *run_in_cgroup_p);
#endif
#if SUPPORT_CAPABILITIES
void base_process_service_set_cap(base_process_service_t *bps, cap_iab_t iab, unsigned int sbits);
#endif
void base_process_service_set_nice(base_process_service_t *bps, int nice_v, bool is_set);
#if SUPPORT_IOPRIO
void base_process_service_set_ioprio(base_process_service_t *bps, int ioprio_v);
#endif
#if SUPPORT_OOM_ADJ
void base_process_service_set_oom_adj(base_process_service_t *bps, short oom_adj_v, bool is_set);
#endif
void base_process_service_set_rlimits(base_process_service_t *bps, dinit_vector_t *rlimits_p);
void base_process_service_set_restart_interval(base_process_service_t *bps,
        const struct timespec *interval, int max_restarts);
void base_process_service_set_restart_delay(base_process_service_t *bps,
        const struct timespec *delay);
void base_process_service_set_stop_timeout(base_process_service_t *bps,
        const struct timespec *timeout);
void base_process_service_set_start_timeout(base_process_service_t *bps,
        const struct timespec *timeout);
void base_process_service_set_extra_termination_signal(base_process_service_t *bps, int signo);
void base_process_service_set_run_as_uid_gid(base_process_service_t *bps, uid_t uid, gid_t gid);
void base_process_service_set_working_dir(base_process_service_t *bps, char *working_dir_p);
void base_process_service_set_notification_fd(base_process_service_t *bps, int fd);
void base_process_service_set_notification_var(base_process_service_t *bps, char *varname);

/* Vtable-compatible methods. */
bool base_process_service_bring_up(service_record_t *svc);
void base_process_service_bring_down(service_record_t *svc);
bool base_process_service_can_interrupt_start(service_record_t *svc);
bool base_process_service_issue_start_interrupt(service_record_t *svc);
void base_process_service_becoming_inactive(service_record_t *svc);
int base_process_service_get_output_pipe_fd_vt(service_record_t *svc);
void base_process_service_transfer_output_pipe_vt(service_record_t *svc, int *read_fd, int *write_fd);
pid_t base_process_service_get_pid(service_record_t *svc);
void base_process_service_destroy_vt(service_record_t *svc);

/* Internal helpers. */
bool base_process_service_get_input_fd(base_process_service_t *bps, int *input_fd);
void base_process_service_kill_with_fire(base_process_service_t *bps);
void base_process_service_kill_pg(base_process_service_t *bps, int signo);
bool base_process_service_open_socket(base_process_service_t *bps);
bool base_process_service_ensure_log_buffer_backing(base_process_service_t *bps, unsigned new_size);

void base_process_service_start_timed_out(base_process_service_t *bps);
void base_process_service_timer_expired(base_process_service_t *bps);
void base_process_service_hard_failure(base_process_service_t *bps);

bool base_process_service_launch_process(base_process_service_t *bps);
bool base_process_service_start_ps_process(base_process_service_t *bps, const char *const *args,
        bool on_console);
bool base_process_service_restart_ps_process(base_process_service_t *bps);

const char *const *base_process_service_get_exec_arg_parts(const base_process_service_t *bps);
run_proc_err_t base_process_service_get_exec_err_info(const base_process_service_t *bps);

/* Vtable provided by base process service methods (used by concrete subclasses). */
extern const service_record_vtable_t base_process_service_vtable;

/* ========================================================================
 * process_service methods
 * ======================================================================== */

struct process_service {
    base_process_service_t base;

    bool reserved_stop_watch : 1;
    bool stop_issued : 1;

    pid_t stop_pid;
    proc_status_t stop_status;

    proc_fd_watcher_t readiness_watcher;
    proc_child_watcher_t stop_watcher;
    proc_fd_watcher_t stop_pipe_watcher;

    bool doing_smooth_recovery;

    service_record_t *consumer_for;

#if USE_UTMPX
    char *inittab_id;
    char *inittab_line;
#endif
};

void process_service_init(process_service_t *ps, service_set_t *sset, const char *name,
        service_type_t s_type, ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count);
void process_service_init_default(process_service_t *ps, service_set_t *sset, const char *name,
        ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count);
void process_service_destroy(process_service_t *ps);

bool process_service_bring_up(service_record_t *svc);
void process_service_bring_down(service_record_t *svc);
bool process_service_can_interrupt_start(service_record_t *svc);
bool process_service_issue_start_interrupt(service_record_t *svc);
void process_service_becoming_inactive(service_record_t *svc);
void process_service_start_timed_out(service_record_t *svc);
int process_service_get_output_pipe_fd(service_record_t *svc);
void process_service_transfer_output_pipe(service_record_t *svc, int *read_fd, int *write_fd);
pid_t process_service_get_pid(service_record_t *svc);
void process_service_destroy_vt(service_record_t *svc);

void process_service_handle_exit_status(process_service_t *ps);
void process_service_exec_failed(process_service_t *ps, run_proc_err_t errcode);
void process_service_exec_succeeded(process_service_t *ps);
void process_service_handle_unexpected_termination(process_service_t *ps);
void process_service_do_smooth_recovery(process_service_t *ps);
bool process_service_start_stop_process(process_service_t *ps, const char *const *cmd);
void process_service_handle_stop_exit(process_service_t *ps);
bool process_service_check_restart(process_service_t *ps);
bool process_service_get_input_fd(base_process_service_t *bps, int *input_fd);
void process_service_kill_with_fire(base_process_service_t *bps);

void process_service_set_consumer_for(process_service_t *ps, service_record_t *consumed);
service_record_t *process_service_get_consumed(const process_service_t *ps);

#if USE_UTMPX
void process_service_set_utmp_id(process_service_t *ps, const char *id);
void process_service_set_utmp_line(process_service_t *ps, const char *line);
const char *process_service_get_utmp_id(const process_service_t *ps);
const char *process_service_get_utmp_line(const process_service_t *ps);
#endif

extern const service_record_vtable_t process_service_vtable;

/* ========================================================================
 * bgproc_service methods
 * ======================================================================== */

struct bgproc_service {
    process_service_t base;
    char *pid_file;
    /* True once the pid file has been read and we are supervising the daemon itself (rather than
     * the launcher which forked it). Needed to tell the two apart when the launcher exits. */
    bool monitoring_daemon;
};

void bgproc_service_init(bgproc_service_t *bs, service_set_t *sset, const char *name,
        ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count);
void bgproc_service_destroy(bgproc_service_t *bs);

void bgproc_service_handle_exit_status(bgproc_service_t *bs);
void bgproc_service_exec_failed(bgproc_service_t *bs, run_proc_err_t errcode);
void bgproc_service_exec_succeeded(bgproc_service_t *bs);
pid_result_t bgproc_service_read_pid_file(bgproc_service_t *bs, proc_status_t *exit_status);

void bgproc_service_set_pid_file(bgproc_service_t *bs, char *pid_file);
const char *bgproc_service_get_pid_file(const bgproc_service_t *bs);

extern const service_record_vtable_t bgproc_service_vtable;

/* ========================================================================
 * scripted_service methods
 * ======================================================================== */

struct scripted_service {
    base_process_service_t base;
    bool interrupting_start;
    bool has_run;
};

void scripted_service_init(scripted_service_t *ss, service_set_t *sset, const char *name,
        ha_string_t *command, const setting_part_position_t *command_offsets,
        const prelim_dep_t *depends_p, size_t depends_count);
void scripted_service_destroy(scripted_service_t *ss);

void scripted_service_handle_exit_status(scripted_service_t *ss);
void scripted_service_exec_failed(scripted_service_t *ss, run_proc_err_t errcode);
void scripted_service_exec_succeeded(scripted_service_t *ss);
bool scripted_service_issue_start_interrupt(service_record_t *svc);
void scripted_service_bring_down(service_record_t *svc);

extern const service_record_vtable_t scripted_service_vtable;

#ifdef __cplusplus
}
#endif

#endif
