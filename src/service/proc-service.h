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
const char **dc23_disjoin_args(dc23_dynstr_t *s, const setting_part_position_t *dc23_arg_indices);

/* ========================================================================
 * base_process_service methods
 * ======================================================================== */

bool base_process_service_init(dc23_task_base_t *bps, dc23_unit_set_t *sset, const char *name,
        dc23_unit_type_t dc23_entry_type, dc23_dynstr_t *dc23_command,
        const setting_part_position_t *dc23_verb_offsets,
        const dc23_draft_prereq_t *dc23_deplist, size_t deplist_count);
void base_process_service_destroy(dc23_task_base_t *bps);

/* Setters. Both take an argument vector that separate_args() has already built: a null array
 * means the build failed, and the caller must not call the setter at all. Once an array is in
 * hand the setter cannot fail - it performs a single assignment over the previous value - so
 * it returns nothing and cannot leave the record half-updated. This is what lets the reload
 * path stage every fallible allocation (both argv arrays) before committing either of them. */
void base_process_service_set_command(dc23_task_base_t *bps, dc23_dynstr_t *dc23_command,
        const char **dc23_verb_parts);
void base_process_service_set_stop_command(dc23_task_base_t *bps, dc23_dynstr_t *dc23_command,
        const char **stop_command_parts);
void base_process_service_set_logfile_details(dc23_task_base_t *bps, char *dc23_logfile,
        int dc23_logfile_perms, uid_t dc23_logfile_uid, gid_t dc23_logfile_gid);
void base_process_service_set_log_mode(dc23_task_base_t *bps, dc23_log_type_id_t dc23_log_type);
dc23_log_type_id_t base_process_service_get_log_mode(const dc23_task_base_t *bps);
void base_process_service_set_output_pipe_fds(dc23_task_base_t *bps, int read_fd, int write_fd);
void base_process_service_transfer_output_pipe(dc23_task_base_t *bps, int *read_fd, int *write_fd);
int base_process_service_get_output_pipe_fd(dc23_task_base_t *bps);
void base_process_service_get_log_buffer(dc23_task_base_t *bps, const char **out_data,
        unsigned *out_len);
void base_process_service_clear_log_buffer(dc23_task_base_t *bps);
/* Returns false when the path could not be copied; the previous path is then kept. */
void base_process_service_set_env_file(dc23_task_base_t *bps, char *dc23_env_file_p);
#if SUPPORT_CGROUPS
void base_process_service_set_cgroup(dc23_task_base_t *bps, char *dc23_run_in_cgroup_p);
#endif
#if SUPPORT_CAPABILITIES
void base_process_service_set_cap(dc23_task_base_t *bps, cap_iab_t iab, unsigned int sbits);
#endif
void base_process_service_set_nice(dc23_task_base_t *bps, int dc23_nice_v, bool dc23_is_set);
#if SUPPORT_IOPRIO
#endif
#if SUPPORT_OOM_ADJ
void base_process_service_set_oom_adj(dc23_task_base_t *bps, short dc23_oom_adj_v, bool dc23_is_set);
#endif
void base_process_service_set_rlimits(dc23_task_base_t *bps, dinit_vector_t *dc23_rlimits_p);
void base_process_service_set_restart_interval(dc23_task_base_t *bps,
        const struct timespec *interval, int dc23_max_restarts);
void base_process_service_set_restart_delay(dc23_task_base_t *bps,
        const struct timespec *delay);
void base_process_service_set_stop_timeout(dc23_task_base_t *bps,
        const struct timespec *dc23_timeout);
void base_process_service_set_start_timeout(dc23_task_base_t *bps,
        const struct timespec *dc23_timeout);
void base_process_service_set_working_dir(dc23_task_base_t *bps, char *dc23_working_dir_p);
void base_process_service_set_notification_fd(dc23_task_base_t *bps, int fd);
void base_process_service_set_notification_var(dc23_task_base_t *bps, char *dc23_varname);

/* Vtable-compatible methods. */
bool base_process_service_bring_up(dc23_unit_entry_t *svc);
void base_process_service_bring_down(dc23_unit_entry_t *svc);
bool base_process_service_can_interrupt_start(dc23_unit_entry_t *svc);
bool base_process_service_issue_start_interrupt(dc23_unit_entry_t *svc);
void base_process_service_becoming_inactive(dc23_unit_entry_t *svc);
int base_process_service_get_output_pipe_fd_vt(dc23_unit_entry_t *svc);
void base_process_service_transfer_output_pipe_vt(dc23_unit_entry_t *svc, int *read_fd, int *write_fd);
pid_t base_process_service_get_pid(dc23_unit_entry_t *svc);
void base_process_service_destroy_vt(dc23_unit_entry_t *svc);

/* Internal helpers. */
bool base_process_service_get_input_fd(dc23_task_base_t *bps, int *dc23_input_fd);
void base_process_service_kill_with_fire(dc23_task_base_t *bps);
void base_process_service_kill_pg(dc23_task_base_t *bps, int signo);
bool base_process_service_open_socket(dc23_task_base_t *bps);
bool base_process_service_ensure_log_buffer_backing(dc23_task_base_t *bps, unsigned dc23_new_size);

void base_process_service_start_timed_out(dc23_task_base_t *bps);
void base_process_service_timer_expired(dc23_task_base_t *bps);
void base_process_service_hard_failure(dc23_task_base_t *bps);

bool base_process_service_launch_process(dc23_task_base_t *bps);
bool base_process_service_start_ps_process(dc23_task_base_t *bps, const char *const *args,
        bool dc23_on_term);
bool base_process_service_restart_ps_process(dc23_task_base_t *bps);

const char *const *base_process_service_get_exec_arg_parts(const dc23_task_base_t *bps);
dc23_spawn_fault_t base_process_service_get_exec_err_info(const dc23_task_base_t *bps);

/* Vtable provided by base process service methods (used by concrete subclasses). */
extern const dc23_unit_vtable_t base_process_service_vtable;

/* ========================================================================
 * process_service methods
 * ======================================================================== */

struct dc23_task_unit {
    dc23_task_base_t base;

    bool dc23_reserved_stop_watch : 1;
    bool dc23_stop_issued : 1;

    pid_t dc23_stop_pid;
    dc23_task_phase_t dc23_stop_phase;

    proc_fd_watcher_t dc23_readiness_watcher;
    proc_child_watcher_t dc23_stop_watcher;
    proc_fd_watcher_t dc23_stop_pipe_watcher;

    bool dc23_doing_smooth_recovery;

    dc23_unit_entry_t *dc23_consumer_for;

#if USE_UTMPX
    char *dc23_inittab_id;
    char *dc23_inittab_line;
#endif
};

bool process_service_init(dc23_task_unit_t *ps, dc23_unit_set_t *sset, const char *name,
        dc23_unit_type_t dc23_s_type, dc23_dynstr_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const dc23_draft_prereq_t *dc23_depends_p, size_t depends_count);
bool process_service_init_default(dc23_task_unit_t *ps, dc23_unit_set_t *sset, const char *name,
        dc23_dynstr_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const dc23_draft_prereq_t *dc23_depends_p, size_t depends_count);
void process_service_destroy(dc23_task_unit_t *ps);

bool process_service_bring_up(dc23_unit_entry_t *svc);
void process_service_bring_down(dc23_unit_entry_t *svc);
bool process_service_can_interrupt_start(dc23_unit_entry_t *svc);
bool process_service_issue_start_interrupt(dc23_unit_entry_t *svc);
void process_service_becoming_inactive(dc23_unit_entry_t *svc);
int process_service_get_output_pipe_fd(dc23_unit_entry_t *svc);
void process_service_transfer_output_pipe(dc23_unit_entry_t *svc, int *read_fd, int *write_fd);
pid_t process_service_get_pid(dc23_unit_entry_t *svc);
void process_service_destroy_vt(dc23_unit_entry_t *svc);

void process_service_handle_exit_status(dc23_task_unit_t *ps);
void process_service_exec_failed(dc23_task_unit_t *ps, dc23_spawn_fault_t dc23_errcode);
void process_service_exec_succeeded(dc23_task_unit_t *ps);
void process_service_handle_unexpected_termination(dc23_task_unit_t *ps);
void process_service_do_smooth_recovery(dc23_task_unit_t *ps);
bool process_service_start_stop_process(dc23_task_unit_t *ps, const char *const *cmd);
void process_service_handle_stop_exit(dc23_task_unit_t *ps);
bool process_service_check_restart(dc23_task_unit_t *ps);
bool process_service_get_input_fd(dc23_task_base_t *bps, int *dc23_input_fd);
void process_service_kill_with_fire(dc23_task_base_t *bps);

void process_service_set_consumer_for(dc23_task_unit_t *ps, dc23_unit_entry_t *consumed);

#if USE_UTMPX
void process_service_set_utmp_id(dc23_task_unit_t *ps, const char *id);
void process_service_set_utmp_line(dc23_task_unit_t *ps, const char *line);
#endif

extern const dc23_unit_vtable_t process_service_vtable;

/* ========================================================================
 * bgproc_service methods
 * ======================================================================== */

struct dc23_bgproc_unit {
    dc23_task_unit_t base;
    char *dc23_pid_file;
    /* True once the pid file has been read and we are supervising the daemon itself (rather than
     * the launcher which forked it). Needed to tell the two apart when the launcher exits. */
    bool monitoring_daemon;
};

bool bgproc_service_init(dc23_bgproc_unit_t *bs, dc23_unit_set_t *sset, const char *name,
        dc23_dynstr_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const dc23_draft_prereq_t *dc23_depends_p, size_t depends_count);

void bgproc_service_handle_exit_status(dc23_bgproc_unit_t *bs);
void bgproc_service_exec_failed(dc23_bgproc_unit_t *bs, dc23_spawn_fault_t dc23_errcode);
void bgproc_service_exec_succeeded(dc23_bgproc_unit_t *bs);
dc23_pid_result_t bgproc_service_read_pid_file(dc23_bgproc_unit_t *bs, dc23_task_phase_t *dc23_exit_phase);

void bgproc_service_set_pid_file(dc23_bgproc_unit_t *bs, char *dc23_pid_file);

/* bgproc records own the pid-file path themselves; the process-service teardown that every other
 * process-backed record shares knows nothing about it, so bgproc gets its own destruction
 * entry points. */
void bgproc_service_destroy(dc23_bgproc_unit_t *bs);
void bgproc_service_destroy_vt(dc23_unit_entry_t *svc);
extern const dc23_unit_vtable_t bgproc_service_vtable;


/* ========================================================================
 * scripted_service methods
 * ======================================================================== */

struct dc23_script_unit {
    dc23_task_base_t base;
    bool dc23_interrupting_start;
    bool has_run;
};

bool scripted_service_init(dc23_script_unit_t *ss, dc23_unit_set_t *sset, const char *name,
        dc23_dynstr_t *dc23_command, const setting_part_position_t *dc23_verb_offsets,
        const dc23_draft_prereq_t *dc23_depends_p, size_t depends_count);

void scripted_service_handle_exit_status(dc23_script_unit_t *ss);
void scripted_service_exec_failed(dc23_script_unit_t *ss, dc23_spawn_fault_t dc23_errcode);
void scripted_service_exec_succeeded(dc23_script_unit_t *ss);
bool scripted_service_issue_start_interrupt(dc23_unit_entry_t *svc);
void scripted_service_bring_down(dc23_unit_entry_t *svc);

extern const dc23_unit_vtable_t scripted_service_vtable;

#endif
