/* SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 *
 * service.c - Service management.
 * See service.h for details.
 */

#include <assert.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <unistd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <termios.h>

#include "daemon/dinit.h"
#include "service/service.h"
#include "core/c23_ext.h"
#include "core/dinit-log.h"
#include <stdio.h>
#include "core/dinit-util.h"
#include "service/baseproc-sys.h"
#include "service/proc-service.h"

/* --------------------------------------------------------------------------
 * Internal helpers (forward declarations)
 * -------------------------------------------------------------------------- */

void service_record_started(dc23_unit_entry_t *svc);
void service_record_stopped(dc23_unit_entry_t *svc);
void service_record_require(dc23_unit_entry_t *svc);
void service_record_release(dc23_unit_entry_t *svc, bool dc23_issue_stop);
void service_record_failed_to_start(dc23_unit_entry_t *svc, bool dc23_prereq_broken,
        bool dc23_immediate_stop);
static void service_record_dependency_started(dc23_unit_entry_t *svc);
static void service_record_dependent_stopped(dc23_unit_entry_t *svc);
static void service_record_all_deps_started(dc23_unit_entry_t *svc);
static bool service_record_start_check_dependencies(dc23_unit_entry_t *svc);
static bool service_record_check_deps_started(dc23_unit_entry_t *svc);
static void service_record_release_dependencies(dc23_unit_entry_t *svc);
static void service_record_initiate_start(dc23_unit_entry_t *svc);
static void service_record_do_start(dc23_unit_entry_t *svc);
void service_record_do_stop(dc23_unit_entry_t *svc, bool dc23_with_reboot);
static bool service_record_stop_dependents(dc23_unit_entry_t *svc, bool dc23_keep_soft_links,
        bool dc23_reboot_prereqs);
bool service_record_stop_check_dependents(dc23_unit_entry_t *svc);
static void service_record_queue_for_console(dc23_unit_entry_t *svc);
static void service_record_release_console(dc23_unit_entry_t *svc);

static bool ensure_dep_capacity(dc23_unit_entry_t *svc, size_t dc23_needed);
static bool ensure_dependent_capacity(dc23_unit_entry_t *svc, size_t dc23_needed);
static bool ensure_listener_capacity(dc23_unit_entry_t *svc, size_t dc23_needed);
static void remove_dep_at_index(dc23_unit_entry_t *svc, size_t idx);
static void detach_dep_at_index(dc23_unit_entry_t *svc, size_t idx);

static bool service_record_default_did_exit_clean([[maybe_unused]] dc23_unit_entry_t *svc)
{
    return true;
}

static void kill_all_timer_cb(void *user);

/* --------------------------------------------------------------------------
 * Default vtable behaviour for base dc23_unit_entry_t
 * -------------------------------------------------------------------------- */

static bool service_record_default_bring_up(dc23_unit_entry_t *svc)
{
    service_record_started(svc);
    return true;
}

static void service_record_default_bring_down(dc23_unit_entry_t *svc)
{
    service_record_stopped(svc);
}

static bool service_record_default_issue_start_interrupt([[maybe_unused]] dc23_unit_entry_t *svc)
{
    return true;
}

bool service_record_default_can_interrupt_start([[maybe_unused]] dc23_unit_entry_t *svc)
{
    return false;
}

void service_record_default_becoming_inactive([[maybe_unused]] dc23_unit_entry_t *svc)
{
}

int service_record_default_get_output_pipe_fd([[maybe_unused]] dc23_unit_entry_t *svc)
{
    return -1;
}

void service_record_default_transfer_output_pipe([[maybe_unused]] dc23_unit_entry_t *svc,
        int *read_fd, int *write_fd)
{
    *read_fd = -1;
    *write_fd = -1;
}

pid_t service_record_default_get_pid([[maybe_unused]] dc23_unit_entry_t *svc)
{
    return -1;
}

static void service_record_default_destroy(dc23_unit_entry_t *svc)
{
    service_record_destroy(svc);
    free(svc);
}

/* Vtables for concrete service types. */
static const dc23_unit_vtable_t service_record_default_vtable = {
    .dc23_bring_up = service_record_default_bring_up,
    .dc23_bring_down = service_record_default_bring_down,
    .dc23_can_interrupt_start = service_record_default_can_interrupt_start,
    .dc23_issue_start_interrupt = service_record_default_issue_start_interrupt,
    .dc23_becoming_idle = service_record_default_becoming_inactive,
    .dc23_get_output_pipe_fd = service_record_default_get_output_pipe_fd,
    .dc23_transfer_output_pipe = service_record_default_transfer_output_pipe,
    .dc23_get_pid = service_record_default_get_pid,
    .destroy = service_record_default_destroy,
    .dc23_did_exit_clean = service_record_default_did_exit_clean,
};

static const dc23_unit_vtable_t placeholder_service_vtable = {
    .dc23_bring_up = service_record_default_bring_up,
    .dc23_bring_down = service_record_default_bring_down,
    .dc23_can_interrupt_start = service_record_default_can_interrupt_start,
    .dc23_issue_start_interrupt = service_record_default_issue_start_interrupt,
    .dc23_becoming_idle = service_record_default_becoming_inactive,
    .dc23_get_output_pipe_fd = placeholder_service_get_output_pipe_fd,
    .dc23_transfer_output_pipe = placeholder_service_transfer_output_pipe,
    .dc23_get_pid = service_record_default_get_pid,
    .destroy = placeholder_service_destroy,
    .dc23_did_exit_clean = service_record_default_did_exit_clean,
};

static const dc23_unit_vtable_t triggered_service_vtable = {
    .dc23_bring_up = triggered_service_bring_up,
    .dc23_bring_down = service_record_default_bring_down,
    .dc23_can_interrupt_start = triggered_service_can_interrupt_start,
    .dc23_issue_start_interrupt = service_record_default_issue_start_interrupt,
    .dc23_becoming_idle = service_record_default_becoming_inactive,
    .dc23_get_output_pipe_fd = service_record_default_get_output_pipe_fd,
    .dc23_transfer_output_pipe = service_record_default_transfer_output_pipe,
    .dc23_get_pid = service_record_default_get_pid,
    .destroy = service_record_default_destroy,
    .dc23_did_exit_clean = service_record_default_did_exit_clean,
};

/* The one-second grace after the broadcast SIGTERM issued for kill-all-on-stop. The timer is
 * one-shot: the loop has already taken it off the heap by the time this runs, so nothing needs
 * releasing here. What remains is exactly what service_record_execute_transition used to do
 * after its sleep, plus draining whatever the bring-down queued -- a timer callback is not
 * inside service_set_process_queues(), so it has to drain the queue itself. */
static void kill_all_timer_cb(void *user)
{
    dc23_unit_entry_t *svc = (dc23_unit_entry_t *)user;
    /* Fetch the set first: the bring-down may let the record reach its final state, and the
     * record must not be touched afterwards. */
    dc23_unit_set_t *sset = svc->dc23_services;
    svc->waiting_kill_all = false;
    svc->kill_all_timer = DINIT_WATCHER_INVALID;
    kill(-1, SIGKILL);
    svc->vtable->dc23_bring_down(svc);
    if (sset != nullptr) {
        service_set_process_queues(sset);
    }
}

/* --------------------------------------------------------------------------
 * Dynamic-array helpers for dependencies / dependents / listeners
 * -------------------------------------------------------------------------- */

static bool ensure_dep_capacity(dc23_unit_entry_t *svc, size_t dc23_needed)
{
    return c23_ensure_array_capacity(svc->dc23_depends_on, svc->depends_on_capacity, 4, dc23_needed);
}

static bool ensure_dependent_capacity(dc23_unit_entry_t *svc, size_t dc23_needed)
{
    return c23_ensure_array_capacity(svc->dc23_dependents, svc->dependents_capacity, 4, dc23_needed);
}

static bool ensure_listener_capacity(dc23_unit_entry_t *svc, size_t dc23_needed)
{
    return c23_ensure_array_capacity(svc->dc23_listeners, svc->listener_capacity, 4, dc23_needed);
}

static void remove_dep_at_index(dc23_unit_entry_t *svc, size_t idx)
{
    dc23_unit_edge_t *dep = svc->dc23_depends_on[idx];
    dc23_unit_entry_t *to = dep->to;

    /* Remove the pointer from to->dependents. */
    for (size_t j = 0; j < to->dependents_count; j++) {
        if (to->dc23_dependents[j] == dep) {
            memmove(&to->dc23_dependents[j], &to->dc23_dependents[j + 1],
                    (to->dependents_count - j - 1) * sizeof(dc23_unit_edge_t *));
            to->dependents_count--;
            break;
        }
    }

    if (dep->dc23_holding_acq) {
        dep->dc23_holding_acq = false;
        service_record_release(to, true);
    }

    memmove(&svc->dc23_depends_on[idx], &svc->dc23_depends_on[idx + 1],
            (svc->depends_on_count - idx - 1) * sizeof(dc23_unit_edge_t *));
    svc->depends_on_count--;
    free(dep);
}

/* Remove a dependency from svc->depends_on (and from its target's dependents
 * list) without releasing the target. Used when transferring an ordering-only
 * dependency to another service. */
/* Remove the pointer at idx from svc->depends_on without touching the dependency object or the
 * target's dependents list. Used when the object is being moved to another record: ownership and
 * the reverse link both travel with it. */
static void detach_dep_at_index(dc23_unit_entry_t *svc, size_t idx)
{
    memmove(&svc->dc23_depends_on[idx], &svc->dc23_depends_on[idx + 1],
            (svc->depends_on_count - idx - 1) * sizeof(dc23_unit_edge_t *));
    svc->depends_on_count--;
}

/* --------------------------------------------------------------------------
 * service_record lifecycle
 * -------------------------------------------------------------------------- */

/* Returns false if the name cannot be copied. A record without a name is not usable:
 * everything finds services by name, so a NULL here becomes strcmp(NULL, ...) later. Callers
 * that ignore the result keep a record whose name is NULL, which is why the loader checks
 * for it before doing anything else with a freshly built record. */
bool service_record_init(dc23_unit_entry_t *svc, dc23_unit_set_t *set, const char *name)
{
    memset(svc, 0, sizeof(*svc));

    svc->dc23_unit_name = strdup(name);
    svc->dc23_entry_type = ST_PLACEHOLDER;
    svc->dc23_unit_state = SS_STOPPED;
    svc->dc23_want_state = SS_STOPPED;
    svc->dc23_auto_reboot = ARM_NEVER;
    svc->dc23_smooth_recovery = false;
    svc->dc23_term_signal = SIGTERM;
    svc->kill_all_timer = DINIT_WATCHER_INVALID;
    svc->dc23_sock_uid = (uid_t)-1;
    svc->dc23_sock_gid = (gid_t)-1;
    svc->dc23_services = set;
    svc->vtable = &service_record_default_vtable;

    environment_init(&svc->dc23_unit_env);

    return svc->dc23_unit_name != nullptr;
}

/* Legal (from -> to) pairs for service_state. This table is the single place
 * that defines which transitions exist; call sites go through
 * service_set_state() instead of assigning the field, so the model can be
 * reviewed and asserted in one spot. Adding a transition means adding a row. */
struct service_state_transition { uint8_t from; uint8_t to; };

static const struct service_state_transition service_state_transitions[] = {
    { SS_STOPPED,  SS_STARTING },   /* start */
    { SS_STOPPED,  SS_STOPPED  },   /* idempotent */
    { SS_STOPPED,  SS_STOPPING },   /* stop requested on an inactive record */
    { SS_STARTING, SS_STARTED  },   /* ready */
    { SS_STARTING, SS_STOPPING },   /* stop requested while starting */
    { SS_STARTING, SS_STOPPED  },   /* start failed / stopped before ready */
    { SS_STARTING, SS_STARTING },   /* restart while starting */
    { SS_STARTED,  SS_STOPPING },   /* stop */
    { SS_STARTED,  SS_STOPPED  },   /* exited without passing through stop */
    { SS_STARTED,  SS_STARTED  },   /* idempotent */
    { SS_STOPPING, SS_STOPPED  },   /* reached stopped */
    { SS_STOPPING, SS_STOPPING },   /* idempotent, and the prepared_by mask */
    /* Leaving SS_STOPPING for SS_STARTING has three distinct sources, which
     * start_kind distinguishes: an automatic restart after an exit
     * (SVC_START_AUTO_RESTART), an explicit restart (SVC_START_USER_RESTART),
     * and a start that lands during stopping and cancels it before the
     * process is gone (SVC_START_NORMAL). All three are legal. */
    { SS_STOPPING, SS_STARTING },
    /* The stop was cancelled before the process came down: the service never left STARTED in
     * substance, so it returns there directly rather than passing through STARTING. */
    { SS_STOPPING, SS_STARTED },
};

void service_set_state(dc23_unit_entry_t *svc, dc23_unit_state_t dc23_new_state)
{
    dc23_unit_state_t old_state = svc->dc23_unit_state;

    /* Leaving SS_STOPPING abandons a pending kill-all grace: the record is no longer on its way
     * down, so the KILL must not land on a service that has been restarted in the meantime. */
    if (old_state == SS_STOPPING && dc23_new_state != SS_STOPPING && svc->waiting_kill_all) {
        if (dinit_event_loop != nullptr) {
            dinit_event_loop_remove_timer(dinit_event_loop, svc->kill_all_timer);
        }
        svc->waiting_kill_all = false;
        svc->kill_all_timer = DINIT_WATCHER_INVALID;
    }

#ifndef NDEBUG
    if (old_state != dc23_new_state) {
        bool legal = false;
        for (size_t i = 0;
                i < sizeof(service_state_transitions) / sizeof(service_state_transitions[0]);
                i++) {
            if (service_state_transitions[i].from == (uint8_t)old_state
                    && service_state_transitions[i].to == (uint8_t)dc23_new_state) {
                legal = true;
                break;
            }
        }
        assert(legal);
    }
#endif

    svc->dc23_unit_state = dc23_new_state;
}

bool service_record_init_loading(dc23_unit_entry_t *svc, dc23_unit_set_t *set, const char *name)
{
    /* Marking a record that failed to initialise as "loading" is not a cosmetic problem: the
     * flag suppresses reloads and changes what the control protocol reports. */
    if (!service_record_init(svc, set, name)) return false;
    svc->dc23_is_loading = true;
    return true;
}

bool service_record_init_with_deps(dc23_unit_entry_t *svc, dc23_unit_set_t *set, const char *name,
        dc23_unit_type_t dc23_entry_type, const dc23_draft_prereq_t *dc23_deplist, size_t deplist_count)
{
    /* The return value of service_record_init() was ignored here: with no name the record would
     * carry a NULL service_name into the service set (which indexes by name), and every later
     * lookup or log line built from it would be working on a record that does not identify
     * itself. */
    if (!service_record_init(svc, set, name)) {
        return false;
    }
    svc->dc23_entry_type = dc23_entry_type;

    for (size_t i = 0; i < deplist_count; i++) {
        if (service_record_add_dep(svc, dc23_deplist[i].to, dc23_deplist[i].dc23_prereq_type) == nullptr) {
            /* Roll back any dependencies already added (this also drops the dependents entries
             * and any acquisition they took). */
            while (svc->depends_on_count > 0) {
                remove_dep_at_index(svc, svc->depends_on_count - 1);
            }
            /* The base record finished its own initialisation before this loop, and the failure
             * contract for this helper leaves the caller nothing but the object shell to free.
             * Whatever the record already owns - the copied name, the environment map - has to be
             * released here, or the shell gets freed with those pointers still live. */
            service_record_destroy(svc);
            log_simple(DLOG_ERROR, "Out of memory while adding service dependencies");
            return false;
        }
    }
    return true;
}

/* Destroy a record through its vtable; the vtable implementation owns the
 * memory (it is the object's own destructor). Every vtable is complete, so there
 * is no fallback: a table with a missing destructor would be a table defect. */
void service_record_destroy_record(dc23_unit_entry_t *svc)
{
    if (svc == nullptr) {
        return;
    }
    svc->vtable->destroy(svc);
}

void service_record_destroy(dc23_unit_entry_t *svc)
{
    if (svc == nullptr) {
        return;
    }

    environment_free(&svc->dc23_unit_env);

    free(svc->dc23_unit_name);
    free(svc->dc23_sock_path);
    free(svc->dc23_unit_dsc_dir);
    free(svc->dc23_start_on_completion);
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        free(svc->dc23_depends_on[i]);
    }
    free(svc->dc23_depends_on);
    free(svc->dc23_dependents);
    free(svc->dc23_listeners);

    /* A record destroyed during the kill-all grace must not leave a timer pointing at freed
     * memory: the callback would run against a record that no longer exists. */
    if (svc->waiting_kill_all) {
        if (dinit_event_loop != nullptr) {
            dinit_event_loop_remove_timer(dinit_event_loop, svc->kill_all_timer);
        }
        svc->waiting_kill_all = false;
    }

    /* Nothing that is queued may be freed while the queue still points at it: the queue is
     * walked later in the same event-loop turn. absorb_placeholder() moves the nodes over, so a
     * record reaching this point still queued means some other path tore it down mid-transition;
     * dropping the queue entry is the only option that does not leave a pointer into freed
     * storage. */
    if (svc->dc23_services != nullptr) {
        if (dlist_node_is_queued(svc, offsetof(dc23_unit_entry_t, dc23_prop_queue_node))) {
            dlist_unlink(&svc->dc23_services->dc23_prop_queue, svc,
                    offsetof(dc23_unit_entry_t, dc23_prop_queue_node));
        }
        if (dlist_node_is_queued(svc, offsetof(dc23_unit_entry_t, dc23_stop_queue_node))) {
            dlist_unlink(&svc->dc23_services->dc23_stop_queue, svc,
                    offsetof(dc23_unit_entry_t, dc23_stop_queue_node));
        }
        if (dlist_node_is_queued(svc, offsetof(dc23_unit_entry_t, dc23_term_queue_node))) {
            dlist_unlink(&svc->dc23_services->dc23_term_queue, svc,
                    offsetof(dc23_unit_entry_t, dc23_term_queue_node));
        }
    }

    memset(svc, 0, sizeof(*svc));
}

/* --------------------------------------------------------------------------
 * Simple getters / setters
 * -------------------------------------------------------------------------- */

dc23_unit_type_t service_record_get_type(dc23_unit_entry_t *svc)
{
    return svc->dc23_entry_type;
}

dc23_unit_state_t service_record_get_target_state(const dc23_unit_entry_t *svc)
{
    return svc->dc23_want_state;
}

pid_t service_record_get_pid(dc23_unit_entry_t *svc)
{
    return svc->vtable->dc23_get_pid(svc);
}

bool service_record_is_marked_active(dc23_unit_entry_t *svc)
{
    return svc->dc23_start_explicit;
}

bool service_record_set_service_dsc_dir(dc23_unit_entry_t *svc, const char *dc23_dsc_dir)
{
    /* Copy first, commit afterwards: a failed copy must leave the old directory in place,
     * and the caller has to be able to refuse the load. */
    char *copy = dc23_dsc_dir != nullptr ? strdup(dc23_dsc_dir) : nullptr;
    if (dc23_dsc_dir != nullptr && copy == nullptr) return false;
    free(svc->dc23_unit_dsc_dir);
    svc->dc23_unit_dsc_dir = copy;
    return true;
}

void service_record_set_auto_restart(dc23_unit_entry_t *svc, dc23_auto_reboot_mode_t dc23_auto_reboot)
{
    svc->dc23_auto_reboot = dc23_auto_reboot;
}

void service_record_set_smooth_recovery(dc23_unit_entry_t *svc, bool dc23_smooth_recovery)
{
    svc->dc23_smooth_recovery = dc23_smooth_recovery;
}

void service_record_set_flags(dc23_unit_entry_t *svc, const dc23_unit_flags_t *flags)
{
    svc->dc23_onstart_flags = *flags;
}

bool service_record_set_socket_details(dc23_unit_entry_t *svc, const char *dc23_sock_path,
        int dc23_sock_perms, uid_t dc23_sock_uid, gid_t dc23_sock_gid)
{
    /* A service configured with 'socket-listen' but loaded without it would create its socket
     * somewhere else (or not at all), so the copy failure has to reach the loader. Copy first:
     * the old path and permissions stay untouched if this fails. */
    char *copy = dc23_sock_path != nullptr ? strdup(dc23_sock_path) : nullptr;
    if (dc23_sock_path != nullptr && copy == nullptr) return false;
    free(svc->dc23_sock_path);
    svc->dc23_sock_path = copy;
    svc->dc23_sock_perms = dc23_sock_perms;
    svc->dc23_sock_uid = dc23_sock_uid;
    svc->dc23_sock_gid = dc23_sock_gid;
    return true;
}

bool service_record_set_chain_to(dc23_unit_entry_t *svc, const char *dc23_chain_to)
{
    /* Losing this string silently changes start behaviour: the "started" event of the chained
     * service would no longer start this one. Copy first so a failure keeps the old value. */
    char *copy = dc23_chain_to != nullptr ? strdup(dc23_chain_to) : nullptr;
    if (dc23_chain_to != nullptr && copy == nullptr) return false;
    free(svc->dc23_start_on_completion);
    svc->dc23_start_on_completion = copy;
    return true;
}

void service_record_set_log_consumer(dc23_unit_entry_t *svc, dc23_task_unit_t *dc23_consumer)
{
    svc->dc23_log_consumer = dc23_consumer;
}

/* Drop both ends of every 'consumer-of' relationship this record is part of, so that the record
 * can be freed without leaving the other side pointing at it.
 *
 * service_record_prepare_for_unload() handles the dependency graph and nothing else: a
 * 'consumer-of' link is not a dc23_unit_edge_t, it is the pair (`log_consumer`, `consumer_for`), and
 * whoever frees one record has to cut both ends. Upstream never has to: a record it means to
 * dispose of goes through service_set_unload_service() first, which hands the pipe over. This port
 * can abandon a record in place when a type-changing reload fails and the old record cannot be put
 * back (see the replacement rollback in load-service.c), and nothing else removes the link there.
 *
 * The two directions both need doing:
 *  - as a producer, this record holds `log_consumer`, and the consumer holds this record in
 *    `consumer_for`; the consumer's stdin pipe belongs to this record and dies with it, so only
 *    clearing the back reference would leave the consumer reading from freed storage;
 *  - as a consumer, the producer holds this record in `log_consumer`, and clearing *that* first
 *    keeps this record's own destructor (`consumer_for != nullptr` clears the producer's field)
 *    from writing into a record that may already be gone. */
void service_record_detach_consumer_links(dc23_unit_entry_t *svc)
{
    dc23_task_unit_t *dc23_consumer = service_record_get_log_consumer(svc);
    if (dc23_consumer != nullptr) {
        /* Only if the link is still this record's: a consumer that has since been pointed at
         * another producer belongs to that one, and clearing its back pointer here would cut a
         * link between two live records. */
        if (dc23_consumer->dc23_consumer_for == svc) {
            process_service_set_consumer_for(dc23_consumer, nullptr);
        }
        service_record_set_log_consumer(svc, nullptr);
    }

    if (service_record_can_consume(svc)) {
        dc23_task_unit_t *ps = (dc23_task_unit_t *)svc;
        dc23_unit_entry_t *consumed = ps->dc23_consumer_for;
        if (consumed != nullptr
                && (dc23_unit_entry_t *)service_record_get_log_consumer(consumed) == svc) {
            service_record_set_log_consumer(consumed, nullptr);
        }
        process_service_set_consumer_for(ps, nullptr);
    }
}

dc23_task_unit_t *service_record_get_log_consumer(dc23_unit_entry_t *svc)
{
    return svc->dc23_log_consumer;
}

void service_record_set_failure_conditions(dc23_unit_entry_t *svc, dc23_fault_conditions_t conditions)
{
    svc->dc23_fault_conditions = conditions;
}

const char *service_record_get_name(const dc23_unit_entry_t *svc)
{
    return svc->dc23_unit_name;
}

dc23_unit_state_t service_record_get_state(const dc23_unit_entry_t *svc)
{
    return svc->dc23_unit_state;
}

bool service_record_is_waiting_for_console(dc23_unit_entry_t *svc)
{
    return svc->dc23_waiting_for_term;
}

bool service_record_has_console(dc23_unit_entry_t *svc)
{
    return svc->dc23_have_term;
}

void service_record_get_dependencies(dc23_unit_entry_t *svc, dc23_unit_edge_t ***out_deps,
        size_t *out_count)
{
    *out_deps = svc->dc23_depends_on;
    *out_count = svc->depends_on_count;
}

/*
 * Snapshot a service's dependents. The returned array is a copy owned by the
 * caller (free() it); the dependency records stay owned by the service. A copy
 * is required because callers iterate while issuing control replies, which can
 * add or remove dependencies.
 */
/* Take over the dependency links held by a placeholder record.  A placeholder is
 * what remains of a service after "unload": it keeps the links that other records
 * still point at (notably the "before" dependencies which are owned by the *other*
 * service's description).  When the service is loaded again we must reuse those
 * link objects, otherwise the ordering constraints are silently lost. */
/* One of the two operations allowed to retarget a link's endpoints (see dc23_unit_edge_t in
 * service.h): every link the placeholder holds changes hands here, and its entry in the
 * placeholder's array is moved to the replacement in the same iteration. */
static void (*replace_notify)(dc23_unit_entry_t *old_rec, dc23_unit_entry_t *new_rec);

void service_set_replace_notify(void (*fn)(dc23_unit_entry_t *old_rec, dc23_unit_entry_t *new_rec))
{
    replace_notify = fn;
}

void service_record_notify_replaced(dc23_unit_entry_t *old_rec, dc23_unit_entry_t *new_rec)
{
    if (replace_notify != nullptr) {
        replace_notify(old_rec, new_rec);
    }
}

/* Take back the links that the *description* of the record being replaced owned, so that a
 * type-changing reload cannot carry the old configuration's dependency graph into a record that
 * was just built from the new one.
 *
 * An outgoing link belongs to this record's description unless it is a "before" link: those are
 * recorded on the side that has to start first, so a DT_BEFORE entry here was created by the
 * description of the service being ordered against, and that description is not being reloaded.
 * Everything else (depends-on, waits-for, depends-ms, after, prepared-by) is precisely what
 * update_depenencies() has just rebuilt on the replacement from the new description; moving the
 * old copies too either duplicates an edge that still exists - two links from the same dependent
 * to the same target, each holding its own acquisition - or resurrects one the new description
 * dropped.
 *
 * An incoming DT_BEFORE link is the other half of our own description's "before = <target>": the
 * new description re-creates it from its own text, so this copy goes, and it has to go through
 * the other record's array because that is where it is owned from. */
static void drop_description_owned_links(dc23_unit_entry_t *ph)
{
    size_t i = 0;
    while (i < ph->depends_on_count) {
        dc23_unit_edge_t *dep = ph->dc23_depends_on[i];
        if (dep->dc23_prereq_type == DT_BEFORE) {
            i++;
            continue;
        }
        /* rm_dep() re-reads the array by identity, so it is safe to call it while walking:
         * a successful removal shrinks the array under the index and the same index is then
         * looked at again. A miss means the array is not the owner of the object; leaving it
         * for the destroy is the only option that does not free somebody else's link. */
        dc23_unit_entry_t *to = dep->to;
        dc23_prereq_kind_t dc23_prereq_type = dep->dc23_prereq_type;
        if (!service_record_rm_dep(ph, to, dc23_prereq_type)) {
            i++;
        }
    }

    i = 0;
    while (i < ph->dependents_count) {
        dc23_unit_edge_t *dept = ph->dc23_dependents[i];
        if (dept->dc23_prereq_type != DT_BEFORE) {
            i++;
            continue;
        }
        dc23_unit_entry_t *from = dept->from;
        if (!service_record_rm_dep(from, ph, DT_BEFORE)) {
            i++;
        }
    }
}

/* Shared body of the two take-over operations. `ordering_only` selects the situation:
 *
 * - false: a placeholder hands back the links it was holding for an unloaded service (#90). A
 *   placeholder can only hold "before"/"after" links - unload refuses a record with any other
 *   kind of dependent - so everything it holds moves, and nothing may be dropped.
 * - true: a stopped service changed type and the record was replaced (#139). The replacement has
 *   already been given its dependencies from the new description, so the old record's own links
 *   must be dropped first (drop_description_owned_links()) and only the ordering links that
 *   belong to other descriptions move. */
static bool absorb_links(dc23_unit_entry_t *ph, dc23_unit_entry_t *svc, bool ordering_only)
{
    if (ph == nullptr || svc == nullptr || ph == svc) {
        return false;
    }

    /* Reserve before anything is dropped: dropping is not reversible, so it may only happen once
     * the operation can no longer fail. The counts are the pre-drop ones, which is the worst
     * case - a few spare slots are cheaper than half a take-over. */
    if (!ensure_dep_capacity(svc, svc->depends_on_count + ph->depends_on_count)
            || !ensure_dependent_capacity(svc, svc->dependents_count + ph->dependents_count)) {
        return false;
    }

    if (ordering_only) {
        drop_description_owned_links(ph);
    }

    for (size_t i = 0; i < ph->depends_on_count; i++) {
        dc23_unit_edge_t *dep = ph->dc23_depends_on[i];
        dep->from = svc;
        svc->dc23_depends_on[svc->depends_on_count++] = dep;
    }
    ph->depends_on_count = 0;

    for (size_t i = 0; i < ph->dependents_count; i++) {
        dc23_unit_edge_t *dept = ph->dc23_dependents[i];
        dept->to = svc;
        svc->dc23_dependents[svc->dependents_count++] = dept;
    }
    ph->dependents_count = 0;

    /* What is left is the service's standing obligations and wishes, which belong to the service
     * and not to the record object that happens to hold the links. Several of the dependent links
     * just moved here hold an acquisition against this target (`dep->holding_acq`), so the count
     * backing those holds has to move with them: losing it makes the later release decrement a
     * count that was never taken (it goes negative and the service is then never considered
     * released), and drops the start a live dependent has already asked for. `start_explicit`
     * covers one of those references and travels with it, so the token and the count stay
     * paired. */
    svc->dc23_required_by += ph->dc23_required_by;
    ph->dc23_required_by = 0;
    if (ph->dc23_start_explicit) {
        svc->dc23_start_explicit = true;
        ph->dc23_start_explicit = false;
    }
    if (ph->dc23_want_state == SS_STARTED) {
        svc->dc23_want_state = SS_STARTED;
    }

    /* Pending propagation work likewise belongs to the service; it is also a pointer into the
     * record, so it cannot be left behind for the destroy. */
    svc->dc23_prop_require |= ph->dc23_prop_require;
    svc->dc23_prop_drop |= ph->dc23_prop_drop;
    svc->dc23_prop_fault |= ph->dc23_prop_fault;
    svc->dc23_prop_start |= ph->dc23_prop_start;
    svc->dc23_prop_stop |= ph->dc23_prop_stop;
    svc->dc23_prop_pin_dpt |= ph->dc23_prop_pin_dpt;
    ph->dc23_prop_require = false;
    ph->dc23_prop_drop = false;
    ph->dc23_prop_fault = false;
    ph->dc23_prop_start = false;
    ph->dc23_prop_stop = false;
    ph->dc23_prop_pin_dpt = false;

    /* The pins are what the dependents asked of this service, not properties of the record object
     * that happens to hold them: a pinned service that changes type stays pinned, and
     * `dept_pinned_started` is a *computed* transitive pin that nothing recomputes until the next
     * propagation runs, so leaving it behind silently unpins the service in between. */
    svc->dc23_pinned_halted |= ph->dc23_pinned_halted;
    svc->dc23_pinned_running |= ph->dc23_pinned_running;
    svc->dc23_dept_pinned_running |= ph->dc23_dept_pinned_running;
    ph->dc23_pinned_halted = false;
    ph->dc23_pinned_running = false;
    ph->dc23_dept_pinned_running = false;

    /* Registrations belong to the service too: a connection that holds a handle must keep
     * receiving its events after the swap, and the listener objects are live connection state, so
     * moving the array costs nothing and cannot fail. Moving it here is also what makes the
     * control layer's handle remap allocation-free - a fresh replacement record has no listener
     * capacity, and re-registering would allocate on the path that runs while the old record is
     * already being taken apart. */
    if (svc->listener_count == 0 && ph->listener_count > 0) {
        svc->dc23_listeners = ph->dc23_listeners;
        svc->listener_count = ph->listener_count;
        svc->listener_capacity = ph->listener_capacity;
        ph->dc23_listeners = nullptr;
        ph->listener_count = 0;
        ph->listener_capacity = 0;
    }

    /* Queue membership is by record pointer. Move it, rather than leaving a node that points into
     * the record that is about to be freed, and rather than losing the work item. */
    dc23_unit_set_t *sset = ph->dc23_services != nullptr ? ph->dc23_services : svc->dc23_services;
    if (sset != nullptr) {
        if (dlist_node_is_queued(ph, offsetof(dc23_unit_entry_t, dc23_prop_queue_node))) {
            dlist_unlink(&sset->dc23_prop_queue, ph, offsetof(dc23_unit_entry_t, dc23_prop_queue_node));
            service_set_add_prop_queue(sset, svc);
        }
        if (dlist_node_is_queued(ph, offsetof(dc23_unit_entry_t, dc23_stop_queue_node))) {
            dlist_unlink(&sset->dc23_stop_queue, ph, offsetof(dc23_unit_entry_t, dc23_stop_queue_node));
            if (!dlist_node_is_queued(svc, offsetof(dc23_unit_entry_t, dc23_stop_queue_node))) {
                dlist_append(&sset->dc23_stop_queue, svc, offsetof(dc23_unit_entry_t, dc23_stop_queue_node));
            }
        }
        if (dlist_node_is_queued(ph, offsetof(dc23_unit_entry_t, dc23_term_queue_node))) {
            /* Swapped in place: going through service_set_append_console_queue() here would
             * toggle the console-log flag against a queue that is momentarily empty. */
            dlist_unlink(&sset->dc23_term_queue, ph, offsetof(dc23_unit_entry_t, dc23_term_queue_node));
            if (!dlist_node_is_queued(svc, offsetof(dc23_unit_entry_t, dc23_term_queue_node))) {
                dlist_append(&sset->dc23_term_queue, svc, offsetof(dc23_unit_entry_t, dc23_term_queue_node));
            }
        }
    }

    /* The placeholder may also own the output pipe of the unloaded service, so that a log
     * consumer keeps reading across an unload/reload. Move the pipe (and the consumer back
     * reference) onto the replacement record. */
    dc23_task_unit_t *dc23_consumer = service_record_get_log_consumer(ph);
    if (dc23_consumer != nullptr) {
        int read_fd = -1;
        int write_fd = -1;
        ph->vtable->dc23_transfer_output_pipe(ph, &read_fd, &write_fd);
        /* Only a process-like record has the pipe fields. Every vtable carries a
         * transfer_output_pipe callback, so testing the callback alone proves nothing: casting
         * an internal service here writes past the end of its allocation. Records of any other
         * type take the closing branch. */
        bool pipe_capable = svc->dc23_entry_type == ST_PROCESS || svc->dc23_entry_type == ST_BGPROCESS
                || svc->dc23_entry_type == ST_SCRIPTED;
        if ((read_fd != -1 || write_fd != -1) && pipe_capable) {
            /* transfer_output_pipe is a symmetric getter/setter pair in this port: reading
             * with -1 fds hands ownership over. Store them directly when possible. */
            base_process_service_set_output_pipe_fds((dc23_task_base_t *)svc,
                    read_fd, write_fd);
        }
        else {
            if (read_fd != -1) close(read_fd);
            if (write_fd != -1) close(write_fd);
        }
        if (pipe_capable) {
            service_record_set_log_consumer(svc, dc23_consumer);
            process_service_set_consumer_for(dc23_consumer, svc);
        }
        else {
            /* The replacement cannot provide an output pipe, so the relationship cannot be
             * carried over: the consumer is detached from a producer that no longer exists
             * instead of pointing at a record that will never write anything. Upstream only
             * transfers the consumer when the new type is process-like, for the same reason. */
            process_service_set_consumer_for(dc23_consumer, nullptr);
        }
        service_record_set_log_consumer(ph, nullptr);
    }

    return true;
}

bool service_record_absorb_placeholder(dc23_unit_entry_t *ph, dc23_unit_entry_t *svc)
{
    return absorb_links(ph, svc, false);
}

bool service_record_take_over_replaced(dc23_unit_entry_t *replaced, dc23_unit_entry_t *svc)
{
    return absorb_links(replaced, svc, true);
}

/* Returns false when the snapshot could not be allocated. Callers must not treat that as
 * "no dependents": a null array with a zero count is then indistinguishable from a service
 * that genuinely has none, and every decision made on it (gentle stop, wake, depth
 * recomputation) would be made on invented information. */
bool service_record_get_dependents(dc23_unit_entry_t *svc, dc23_unit_edge_t ***out_dependents,
        size_t *out_count)
{
    *out_count = 0;
    *out_dependents = nullptr;

    if (svc->dependents_count == 0) {
        return true;
    }

    dc23_unit_edge_t **copy = (dc23_unit_edge_t **)malloc(
            svc->dependents_count * sizeof(dc23_unit_edge_t *));
    if (copy == nullptr) {
        return false;
    }

    memcpy(copy, svc->dc23_dependents, svc->dependents_count * sizeof(dc23_unit_edge_t *));
    *out_dependents = copy;
    *out_count = svc->dependents_count;
    return true;
}

dc23_unit_edge_t *service_record_add_dep(dc23_unit_entry_t *svc, dc23_unit_entry_t *to,
        dc23_prereq_kind_t dc23_prereq_type)
{
    /* Allocate space first so that we never leave a partially-constructed dependency. */
    if (!ensure_dep_capacity(svc, svc->depends_on_count + 1)) {
        return nullptr;
    }
    if (!ensure_dependent_capacity(to, to->dependents_count + 1)) {
        return nullptr;
    }

    dc23_unit_edge_t *dep = service_dep_new(svc, to, dc23_prereq_type);
    if (dep == nullptr) {
        return nullptr;
    }
    svc->dc23_depends_on[svc->depends_on_count++] = dep;

    to->dc23_dependents[to->dependents_count++] = dep;

    if (dc23_prereq_type != DT_BEFORE && dc23_prereq_type != DT_AFTER) {
        if (dc23_prereq_type == DT_REGULAR || dc23_prereq_type == DT_PREPARED_BY
                || to->dc23_unit_state == SS_STARTED || to->dc23_unit_state == SS_STARTING) {
            if (svc->dc23_unit_state == SS_STARTING || svc->dc23_unit_state == SS_STARTED) {
                service_record_require(to);
                dep->dc23_holding_acq = true;
            }
        }
    }

    return dep;
}

bool service_record_rm_dep(dc23_unit_entry_t *svc, dc23_unit_entry_t *to,
        dc23_prereq_kind_t dc23_prereq_type)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
        if (dep->to == to && dep->dc23_prereq_type == dc23_prereq_type) {
            remove_dep_at_index(svc, i);
            return true;
        }
    }
    return false;
}

void service_record_start_dep([[maybe_unused]] dc23_unit_entry_t *svc, dc23_unit_edge_t *dep)
{
    if (!dep->dc23_holding_acq) {
        service_record_require(dep->to);
        dep->dc23_holding_acq = true;
    }
}

unsigned service_record_get_dep_depth(dc23_unit_entry_t *svc)
{
    return svc->dc23_prereq_depth;
}

void service_record_set_dep_depth(dc23_unit_entry_t *svc, unsigned dc23_prereq_depth)
{
    svc->dc23_prereq_depth = dc23_prereq_depth;
}

/* Depth of a service = 1 + depth of its deepest dependency, 0 when it has none. Only
 * "downward" edges count: 'before'/'after' record ordering (a service that merely has to
 * start later is not nested inside us), and counting them inflates the
 * depth and can trip MAX_DEP_DEPTH for a graph whose real nesting is shallow.
 *
 * The point of the number is to bound load recursion and dependency-chain walking, so the
 * *longest* path is what matters. Taking the shortest branch instead would let a graph whose
 * shallowest branch is short through no matter how deep the rest is. */
unsigned service_record_compute_dep_depth(dc23_unit_entry_t *svc)
{
    unsigned depth = 0;
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
        if (dep->dc23_prereq_type == DT_BEFORE || dep->dc23_prereq_type == DT_AFTER) {
            continue;
        }
        unsigned candidate = service_record_get_dep_depth(dep->to) + 1;
        if (candidate > depth) depth = candidate;
    }
    return depth;
}

/* --------------------------------------------------------------------------
 * Listener management
 * -------------------------------------------------------------------------- */

bool service_record_add_listener(dc23_unit_entry_t *svc, dc23_unit_watcher_t *dc23_observer)
{
    for (size_t i = 0; i < svc->listener_count; i++) {
        if (svc->dc23_listeners[i] == dc23_observer) {
            return true;
        }
    }
    if (!ensure_listener_capacity(svc, svc->listener_count + 1)) {
        return false;
    }
    svc->dc23_listeners[svc->listener_count++] = dc23_observer;
    return true;
}

void service_record_remove_listener(dc23_unit_entry_t *svc, dc23_unit_watcher_t *dc23_observer)
{
    for (size_t i = 0; i < svc->listener_count; i++) {
        if (svc->dc23_listeners[i] == dc23_observer) {
            memmove(&svc->dc23_listeners[i], &svc->dc23_listeners[i + 1],
                    (svc->listener_count - i - 1) * sizeof(dc23_unit_watcher_t *));
            svc->listener_count--;
            return;
        }
    }
}

/* --------------------------------------------------------------------------
 * Reference / unload helpers
 * -------------------------------------------------------------------------- */

bool service_record_has_lone_ref(dc23_unit_entry_t *svc, bool dc23_check_prereqs)
{
    if (dc23_check_prereqs) {
        for (size_t i = 0; i < svc->dependents_count; i++) {
            dc23_unit_edge_t *dept = svc->dc23_dependents[i];
            if (dept->dc23_prereq_type != DT_BEFORE && dept->dc23_prereq_type != DT_AFTER) {
                return false;
            }
        }
    }
    return svc->listener_count == 1;
}

bool service_record_has_listener(const dc23_unit_entry_t *svc, const dc23_unit_watcher_t *dc23_observer)
{
    if (dc23_observer == nullptr) {
        return false;
    }
    for (size_t i = 0; i < svc->listener_count; i++) {
        if (svc->dc23_listeners[i] == dc23_observer) {
            return true;
        }
    }
    return false;
}

bool service_record_is_unrefd(dc23_unit_entry_t *svc)
{
    return svc->depends_on_count == 0 && svc->dependents_count == 0
            && svc->dc23_log_consumer == nullptr;
}

/* Drop `dep` from `to->dependents`. Returns false when it was not there, which means the two
 * sides of the link already disagreed before anyone asked for the removal. */
static bool dep_remove_ref(dc23_unit_entry_t *to, dc23_unit_edge_t *dep)
{
    for (size_t j = 0; j < to->dependents_count; j++) {
        if (to->dc23_dependents[j] == dep) {
            memmove(&to->dc23_dependents[j], &to->dc23_dependents[j + 1],
                    (to->dependents_count - j - 1) * sizeof(dc23_unit_edge_t *));
            to->dependents_count--;
            return true;
        }
    }
    return false;
}

static bool dependents_contains(const dc23_unit_entry_t *to, const dc23_unit_edge_t *dep)
{
    for (size_t j = 0; j < to->dependents_count; j++) {
        if (to->dc23_dependents[j] == dep) return true;
    }
    return false;
}

static bool depends_on_contains(const dc23_unit_entry_t *from, const dc23_unit_edge_t *dep)
{
    for (size_t j = 0; j < from->depends_on_count; j++) {
        if (from->dc23_depends_on[j] == dep) return true;
    }
    return false;
}

/* Can this record be unloaded without the graph becoming unexplainable?
 *
 * Unloading destroys the record, so any link this function cannot account for is either dropped
 * (a dependent silently loses an ordering constraint) or left pointing at freed memory. Both are
 * invisible afterwards: the record that held the evidence is gone, and the invariant checker
 * walks only what is still reachable from the set. Refusing is the only answer that keeps the
 * defect observable -- the caller reports the failure and the graph stays exactly as it was,
 * wrong in the same way it was wrong before, but still there to be inspected.
 *
 * This is a read-only pass. service_record_prepare_for_unload() still has to tolerate a
 * corrupted graph, because the loader calls it on records whose load failed and which must be
 * torn down regardless of what state the graph is in.
 */
bool service_record_unload_preconditions_ok(dc23_unit_entry_t *svc, const char **why)
{
    const char *unused = nullptr;
    if (why == nullptr) {
        why = &unused;
    }
    *why = nullptr;

    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
        if (dep == nullptr) { *why = "null dependency in depends_on"; return false; }
        if (dep->from != svc) { *why = "dependency owner is not the record being unloaded"; return false; }
        if (dep->to == nullptr) { *why = "dependency with no target"; return false; }
        if (!dependents_contains(dep->to, dep)) {
            *why = "target does not reference the dependency";
            return false;
        }
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (dept == nullptr) { *why = "null dependency in dependents"; return false; }
        if (dept->to != svc) { *why = "dependent link targets another record"; return false; }
        if (dept->from == nullptr) { *why = "dependent link with no owner"; return false; }
        if (!depends_on_contains(dept->from, dept)) {
            *why = "dependent link is not owned by its source";
            return false;
        }
    }

    /* The checks above only look at the record being unloaded, and that is not enough: a link that
     * lives in another record's depends_on and points at this one is invisible from here when the
     * referring side has lost it. Unload would then destroy the record this link points at and
     * leave the other record holding a pointer into freed memory -- with nothing left to inspect.
     * So walk every record for links that involve this one and require both sides to agree. */
    dc23_unit_set_t *set = svc->dc23_services;
    if (set != nullptr) {
        for (size_t r = 0; r < set->records_count; r++) {
            dc23_unit_entry_t *rec = set->dc23_entries[r];
            if (rec == nullptr) {
                *why = "null record in service set";
                return false;
            }
            for (size_t i = 0; i < rec->depends_on_count; i++) {
                dc23_unit_edge_t *dep = rec->dc23_depends_on[i];
                if (dep == nullptr) {
                    *why = "null dependency in the service set";
                    return false;
                }
                if (dep->from != svc && dep->to != svc) {
                    continue;
                }
                if (dep->from != rec) {
                    *why = "dependency owner does not own the array entry";
                    return false;
                }
                if (dep->to == nullptr) {
                    *why = "dependency with no target";
                    return false;
                }
                if (!dependents_contains(dep->to, dep)) {
                    *why = "a link to or from this record is not referenced by its target";
                    return false;
                }
            }
            /* The mirror image, and the one that hides better: a referrer that still points at a
             * link its owner no longer has. Walking depends_on cannot see it -- the link is not in
             * any depends_on array at all -- so it has to be looked for from the dependents side. */
            for (size_t i = 0; i < rec->dependents_count; i++) {
                dc23_unit_edge_t *dept = rec->dc23_dependents[i];
                if (dept == nullptr) {
                    *why = "null dependent link in the service set";
                    return false;
                }
                if (dept->from != svc && dept->to != svc) {
                    continue;
                }
                if (dept->to != rec) {
                    *why = "dependent link points at a record that does not list it";
                    return false;
                }
                if (dept->from == nullptr) {
                    *why = "dependent link with no owner";
                    return false;
                }
                if (!depends_on_contains(dept->from, dept)) {
                    *why = "a dependent link is not owned by its source";
                    return false;
                }
            }
        }
    }

    return true;
}

void service_record_prepare_for_unload(dc23_unit_entry_t *svc)
{
    /* Remove all dependencies, and free the link objects with the links.
     *
     * dep_remove_ref() only drops the back pointer from the target's `dependents` array; the
     * dc23_unit_edge_t itself belongs to this record and was reached through `depends_on`. The
     * count is zeroed below so that the later destroy does not walk the array twice, and that
     * same zeroing used to be the only thing that happened to these objects: the destroy loop
     * is bounded by `depends_on_count`, so every detached link leaked. Unload/reload cycles
     * grew memory in proportion to the number of removed links. */
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
        dc23_unit_entry_t *dc23_prereq = dep->to;

        if (dc23_prereq == nullptr) {
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: dependency with no target");
            free(dep);
            continue;
        }
        if (!dep_remove_ref(dc23_prereq, dep)) {
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: target did not reference the dependency");
        }

        if (dep->dc23_prereq_type == DT_AFTER && dc23_prereq->dc23_entry_type == ST_PLACEHOLDER
                && service_record_is_unrefd(dc23_prereq)) {
            service_set_remove_service(svc->dc23_services, dc23_prereq);
            /* The vtable destroy owns the release: placeholder_service_destroy() ends with
             * free() on the record it is given, exactly like service_record_destroy_record().
             * Freeing here as well was a double free -- reached only when the unloaded record is
             * the placeholder's last referrer, which is why nothing caught it until a chain was
             * built on purpose. */
            service_record_destroy_record(dc23_prereq);
        }

        /* After the branch above, which still reads dep_type: the object is released here. */
        free(dep);
    }
    svc->depends_on_count = 0;

    /* Remove all dependents (only expected for "before" ordering links).
     *
     * The array is detached first and iterated from a private snapshot. remove_dep_at_index()
     * can release the record, and release can run stop propagation, which walks and rewrites
     * dependency lists of services on the far side of the graph -- including this one. Iterating
     * live indices across a call that may re-enter would let the loop skip a link or read past
     * the shrunk array. Taking the array out of the record makes the loop's view immutable. */
    _cleanup_free_ dc23_unit_edge_t **snapshot = svc->dc23_dependents;
    size_t n_snapshot = svc->dependents_count;
    svc->dc23_dependents = nullptr;
    svc->dependents_count = 0;
    svc->dependents_capacity = 0;

    for (size_t i = n_snapshot; i > 0; i--) {
        dc23_unit_edge_t *dept = snapshot[i - 1];
        if (dept == nullptr) {
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: null dependent link");
            continue;
        }

        dc23_unit_entry_t *dc23_before_unit = dept->from;
        if (dc23_before_unit == nullptr) {
            /* Nobody owns the link: nothing can ever reach it again, and it points at the record
             * that is about to be destroyed. Freeing it is the only option that neither leaks
             * the object nor leaves a pointer into freed memory. */
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: dependent link with no owner; dropping it");
            free(dept);
            continue;
        }

        /* Only remove the entry that is actually this dependency. A bare index initialised to 0
         * and left at 0 on a miss deletes the *first* dependency of an unrelated service and
         * frees it, which corrupts the graph silently (and reads past the end when the list is
         * empty). Upstream removes by object identity and does nothing on a miss; so do we. */
        size_t idx = 0;
        bool found = false;
        for (size_t k = 0; k < dc23_before_unit->depends_on_count; k++) {
            if (dc23_before_unit->dc23_depends_on[k] == dept) { idx = k; found = true; break; }
        }
        if (!found) {
            /* The owner's array does not know this link, so nothing owns it. Releasing a target
             * on behalf of a link that does not exist would decrement a count that was never
             * incremented; drop the object and say so. */
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: dependent link not found; dropping it");
            free(dept);
            continue;
        }
        remove_dep_at_index(dc23_before_unit, idx);

        if (dc23_before_unit->dc23_entry_type == ST_PLACEHOLDER && service_record_is_unrefd(dc23_before_unit)) {
            service_set_remove_service(svc->dc23_services, dc23_before_unit);
            service_record_destroy_record(dc23_before_unit);   /* frees the record itself too */
        }
    }
}

/* --------------------------------------------------------------------------
 * State machine
 * -------------------------------------------------------------------------- */

void service_record_start(dc23_unit_entry_t *svc)
{
    if (svc->dc23_pinned_halted) {
        return;
    }
    /* One user-visible reference. start_explicit is a one-shot token: it marks
     * that this reference has not been released yet, so the decrement happens
     * exactly once even when several teardown paths inspect the record.
     * Clearing the token never implies a decrement by itself; only
     * service_record_stop() / service_record_release() drop the count. */
    if (!svc->dc23_start_explicit) {
        svc->dc23_required_by++;
        svc->dc23_start_explicit = true;
    }
    service_record_do_start(svc);
}

void service_record_stop(dc23_unit_entry_t *svc, bool dc23_bring_down)
{
    if (svc->dc23_start_explicit) {
        /* Consume the token and drop its reference together, so a later
         * teardown path that finds start_explicit clear will not release it a
         * second time. */
        svc->dc23_start_explicit = false;
        svc->dc23_required_by--;
    }

    if (dc23_bring_down || svc->dc23_required_by == 0) {
        svc->dc23_want_state = SS_STOPPED;
    }

    if (service_record_is_start_pinned(svc)) {
        return;
    }

    if (svc->dc23_required_by == 0) {
        dc23_bring_down = true;
        svc->dc23_prop_drop = !svc->dc23_prop_require;
        if (svc->dc23_prop_drop) {
            service_set_add_prop_queue(svc->dc23_services, svc);
        }
    }

    if (dc23_bring_down && svc->dc23_unit_state != SS_STOPPED) {
        svc->dc23_stop_reason = SRD_NORMAL;
        service_record_do_stop(svc, false);
    }
}

bool service_record_restart(dc23_unit_entry_t *svc)
{
    if (svc->dc23_unit_state == SS_STARTED) {
        svc->dc23_stop_reason = SRD_NORMAL;
        svc->dc23_force_stop = true;
        service_record_do_stop(svc, true);
        return true;
    }
    return false;
}

void service_record_forced_stop(dc23_unit_entry_t *svc)
{
    if (svc->dc23_force_stop) {
        return;
    }
    if (svc->dc23_unit_state != SS_STOPPED) {
        svc->dc23_force_stop = true;
        if (!service_record_is_start_pinned(svc)) {
            svc->dc23_prop_stop = true;
            service_set_add_prop_queue(svc->dc23_services, svc);
        }
    }
}

void service_record_pin_start(dc23_unit_entry_t *svc)
{
    if (!svc->dc23_pinned_running) {
        if (!svc->dc23_dept_pinned_running) {
            for (size_t i = 0; i < svc->depends_on_count; i++) {
                dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
                if (service_dep_is_hard(dep) && !dep->to->dc23_dept_pinned_running) {
                    dep->to->dc23_prop_pin_dpt = true;
                    service_set_add_prop_queue(svc->dc23_services, dep->to);
                }
            }
        }
        svc->dc23_pinned_running = true;
    }
}

void service_record_pin_stop(dc23_unit_entry_t *svc)
{
    svc->dc23_pinned_halted = true;
}

void service_record_unpin(dc23_unit_entry_t *svc)
{
    if (svc->dc23_pinned_running) {
        svc->dc23_pinned_running = false;

        if (svc->dc23_dept_pinned_running) {
            return;
        }

        for (size_t i = 0; i < svc->depends_on_count; i++) {
            dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
            if (service_dep_is_hard(dep) && dep->to->dc23_dept_pinned_running) {
                dep->to->dc23_prop_pin_dpt = true;
                service_set_add_prop_queue(svc->dc23_services, dep->to);
            }
        }

        if (svc->dc23_unit_state == SS_STARTED) {
            if (svc->dc23_required_by == 0) {
                svc->dc23_prop_drop = true;
                service_set_add_prop_queue(svc->dc23_services, svc);
            }

            if (svc->dc23_want_state == SS_STOPPED || svc->dc23_force_stop) {
                service_record_do_stop(svc, false);
                service_set_process_queues(svc->dc23_services);
            }
        }
    }

    if (svc->dc23_pinned_halted) {
        svc->dc23_pinned_halted = false;
    }
}

bool service_record_is_start_pinned(dc23_unit_entry_t *svc)
{
    return svc->dc23_pinned_running || svc->dc23_dept_pinned_running;
}

bool service_record_is_stop_pinned(dc23_unit_entry_t *svc)
{
    return svc->dc23_pinned_halted;
}



bool service_record_was_start_skipped(dc23_unit_entry_t *svc)
{
    return svc->dc23_start_skipped;
}

void service_record_require(dc23_unit_entry_t *svc)
{
    if (svc->dc23_required_by++ == 0) {
        if (svc->dc23_unit_state != SS_STARTING && svc->dc23_unit_state != SS_STARTED) {
            svc->dc23_prop_start = true;
            service_set_add_prop_queue(svc->dc23_services, svc);
        }
    }
}

void service_record_release(dc23_unit_entry_t *svc, bool dc23_issue_stop)
{
    if (--svc->dc23_required_by == 0) {
        if (svc->dc23_unit_state == SS_STOPPING) {
            if (svc->dc23_want_state == SS_STARTED && !service_record_is_start_pinned(svc)) {
                service_record_notify_listeners(svc, SEVT_STARTCANCELLED);
            }
        }
        svc->dc23_want_state = SS_STOPPED;

        if (service_record_is_start_pinned(svc)) {
            return;
        }

        svc->dc23_prop_drop = !svc->dc23_prop_require;
        svc->dc23_prop_require = false;
        if (svc->dc23_prop_drop) {
            service_set_add_prop_queue(svc->dc23_services, svc);
        }

        if (svc->dc23_unit_state != SS_STOPPED && svc->dc23_unit_state != SS_STOPPING && dc23_issue_stop) {
            svc->dc23_stop_reason = SRD_NORMAL;
            service_record_do_stop(svc, false);
        }
    }
}

static void service_record_release_dependencies(dc23_unit_entry_t *svc)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dc23_prereq = svc->dc23_depends_on[i];
        dc23_unit_entry_t *dc23_prereq_to = dc23_prereq->to;
        if (dc23_prereq->dc23_holding_acq) {
            dc23_prereq->dc23_holding_acq = false;
            service_record_release(dc23_prereq_to, true);
        }
    }
}

static void service_record_do_start(dc23_unit_entry_t *svc)
{
    bool dc23_was_live = svc->dc23_unit_state != SS_STOPPED;

    svc->dc23_want_state = SS_STARTED;

    if (svc->dc23_pinned_halted) {
        if (!dc23_was_live) {
            svc->dc23_stop_reason = SRD_FAILED;
            service_record_failed_to_start(svc, false, false);
        }
        return;
    }

    if (!dc23_was_live) {
        for (size_t i = 0; i < svc->dependents_count; i++) {
            dc23_unit_edge_t *dept = svc->dc23_dependents[i];
            /* Ordering-only links (`before`/`after`) constrain the order two services start
             * in; they do not make the ordered service depend on the dependent staying up.
             * Reacquiring a hold for them would keep a service running that nothing actually
             * requires — upstream #609. */
            if (!service_dep_is_hard(dept) && !service_dep_is_only_ordering(dept)) {
                dc23_unit_state_t dc23_dept_state = dept->from->dc23_unit_state;
                if (!dept->dc23_holding_acq
                        && (dc23_dept_state == SS_STARTED || dc23_dept_state == SS_STARTING)) {
                    dept->dc23_holding_acq = true;
                    svc->dc23_required_by++;
                }
            }
        }
    }

    if (dc23_was_live) {
        if (svc->dc23_unit_state != SS_STOPPING) {
            return;
        }

        if (!service_record_can_interrupt_stop(svc)) {
            return;
        }

        /* The stop can be interrupted, which means the process was never brought down:
         * `waiting_for_deps` is still set, i.e. the service is still internally up. Going
         * through initiate_start() here would enter STARTING and run bring_up() again --
         * i.e. restart a process that never stopped (upstream #603: a chain-to load that
         * re-requests a shared dependency while its stop is pending relaunched it). The
         * correct transition is straight back to STARTED, then release the dependents that
         * were blocked on this service. Mirrors upstream 5433c9e. */
        service_record_notify_listeners(svc, SEVT_STOPCANCELLED);
        service_set_state(svc, SS_STARTED);
        for (size_t i = 0; i < svc->dependents_count; i++) {
            dc23_unit_edge_t *dept = svc->dc23_dependents[i];
            if (dept->dc23_waiting_on) {
                service_record_dependency_started(dept->from);
                dept->dc23_waiting_on = false;
            }
        }
        return;
    }
    else {
        service_set_service_active(svc->dc23_services, svc);
        svc->dc23_prop_require = !svc->dc23_prop_drop;
        svc->dc23_prop_drop = false;
        if (svc->dc23_prop_require) {
            service_set_add_prop_queue(svc->dc23_services, svc);
        }
    }

    service_record_initiate_start(svc);
}

static void service_record_initiate_start(dc23_unit_entry_t *svc)
{
    svc->chain_to_issued = false;

    if (svc->dc23_unit_state == SS_STOPPING
            && (svc->dc23_stop_reason == SRD_TERMINATED || svc->dc23_stop_reason == SRD_TERMINATED_FAILED)
            && !svc->dc23_start_broken) {
        svc->start_kind = SVC_START_AUTO_RESTART;
    }

    svc->dc23_start_broken = false;
    svc->dc23_start_skipped = false;
    service_set_state(svc, SS_STARTING);
    svc->dc23_waiting_for_prereqs = true;

    if (service_record_start_check_dependencies(svc)) {
        service_set_add_transition_queue(svc->dc23_services, svc);
    }
}

static void service_record_dependency_started(dc23_unit_entry_t *svc)
{
    if ((svc->dc23_unit_state == SS_STARTING || svc->dc23_unit_state == SS_STARTED)
            && svc->dc23_waiting_for_prereqs) {
        service_set_add_transition_queue(svc->dc23_services, svc);
    }
}

static bool service_record_start_check_dependencies(dc23_unit_entry_t *svc)
{
    bool dc23_all_prereqs_running = true;

    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
        dc23_unit_entry_t *to = dep->to;
        if (service_dep_is_only_ordering(dep) && to->dc23_unit_state != SS_STARTING) {
            continue;
        }
        if (to->dc23_unit_state != SS_STARTED) {
            dep->dc23_waiting_on = true;
            dc23_all_prereqs_running = false;
        }
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (!dept->dc23_waiting_on && service_dep_is_only_ordering(dept)) {
            dc23_unit_entry_t *from = dept->from;
            if (from->dc23_unit_state == SS_STARTING && from->dc23_waiting_for_prereqs) {
                dept->dc23_waiting_on = true;
            }
        }
    }

    return dc23_all_prereqs_running;
}

static bool service_record_check_deps_started(dc23_unit_entry_t *svc)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        if (svc->dc23_depends_on[i]->dc23_waiting_on) {
            return false;
        }
    }
    return true;
}

static void service_record_all_deps_started(dc23_unit_entry_t *svc)
{
    svc->dc23_waiting_for_prereqs = false;

    if (svc->dc23_onstart_flags.dc23_starts_on_term && !svc->dc23_have_term) {
        service_record_queue_for_console(svc);
        return;
    }

    svc->vtable->dc23_bring_up(svc);
}

void service_record_acquired_console(dc23_unit_entry_t *svc)
{
    svc->dc23_waiting_for_term = false;
    svc->dc23_have_term = true;

    if (svc->dc23_unit_state != SS_STARTING) {
        service_record_release_console(svc);
    }
    else if (service_record_check_deps_started(svc)) {
        service_record_all_deps_started(svc);
    }
    else {
        service_record_release_console(svc);
    }
}

void service_record_started(dc23_unit_entry_t *svc)
{
    if (svc->dc23_have_term && !svc->dc23_onstart_flags.dc23_runs_on_term) {
        bp_tcsetpgrp(0, bp_getpgrp());
        service_record_release_console(svc);
    }

    dc23_log_unit_running(svc->dc23_unit_name);
    service_set_state(svc, SS_STARTED);
    service_record_notify_listeners(svc, SEVT_STARTED);

    if (svc->dc23_onstart_flags.dc23_rw_ready) {
        dc23_rootfs_is_rw();
    }
    if (svc->dc23_onstart_flags.dc23_log_ready) {
        dc23_setup_external_log();
    }

    if (svc->dc23_force_stop || svc->dc23_want_state == SS_STOPPED) {
        service_record_do_stop(svc, false);
        return;
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (dept->dc23_waiting_on) {
            service_record_dependency_started(dept->from);
            dept->dc23_waiting_on = false;
        }
    }
}

void service_record_failed_to_start(dc23_unit_entry_t *svc, bool dc23_prereq_broken,
        bool dc23_immediate_stop)
{
    svc->dc23_want_state = SS_STOPPED;

    if (svc->dc23_waiting_for_term) {
        service_set_unqueue_console(svc->dc23_services, svc);
        svc->dc23_waiting_for_term = false;
    }

    if (svc->dc23_start_explicit) {
        svc->dc23_start_explicit = false;
        service_record_release(svc, false);
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        switch (dept->dc23_prereq_type) {
        case DT_REGULAR:
        case DT_PREPARED_BY:
        case DT_MILESTONE:
            if (dept->from->dc23_unit_state == SS_STARTING) {
                dept->from->dc23_prop_fault = true;
                service_set_add_prop_queue(svc->dc23_services, dept->from);
            }
            break;
        case DT_WAITS_FOR:
        case DT_SOFT:
        case DT_BEFORE:
        case DT_AFTER:
            if (dept->dc23_waiting_on) {
                dept->dc23_waiting_on = false;
                service_record_dependency_started(dept->from);
            }
            break;
        }

        if (dept->dc23_holding_acq) {
            dept->dc23_holding_acq = false;
            service_record_release(svc, false);
        }
    }

    if (svc->dc23_unit_state != SS_STOPPED) {
        service_set_state(svc, SS_STOPPING);
    }

    svc->dc23_start_broken = true;
    dc23_log_unit_broken(svc->dc23_unit_name, dc23_prereq_broken);
    service_record_notify_listeners(svc, SEVT_FAILEDSTART);
    svc->dc23_pinned_running = false;

    if (dc23_immediate_stop) {
        service_record_stopped(svc);
    }
}

void service_record_unrecoverable_stop(dc23_unit_entry_t *svc)
{
    svc->dc23_want_state = SS_STOPPED;
    svc->dc23_force_stop = true;
    service_record_do_stop(svc, false);
}

static void service_record_dependent_stopped(dc23_unit_entry_t *svc)
{
    if (svc->dc23_unit_state == SS_STOPPING && svc->dc23_waiting_for_prereqs) {
        service_set_add_transition_queue(svc->dc23_services, svc);
    }
}

void service_record_do_stop(dc23_unit_entry_t *svc, bool dc23_with_reboot)
{
    if (service_record_is_start_pinned(svc)) {
        return;
    }

    svc->start_kind = SVC_START_NORMAL;

    bool dc23_do_auto_reboot = false;
    if (svc->dc23_want_state == SS_STARTED) {
        if (svc->dc23_auto_reboot == ARM_ALWAYS) {
            dc23_do_auto_reboot = true;
        }
        else if (svc->dc23_auto_reboot == ARM_ON_FAILURE) {
            if (svc->dc23_stop_reason == SRD_FAILED || svc->dc23_stop_reason == SRD_DEPFAILED
                    || svc->dc23_stop_reason == SRD_TERMINATED_FAILED) {
                dc23_do_auto_reboot = true;
            }
        }
    }
    bool dc23_keep_soft_links = dc23_with_reboot || dc23_do_auto_reboot;

    if (!dc23_keep_soft_links) {
        if (svc->dc23_start_explicit) {
            svc->dc23_start_explicit = false;
            service_record_release(svc, false);
        }
    }

    bool dc23_all_prereqs_halted = service_record_stop_dependents(svc, dc23_keep_soft_links, dc23_with_reboot);

    if (svc->dc23_unit_state == SS_STOPPING) {
        return;
    }

    if (svc->dc23_unit_state == SS_STARTING) {
        if (!svc->dc23_waiting_for_prereqs && !svc->dc23_waiting_for_term) {
            if (!svc->vtable->dc23_can_interrupt_start(svc)) {
                return;
            }

            if (!svc->vtable->dc23_issue_start_interrupt(svc)) {
                service_record_notify_listeners(svc, SEVT_STARTCANCELLED);
                return;
            }
        }
        else if (svc->dc23_waiting_for_term) {
            service_set_unqueue_console(svc->dc23_services, svc);
            svc->dc23_waiting_for_term = false;
        }

        service_record_notify_listeners(svc, SEVT_STARTCANCELLED);
    }

    service_set_state(svc, SS_STOPPING);
    svc->dc23_waiting_for_prereqs = !dc23_all_prereqs_halted;
    if (dc23_all_prereqs_halted) {
        service_set_add_transition_queue(svc->dc23_services, svc);
    }
}

bool service_record_stop_check_dependents(dc23_unit_entry_t *svc)
{
    bool dc23_all_prereqs_halted = true;

    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (service_dep_is_hard(dept) && dept->from->dc23_unit_state != SS_STOPPED
                && !dept->dc23_waiting_on) {
            dc23_all_prereqs_halted = false;
            break;
        }
    }

    return dc23_all_prereqs_halted;
}

static bool service_record_stop_dependents(dc23_unit_entry_t *svc, bool dc23_keep_soft_links,
        bool dc23_reboot_prereqs)
{
    bool dc23_all_prereqs_halted = true;

    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (service_dep_is_hard(dept)) {
            dc23_unit_entry_t *dc23_prereq_from = dept->from;

            if (!service_record_is_fundamentally_stopped(dc23_prereq_from)) {
                dc23_all_prereqs_halted = false;
            }

            if (dc23_prereq_from->dc23_unit_state == SS_STOPPED) {
                continue;
            }

            if (svc->dc23_force_stop) {
                if (svc->dc23_want_state == SS_STOPPED) {
                    bool dc23_is_dept_fault = svc->dc23_stop_reason == SRD_FAILED
                            || svc->dc23_stop_reason == SRD_DEPFAILED
                            || svc->dc23_stop_reason == SRD_TERMINATED_FAILED;

                    dc23_prereq_from->dc23_stop_reason = dc23_is_dept_fault ? SRD_DEPFAILED : SRD_NORMAL;
                    dc23_prereq_from->dc23_want_state = SS_STOPPED;
                    service_record_forced_stop(dc23_prereq_from);
                }
                else if (dc23_prereq_from->dc23_want_state == SS_STARTED
                        && dc23_prereq_from->dc23_unit_state != SS_STOPPING
                        && (dc23_prereq_from->dc23_unit_state != SS_STARTING
                                || !service_record_is_fundamentally_stopped(dc23_prereq_from))) {
                    if (dc23_reboot_prereqs) {
                        dc23_prereq_from->dc23_stop_reason = SRD_DEPRESTART;
                        dc23_prereq_from->start_kind = SVC_START_USER_RESTART;
                    }
                    else {
                        bool dc23_did_fail = svc->dc23_stop_reason == SRD_FAILED
                                || svc->dc23_stop_reason == SRD_DEPFAILED
                                || svc->dc23_stop_reason == SRD_TERMINATED_FAILED;
                        dc23_prereq_from->dc23_stop_reason = dc23_did_fail ? SRD_DEPFAILED : SRD_NORMAL;
                    }
                    service_record_forced_stop(dc23_prereq_from);
                }
            }
            else if (svc->dc23_want_state == SS_STOPPED) {
                if (dc23_prereq_from->dc23_want_state != SS_STOPPED) {
                    if (dc23_prereq_from->dc23_unit_state != SS_STOPPING) {
                        dc23_prereq_from->dc23_stop_reason = SRD_NORMAL;
                    }
                    dc23_prereq_from->dc23_want_state = SS_STOPPED;
                    dc23_prereq_from->dc23_prop_stop = true;
                    service_set_add_prop_queue(svc->dc23_services, dc23_prereq_from);
                }
            }
        }
        else if (!dc23_keep_soft_links) {
            if (dept->dc23_waiting_on) {
                dept->dc23_waiting_on = false;
                service_record_dependency_started(dept->from);
            }
            if (dept->dc23_holding_acq) {
                dept->dc23_holding_acq = false;
                service_record_release(svc, false);
            }
        }
    }

    return dc23_all_prereqs_halted;
}

#ifndef NDEBUG
/* Structural checks for the four-state model. It has no state for "stopping
 * while a start has already been requested", so those situations live in side
 * flags; the assertions below pin down combinations that must never occur. */
static void service_record_check_invariants(const dc23_unit_entry_t *svc)
{
    if (svc->dc23_unit_state == SS_STOPPED) {
        assert(!svc->dc23_waiting_for_prereqs);
        assert(!svc->dc23_waiting_for_term);
    }
    assert(svc->dc23_required_by >= 0);
}
#else
#define service_record_check_invariants(svc) ((void)0)
#endif

/* --------------------------------------------------------------------------
 * Reaching the stopped state
 *
 * Five things happen when a record settles into "stopped", and the order between them
 * is a contract, not a detail. This used to be one eighty-line body where the order was
 * implicit; each step now has a name so that a change to one cannot silently reorder
 * the others.
 *
 *   1. release_console_on_stop() -- return the terminal to the daemon's process group
 *   2. wake_soft_dependents()    -- only when the service is NOT going to restart:
 *                                   a service that comes right back must not release
 *                                   the soft dependents that depend on it staying up
 *   3. notify_dependencies_stopped() -- always, before the state changes, because a
 *                                   dependent-stopped notification reads the dependency's
 *                                   state
 *   4. restart_after_stop() / settle_stopped() -- exactly one of the two
 *   5. chain_to_after_stop()     -- after the record is fully stopped
 * -------------------------------------------------------------------------- */

/* Step 1. */
static void release_console_on_stop(dc23_unit_entry_t *svc)
{
    if (svc->dc23_have_term) {
        bp_tcsetpgrp(0, bp_getpgrp());
        service_record_release_console(svc);
    }
}

/* Step 2. A soft dependency (waits-for, or a milestone) does not keep the service up,
 * so when it stops without coming back the dependents that were waiting on it may
 * proceed and the acquisition they held must be dropped. Doing this on the restart path
 * would tell them "it stopped" and then immediately start it again. */
static void wake_soft_dependents(dc23_unit_entry_t *svc)
{
    for (size_t i = 0; i < svc->dependents_count; i++) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (!service_dep_is_hard(dept)) {
            if (dept->dc23_waiting_on) {
                dept->dc23_waiting_on = false;
                service_record_dependency_started(dept->from);
            }
            if (dept->dc23_holding_acq) {
                dept->dc23_holding_acq = false;
                service_record_release(svc, false);
            }
        }
    }
}

/* Step 3. */
static void notify_dependencies_stopped(dc23_unit_entry_t *svc)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_record_dependent_stopped(svc->dc23_depends_on[i]->to);
    }
}

/* Step 4a. The service is going to be started again: its own start sequence is re-run
 * from the stopped state, and the prepared-by dependencies are restarted first. */
static void restart_after_stop(dc23_unit_entry_t *svc)
{
    /* Load-bearing: prepared_by dependencies are restarted below and their
     * prepare step re-checks this record's state, so the record has to
     * look stopped while that happens (see the prepared_by_restart unit
     * test). Keep the window minimal and assert the surrounding states so
     * a future reordering fails loudly instead of silently skipping the
     * re-prepare. */
    assert(svc->dc23_unit_state == SS_STOPPING);
    service_set_state(svc, SS_STOPPED);

    for (size_t i = 0; i < svc->depends_on_count; i++) {
        dc23_unit_edge_t *dc23_prereq = svc->dc23_depends_on[i];
        if (dc23_prereq->dc23_prereq_type == DT_PREPARED_BY) {
            service_record_restart(dc23_prereq->to);
        }
    }

    service_set_state(svc, SS_STOPPING);
    service_record_initiate_start(svc);
}

/* Step 4b. The service is really stopping: drop the transitional flags, decide whether
 * the record becomes inactive, and let go of the acquisition its own start held. */
static void settle_stopped(dc23_unit_entry_t *svc)
{
    service_set_state(svc, SS_STOPPED);
    /* Transitional flags must not survive into the stopped state; a stale
     * waiting_for_deps would be read by the next start before it is
     * recomputed. */
    svc->dc23_waiting_for_prereqs = false;
    svc->dc23_waiting_for_term = false;
    svc->vtable->dc23_becoming_idle(svc);

    if (svc->dc23_start_explicit) {
        svc->dc23_start_explicit = false;
        service_record_release(svc, false);
    }
    else if (svc->dc23_required_by == 0) {
        service_set_service_inactive(svc->dc23_services, svc);
    }
}

/* Step 5. Log the stop and, if the description asks for it, chain to another service.
 * A start that failed is not a stop worth logging and never chains. */
static void chain_to_after_stop(dc23_unit_entry_t *svc, bool dc23_will_reboot)
{
    if (svc->dc23_start_broken) return;

    dc23_log_unit_halted(svc->dc23_unit_name);

    if (!svc->chain_to_issued && (svc->dc23_onstart_flags.dc23_always_chain
                    || (dc23_did_finish(svc->dc23_stop_reason) && !dc23_will_reboot
                            && svc->vtable->dc23_did_exit_clean(svc)))
            && svc->dc23_start_on_completion != nullptr && svc->dc23_start_on_completion[0] != '\0'
            && !service_set_is_shutting_down(svc->dc23_services)) {
        dc23_unit_entry_t *dc23_chain_to = service_set_load_service(svc->dc23_services,
                svc->dc23_start_on_completion);
        if (dc23_chain_to != nullptr) {
            service_record_start(dc23_chain_to);
        }
        else {
            dc23_log_parts(DLOG_ERROR, "Couldn't chain to service ", svc->dc23_start_on_completion,
                    ": couldn't load", nullptr);
        }
    }
}

void service_record_stopped(dc23_unit_entry_t *svc)
{
    release_console_on_stop(svc);

    svc->dc23_force_stop = false;

    /* Whether the service comes back decides which of the two halves below runs, and
     * both of them need the answer before they touch the record. */
    const bool dc23_will_reboot = svc->dc23_want_state == SS_STARTED && !svc->dc23_pinned_halted;

    if (!dc23_will_reboot) {
        wake_soft_dependents(svc);
    }

    notify_dependencies_stopped(svc);

    if (dc23_will_reboot) {
        restart_after_stop(svc);
    }
    else {
        settle_stopped(svc);
    }

    chain_to_after_stop(svc, dc23_will_reboot);

    service_record_check_invariants(svc);
    service_record_notify_listeners(svc, SEVT_STOPPED);
}

void service_record_execute_transition(dc23_unit_entry_t *svc)
{
    if (svc->dc23_unit_state == SS_STARTING) {
        if (!svc->dc23_waiting_for_prereqs || service_record_check_deps_started(svc)) {
            svc->dc23_waiting_for_prereqs = false;
            service_record_all_deps_started(svc);
        }
    }
    else if (svc->dc23_unit_state == SS_STOPPING) {
        if (!svc->dc23_waiting_for_prereqs || service_record_stop_check_dependents(svc)) {
            svc->dc23_waiting_for_prereqs = false;
            if (svc->dc23_onstart_flags.dc23_kill_all_on_stop) {
                if (svc->waiting_kill_all) {
                    /* The TERM-to-KILL grace is already armed. Something re-queued the record
                     * during that second; sending TERM again would restart the clock and the
                     * transition would never finish. */
                    return;
                }
                log_simple_to_cons(DLOG_NOTICE, true,
                        "Sending TERM/KILL to all processes...\n");
                kill(-1, SIGTERM);

                /* Hold the record in SS_STOPPING for one second without holding the loop: arm
                 * a one-shot timer and let its callback send KILL and bring the service down.
                 * shutdown.c already waits the same second this way. The sleep that used to be
                 * here blocked child reaping, the control socket and every other timer for its
                 * whole duration. */
                if (dinit_event_loop != nullptr) {
                    dinit_timeval_t deadline;
                    dinit_timeval_now(&deadline);
                    deadline.sec += 1;
                    dinit_timer_watcher_t timer = dinit_event_loop_add_timer(dinit_event_loop,
                            &deadline, kill_all_timer_cb, svc);
                    if (timer != DINIT_WATCHER_INVALID) {
                        svc->kill_all_timer = timer;
                        svc->waiting_kill_all = true;
                        return;
                    }
                }

                /* No event loop (unit tests) or no room for a timer. A stop that hangs is the
                 * worse failure, so send KILL now rather than wait for a callback that cannot
                 * arrive. */
                kill(-1, SIGKILL);
            }
            svc->vtable->dc23_bring_down(svc);
        }
    }
}

void service_record_do_propagation(dc23_unit_entry_t *svc)
{
    if (svc->dc23_prop_require) {
        for (size_t i = 0; i < svc->depends_on_count; i++) {
            dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
            if (!service_dep_is_only_ordering(dep)) {
                service_record_require(dep->to);
                dep->dc23_holding_acq = true;
            }
        }
        svc->dc23_prop_require = false;
    }

    if (svc->dc23_prop_drop) {
        service_record_release_dependencies(svc);
        svc->dc23_prop_drop = false;
    }

    if (svc->dc23_prop_fault) {
        svc->dc23_prop_fault = false;
        svc->dc23_stop_reason = SRD_DEPFAILED;
        service_record_failed_to_start(svc, true, true);
    }

    if (svc->dc23_prop_start) {
        svc->dc23_prop_start = false;
        service_record_do_start(svc);
    }

    if (svc->dc23_prop_stop) {
        svc->dc23_prop_stop = false;
        service_record_do_stop(svc, svc->start_kind == SVC_START_USER_RESTART);
    }

    if (svc->dc23_prop_pin_dpt) {
        bool dc23_dept_pin = false;
        for (size_t i = 0; i < svc->dependents_count; i++) {
            dc23_unit_edge_t *dept = svc->dc23_dependents[i];
            if (service_dep_is_hard(dept) && service_record_is_start_pinned(dept->from)) {
                dc23_dept_pin = true;
                break;
            }
        }

        if (dc23_dept_pin != svc->dc23_dept_pinned_running) {
            svc->dc23_dept_pinned_running = dc23_dept_pin;
            for (size_t i = 0; i < svc->depends_on_count; i++) {
                dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
                if (service_dep_is_hard(dep) && dep->to->dc23_dept_pinned_running != dc23_dept_pin) {
                    dep->to->dc23_prop_pin_dpt = true;
                    service_set_add_prop_queue(svc->dc23_services, dep->to);
                }
            }

            if (!svc->dc23_dept_pinned_running && !svc->dc23_pinned_running) {
                if ((svc->dc23_want_state == SS_STOPPED || svc->dc23_force_stop)
                        && svc->dc23_unit_state == SS_STARTED) {
                    service_record_do_stop(svc, false);
                }
            }
        }
    }
}

static void service_record_queue_for_console(dc23_unit_entry_t *svc)
{
    if (!svc->dc23_waiting_for_term) {
        svc->dc23_waiting_for_term = true;
        service_set_append_console_queue(svc->dc23_services, svc);
    }
}

static void service_record_release_console(dc23_unit_entry_t *svc)
{
    svc->dc23_have_term = false;
    service_set_pull_console_queue(svc->dc23_services);
}

/* --------------------------------------------------------------------------
 * service_set
 * -------------------------------------------------------------------------- */

static dc23_unit_entry_t *find_service_internal(dc23_unit_entry_t **dc23_entries, size_t count,
        const char *name)
{
    for (size_t i = 0; i < count; i++) {
        /* A record can only be nameless if an allocation failed while it was being built; it
         * is skipped here rather than crashing the lookup, and callers never add one. */
        const char *rname = service_record_get_name(dc23_entries[i]);
        if (rname != nullptr && strcmp(rname, name) == 0) {
            return dc23_entries[i];
        }
    }
    return nullptr;
}

void service_set_init(dc23_unit_set_t *sset)
{
    memset(sset, 0, sizeof(*sset));
    sset->set_type = SSET_TYPE_NONE;
    sset->dc23_reboot_enabled = true;
    sset->dc23_halt_type = SDT_NONE;
}

void service_set_destroy(dc23_unit_set_t *sset)
{
    /* Detach the log-consumer links before the first record is freed.
     *
     * A process consumer records its producer in `consumer_for` and clears the producer's
     * `log_consumer` in its own destructor. Destroying the records in array order is not safe
     * for that: if a producer is freed first, the consumer's destructor writes the producer's
     * `log_consumer` field through a dangling pointer. Clearing every consumer's forward link
     * here, while both ends are still alive, makes the destructor's `consumer_for != nullptr`
     * test false and removes the write entirely. The producer's own `log_consumer` field needs
     * no clearing here: it dies with its record. (This mirrors upstream's ordering hazard; the
     * consumer side is the only end that writes.) */
    for (size_t i = 0; i < sset->records_count; i++) {
        dc23_unit_entry_t *svc = sset->dc23_entries[i];
        if (svc != nullptr && service_record_can_consume(svc)) {
            process_service_set_consumer_for((dc23_task_unit_t *)svc, nullptr);
        }
    }

    for (size_t i = 0; i < sset->records_count; i++) {
        dc23_unit_entry_t *svc = sset->dc23_entries[i];
        service_record_destroy_record(svc);
    }
    free(sset->dc23_entries);
    memset(sset, 0, sizeof(*sset));
}

void service_set_start_service(dc23_unit_set_t *sset, dc23_unit_entry_t *svc)
{
    service_record_start(svc);
    service_set_process_queues(sset);
}

void service_set_stop_service(dc23_unit_set_t *sset, dc23_unit_entry_t *svc)
{
    service_record_stop(svc, true);
    service_set_process_queues(sset);
}

dc23_unit_entry_t *service_set_find_service(dc23_unit_set_t *sset, const char *name,
        bool dc23_find_placeholders)
{
    dc23_unit_entry_t *r = find_service_internal(
            sset->dc23_entries, sset->records_count, name);
    if (r != nullptr && !dc23_find_placeholders && service_record_get_type(r) == ST_PLACEHOLDER) {
        return nullptr;
    }
    return r;
}

dc23_unit_entry_t *service_set_load_service_with_arg(dc23_unit_set_t *sset, const char *name,
        const char *dc23_unit_arg)
{
    if (sset->load_fn != nullptr) {
        return sset->load_fn(sset, name, dc23_unit_arg);
    }
    /* Base service_set: find an existing record only. */
    return service_set_find_service(sset, name, false);
}

dc23_unit_entry_t *service_set_load_service(dc23_unit_set_t *sset, const char *name)
{
    return service_set_load_service_with_arg(sset, name, nullptr);
}

dc23_unit_entry_t *service_set_reload_service(dc23_unit_set_t *sset, dc23_unit_entry_t *dc23_service)
{
    if (sset->reload_fn != nullptr) {
        return sset->reload_fn(sset, dc23_service);
    }
    return dc23_service;
}

bool service_set_add_service(dc23_unit_set_t *sset, dc23_unit_entry_t *svc)
{
    if (sset->records_count == sset->records_capacity
            && !c23_array_grow(sset->dc23_entries, sset->records_capacity, 4)) {
        log_simple(DLOG_ERROR, "Out of memory adding service to set");
        return false;
    }
    sset->dc23_entries[sset->records_count++] = svc;
    return true;
}

void service_set_remove_service(dc23_unit_set_t *sset, dc23_unit_entry_t *svc)
{
    for (size_t i = 0; i < sset->records_count; i++) {
        if (sset->dc23_entries[i] == svc) {
            memmove(&sset->dc23_entries[i], &sset->dc23_entries[i + 1],
                    (sset->records_count - i - 1) * sizeof(dc23_unit_entry_t *));
            sset->records_count--;
            return;
        }
    }
}

static dc23_stub_unit_t *create_placeholder(dc23_unit_set_t *sset, const char *name)
{
    _cleanup_free_ dc23_stub_unit_t *ph = malloc(sizeof(dc23_stub_unit_t));
    if (ph == nullptr) {
        return nullptr;
    }
    placeholder_service_init(ph, sset, name);
    if (service_record_get_name(&ph->base) == nullptr) {
        /* The placeholder has to be found by name (the next load adopts it), so a record
         * without one is useless and must never enter the set. */
        service_record_destroy(&ph->base);
        return nullptr;   /* cleanup frees the shell */
    }

    /* A placeholder the set does not track would never be found again nor freed, and
     * would keep pointing at migrated dependencies. */
    if (!service_set_add_service(sset, &ph->base)) {
        log_simple(DLOG_ERROR, "Out of memory adding placeholder to service set");
        dc23_stub_unit_t *owned = ph;
        ph = nullptr;   /* vtable destroy owns the release (frees the record itself) */
        service_record_destroy_record(&owned->base);
        return nullptr;
    }
    dc23_stub_unit_t *result = ph;
    ph = nullptr;   /* ownership transferred to the service set */
    return result;
}

/* Find the record for `name`, creating a placeholder when nothing is loaded under that name.
 *
 * A consumer-of relationship has to survive its producer not being loaded yet: upstream resolves
 * the name with a placeholder-aware lookup and builds a placeholder, so that the link is carried
 * until the producer arrives and absorbs it. Returning NULL instead discarded the relationship. */
dc23_unit_entry_t *service_set_get_or_create_placeholder(dc23_unit_set_t *sset, const char *name)
{
    dc23_unit_entry_t *dc23_existing = service_set_find_service(sset, name, true);
    if (dc23_existing != nullptr) {
        return dc23_existing;
    }
    dc23_stub_unit_t *ph = create_placeholder(sset, name);
    return (dc23_unit_entry_t *)ph;
}

void service_record_count_ordering_links(dc23_unit_entry_t *svc, size_t *n_after, size_t *n_before)
{
    size_t after = 0;
    size_t before = 0;
    for (size_t i = 0; i < svc->dependents_count; i++) {
        if (svc->dc23_dependents[i]->dc23_prereq_type == DT_AFTER) after++;
    }
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        if (svc->dc23_depends_on[i]->dc23_prereq_type == DT_BEFORE) before++;
    }
    *n_after = after;
    *n_before = before;
}

/* Move the ordering links that outlive the record: DT_AFTER entries out of dependents, DT_BEFORE
 * entries out of depends_on. Objects are MOVED, not copied, so both directions of each link keep
 * pointing at the same live dependency with no allocation between them.
 *
 * reserve_after / reserve_before are the capacities to reserve on `ph`. Production passes the
 * exact counts from service_record_count_ordering_links(); passing less exercises the rollback
 * below, which is why this is not static -- see case_migrate_short_reservation.
 *
 * Either every eligible link moves or none does. A partial move would leave some links owned by
 * the placeholder and some by a record that is about to be destroyed: the exact shape of "all
 * tests pass, graph broken" this function has to make impossible.
 */
/* The other operation allowed to retarget endpoints: an ordering link moves onto the placeholder
 * on unload and back onto the record if the reload is rolled back. Each move also relocates the
 * link in the two records' arrays, so no array ever lists a link that points elsewhere. */
bool service_record_migrate_ordering_links(dc23_unit_entry_t *svc, dc23_unit_entry_t *ph,
        size_t reserve_after, size_t reserve_before)
{
    if (reserve_after > 0
            && !ensure_dependent_capacity(ph, ph->dependents_count + reserve_after)) {
        return false;
    }
    if (reserve_before > 0
            && !ensure_dep_capacity(ph, ph->depends_on_count + reserve_before)) {
        return false;
    }

    size_t moved_after = 0;
    size_t moved_before = 0;
    bool ran_out = false;

    for (size_t i = 0; i < svc->dependents_count; ) {
        dc23_unit_edge_t *dept = svc->dc23_dependents[i];
        if (dept->dc23_prereq_type != DT_AFTER) {
            i++;
            continue;
        }
        if (ph->dependents_count == ph->dependents_capacity) {
            /* The count taken before the call and the loop must agree; if they ever do not, not
             * moving the link is wrong but writing past the array is worse. */
            ran_out = true;
            break;
        }
        dept->to = ph;
        ph->dc23_dependents[ph->dependents_count++] = dept;
        memmove(&svc->dc23_dependents[i], &svc->dc23_dependents[i + 1],
                (svc->dependents_count - i - 1) * sizeof(dc23_unit_edge_t *));
        svc->dependents_count--;
        moved_after++;
    }

    if (!ran_out) {
        for (size_t i = 0; i < svc->depends_on_count; ) {
            dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
            if (dep->dc23_prereq_type != DT_BEFORE) {
                i++;
                continue;
            }
            if (ph->depends_on_count == ph->depends_on_capacity) {
                ran_out = true;
                break;
            }
            dep->from = ph;
            ph->dc23_depends_on[ph->depends_on_count++] = dep;
            /* detach, not unlink: the object is still owned (by the placeholder) and still
             * referenced from the target's dependents list, so it must not be freed and its
             * reverse link must not be removed. */
            detach_dep_at_index(svc, i);
            moved_before++;
        }
    }

    if (!ran_out) {
        return true;
    }

    /* Put the links that already moved back where they came from. Both arrays on `svc` only
     * shrank, so their capacity still holds what is coming back and nothing here can fail.
     * Link order within an array carries no meaning (the loader sorts by dependency, not by
     * position), so appending rather than restoring the original slot is enough. */
    while (moved_after > 0) {
        dc23_unit_edge_t *dept = ph->dc23_dependents[--ph->dependents_count];
        dept->to = svc;
        svc->dc23_dependents[svc->dependents_count++] = dept;
        moved_after--;
    }
    while (moved_before > 0) {
        dc23_unit_edge_t *dep = ph->dc23_depends_on[--ph->depends_on_count];
        dep->from = svc;
        svc->dc23_depends_on[svc->depends_on_count++] = dep;
        moved_before--;
    }

    log_simple(DLOG_ERROR, "Ordering-link migration ran out of reserved space; unload abandoned");
    return false;
}

bool service_set_unload_service(dc23_unit_set_t *sset, dc23_unit_entry_t *svc)
{
    /* Refuse before touching anything when the graph cannot be accounted for: see the comment on
     * service_record_unload_preconditions_ok(). Nothing has been created or moved yet, so the
     * caller can carry on as if the request had never been made. */
    const char *why = nullptr;
    if (!service_record_unload_preconditions_ok(svc, &why)) {
        log_fmt_unknown(DLOG_ERROR, "%s: not unloading: dependency graph inconsistent (%s)",
                service_record_get_name(svc), why != nullptr ? why : "unknown");
        return false;
    }

    size_t n_after = 0;
    size_t n_before = 0;
    service_record_count_ordering_links(svc, &n_after, &n_before);

    dc23_task_unit_t *dc23_consumer = service_record_get_log_consumer(svc);
    dc23_stub_unit_t *dc23_placeholder = nullptr;

    if (dc23_consumer != nullptr || n_after > 0 || n_before > 0) {
        dc23_placeholder = create_placeholder(sset, service_record_get_name(svc));
        if (dc23_placeholder == nullptr) {
            log_simple(DLOG_ERROR, "Out of memory creating placeholder during unload");
            return false;
        }

        /* The last fallible step. It reserves the capacity it needs and moves the links in one
         * go, undoing itself if it cannot: on false the graph is exactly as it was found, and the
         * placeholder -- which owns nothing at that point -- is dropped. */
        if (!service_record_migrate_ordering_links(svc, &dc23_placeholder->base, n_after, n_before)) {
            service_set_remove_service(sset, &dc23_placeholder->base);
            service_record_destroy_record(&dc23_placeholder->base);
            return false;
        }
    }

    /* Nothing below can fail. That is the reason the consumer hand-off sits here and not before
     * the migration: re-pointing the consumer at a placeholder that then had to be thrown away
     * would leave the process service reading from a record that no longer exists. */
    if (dc23_consumer != nullptr) {
        int read_fd = -1;
        int write_fd = -1;
        svc->vtable->dc23_transfer_output_pipe(svc, &read_fd, &write_fd);
        placeholder_service_set_output_pipe(dc23_placeholder, read_fd, write_fd);
        service_record_set_log_consumer(&dc23_placeholder->base, dc23_consumer);
        /* The consumer must now read from the placeholder, which owns the pipe until the
         * service is loaded again. */
        process_service_set_consumer_for(dc23_consumer, &dc23_placeholder->base);
    }

    service_record_prepare_for_unload(svc);
    service_set_remove_service(sset, svc);
    service_record_destroy_record(svc);
    return true;
}

/*
 * Snapshot the set of service records.
 *
 * The returned array is a copy owned by the caller (free() it); the records
 * themselves stay owned by the service set. Copying is required because the
 * caller iterates and replies over the control connection, during which the
 * set may be modified.
 */
/* Returns false when the snapshot could not be allocated, so that a caller replying over the
 * control protocol does not send "the set is empty" in place of an out-of-memory reply. */
bool service_set_list_services(dc23_unit_set_t *sset, dc23_unit_entry_t ***out_records,
        size_t *out_count)
{
    *out_count = 0;
    *out_records = nullptr;

    if (sset->records_count == 0) {
        return true;
    }

    dc23_unit_entry_t **copy = (dc23_unit_entry_t **)malloc(
            sset->records_count * sizeof(dc23_unit_entry_t *));
    if (copy == nullptr) {
        return false;
    }

    memcpy(copy, sset->dc23_entries, sset->records_count * sizeof(dc23_unit_entry_t *));
    *out_records = copy;
    *out_count = sset->records_count;
    return true;
}

/* --------------------------------------------------------------------------
 * Dependency-graph invariant check (tests only)
 * --------------------------------------------------------------------------
 *
 * The graph has exactly one owner per link: the dc23_unit_edge_t lives in from->depends_on and is
 * merely referenced by to->dependents. Every operation that moves or removes a link therefore
 * has to keep two arrays in step, and a mistake in one of them is invisible until something
 * later walks the wrong side -- which is why unload had the bugs described in item 184.
 *
 * This walks the whole set and reports the first disagreement by category so a failing test
 * names the invariant instead of just crashing later under ASan.
 */
static size_t count_ptr(dc23_unit_edge_t **arr, size_t n, dc23_unit_edge_t *needle)
{
    size_t hits = 0;
    for (size_t i = 0; i < n; i++) {
        if (arr[i] == needle) hits++;
    }
    return hits;
}

size_t service_set_check_dependency_invariants(dc23_unit_set_t *sset, const char **first_error)
{
    size_t bad = 0;
    size_t owning = 0;
    size_t referencing = 0;
    const char *err = nullptr;

    for (size_t r = 0; r < sset->records_count; r++) {
        dc23_unit_entry_t *svc = sset->dc23_entries[r];
        if (svc == nullptr) {
            bad++;
            if (err == nullptr) err = "null record in service set";
            continue;
        }

        for (size_t i = 0; i < svc->depends_on_count; i++) {
            dc23_unit_edge_t *dep = svc->dc23_depends_on[i];
            owning++;
            if (dep == nullptr) {
                bad++;
                if (err == nullptr) err = "null dependency in depends_on";
                continue;
            }
            if (dep->from != svc) {
                bad++;
                if (err == nullptr) err = "dep->from does not own the dependency";
                continue;
            }
            if (dep->to == nullptr) {
                bad++;
                if (err == nullptr) err = "dependency with null target";
                continue;
            }
            size_t back = count_ptr(dep->to->dc23_dependents, dep->to->dependents_count, dep);
            if (back != 1) {
                bad++;
                if (err == nullptr) {
                    err = back == 0 ? "dependency missing from the target's dependents"
                                    : "dependency listed twice by the target";
                }
            }
            if (count_ptr(svc->dc23_depends_on, svc->depends_on_count, dep) != 1) {
                bad++;
                if (err == nullptr) err = "dependency listed twice in depends_on";
            }
        }

        for (size_t i = 0; i < svc->dependents_count; i++) {
            dc23_unit_edge_t *dept = svc->dc23_dependents[i];
            referencing++;
            if (dept == nullptr) {
                bad++;
                if (err == nullptr) err = "null dependency in dependents";
                continue;
            }
            if (dept->to != svc) {
                bad++;
                if (err == nullptr) err = "dependents entry does not point back at this record";
                continue;
            }
            if (dept->from == nullptr) {
                bad++;
                if (err == nullptr) err = "dependents entry with null owner";
                continue;
            }
            size_t fwd = count_ptr(dept->from->dc23_depends_on, dept->from->depends_on_count, dept);
            if (fwd != 1) {
                bad++;
                if (err == nullptr) {
                    err = fwd == 0 ? "dependents entry not owned by its from record"
                                   : "dependents entry owned twice";
                }
            }
            if (count_ptr(svc->dc23_dependents, svc->dependents_count, dept) != 1) {
                bad++;
                if (err == nullptr) err = "dependents entry listed twice";
            }
        }
    }

    if (owning != referencing) {
        bad++;
        if (err == nullptr) err = "owner count differs from reference count";
    }

    if (first_error != nullptr) *first_error = err;
    return bad;
}

void service_set_add_prop_queue(dc23_unit_set_t *sset, dc23_unit_entry_t *dc23_service)
{
    if (!dlist_node_is_queued(dc23_service, offsetof(dc23_unit_entry_t, dc23_prop_queue_node))) {
        dlist_append(&sset->dc23_prop_queue, dc23_service, offsetof(dc23_unit_entry_t, dc23_prop_queue_node));
    }
}

void service_set_add_transition_queue(dc23_unit_set_t *sset, dc23_unit_entry_t *dc23_service)
{
    if (!dlist_node_is_queued(dc23_service, offsetof(dc23_unit_entry_t, dc23_stop_queue_node))) {
        dlist_append(&sset->dc23_stop_queue, dc23_service, offsetof(dc23_unit_entry_t, dc23_stop_queue_node));
    }
}

void service_set_process_queues(dc23_unit_set_t *sset)
{
    while (!dlist_is_empty(&sset->dc23_stop_queue) || !dlist_is_empty(&sset->dc23_prop_queue)) {
        while (!dlist_is_empty(&sset->dc23_prop_queue)) {
            dc23_unit_entry_t *next = dlist_pop_front(&sset->dc23_prop_queue,
                    offsetof(dc23_unit_entry_t, dc23_prop_queue_node));
            service_record_do_propagation(next);
        }
        if (!dlist_is_empty(&sset->dc23_stop_queue)) {
            dc23_unit_entry_t *next = dlist_pop_front(&sset->dc23_stop_queue,
                    offsetof(dc23_unit_entry_t, dc23_stop_queue_node));
            service_record_execute_transition(next);
        }
    }
}

void service_set_append_console_queue(dc23_unit_set_t *sset, dc23_unit_entry_t *dc23_new_tail)
{
    bool dc23_was_empty = dlist_is_empty(&sset->dc23_term_queue);
    dlist_append(&sset->dc23_term_queue, dc23_new_tail, offsetof(dc23_unit_entry_t, dc23_term_queue_node));
    if (dc23_was_empty) {
        dc23_allow_term_log(false);
    }
}

void service_set_pull_console_queue(dc23_unit_set_t *sset)
{
    if (dlist_is_empty(&sset->dc23_term_queue)) {
        dc23_discard_term_log_buf();
        dc23_allow_term_log(true);
    }
    else {
        dc23_unit_entry_t *front = dlist_pop_front(&sset->dc23_term_queue,
                offsetof(dc23_unit_entry_t, dc23_term_queue_node));
        /* pop_front() returns NULL only when the list is empty, which the branch above has
         * just ruled out -- but nothing in the code says so to a reader or to an analyser.
         * Checking keeps the invariant local instead of spread across two calls. */
        if (front != nullptr) {
            service_record_acquired_console(front);
        }
    }
}

void service_set_unqueue_console(dc23_unit_set_t *sset, dc23_unit_entry_t *dc23_service)
{
    if (dlist_node_is_queued(dc23_service, offsetof(dc23_unit_entry_t, dc23_term_queue_node))) {
        dlist_unlink(&sset->dc23_term_queue, dc23_service, offsetof(dc23_unit_entry_t, dc23_term_queue_node));
    }
}

bool service_set_is_console_queue_empty(dc23_unit_set_t *sset)
{
    return dlist_is_empty(&sset->dc23_term_queue);
}

bool service_set_is_queued_for_console([[maybe_unused]] dc23_unit_set_t *sset,
        dc23_unit_entry_t *dc23_service)
{
    return dlist_node_is_queued(dc23_service, offsetof(dc23_unit_entry_t, dc23_term_queue_node));
}

void service_set_service_active(dc23_unit_set_t *sset, [[maybe_unused]] dc23_unit_entry_t *svc)
{
    sset->dc23_live_units++;
}

void service_set_service_inactive(dc23_unit_set_t *sset, [[maybe_unused]] dc23_unit_entry_t *svc)
{
    sset->dc23_live_units--;
}

int service_set_count_active_services(dc23_unit_set_t *sset)
{
    return sset->dc23_live_units;
}

void service_set_stop_all_services(dc23_unit_set_t *sset, dc23_halt_type_t type)
{
    sset->dc23_reboot_enabled = false;
    sset->dc23_halt_type = type;
    for (size_t i = 0; i < sset->records_count; i++) {
        service_record_stop(sset->dc23_entries[i], false);
        service_record_unpin(sset->dc23_entries[i]);
    }
    service_set_process_queues(sset);
}

bool service_set_is_shutting_down(dc23_unit_set_t *sset)
{
    return !sset->dc23_reboot_enabled;
}

dc23_halt_type_t service_set_get_shutdown_type(dc23_unit_set_t *sset)
{
    return sset->dc23_halt_type;
}

int service_set_get_set_type_id(dc23_unit_set_t *sset)
{
    return sset->set_type;
}

/* --------------------------------------------------------------------------
 * Placeholder service
 * -------------------------------------------------------------------------- */

bool placeholder_service_init(dc23_stub_unit_t *svc, dc23_unit_set_t *set, const char *name)
{
    if (!service_record_init(&svc->base, set, name)) {
        return false;
    }
    svc->base.vtable = &placeholder_service_vtable;
    svc->dc23_log_output_fd = -1;
    svc->dc23_log_input_fd = -1;
    return true;
}

void placeholder_service_destroy(dc23_unit_entry_t *svc_p)
{
    dc23_stub_unit_t *svc = (dc23_stub_unit_t *)svc_p;
    if (svc->dc23_log_output_fd != -1) {
        bp_close(svc->dc23_log_output_fd);
        bp_close(svc->dc23_log_input_fd);
    }
    service_record_destroy(&svc->base);
    free(svc);
}

int placeholder_service_get_output_pipe_fd(dc23_unit_entry_t *svc_p)
{
    dc23_stub_unit_t *svc = (dc23_stub_unit_t *)svc_p;
    if (svc->dc23_log_input_fd != -1) {
        return svc->dc23_log_input_fd;
    }

    int dc23_pipefds[2];
    if (bp_sys_pipe2(dc23_pipefds, O_CLOEXEC) == -1) {
        dc23_log_parts(DLOG_ERROR, service_record_get_name(&svc->base),
                " (placeholder): Can't open output pipe: ", strerror(errno), nullptr);
        return -1;
    }

    svc->dc23_log_input_fd = dc23_pipefds[0];
    svc->dc23_log_output_fd = dc23_pipefds[1];
    return svc->dc23_log_input_fd;
}

void placeholder_service_transfer_output_pipe(dc23_unit_entry_t *svc_p, int *read_fd,
        int *write_fd)
{
    dc23_stub_unit_t *svc = (dc23_stub_unit_t *)svc_p;
    *read_fd = svc->dc23_log_input_fd;
    *write_fd = svc->dc23_log_output_fd;
    svc->dc23_log_input_fd = -1;
    svc->dc23_log_output_fd = -1;
}

void placeholder_service_set_output_pipe(dc23_stub_unit_t *svc, int read_fd, int write_fd)
{
    svc->dc23_log_input_fd = read_fd;
    svc->dc23_log_output_fd = write_fd;
}

/* --------------------------------------------------------------------------
 * Triggered service
 * -------------------------------------------------------------------------- */

bool triggered_service_init(dc23_triggered_unit_t *svc, dc23_unit_set_t *set, const char *name)
{
    if (!service_record_init(&svc->base, set, name)) {
        return false;
    }
    svc->base.dc23_entry_type = ST_TRIGGERED;
    svc->base.vtable = &triggered_service_vtable;
    svc->dc23_is_triggered = false;
    return true;
}

bool triggered_service_bring_up(dc23_unit_entry_t *svc_p)
{
    dc23_triggered_unit_t *svc = (dc23_triggered_unit_t *)svc_p;
    if (svc->dc23_is_triggered) {
        service_record_started(&svc->base);
    }
    return true;
}

bool triggered_service_can_interrupt_start([[maybe_unused]] dc23_unit_entry_t *svc)
{
    return true;
}

void triggered_service_set_trigger(dc23_triggered_unit_t *svc, bool dc23_new_trigger)
{
    svc->dc23_is_triggered = dc23_new_trigger;
    if (svc->dc23_is_triggered && svc->base.dc23_unit_state == SS_STARTING
            && !svc->base.dc23_waiting_for_prereqs) {
        service_record_started(&svc->base);
    }
}

/* --------------------------------------------------------------------------
 * Dependency depth updater
 * -------------------------------------------------------------------------- */

#define DEP_DEPTH_UPDATER_INITIAL_CAPACITY 16

void dep_depth_updater_init(dc23_depth_fixer_t *dc23_updater)
{
    dc23_updater->updates = nullptr;
    dc23_updater->count = 0;
    dc23_updater->capacity = 0;
    dc23_updater->committed = false;
    dc23_updater->processed_count = 0;
    dc23_updater->failed_oom = false;
}

void dep_depth_updater_destroy(dc23_depth_fixer_t *dc23_updater)
{
    if (!dc23_updater->committed) {
        /* Roll back every entry this run changed. Tracking it per entry (rather than
         * "the first processed_count entries") keeps the rollback correct now that an
         * entry can be revisited: the queue grows while it is being walked, so processing
         * is not strictly in insertion order. */
        for (size_t i = 0; i < dc23_updater->count; i++) {
            if (dc23_updater->updates[i].modified) {
                service_record_set_dep_depth(dc23_updater->updates[i].dc23_service,
                        dc23_updater->updates[i].dc23_orig_depth);
                dc23_updater->updates[i].modified = false;
            }
        }
    }
    free(dc23_updater->updates);
    dc23_updater->updates = nullptr;
    dc23_updater->count = 0;
    dc23_updater->capacity = 0;
}

static bool dep_depth_updater_contains(dc23_depth_fixer_t *dc23_updater, dc23_unit_entry_t *svc)
{
    for (size_t i = 0; i < dc23_updater->count; i++) {
        if (dc23_updater->updates[i].dc23_service == svc) return true;
    }
    return false;
}

bool dep_depth_updater_add_potential_update(dc23_depth_fixer_t *dc23_updater, dc23_unit_entry_t *svc)
{
    if (dep_depth_updater_contains(dc23_updater, svc)) return true;
    if (dc23_updater->count == dc23_updater->capacity
            && !c23_array_grow(dc23_updater->updates, dc23_updater->capacity,
                    DEP_DEPTH_UPDATER_INITIAL_CAPACITY)) {
        return false;
    }
    dc23_updater->updates[dc23_updater->count].dc23_service = svc;
    dc23_updater->updates[dc23_updater->count].dc23_orig_depth = service_record_get_dep_depth(svc);
    dc23_updater->updates[dc23_updater->count].modified = false;
    dc23_updater->count++;
    return true;
}

bool dep_depth_updater_process_updates(dc23_depth_fixer_t *dc23_updater)
{
    dc23_updater->processed_count = 0;
    dc23_updater->failed_oom = false;

    /* Processing a service can queue its dependents, and an entry can be queued again after
     * it was already visited (the queue grows while it is walked), so repeat until a whole
     * pass changes nothing. Depths only ever grow here, so a dependency cycle never settles:
     * the pass budget turns that into a reported failure instead of a hang.
     *
     * Returns false when the graph is too deep (MAX_DEP_DEPTH) or when a pass budget is
     * exhausted; the caller must then throw the updates away (destroy without commit) so the
     * partial changes are rolled back. */
    size_t budget = (dc23_updater->count + 1) * (MAX_DEP_DEPTH + 2);
    bool changed = true;
    while (changed) {
        if (budget-- == 0) {
            return false;
        }
        changed = false;
        for (size_t i = 0; i < dc23_updater->count; i++) {
            dc23_unit_entry_t *svc = dc23_updater->updates[i].dc23_service;
            unsigned dc23_new_depth = service_record_compute_dep_depth(svc);

            if (dc23_new_depth > MAX_DEP_DEPTH) {
                return false;
            }
            if (dc23_new_depth == service_record_get_dep_depth(svc)) {
                continue;
            }

            service_record_set_dep_depth(svc, dc23_new_depth);
            dc23_updater->updates[i].modified = true;
            if (i + 1 > dc23_updater->processed_count) {
                dc23_updater->processed_count = i + 1;
            }
            changed = true;

            _cleanup_free_ dc23_unit_edge_t **dc23_dependents = nullptr;
            size_t dependent_count = 0;
            /* A failed snapshot means this record is already at its new depth while its
             * dependents are still at the old one: a partially applied update that commit()
             * cannot tell from a complete one. */
            if (!service_record_get_dependents(svc, &dc23_dependents, &dependent_count)) {
                dc23_updater->failed_oom = true;
                return false;
            }
            for (size_t d = 0; d < dependent_count; d++) {
                dc23_unit_entry_t *dept_from = dc23_dependents[d]->from;
                if (!dep_depth_updater_add_potential_update(dc23_updater, dept_from)) {
                    dc23_updater->failed_oom = true;
                    return false;
                }
            }
        }
    }
    return true;
}

void dep_depth_updater_commit(dc23_depth_fixer_t *dc23_updater)
{
    dc23_updater->committed = true;
}
