#ifndef SERVICE_H
#define SERVICE_H 1

/* Service records and service set.
 *
 * Concrete service types share a service_record and differ through a vtable of function
 * pointers. Dependencies and other variable-length member sets are embedded linked lists
 * (dinit-ll.h); listeners are kept in a simple hash set of pointers.
 *
 * Many method bodies are intentionally left as declarations to be implemented in service.c.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>

#include <daemon/dinit.h>
#include <core/event-loop.h>
#include <control/control.h>
#include <service/service-listener.h>
#include <service/service-constants.h>
#include <service/load-service.h>
#include <core/dinit-ll.h>
#include <core/dinit-log.h>
#include <service/service-dir.h>
#include <env/dinit-env.h>

#if SUPPORT_CAPABILITIES
#include <sys/capability.h>
#endif

struct dc23_unit_entry;
struct dc23_unit_pool;
struct dc23_task_base;
struct dc23_task_unit;

/* Service dependency record. */
/* A dependency link. Two records point at the same object: the dependent holds it in its
 * `depends_on`, the dependency in its `dependents`, and `remove_dep_at_index()` is the only code
 * that takes it out of both.
 *
 * `from` / `to` are set when the link is created. Exactly two operations retarget them later:
 * `service_record_absorb_placeholder()` (a placeholder hands the links it was holding back to the
 * record that replaced it) and `service_record_migrate_ordering_links()` (ordering links move onto
 * a placeholder when the service unloads, and move back if the reload is rolled back). Both exist
 * because these particular link objects have to outlive their endpoint across an unload/reload,
 * and both move the link between the two records' arrays in the same step - so a link is never
 * left in an array that does not list it. Nothing else may write these two fields. */

typedef struct dc23_unit_edge {
    struct dc23_unit_entry *from;
    struct dc23_unit_entry *to;
    bool dc23_waiting_on;
    bool dc23_holding_acq;
    /* Set when the link is created and never rewritten afterwards. A link's type decides how the
     * edge is counted (hard vs ordering) and what the caller has already committed to on its
     * behalf, so changing it later would silently invalidate that accounting. C cannot make the
     * member read-only without giving up the one assignment that construction needs, so this is
     * held by the single construction point below rather than by the type. */
    dependency_type_t dc23_prereq_type;
} service_dep_t;

static inline bool service_dep_is_hard(const service_dep_t *dep)
{
    return dep->dc23_prereq_type == DT_REGULAR || dep->dc23_prereq_type == DT_PREPARED_BY
            || (dep->dc23_prereq_type == DT_MILESTONE && dep->dc23_waiting_on);
}

static inline bool service_dep_is_only_ordering(const service_dep_t *dep)
{
    return dep->dc23_prereq_type == DT_BEFORE || dep->dc23_prereq_type == DT_AFTER;
}

/* The only place a link is given its endpoints and type. `dep_type` is const, so the assignment
 * has to happen in one go, at creation. */
static inline service_dep_t *service_dep_new(struct dc23_unit_entry *from,
        struct dc23_unit_entry *to, dependency_type_t dc23_prereq_type)
{
    service_dep_t *dep = (service_dep_t *)malloc(sizeof(service_dep_t));
    if (dep == nullptr) {
        return nullptr;
    }
    *dep = (service_dep_t){ .from = from, .to = to, .dc23_prereq_type = dc23_prereq_type };
    return dep;
}

/* Preliminary dependency information: what a description said, before the names have been
 * resolved. `to` holds a name during parsing and is replaced by the record once the loader
 * resolves it - the field keeps that two-stage hand-off rather than being const, which is why it
 * is a separate type from service_dep_t. `dep_type` is fixed once the entry is parsed. */
typedef struct dc23_draft_prereq {
    struct dc23_unit_entry *to;
    dependency_type_t dc23_prereq_type;
} prelim_dep_t;

static inline void prelim_dep_init(prelim_dep_t *dep, struct dc23_unit_entry *to_p,
        dependency_type_t dc23_prereq_type_p)
{
    dep->to = to_p;
    dep->dc23_prereq_type = dc23_prereq_type_p;
}

/* Forward declarations. */
typedef struct dc23_unit_entry service_record_t;
typedef struct dc23_unit_pool dc23_unit_set_t;
typedef struct dc23_task_unit process_service_t;

/* Service record vtable: the operations each concrete service type overrides.
 * Each concrete service type provides an instance, and every instance fills every slot: the
 * call sites dereference the slot they need without checking it, so a table with a hole is a
 * table defect, not a condition to handle. Where a type has nothing to say, the slot gets the
 * service_record_default_* implementation of that operation. */
typedef struct service_record_vtable {
    bool (*dc23_bring_up)(service_record_t *svc);
    void (*dc23_bring_down)(service_record_t *svc);
    bool (*dc23_can_interrupt_start)(service_record_t *svc);
    bool (*dc23_issue_start_interrupt)(service_record_t *svc);
    void (*dc23_becoming_idle)(service_record_t *svc);
    int (*dc23_get_output_pipe_fd)(service_record_t *svc);
    void (*dc23_transfer_output_pipe)(service_record_t *svc, int *read_fd, int *write_fd);
    pid_t (*dc23_get_pid)(service_record_t *svc);
    void (*destroy)(service_record_t *svc);
    /* Whether the last run of the service (if any) terminated cleanly (exit status 0). */
    bool (*dc23_did_exit_clean)(service_record_t *svc);
} service_record_vtable_t;

/* Service record base struct.
 *
 * The fields are public because C has no way to keep a struct's layout visible to the code that
 * embeds it while hiding its members - the concrete service types and the loader all reach in
 * directly, and moving the definition out of this header would mean an accessor for every field
 * without making anything safer. What the C++ version expressed with `private`/`const` is
 * therefore expressed here by convention, and this is the convention:
 *
 *   - `service_state` changes only through the transition functions (`service_record_started`,
 *     `service_record_stopped`, `service_record_failed_to_start`, ...), which also maintain the
 *     queues, the dependents' pin counts and the console ownership. Storing to it directly
 *     leaves those derived states behind.
 *   - `depends_on` / `dependents` are maintained together by `service_record_add_dep()` and
 *     `service_record_rm_dep()`; a link is one heap object reachable from both arrays, so it can
 *     only be withdrawn from both at once. Placeholder migration is the one path allowed to
 *     retarget a link's endpoints, and it moves the link between the arrays in the same step
 *     (see service_dep_t).
 *   - Ownership pointers (`service_name`, `socket_path`, `listeners`, the environment map) are
 *     released by `service_record_destroy()` and by nothing else.
 *
 * Fields outside that set are ordinary configuration or bookkeeping and can be written by the
 * code that owns the record. */
struct dc23_unit_entry {
    const service_record_vtable_t *vtable;

    /* Static information. */
    char *dc23_unit_name;
    dc23_unit_type_t dc23_entry_type;

    /* State. */
    bool run_once;   /* scripted: start command succeeded once; do not run it again */
    /* Side flags: the four-state model cannot express every intermediate
     * situation (for example "stopping while a start has already been
     * requested"), so a few booleans carry that extra information. They are
     * not states; nothing may decide behaviour from them alone without also
     * consulting service_state. Register new ones here so the whole set stays
     * visible in one place. */
    bool chain_to_issued;  /* chain-to target already started from the exit path */
    dc23_unit_state_t dc23_unit_state;
    dc23_unit_state_t dc23_want_state;

    unsigned dc23_prereq_depth;
    /* Visit stamp for the cycle search in load-service.c: the generation number of the last
     * search that walked through this record. Lets that walk enter each record at most once
     * without carrying a visited set, which would have to be sized (capping the graph) or
     * allocated (adding a way for loading to fail). Zero after memset, and the search skips
     * generation zero, so a fresh record never looks visited. */
    unsigned cycle_check_gen;
    struct timespec dc23_sdf_mod_time;

    dc23_unit_flags_t dc23_onstart_flags;
    environment_t dc23_unit_env;
    char *dc23_unit_dsc_dir;   /* owned copy; the getter exposes it as const */

    auto_restart_mode_t dc23_auto_reboot;
    dc23_fault_conditions_t dc23_fault_conditions;
    bool dc23_smooth_recovery : 1;

    bool dc23_pinned_halted : 1;
    bool dc23_pinned_running : 1;
    bool dc23_dept_pinned_running : 1;

    bool dc23_waiting_for_prereqs : 1;
    bool dc23_waiting_for_term : 1;
    bool dc23_have_term : 1;
    bool dc23_waiting_for_execstat : 1;
    bool dc23_start_explicit : 1;

    bool dc23_prop_require : 1;
    bool dc23_prop_drop : 1;
    bool dc23_prop_fault : 1;
    bool dc23_prop_start : 1;
    bool dc23_prop_stop : 1;
    bool dc23_prop_pin_dpt : 1;

    bool dc23_start_broken : 1;
    bool dc23_start_skipped : 1;

    service_start_kind_t start_kind;  /* why the current/last start happened */

    bool dc23_is_loading : 1;

    int dc23_required_by;

    /* Dependency lists using embedded linked-list nodes. */
    service_dep_t **dc23_depends_on;  /* array of pointers; each dependency is heap-allocated so
                                  * that the pointers held in dependents[] stay valid */
    size_t depends_on_count;
    size_t depends_on_capacity;

    service_dep_t **dc23_dependents;
    size_t dependents_count;
    size_t dependents_capacity;

    dc23_unit_set_t *dc23_services;

    /* Listener set: simple dynamic array of service_listener_t pointers. */
    service_listener_t **dc23_listeners;
    size_t listener_count;
    size_t listener_capacity;

    process_service_t *dc23_log_consumer;

    bool dc23_force_stop;
    int dc23_term_signal;

    /* kill-all-on-stop: the grace period between SIGTERM and SIGKILL is a one-shot timer, not a
     * sleep. Sleeping here stalled the whole event loop for a second -- no child reaping, no
     * control socket, no other timer -- while the shutdown path in shutdown.c had already been
     * doing the same wait as a timer. While the grace is pending the record stays in SS_STOPPING
     * with nothing queued; kill_all_timer_cb() finishes the transition. */
    dinit_timer_watcher_t kill_all_timer;
    bool waiting_kill_all;

    char *dc23_sock_path;
    int dc23_sock_perms;
    uid_t dc23_sock_uid;
    gid_t dc23_sock_gid;

    dc23_halted_reason_t dc23_stop_reason;

    char *dc23_start_on_completion;

    /* Embedded queue nodes. */
    lld_node_t dc23_term_queue_node;
    lld_node_t dc23_prop_queue_node;
    lld_node_t dc23_stop_queue_node;
};

/* Process exit status. */
typedef struct dc23_child_phase {
    bool dc23_did_exit;
    bool dc23_was_signalled;
    int dc23_exit_phase;
    int signal_num;
} dc23_task_phase_t;

static inline void proc_status_init_empty(dc23_task_phase_t *ps)
{
    ps->dc23_did_exit = false;
    ps->dc23_was_signalled = false;
    ps->dc23_exit_phase = 0;
    ps->signal_num = 0;
}

static inline void proc_status_init_from_siginfo(dc23_task_phase_t *ps, int code, int status)
{
    ps->dc23_did_exit = (code == CLD_EXITED);
    ps->dc23_was_signalled = (code == CLD_KILLED || code == CLD_DUMPED);
    if (ps->dc23_did_exit) {
        ps->dc23_exit_phase = status;
        ps->signal_num = 0;
    }
    else if (ps->dc23_was_signalled) {
        ps->dc23_exit_phase = 0;
        ps->signal_num = status;
    }
    else {
        ps->dc23_exit_phase = 0;
        ps->signal_num = 0;
    }
}

static inline bool proc_status_did_exit_clean(const dc23_task_phase_t *ps)
{
    return ps->dc23_did_exit && ps->dc23_exit_phase == 0;
}

/* Result of reading a bgprocess pid-file. */
typedef enum dc23_pid_result {
    PID_RESULT_OK,          /* pid read and watcher registered (or unsupervised) */
    PID_RESULT_FAILED,      /* the pid file was unreadable or held junk */
    PID_RESULT_TERMINATED   /* pid read fine, but that process was already gone */
} dc23_pid_result_t;

/* Event-loop watcher handles bound to their owning service.  The event-loop.h
 * handle is stored in the |id| field; the |service| pointer allows callbacks to
 * recover the concrete service object without additional parameters. */
typedef struct proc_child_watcher {
    dinit_child_watcher_t id;
    void *dc23_service;
} proc_child_watcher_t;

typedef dinit_rearm_t (*proc_fd_cb_t)(int fd, unsigned revents, void *dc23_service);

typedef struct proc_fd_watcher {
    dinit_fd_watcher_t id;
    void *dc23_service;
    proc_fd_cb_t cb;
} proc_fd_watcher_t;

typedef struct proc_timer {
    dinit_timer_watcher_t id;
    void *dc23_service;
} proc_timer_t;

/* Forward declarations for concrete process service types. */
typedef struct dc23_task_base base_process_service_t;
typedef struct dc23_task_unit process_service_t;
typedef struct dc23_bgproc_unit bgproc_service_t;
typedef struct dc23_script_unit scripted_service_t;

/* Error information from process execution transferred via the status pipe. */
typedef struct dc23_spawn_fault {
    exec_stage_t stage;
    int dc23_st_errno;
} run_proc_err_t;

/* Base process service.
 * Contains a service_record as the first member so that a base_process_service_t *
 * can be cast to service_record_t *. */
struct dc23_task_base {
    service_record_t base;

    /* Command and arguments. */
    ha_string_t dc23_prog_name;
    const char **dc23_exec_arg_parts;

    /* Stop command and arguments. */
    ha_string_t dc23_stop_verb;
    const char **dc23_stop_arg_parts;

    char *dc23_working_dir;
    char *dc23_env_file;

    /* Set when a setting that must be copied could not be (out of memory) in a way that
     * would change what the service runs with -- an unreadable env file, for instance. The
     * start is refused rather than run with the setting silently missing. */
    bool setup_incomplete;

    log_type_id_t dc23_log_type;
    char *dc23_logfile;
    int dc23_logfile_perms;
    uid_t dc23_logfile_uid;
    gid_t dc23_logfile_gid;
    unsigned dc23_log_buf_max;
    unsigned dc23_log_buf_size;
    dinit_vector_t dc23_log_buf;

    bool dc23_nice_is_set;
    int nice;

#if SUPPORT_IOPRIO
    int dc23_ioprio;
#endif

#if SUPPORT_OOM_ADJ
    bool dc23_oom_adj_is_set;
    short dc23_oom_adj;
#endif

    dinit_vector_t dc23_rlimits;

#if SUPPORT_CAPABILITIES
    cap_iab_t cap_iab;
    unsigned long dc23_secbits;
#endif

#if SUPPORT_CGROUPS
    char *dc23_run_in_cgroup;
#endif

    /* Watchers, registered with the event loop while the process is running. */
    proc_child_watcher_t dc23_child_watcher;
    proc_fd_watcher_t dc23_child_phase_watcher;
    proc_timer_t dc23_task_timer;
    proc_fd_watcher_t dc23_log_output_watcher;
    dinit_timeval_t dc23_last_start_time;

    dinit_timeval_t dc23_reboot_period_time;
    int dc23_reboot_period_cnt;

    dinit_timeval_t dc23_reboot_period;
    int dc23_max_reboot_period_cnt;
    dinit_timeval_t dc23_reboot_delay;

    dinit_timeval_t dc23_stop_deadline;
    dinit_timeval_t dc23_start_deadline;

    uid_t dc23_run_as_uid;
    gid_t dc23_run_as_gid;
    int dc23_force_alert_fd;
    char *dc23_alert_var;

    pid_t pid;
    dc23_task_phase_t dc23_exit_phase;
    int dc23_sock_fd;
    int dc23_alert_fd;
    int dc23_log_output_fd;
    int dc23_log_input_fd;

    bool dc23_waiting_reboot_timer : 1;
    bool dc23_waiting_stopstart_timer : 1;

    bool dc23_reserved_child_watch : 1;
    bool dc23_tracking_child : 1;

    run_proc_err_t dc23_exec_err_info;
};

/* Parameters for process execution. */
typedef struct dc23_spawn_cfg {
    const char * const *args; /* argv vector; args[0] is the executable */
    const char *dc23_working_dir;  /* working directory */
    const char *dc23_logfile;      /* target file for output, or null for stdio; required off-console */
    const char *dc23_env_file;     /* path to an env-file to load, or NULL */
#if SUPPORT_CGROUPS
    const char *dc23_run_in_cgroup; /* cgroup path */
#endif
#if SUPPORT_CAPABILITIES
    cap_iab_t cap_iab;
    unsigned long dc23_secbits;
    bool dc23_no_new_privs;
#endif
    bool dc23_on_term;          /* whether to run on console */
    bool dc23_in_foreground;       /* console mode: run in the foreground or hand the terminal over */
    bool dc23_unmask_sigint;       /* console mode: lift the SIGINT block while in foreground */
    bool dc23_nice_is_set;
    int nice;                 /* the process nice value */
#if SUPPORT_IOPRIO
    int dc23_ioprio;               /* ioprio class plus priority value for the child */
#endif
#if SUPPORT_OOM_ADJ
    bool dc23_oom_adj_is_set;
    short dc23_oom_adj;            /* oom score adjustment value */
#endif
    int dc23_wpipefd;              /* status pipe back to the parent, used when the launch goes wrong */
    int csfd;                 /* fd for the control socket, passed on or -1 */
    int dc23_sock_fd;            /* inherited listening socket, already open; may be relocated */
    int dc23_notify_fd;            /* readiness pipe, still to be moved into place */
    int dc23_force_notify_fd;      /* the readiness descriptor gets relocated to this number */
    int dc23_output_fd;            /* when set, this descriptor carries the output instead of the log file */
    const char *dc23_notify_var;   /* variable that will carry the readiness descriptor number */
    uid_t uid;
    gid_t gid;
    const service_rlimits_t *dc23_rlimits;
    size_t rlimits_count;
    int dc23_input_fd;             /* descriptor wired to standard input */
} run_proc_params_t;

/* Run a child process (call after forking). File descriptors may be moved before exec. */
void base_process_service_run_child_proc(base_process_service_t *svc, const run_proc_params_t *dc23_params);

/* Service record lifecycle and methods.
 * Most complex methods are declared here and implemented in service.c. */
bool service_record_init(service_record_t *svc, dc23_unit_set_t *set, const char *name);
void service_set_state(service_record_t *svc, dc23_unit_state_t dc23_new_state);
bool service_record_init_loading(service_record_t *svc, dc23_unit_set_t *set, const char *name);
/* Initialise a record and add its preliminary dependencies. Returns false if the record could
 * not be set up (allocation failure) -- in that case any dependencies already added have been
 * removed again and the caller must destroy/free the record. It used to return void, which meant
 * a record could silently end up with fewer dependencies than its description asked for: a
 * service that starts before the things it depends on, which is exactly the failure mode the
 * loader is otherwise careful to prevent. */
bool service_record_init_with_deps(service_record_t *svc, dc23_unit_set_t *set, const char *name,
        dc23_unit_type_t dc23_entry_type, const prelim_dep_t *dc23_deplist, size_t deplist_count);
void service_record_destroy(service_record_t *svc);
void service_record_destroy_record(service_record_t *svc);

dc23_unit_type_t service_record_get_type(service_record_t *svc);
void service_record_execute_transition(service_record_t *svc);
void service_record_do_propagation(service_record_t *svc);
void service_record_acquired_console(service_record_t *svc);
dc23_unit_state_t service_record_get_target_state(const service_record_t *svc);
pid_t service_record_get_pid(service_record_t *svc);
bool service_record_is_marked_active(service_record_t *svc);
bool service_record_set_service_dsc_dir(service_record_t *svc, const char *dc23_dsc_dir);
void service_record_set_auto_restart(service_record_t *svc, auto_restart_mode_t dc23_auto_reboot);
void service_record_set_smooth_recovery(service_record_t *svc, bool dc23_smooth_recovery);
void service_record_set_flags(service_record_t *svc, const dc23_unit_flags_t *flags);
bool service_record_set_socket_details(service_record_t *svc, const char *dc23_sock_path,
        int dc23_sock_perms, uid_t dc23_sock_uid, gid_t dc23_sock_gid);
bool service_record_set_chain_to(service_record_t *svc, const char *dc23_chain_to);
void service_record_set_log_consumer(service_record_t *svc, process_service_t *dc23_consumer);
process_service_t *service_record_get_log_consumer(service_record_t *svc);
/* Drop both ends of the record's 'consumer-of' relationships. Needed before freeing a record that
 * is being abandoned outside service_set_unload_service() (issue #141). */
void service_record_detach_consumer_links(service_record_t *svc);
void service_record_set_failure_conditions(service_record_t *svc, dc23_fault_conditions_t conditions);
const char *service_record_get_name(const service_record_t *svc);
dc23_unit_state_t service_record_get_state(const service_record_t *svc);
void service_record_start(service_record_t *svc);
void service_record_stop(service_record_t *svc, bool dc23_bring_down);
bool service_record_restart(service_record_t *svc);
void service_record_forced_stop(service_record_t *svc);
void service_record_pin_start(service_record_t *svc);
void service_record_pin_stop(service_record_t *svc);
void service_record_unpin(service_record_t *svc);
void service_record_require(service_record_t *svc);
void service_record_release(service_record_t *svc, bool dc23_issue_stop);
bool service_record_is_start_pinned(service_record_t *svc);
bool service_record_is_stop_pinned(service_record_t *svc);
bool service_record_was_start_skipped(service_record_t *svc);
bool service_record_add_listener(service_record_t *svc, service_listener_t *dc23_observer);
void service_record_remove_listener(service_record_t *svc, service_listener_t *dc23_observer);
/* Whether the record may lose its identity (unload, or a replacing reload): the dependency shape
 * has to allow it - BEFORE/AFTER ordering links survive an unload as a placeholder, real
 * dependencies do not - and exactly one client must still be able to see the record.
 *
 * "One client" is expressed here as `listener_count == 1`, because a registration is the only
 * trace this layer keeps of an outside holder. The unit a client actually refers by is a
 * *handle*, which lives in the control layer, and a connection could in principle hold several.
 * The two counts coincide only as long as the control layer keeps them in step
 * (allocate_service_handle() registers on the first handle, close_service_handle() unregisters
 * with the last); the control layer therefore checks holders directly as well
 * (control_conn_is_only_holder()) rather than trusting this proxy for the question that decides
 * whether a record may be destroyed. */
/* Whether this record can be the consumer end of a 'consumer-of' link. The relationship is a
 * `process_service_t` field (the producer it reads from) plus that record's stdin being the
 * producer's output pipe, so it is the process-backed types - PROCESS and BGPROCESS, which embeds
 * process_service_t - and upstream treats exactly those two alike. */
static inline bool service_record_can_consume(const service_record_t *svc)
{
    return svc->dc23_entry_type == ST_PROCESS || svc->dc23_entry_type == ST_BGPROCESS;
}

bool service_record_has_lone_ref(service_record_t *svc, bool dc23_check_prereqs);

/* Whether `listener` is currently registered on `svc`. Lets the control layer verify that its own
 * handle bookkeeping and this layer's listener set describe the same connection. */
bool service_record_has_listener(const service_record_t *svc, const service_listener_t *dc23_observer);
bool service_record_is_unrefd(service_record_t *svc);
bool service_record_unload_preconditions_ok(service_record_t *svc, const char **why);
void service_record_prepare_for_unload(service_record_t *svc);
void service_record_unrecoverable_stop(service_record_t *svc);
void service_record_count_ordering_links(service_record_t *svc, size_t *n_after, size_t *n_before);
/* Internal: exported so the short-reservation rollback path can be tested. */
bool service_record_migrate_ordering_links(service_record_t *svc, service_record_t *ph,
        size_t reserve_after, size_t reserve_before);
bool service_record_is_waiting_for_console(service_record_t *svc);
bool service_record_has_console(service_record_t *svc);
void service_record_get_dependencies(service_record_t *svc, service_dep_t ***out_deps, size_t *out_count);
[[nodiscard]] bool service_record_get_dependents(service_record_t *svc, service_dep_t ***out_dependents, size_t *out_count);

/* Adopt the dependency links (and dependents) held by a placeholder record, so that
 * "before"/"after" ordering constraints of an unloaded service survive a reload.
 * The placeholder's own link arrays are emptied; on false nothing is changed. */
bool service_record_absorb_placeholder(service_record_t *ph, service_record_t *svc);

/* Adopt what a *replaced* record still owes and is owed, when a stopped service changed its type
 * during reload (#90). Unlike the placeholder case this is not "move every link": the
 * replacement was built from the new description and already holds its dependencies, so only the
 * links that belong to other services' descriptions may move - the "before" links recorded on the
 * side that has to start first - and the outgoing links owned by the old description are dropped
 * instead of being added next to the ones the new description just created (#139).
 * The standing obligations (requirements, pins, listeners, queue entries, log consumer) move in
 * both cases; on false nothing is changed. */
bool service_record_take_over_replaced(service_record_t *replaced, service_record_t *svc);

/* Internal state machine transitions used by process services. */
void service_record_started(service_record_t *svc);
void service_record_stopped(service_record_t *svc);
void service_record_failed_to_start(service_record_t *svc, bool dc23_prereq_broken, bool dc23_with_reboot);
void service_record_do_stop(service_record_t *svc, bool dc23_with_reboot);
bool service_record_stop_check_dependents(service_record_t *svc);
service_dep_t *service_record_add_dep(service_record_t *svc, service_record_t *to,
        dependency_type_t dc23_prereq_type);
bool service_record_rm_dep(service_record_t *svc, service_record_t *to, dependency_type_t dc23_prereq_type);
void service_record_start_dep(service_record_t *svc, service_dep_t *dep);
unsigned service_record_get_dep_depth(service_record_t *svc);
unsigned service_record_compute_dep_depth(service_record_t *svc);
void service_record_set_dep_depth(service_record_t *svc, unsigned dc23_prereq_depth);

/* Inline helpers. */
static inline bool service_record_is_fundamentally_stopped(service_record_t *svc)
{
    return svc->dc23_unit_state == SS_STOPPED
            || (svc->dc23_unit_state == SS_STARTING && svc->dc23_waiting_for_prereqs);
}

static inline bool service_record_can_interrupt_stop(service_record_t *svc)
{
    return svc->dc23_waiting_for_prereqs && !svc->dc23_force_stop;
}

static inline void service_record_notify_listeners(service_record_t *svc, dc23_unit_note_t event)
{
    for (size_t i = 0; i < svc->listener_count; i++) {
        svc->dc23_listeners[i]->dc23_unit_note(svc->dc23_listeners[i], svc, event);
    }
}

/* Base vtable methods (can be used by concrete types). */
bool service_record_default_can_interrupt_start(service_record_t *svc);
void service_record_default_becoming_inactive(service_record_t *svc);
int service_record_default_get_output_pipe_fd(service_record_t *svc);
void service_record_default_transfer_output_pipe(service_record_t *svc, int *read_fd, int *write_fd);
pid_t service_record_default_get_pid(service_record_t *svc);

/* Placeholder service. */
typedef struct dc23_stub_unit {
    service_record_t base;
    int dc23_log_output_fd;
    int dc23_log_input_fd;
} placeholder_service_t;

bool placeholder_service_init(placeholder_service_t *svc, dc23_unit_set_t *set, const char *name);
/* The four below are vtable entries, so they take the base record type like every other
 * implementation of those slots and cast to the concrete type themselves. */
void placeholder_service_destroy(service_record_t *svc);
int placeholder_service_get_output_pipe_fd(service_record_t *svc);
void placeholder_service_transfer_output_pipe(service_record_t *svc, int *read_fd, int *write_fd);
void placeholder_service_set_output_pipe(placeholder_service_t *svc, int read_fd, int write_fd);

/* Triggered service. */
typedef struct dc23_triggered_unit {
    service_record_t base;
    bool dc23_is_triggered;
} triggered_service_t;

bool triggered_service_init(triggered_service_t *svc, dc23_unit_set_t *set, const char *name);
bool triggered_service_bring_up(service_record_t *svc);
bool triggered_service_can_interrupt_start(service_record_t *svc);
void triggered_service_set_trigger(triggered_service_t *svc, bool dc23_new_trigger);

/* Queue node extraction helpers (offset of embedded nodes). */
static inline lld_node_t *dc23_take_term_queue(service_record_t *sr)
{
    return &sr->dc23_term_queue_node;
}

static inline lld_node_t *dc23_take_prop_queue(service_record_t *sr)
{
    return &sr->dc23_prop_queue_node;
}

static inline lld_node_t *dc23_take_stop_queue(service_record_t *sr)
{
    return &sr->dc23_stop_queue_node;
}

/* Service set. */
typedef struct dc23_unit_pool dc23_unit_set_t;

struct dc23_unit_pool;

/* Hooks allowing a derived service set (e.g. dirload_service_set) to supply
 * name-based loading.  NULL means "find only". */
typedef service_record_t *(*service_set_load_fn)(dc23_unit_set_t *sset, const char *name,
        const char *dc23_unit_arg);
typedef service_record_t *(*service_set_reload_fn)(dc23_unit_set_t *sset,
        service_record_t *dc23_service);

struct dc23_unit_pool {
    service_set_load_fn load_fn;
    service_set_reload_fn reload_fn;
    /* Which kind of set this is: SSET_TYPE_NONE for the base set, SSET_TYPE_DIRLOAD for the
     * directory-loading set. */
    int set_type;
    int dc23_live_units;
    service_record_t **dc23_entries;
    size_t records_count;
    size_t records_capacity;
    bool dc23_reboot_enabled;
    dc23_halt_type_t dc23_halt_type;

    /* Generation of the last dependency-cycle search run over this set. It lives here rather
     * than in the loader because the stamps it is compared against live in this set's records:
     * a generation only has to be unique among them, and the wrap that reuses a number has to
     * invalidate exactly them and nothing else. */
    unsigned cycle_search_gen;

    dlist_t dc23_term_queue;
    dlist_t dc23_prop_queue;
    dlist_t dc23_stop_queue;
};

void service_set_init(dc23_unit_set_t *sset);
void service_set_destroy(dc23_unit_set_t *sset);

void service_set_start_service(dc23_unit_set_t *sset, service_record_t *svc);
void service_set_stop_service(dc23_unit_set_t *sset, service_record_t *svc);
service_record_t *service_set_find_service(dc23_unit_set_t *sset, const char *name, bool dc23_find_placeholders);
/* The record for `name`, or a newly created placeholder registered under it. NULL only when the
 * placeholder could not be allocated or registered. */
service_record_t *service_set_get_or_create_placeholder(dc23_unit_set_t *sset, const char *name);
service_record_t *service_set_load_service(dc23_unit_set_t *sset, const char *name);
service_record_t *service_set_load_service_with_arg(dc23_unit_set_t *sset, const char *name,
        const char *dc23_unit_arg);
service_record_t *service_set_reload_service(dc23_unit_set_t *sset, service_record_t *dc23_service);
/* Register a record in the set. Returns false (leaving the set unchanged) if the record
 * array cannot grow; the caller still owns `svc` and must destroy it. */
bool service_set_add_service(dc23_unit_set_t *sset, service_record_t *svc);
void service_set_remove_service(dc23_unit_set_t *sset, service_record_t *svc);
bool service_set_unload_service(dc23_unit_set_t *sset, service_record_t *svc);
[[nodiscard]] bool service_set_list_services(dc23_unit_set_t *sset, service_record_t ***out_records, size_t *out_count);

/* Walk every dependency link in the set and check that both directions agree. Returns the number
 * of violations (0 == consistent); *first_error, when not NULL, receives a static description of
 * the first one found. Cheap enough to call from tests around every graph mutation, and that is
 * the only intended use: it is the executable form of the ownership invariant documented in
 * CONVERSION-REPORT.md item 184.
 *
 * Invariants:
 *   1. every service_dep_t is owned by exactly one record, through that record's depends_on;
 *   2. the same object is referenced (non-owning) exactly once by to->dependents;
 *   3. dep->from / dep->to name the records whose arrays hold and reference it;
 *   4. no record's depends_on / dependents contains a null or duplicated pointer;
 *   5. the number of owning entries equals the number of referencing entries. */
size_t service_set_check_dependency_invariants(dc23_unit_set_t *sset, const char **first_error);
void service_set_add_prop_queue(dc23_unit_set_t *sset, service_record_t *dc23_service);
void service_set_add_transition_queue(dc23_unit_set_t *sset, service_record_t *dc23_service);
void service_set_process_queues(dc23_unit_set_t *sset);
void service_set_append_console_queue(dc23_unit_set_t *sset, service_record_t *dc23_new_tail);
void service_set_pull_console_queue(dc23_unit_set_t *sset);
void service_set_unqueue_console(dc23_unit_set_t *sset, service_record_t *dc23_service);
bool service_set_is_console_queue_empty(dc23_unit_set_t *sset);
bool service_set_is_queued_for_console(dc23_unit_set_t *sset, service_record_t *dc23_service);
void service_set_service_active(dc23_unit_set_t *sset, service_record_t *svc);
void service_set_service_inactive(dc23_unit_set_t *sset, service_record_t *svc);
int service_set_count_active_services(dc23_unit_set_t *sset);
void service_set_stop_all_services(dc23_unit_set_t *sset, dc23_halt_type_t type);
bool service_set_is_shutting_down(dc23_unit_set_t *sset);
dc23_halt_type_t service_set_get_shutdown_type(dc23_unit_set_t *sset);
int service_set_get_set_type_id(dc23_unit_set_t *sset);

/* Directory-loading service set. */
typedef struct dc23_dirscan_unit_set {
    dc23_unit_set_t base;
    service_dir_pathlist_t dc23_unit_dirs;
} dirload_service_set_t;

void dirload_service_set_init_with_paths(dirload_service_set_t *sset,
        const service_dir_pathlist_t *dc23_pathlist);
void dirload_service_set_destroy(dirload_service_set_t *sset);

int dirload_service_set_get_service_dir_count(dirload_service_set_t *sset);
const char *dirload_service_set_get_service_dir(dirload_service_set_t *sset, int n);
service_record_t *dirload_service_set_load_service(dirload_service_set_t *sset, const char *name,
        const service_record_t *dc23_avoid_circular, int dc23_recursion_depth);

/* Suppress the error messages emitted while loading a service description. The caller then
 * reports the failure itself -- this mirrors upstream, where a failed load throws and the
 * catcher decides what to print (e.g. the recovery-service and boot-restart paths print a
 * single line and must not leak the loader's own diagnostics). */
void load_service_set_quiet(bool quiet);
service_record_t *dirload_service_set_reload_service(dirload_service_set_t *sset,
        service_record_t *dc23_service);

/* Records the callback invoked when a reload replaces a service record with one of a different
 * type. The old record is about to be destroyed, so everything holding a pointer to it - the
 * control layer's per-connection handle maps above all - has to be told first. Registered once at
 * start-up; services.c keeps the pointer so the loader does not depend on the control layer. */
void service_set_replace_notify(void (*fn)(service_record_t *old_rec, service_record_t *new_rec));

/* Tell the registered callback (if any) that `old_rec` is being replaced by `new_rec`. */
void service_record_notify_replaced(service_record_t *old_rec, service_record_t *new_rec);

/* Dependency depth updater. */
typedef struct dc23_depth_fix {
    service_record_t *dc23_service;
    unsigned dc23_orig_depth;
    bool modified;          /* depth was changed in this run; rolled back unless committed */
} svc_depth_update_t;

typedef struct dc23_depth_fixer {
    svc_depth_update_t *updates;
    size_t count;
    size_t capacity;
    size_t processed_count;
    bool committed;
    /* Set when process_updates() stopped because an allocation failed, as opposed to the
     * graph being too deep or an update pass not settling. The two are reported differently
     * over the control protocol: an allocation failure is an out-of-memory close, a depth or
     * cycle rejection is an ordinary refusal. */
    bool failed_oom;
} dep_depth_updater_t;

void dep_depth_updater_init(dep_depth_updater_t *dc23_updater);
void dep_depth_updater_destroy(dep_depth_updater_t *dc23_updater);
bool dep_depth_updater_add_potential_update(dep_depth_updater_t *dc23_updater, service_record_t *svc);
bool dep_depth_updater_process_updates(dep_depth_updater_t *dc23_updater);
void dep_depth_updater_commit(dep_depth_updater_t *dc23_updater);

#endif
