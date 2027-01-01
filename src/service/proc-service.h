#ifndef PROC_SERVICE_H
#define PROC_SERVICE_H 1

/* Process-based service records declarations.
 *
 * Covers the base process, process, bgprocess and scripted service types.
 *
 * The shared structs (base_process_service, process_service, etc.) and
 * proc_status_t are defined in service.h.  This header declares constructors,
 * accessors, internal methods and vtable instances.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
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

/* ========================================================================
 * Argument separation helper
 * ======================================================================== */

/* Given a string and a list of [start,end) pairs for each argument, store a
 * null terminator for each part and return a nullptr-terminated array of
 * pointers to the beginning of each argument.  The returned array is
 * heap-allocated and must be freed by the caller; the pointed-to strings are
 * owned by the ha_string and are invalidated if it is modified. */
const char **dc23_disjoin_args(ha_string_t *s, const setting_part_position_t *dc23_arg_indices);

/* ========================================================================
 * base_process_service methods
 * ======================================================================== */

bool base_process_service_init(base_process_service_t *bps, dc23_unit_set_t *sset, const char *name,
        dc23_unit_type_t dc23_entry_type, ha_string_t *dc23_command,
        const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_deplist, size_t deplist_count);
void base_process_service_destroy(base_process_service_t *bps);

/* Setters. Both take an argument vector that separate_args() has already built: a null array
 * means the build failed, and the caller must not call the setter at all. Once an array is in
 * hand the setter cannot fail - it performs a single assignment over the previous value - so
 * it returns nothing and cannot leave the record half-updated. This is what lets the reload
 * path stage every fallible allocation (both argv arrays) before committing either of them. */
void base_process_service_set_command(base_process_service_t *bps, ha_string_t *dc23_command,
        const char **dc23_verb_parts);
void base_process_service_set_stop_command(base_process_service_t *bps, ha_string_t *dc23_command,
        const char **stop_command_parts);
void base_process_service_set_logfile_details(base_process_service_t *bps, char *dc23_logfile,
        int dc23_logfile_perms, uid_t dc23_logfile_uid, gid_t dc23_logfile_gid);
void base_process_service_set_log_mode(base_process_service_t *bps, log_type_id_t dc23_log_type);
log_type_id_t base_process_service_get_log_mode(const base_process_service_t *bps);
void base_process_service_set_output_pipe_fds(base_process_service_t *bps, int read_fd, int write_fd);
void base_process_service_transfer_output_pipe(base_process_service_t *bps, int *read_fd, int *write_fd);
int base_process_service_get_output_pipe_fd(base_process_service_t *bps);
void base_process_service_get_log_buffer(base_process_service_t *bps, const char **out_data,
        unsigned *out_len);
void base_process_service_clear_log_buffer(base_process_service_t *bps);
/* Returns false when the path could not be copied; the previous path is then kept. */
void base_process_service_set_env_file(base_process_service_t *bps, char *dc23_env_file_p);
#if SUPPORT_CGROUPS
void base_process_service_set_cgroup(base_process_service_t *bps, char *dc23_run_in_cgroup_p);
#endif
#if SUPPORT_CAPABILITIES
void base_process_service_set_cap(base_process_service_t *bps, cap_iab_t iab, unsigned int sbits);
#endif
void base_process_service_set_nice(base_process_service_t *bps, int dc23_nice_v, bool dc23_is_set);
#if SUPPORT_IOPRIO
#endif
#if SUPPORT_OOM_ADJ
void base_process_service_set_oom_adj(base_process_service_t *bps, short dc23_oom_adj_v, bool dc23_is_set);
#endif
void base_process_service_set_rlimits(base_process_service_t *bps, dinit_vector_t *dc23_rlimits_p);
void base_process_service_set_restart_interval(base_process_service_t *bps,
        const struct timespec *interval, int dc23_max_restarts);
void base_process_service_set_restart_delay(base_process_service_t *bps,
        const struct timespec *delay);
void base_process_service_set_stop_timeout(base_process_service_t *bps,
        const struct timespec *dc23_timeout);
void base_process_service_set_start_timeout(base_process_service_t *bps,
        const struct timespec *dc23_timeout);
void base_process_service_set_working_dir(base_process_service_t *bps, char *dc23_working_dir_p);
void base_process_service_set_notification_fd(base_process_service_t *bps, int fd);
void base_process_service_set_notification_var(base_process_service_t *bps, char *dc23_varname);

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
bool base_process_service_get_input_fd(base_process_service_t *bps, int *dc23_input_fd);
void base_process_service_kill_with_fire(base_process_service_t *bps);
void base_process_service_kill_pg(base_process_service_t *bps, int signo);
bool base_process_service_open_socket(base_process_service_t *bps);
bool base_process_service_ensure_log_buffer_backing(base_process_service_t *bps, unsigned dc23_new_size);

void base_process_service_start_timed_out(base_process_service_t *bps);
void base_process_service_timer_expired(base_process_service_t *bps);
void base_process_service_hard_failure(base_process_service_t *bps);

bool base_process_service_launch_process(base_process_service_t *bps);
bool base_process_service_start_ps_process(base_process_service_t *bps, const char *const *args,
        bool dc23_on_term);
bool base_process_service_restart_ps_process(base_process_service_t *bps);

const char *const *base_process_service_get_exec_arg_parts(const base_process_service_t *bps);
run_proc_err_t base_process_service_get_exec_err_info(const base_process_service_t *bps);

/* Vtable provided by base process service methods (used by concrete subclasses). */
extern const service_record_vtable_t base_process_service_vtable;

/* ========================================================================
 * process_service methods
 * ======================================================================== */

struct dc23_task_unit {
    base_process_service_t base;

    bool dc23_reserved_stop_watch : 1;
    bool dc23_stop_issued : 1;

    pid_t dc23_stop_pid;
    dc23_task_phase_t dc23_stop_phase;

    proc_fd_watcher_t dc23_readiness_watcher;
    proc_child_watcher_t dc23_stop_watcher;
    proc_fd_watcher_t dc23_stop_pipe_watcher;

    bool dc23_doing_smooth_recovery;

    service_record_t *dc23_consumer_for;

#if USE_UTMPX
    char *dc23_inittab_id;
    char *dc23_inittab_line;
#endif
};

bool process_service_init(process_service_t *ps, dc23_unit_set_t *sset, const char *name,
        dc23_unit_type_t dc23_s_type, ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count);
bool process_service_init_default(process_service_t *ps, dc23_unit_set_t *sset, const char *name,
        ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count);
void process_service_destroy(process_service_t *ps);

bool process_service_bring_up(service_record_t *svc);
void process_service_bring_down(service_record_t *svc);
bool process_service_can_interrupt_start(service_record_t *svc);
bool process_service_issue_start_interrupt(service_record_t *svc);
void process_service_becoming_inactive(service_record_t *svc);
int process_service_get_output_pipe_fd(service_record_t *svc);
void process_service_transfer_output_pipe(service_record_t *svc, int *read_fd, int *write_fd);
pid_t process_service_get_pid(service_record_t *svc);
void process_service_destroy_vt(service_record_t *svc);

void process_service_handle_exit_status(process_service_t *ps);
void process_service_exec_failed(process_service_t *ps, run_proc_err_t dc23_errcode);
void process_service_exec_succeeded(process_service_t *ps);
void process_service_handle_unexpected_termination(process_service_t *ps);
void process_service_do_smooth_recovery(process_service_t *ps);
bool process_service_start_stop_process(process_service_t *ps, const char *const *cmd);
void process_service_handle_stop_exit(process_service_t *ps);
bool process_service_check_restart(process_service_t *ps);
bool process_service_get_input_fd(base_process_service_t *bps, int *dc23_input_fd);
void process_service_kill_with_fire(base_process_service_t *bps);

void process_service_set_consumer_for(process_service_t *ps, service_record_t *consumed);

#if USE_UTMPX
void process_service_set_utmp_id(process_service_t *ps, const char *id);
void process_service_set_utmp_line(process_service_t *ps, const char *line);
#endif

extern const service_record_vtable_t process_service_vtable;

/* ========================================================================
 * bgproc_service methods
 * ======================================================================== */

struct dc23_bgproc_unit {
    process_service_t base;
    char *dc23_pid_file;
    /* True once the pid file has been read and we are supervising the daemon itself (rather than
     * the launcher which forked it). Needed to tell the two apart when the launcher exits. */
    bool monitoring_daemon;
};

bool bgproc_service_init(bgproc_service_t *bs, dc23_unit_set_t *sset, const char *name,
        ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count);

void bgproc_service_handle_exit_status(bgproc_service_t *bs);
void bgproc_service_exec_failed(bgproc_service_t *bs, run_proc_err_t dc23_errcode);
void bgproc_service_exec_succeeded(bgproc_service_t *bs);
dc23_pid_result_t bgproc_service_read_pid_file(bgproc_service_t *bs, dc23_task_phase_t *dc23_exit_phase);

void bgproc_service_set_pid_file(bgproc_service_t *bs, char *dc23_pid_file);

/* bgproc records own the pid-file path themselves; the process-service teardown that every other
 * process-backed record shares knows nothing about it, so bgproc gets its own destruction
 * entry points. */
void bgproc_service_destroy(bgproc_service_t *bs);
void bgproc_service_destroy_vt(service_record_t *svc);
extern const service_record_vtable_t bgproc_service_vtable;


/* ========================================================================
 * scripted_service methods
 * ======================================================================== */

struct dc23_script_unit {
    base_process_service_t base;
    bool dc23_interrupting_start;
    bool has_run;
};

bool scripted_service_init(scripted_service_t *ss, dc23_unit_set_t *sset, const char *name,
        ha_string_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const prelim_dep_t *dc23_depends_p, size_t depends_count);

void scripted_service_handle_exit_status(scripted_service_t *ss);
void scripted_service_exec_failed(scripted_service_t *ss, run_proc_err_t dc23_errcode);
void scripted_service_exec_succeeded(scripted_service_t *ss);
bool scripted_service_issue_start_interrupt(service_record_t *svc);
void scripted_service_bring_down(service_record_t *svc);

extern const service_record_vtable_t scripted_service_vtable;

#endif
