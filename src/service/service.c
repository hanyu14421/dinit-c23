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

void service_record_started(service_record_t *svc);
void service_record_stopped(service_record_t *svc);
void service_record_require(service_record_t *svc);
void service_record_release(service_record_t *svc, bool issue_stop);
void service_record_failed_to_start(service_record_t *svc, bool dep_failed,
        bool immediate_stop);
static void service_record_dependency_started(service_record_t *svc);
static void service_record_dependent_stopped(service_record_t *svc);
static void service_record_all_deps_started(service_record_t *svc);
static bool service_record_start_check_dependencies(service_record_t *svc);
static bool service_record_check_deps_started(service_record_t *svc);
static void service_record_release_dependencies(service_record_t *svc);
static void service_record_initiate_start(service_record_t *svc);
static void service_record_do_start(service_record_t *svc);
void service_record_do_stop(service_record_t *svc, bool with_restart);
static bool service_record_stop_dependents(service_record_t *svc, bool keep_soft_links,
        bool restart_deps);
bool service_record_stop_check_dependents(service_record_t *svc);
static void service_record_queue_for_console(service_record_t *svc);
static void service_record_release_console(service_record_t *svc);

static bool ensure_dep_capacity(service_record_t *svc, size_t needed);
static bool ensure_dependent_capacity(service_record_t *svc, size_t needed);
static bool ensure_listener_capacity(service_record_t *svc, size_t needed);
static void remove_dep_at_index(service_record_t *svc, size_t idx);
static void detach_dep_at_index(service_record_t *svc, size_t idx);

static bool service_record_default_did_exit_clean([[maybe_unused]] service_record_t *svc)
{
    return true;
}

static void kill_all_timer_cb(void *user);

/* --------------------------------------------------------------------------
 * Default vtable behaviour for base service_record_t
 * -------------------------------------------------------------------------- */

static bool service_record_default_bring_up(service_record_t *svc)
{
    service_record_started(svc);
    return true;
}

static void service_record_default_bring_down(service_record_t *svc)
{
    service_record_stopped(svc);
}

static bool service_record_default_issue_start_interrupt([[maybe_unused]] service_record_t *svc)
{
    return true;
}

bool service_record_default_can_interrupt_start([[maybe_unused]] service_record_t *svc)
{
    return false;
}

void service_record_default_becoming_inactive([[maybe_unused]] service_record_t *svc)
{
}

int service_record_default_get_output_pipe_fd([[maybe_unused]] service_record_t *svc)
{
    return -1;
}

void service_record_default_transfer_output_pipe([[maybe_unused]] service_record_t *svc,
        int *read_fd, int *write_fd)
{
    *read_fd = -1;
    *write_fd = -1;
}

pid_t service_record_default_get_pid([[maybe_unused]] service_record_t *svc)
{
    return -1;
}

static void service_record_default_destroy(service_record_t *svc)
{
    service_record_destroy(svc);
    free(svc);
}

/* Vtables for concrete service types. */
static const service_record_vtable_t service_record_default_vtable = {
    .bring_up = service_record_default_bring_up,
    .bring_down = service_record_default_bring_down,
    .can_interrupt_start = service_record_default_can_interrupt_start,
    .issue_start_interrupt = service_record_default_issue_start_interrupt,
    .becoming_inactive = service_record_default_becoming_inactive,
    .get_output_pipe_fd = service_record_default_get_output_pipe_fd,
    .transfer_output_pipe = service_record_default_transfer_output_pipe,
    .get_pid = service_record_default_get_pid,
    .destroy = service_record_default_destroy,
    .did_exit_clean = service_record_default_did_exit_clean,
};

static const service_record_vtable_t placeholder_service_vtable = {
    .bring_up = service_record_default_bring_up,
    .bring_down = service_record_default_bring_down,
    .can_interrupt_start = service_record_default_can_interrupt_start,
    .issue_start_interrupt = service_record_default_issue_start_interrupt,
    .becoming_inactive = service_record_default_becoming_inactive,
    .get_output_pipe_fd = placeholder_service_get_output_pipe_fd,
    .transfer_output_pipe = placeholder_service_transfer_output_pipe,
    .get_pid = service_record_default_get_pid,
    .destroy = placeholder_service_destroy,
    .did_exit_clean = service_record_default_did_exit_clean,
};

static const service_record_vtable_t triggered_service_vtable = {
    .bring_up = triggered_service_bring_up,
    .bring_down = service_record_default_bring_down,
    .can_interrupt_start = triggered_service_can_interrupt_start,
    .issue_start_interrupt = service_record_default_issue_start_interrupt,
    .becoming_inactive = service_record_default_becoming_inactive,
    .get_output_pipe_fd = service_record_default_get_output_pipe_fd,
    .transfer_output_pipe = service_record_default_transfer_output_pipe,
    .get_pid = service_record_default_get_pid,
    .destroy = service_record_default_destroy,
    .did_exit_clean = service_record_default_did_exit_clean,
};

/* The one-second grace after the broadcast SIGTERM issued for kill-all-on-stop. The timer is
 * one-shot: the loop has already taken it off the heap by the time this runs, so nothing needs
 * releasing here. What remains is exactly what service_record_execute_transition used to do
 * after its sleep, plus draining whatever the bring-down queued -- a timer callback is not
 * inside service_set_process_queues(), so it has to drain the queue itself. */
static void kill_all_timer_cb(void *user)
{
    service_record_t *svc = (service_record_t *)user;
    /* Fetch the set first: the bring-down may let the record reach its final state, and the
     * record must not be touched afterwards. */
    service_set_t *sset = svc->services;
    svc->waiting_kill_all = false;
    svc->kill_all_timer = DINIT_WATCHER_INVALID;
    kill(-1, SIGKILL);
    svc->vtable->bring_down(svc);
    if (sset != nullptr) {
        service_set_process_queues(sset);
    }
}

/* --------------------------------------------------------------------------
 * Dynamic-array helpers for dependencies / dependents / listeners
 * -------------------------------------------------------------------------- */

static bool ensure_dep_capacity(service_record_t *svc, size_t needed)
{
    return c23_ensure_array_capacity(svc->depends_on, svc->depends_on_capacity, 4, needed);
}

static bool ensure_dependent_capacity(service_record_t *svc, size_t needed)
{
    return c23_ensure_array_capacity(svc->dependents, svc->dependents_capacity, 4, needed);
}

static bool ensure_listener_capacity(service_record_t *svc, size_t needed)
{
    return c23_ensure_array_capacity(svc->listeners, svc->listener_capacity, 4, needed);
}

static void remove_dep_at_index(service_record_t *svc, size_t idx)
{
    service_dep_t *dep = svc->depends_on[idx];
    service_record_t *to = dep->to;

    /* Remove the pointer from to->dependents. */
    for (size_t j = 0; j < to->dependents_count; j++) {
        if (to->dependents[j] == dep) {
            memmove(&to->dependents[j], &to->dependents[j + 1],
                    (to->dependents_count - j - 1) * sizeof(service_dep_t *));
            to->dependents_count--;
            break;
        }
    }

    if (dep->holding_acq) {
        dep->holding_acq = false;
        service_record_release(to, true);
    }

    memmove(&svc->depends_on[idx], &svc->depends_on[idx + 1],
            (svc->depends_on_count - idx - 1) * sizeof(service_dep_t *));
    svc->depends_on_count--;
    free(dep);
}

/* Remove a dependency from svc->depends_on (and from its target's dependents
 * list) without releasing the target. Used when transferring an ordering-only
 * dependency to another service. */
/* Remove the pointer at idx from svc->depends_on without touching the dependency object or the
 * target's dependents list. Used when the object is being moved to another record: ownership and
 * the reverse link both travel with it. */
static void detach_dep_at_index(service_record_t *svc, size_t idx)
{
    memmove(&svc->depends_on[idx], &svc->depends_on[idx + 1],
            (svc->depends_on_count - idx - 1) * sizeof(service_dep_t *));
    svc->depends_on_count--;
}

/* --------------------------------------------------------------------------
 * service_record lifecycle
 * -------------------------------------------------------------------------- */

/* Returns false if the name cannot be copied. A record without a name is not usable:
 * everything finds services by name, so a NULL here becomes strcmp(NULL, ...) later. Callers
 * that ignore the result keep a record whose name is NULL, which is why the loader checks
 * for it before doing anything else with a freshly built record. */
bool service_record_init(service_record_t *svc, service_set_t *set, const char *name)
{
    memset(svc, 0, sizeof(*svc));

    svc->service_name = strdup(name);
    svc->record_type = ST_PLACEHOLDER;
    svc->service_state = SS_STOPPED;
    svc->desired_state = SS_STOPPED;
    svc->auto_restart = ARM_NEVER;
    svc->smooth_recovery = false;
    svc->term_signal = SIGTERM;
    svc->kill_all_timer = DINIT_WATCHER_INVALID;
    svc->socket_uid = (uid_t)-1;
    svc->socket_gid = (gid_t)-1;
    svc->services = set;
    svc->vtable = &service_record_default_vtable;

    environment_init(&svc->service_env);

    return svc->service_name != nullptr;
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

void service_set_state(service_record_t *svc, service_state_t new_state)
{
    service_state_t old_state = svc->service_state;

    /* Leaving SS_STOPPING abandons a pending kill-all grace: the record is no longer on its way
     * down, so the KILL must not land on a service that has been restarted in the meantime. */
    if (old_state == SS_STOPPING && new_state != SS_STOPPING && svc->waiting_kill_all) {
        if (dinit_event_loop != nullptr) {
            dinit_event_loop_remove_timer(dinit_event_loop, svc->kill_all_timer);
        }
        svc->waiting_kill_all = false;
        svc->kill_all_timer = DINIT_WATCHER_INVALID;
    }

#ifndef NDEBUG
    if (old_state != new_state) {
        bool legal = false;
        for (size_t i = 0;
                i < sizeof(service_state_transitions) / sizeof(service_state_transitions[0]);
                i++) {
            if (service_state_transitions[i].from == (uint8_t)old_state
                    && service_state_transitions[i].to == (uint8_t)new_state) {
                legal = true;
                break;
            }
        }
        assert(legal);
    }
#endif

    svc->service_state = new_state;
}

bool service_record_init_loading(service_record_t *svc, service_set_t *set, const char *name)
{
    /* Marking a record that failed to initialise as "loading" is not a cosmetic problem: the
     * flag suppresses reloads and changes what the control protocol reports. */
    if (!service_record_init(svc, set, name)) return false;
    svc->is_loading = true;
    return true;
}

bool service_record_init_with_deps(service_record_t *svc, service_set_t *set, const char *name,
        service_type_t record_type, const prelim_dep_t *deplist, size_t deplist_count)
{
    /* The return value of service_record_init() was ignored here: with no name the record would
     * carry a NULL service_name into the service set (which indexes by name), and every later
     * lookup or log line built from it would be working on a record that does not identify
     * itself. */
    if (!service_record_init(svc, set, name)) {
        return false;
    }
    svc->record_type = record_type;

    for (size_t i = 0; i < deplist_count; i++) {
        if (service_record_add_dep(svc, deplist[i].to, deplist[i].dep_type) == nullptr) {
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
void service_record_destroy_record(service_record_t *svc)
{
    if (svc == nullptr) {
        return;
    }
    svc->vtable->destroy(svc);
}

void service_record_destroy(service_record_t *svc)
{
    if (svc == nullptr) {
        return;
    }

    environment_free(&svc->service_env);

    free(svc->service_name);
    free(svc->socket_path);
    free(svc->service_dsc_dir);
    free(svc->start_on_completion);
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        free(svc->depends_on[i]);
    }
    free(svc->depends_on);
    free(svc->dependents);
    free(svc->listeners);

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
    if (svc->services != nullptr) {
        if (dlist_node_is_queued(svc, offsetof(service_record_t, prop_queue_node))) {
            dlist_unlink(&svc->services->prop_queue, svc,
                    offsetof(service_record_t, prop_queue_node));
        }
        if (dlist_node_is_queued(svc, offsetof(service_record_t, stop_queue_node))) {
            dlist_unlink(&svc->services->stop_queue, svc,
                    offsetof(service_record_t, stop_queue_node));
        }
        if (dlist_node_is_queued(svc, offsetof(service_record_t, console_queue_node))) {
            dlist_unlink(&svc->services->console_queue, svc,
                    offsetof(service_record_t, console_queue_node));
        }
    }

    memset(svc, 0, sizeof(*svc));
}

/* --------------------------------------------------------------------------
 * Simple getters / setters
 * -------------------------------------------------------------------------- */

service_type_t service_record_get_type(service_record_t *svc)
{
    return svc->record_type;
}

service_state_t service_record_get_target_state(const service_record_t *svc)
{
    return svc->desired_state;
}

pid_t service_record_get_pid(service_record_t *svc)
{
    return svc->vtable->get_pid(svc);
}

bool service_record_is_marked_active(service_record_t *svc)
{
    return svc->start_explicit;
}

bool service_record_set_service_dsc_dir(service_record_t *svc, const char *dsc_dir)
{
    /* Copy first, commit afterwards: a failed copy must leave the old directory in place,
     * and the caller has to be able to refuse the load. */
    char *copy = dsc_dir != nullptr ? strdup(dsc_dir) : nullptr;
    if (dsc_dir != nullptr && copy == nullptr) return false;
    free(svc->service_dsc_dir);
    svc->service_dsc_dir = copy;
    return true;
}

void service_record_set_auto_restart(service_record_t *svc, auto_restart_mode_t auto_restart)
{
    svc->auto_restart = auto_restart;
}

void service_record_set_smooth_recovery(service_record_t *svc, bool smooth_recovery)
{
    svc->smooth_recovery = smooth_recovery;
}

void service_record_set_flags(service_record_t *svc, const service_flags_t *flags)
{
    svc->onstart_flags = *flags;
}

bool service_record_set_socket_details(service_record_t *svc, const char *socket_path,
        int socket_perms, uid_t socket_uid, gid_t socket_gid)
{
    /* A service configured with 'socket-listen' but loaded without it would create its socket
     * somewhere else (or not at all), so the copy failure has to reach the loader. Copy first:
     * the old path and permissions stay untouched if this fails. */
    char *copy = socket_path != nullptr ? strdup(socket_path) : nullptr;
    if (socket_path != nullptr && copy == nullptr) return false;
    free(svc->socket_path);
    svc->socket_path = copy;
    svc->socket_perms = socket_perms;
    svc->socket_uid = socket_uid;
    svc->socket_gid = socket_gid;
    return true;
}

bool service_record_set_chain_to(service_record_t *svc, const char *chain_to)
{
    /* Losing this string silently changes start behaviour: the "started" event of the chained
     * service would no longer start this one. Copy first so a failure keeps the old value. */
    char *copy = chain_to != nullptr ? strdup(chain_to) : nullptr;
    if (chain_to != nullptr && copy == nullptr) return false;
    free(svc->start_on_completion);
    svc->start_on_completion = copy;
    return true;
}

void service_record_set_log_consumer(service_record_t *svc, process_service_t *consumer)
{
    svc->log_consumer = consumer;
}

/* Drop both ends of every 'consumer-of' relationship this record is part of, so that the record
 * can be freed without leaving the other side pointing at it.
 *
 * service_record_prepare_for_unload() handles the dependency graph and nothing else: a
 * 'consumer-of' link is not a service_dep_t, it is the pair (`log_consumer`, `consumer_for`), and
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
void service_record_detach_consumer_links(service_record_t *svc)
{
    process_service_t *consumer = service_record_get_log_consumer(svc);
    if (consumer != nullptr) {
        /* Only if the link is still this record's: a consumer that has since been pointed at
         * another producer belongs to that one, and clearing its back pointer here would cut a
         * link between two live records. */
        if (consumer->consumer_for == svc) {
            process_service_set_consumer_for(consumer, nullptr);
        }
        service_record_set_log_consumer(svc, nullptr);
    }

    if (service_record_can_consume(svc)) {
        process_service_t *ps = (process_service_t *)svc;
        service_record_t *consumed = ps->consumer_for;
        if (consumed != nullptr
                && (service_record_t *)service_record_get_log_consumer(consumed) == svc) {
            service_record_set_log_consumer(consumed, nullptr);
        }
        process_service_set_consumer_for(ps, nullptr);
    }
}

process_service_t *service_record_get_log_consumer(service_record_t *svc)
{
    return svc->log_consumer;
}

void service_record_set_failure_conditions(service_record_t *svc, failure_conditions_t conditions)
{
    svc->failure_conditions = conditions;
}

const char *service_record_get_name(const service_record_t *svc)
{
    return svc->service_name;
}

service_state_t service_record_get_state(const service_record_t *svc)
{
    return svc->service_state;
}

bool service_record_is_waiting_for_console(service_record_t *svc)
{
    return svc->waiting_for_console;
}

bool service_record_has_console(service_record_t *svc)
{
    return svc->have_console;
}

void service_record_get_dependencies(service_record_t *svc, service_dep_t ***out_deps,
        size_t *out_count)
{
    *out_deps = svc->depends_on;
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
/* One of the two operations allowed to retarget a link's endpoints (see service_dep_t in
 * service.h): every link the placeholder holds changes hands here, and its entry in the
 * placeholder's array is moved to the replacement in the same iteration. */
static void (*replace_notify)(service_record_t *old_rec, service_record_t *new_rec);

void service_set_replace_notify(void (*fn)(service_record_t *old_rec, service_record_t *new_rec))
{
    replace_notify = fn;
}

void service_record_notify_replaced(service_record_t *old_rec, service_record_t *new_rec)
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
static void drop_description_owned_links(service_record_t *ph)
{
    size_t i = 0;
    while (i < ph->depends_on_count) {
        service_dep_t *dep = ph->depends_on[i];
        if (dep->dep_type == DT_BEFORE) {
            i++;
            continue;
        }
        /* rm_dep() re-reads the array by identity, so it is safe to call it while walking:
         * a successful removal shrinks the array under the index and the same index is then
         * looked at again. A miss means the array is not the owner of the object; leaving it
         * for the destroy is the only option that does not free somebody else's link. */
        service_record_t *to = dep->to;
        dependency_type_t dep_type = dep->dep_type;
        if (!service_record_rm_dep(ph, to, dep_type)) {
            i++;
        }
    }

    i = 0;
    while (i < ph->dependents_count) {
        service_dep_t *dept = ph->dependents[i];
        if (dept->dep_type != DT_BEFORE) {
            i++;
            continue;
        }
        service_record_t *from = dept->from;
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
static bool absorb_links(service_record_t *ph, service_record_t *svc, bool ordering_only)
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
        service_dep_t *dep = ph->depends_on[i];
        dep->from = svc;
        svc->depends_on[svc->depends_on_count++] = dep;
    }
    ph->depends_on_count = 0;

    for (size_t i = 0; i < ph->dependents_count; i++) {
        service_dep_t *dept = ph->dependents[i];
        dept->to = svc;
        svc->dependents[svc->dependents_count++] = dept;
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
    svc->required_by += ph->required_by;
    ph->required_by = 0;
    if (ph->start_explicit) {
        svc->start_explicit = true;
        ph->start_explicit = false;
    }
    if (ph->desired_state == SS_STARTED) {
        svc->desired_state = SS_STARTED;
    }

    /* Pending propagation work likewise belongs to the service; it is also a pointer into the
     * record, so it cannot be left behind for the destroy. */
    svc->prop_require |= ph->prop_require;
    svc->prop_release |= ph->prop_release;
    svc->prop_failure |= ph->prop_failure;
    svc->prop_start |= ph->prop_start;
    svc->prop_stop |= ph->prop_stop;
    svc->prop_pin_dpt |= ph->prop_pin_dpt;
    ph->prop_require = false;
    ph->prop_release = false;
    ph->prop_failure = false;
    ph->prop_start = false;
    ph->prop_stop = false;
    ph->prop_pin_dpt = false;

    /* The pins are what the dependents asked of this service, not properties of the record object
     * that happens to hold them: a pinned service that changes type stays pinned, and
     * `dept_pinned_started` is a *computed* transitive pin that nothing recomputes until the next
     * propagation runs, so leaving it behind silently unpins the service in between. */
    svc->pinned_stopped |= ph->pinned_stopped;
    svc->pinned_started |= ph->pinned_started;
    svc->dept_pinned_started |= ph->dept_pinned_started;
    ph->pinned_stopped = false;
    ph->pinned_started = false;
    ph->dept_pinned_started = false;

    /* Registrations belong to the service too: a connection that holds a handle must keep
     * receiving its events after the swap, and the listener objects are live connection state, so
     * moving the array costs nothing and cannot fail. Moving it here is also what makes the
     * control layer's handle remap allocation-free - a fresh replacement record has no listener
     * capacity, and re-registering would allocate on the path that runs while the old record is
     * already being taken apart. */
    if (svc->listener_count == 0 && ph->listener_count > 0) {
        svc->listeners = ph->listeners;
        svc->listener_count = ph->listener_count;
        svc->listener_capacity = ph->listener_capacity;
        ph->listeners = nullptr;
        ph->listener_count = 0;
        ph->listener_capacity = 0;
    }

    /* Queue membership is by record pointer. Move it, rather than leaving a node that points into
     * the record that is about to be freed, and rather than losing the work item. */
    service_set_t *sset = ph->services != nullptr ? ph->services : svc->services;
    if (sset != nullptr) {
        if (dlist_node_is_queued(ph, offsetof(service_record_t, prop_queue_node))) {
            dlist_unlink(&sset->prop_queue, ph, offsetof(service_record_t, prop_queue_node));
            service_set_add_prop_queue(sset, svc);
        }
        if (dlist_node_is_queued(ph, offsetof(service_record_t, stop_queue_node))) {
            dlist_unlink(&sset->stop_queue, ph, offsetof(service_record_t, stop_queue_node));
            if (!dlist_node_is_queued(svc, offsetof(service_record_t, stop_queue_node))) {
                dlist_append(&sset->stop_queue, svc, offsetof(service_record_t, stop_queue_node));
            }
        }
        if (dlist_node_is_queued(ph, offsetof(service_record_t, console_queue_node))) {
            /* Swapped in place: going through service_set_append_console_queue() here would
             * toggle the console-log flag against a queue that is momentarily empty. */
            dlist_unlink(&sset->console_queue, ph, offsetof(service_record_t, console_queue_node));
            if (!dlist_node_is_queued(svc, offsetof(service_record_t, console_queue_node))) {
                dlist_append(&sset->console_queue, svc, offsetof(service_record_t, console_queue_node));
            }
        }
    }

    /* The placeholder may also own the output pipe of the unloaded service, so that a log
     * consumer keeps reading across an unload/reload. Move the pipe (and the consumer back
     * reference) onto the replacement record. */
    process_service_t *consumer = service_record_get_log_consumer(ph);
    if (consumer != nullptr) {
        int read_fd = -1;
        int write_fd = -1;
        ph->vtable->transfer_output_pipe(ph, &read_fd, &write_fd);
        /* Only a process-like record has the pipe fields. Every vtable carries a
         * transfer_output_pipe callback, so testing the callback alone proves nothing: casting
         * an internal service here writes past the end of its allocation. Records of any other
         * type take the closing branch. */
        bool pipe_capable = svc->record_type == ST_PROCESS || svc->record_type == ST_BGPROCESS
                || svc->record_type == ST_SCRIPTED;
        if ((read_fd != -1 || write_fd != -1) && pipe_capable) {
            /* transfer_output_pipe is a symmetric getter/setter pair in this port: reading
             * with -1 fds hands ownership over. Store them directly when possible. */
            base_process_service_set_output_pipe_fds((base_process_service_t *)svc,
                    read_fd, write_fd);
        }
        else {
            if (read_fd != -1) close(read_fd);
            if (write_fd != -1) close(write_fd);
        }
        if (pipe_capable) {
            service_record_set_log_consumer(svc, consumer);
            process_service_set_consumer_for(consumer, svc);
        }
        else {
            /* The replacement cannot provide an output pipe, so the relationship cannot be
             * carried over: the consumer is detached from a producer that no longer exists
             * instead of pointing at a record that will never write anything. Upstream only
             * transfers the consumer when the new type is process-like, for the same reason. */
            process_service_set_consumer_for(consumer, nullptr);
        }
        service_record_set_log_consumer(ph, nullptr);
    }

    return true;
}

bool service_record_absorb_placeholder(service_record_t *ph, service_record_t *svc)
{
    return absorb_links(ph, svc, false);
}

bool service_record_take_over_replaced(service_record_t *replaced, service_record_t *svc)
{
    return absorb_links(replaced, svc, true);
}

/* Returns false when the snapshot could not be allocated. Callers must not treat that as
 * "no dependents": a null array with a zero count is then indistinguishable from a service
 * that genuinely has none, and every decision made on it (gentle stop, wake, depth
 * recomputation) would be made on invented information. */
bool service_record_get_dependents(service_record_t *svc, service_dep_t ***out_dependents,
        size_t *out_count)
{
    *out_count = 0;
    *out_dependents = nullptr;

    if (svc->dependents_count == 0) {
        return true;
    }

    service_dep_t **copy = (service_dep_t **)malloc(
            svc->dependents_count * sizeof(service_dep_t *));
    if (copy == nullptr) {
        return false;
    }

    memcpy(copy, svc->dependents, svc->dependents_count * sizeof(service_dep_t *));
    *out_dependents = copy;
    *out_count = svc->dependents_count;
    return true;
}

service_dep_t *service_record_add_dep(service_record_t *svc, service_record_t *to,
        dependency_type_t dep_type)
{
    /* Allocate space first so that we never leave a partially-constructed dependency. */
    if (!ensure_dep_capacity(svc, svc->depends_on_count + 1)) {
        return nullptr;
    }
    if (!ensure_dependent_capacity(to, to->dependents_count + 1)) {
        return nullptr;
    }

    service_dep_t *dep = service_dep_new(svc, to, dep_type);
    if (dep == nullptr) {
        return nullptr;
    }
    svc->depends_on[svc->depends_on_count++] = dep;

    to->dependents[to->dependents_count++] = dep;

    if (dep_type != DT_BEFORE && dep_type != DT_AFTER) {
        if (dep_type == DT_REGULAR || dep_type == DT_PREPARED_BY
                || to->service_state == SS_STARTED || to->service_state == SS_STARTING) {
            if (svc->service_state == SS_STARTING || svc->service_state == SS_STARTED) {
                service_record_require(to);
                dep->holding_acq = true;
            }
        }
    }

    return dep;
}

bool service_record_rm_dep(service_record_t *svc, service_record_t *to,
        dependency_type_t dep_type)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dep = svc->depends_on[i];
        if (dep->to == to && dep->dep_type == dep_type) {
            remove_dep_at_index(svc, i);
            return true;
        }
    }
    return false;
}

void service_record_start_dep([[maybe_unused]] service_record_t *svc, service_dep_t *dep)
{
    if (!dep->holding_acq) {
        service_record_require(dep->to);
        dep->holding_acq = true;
    }
}

unsigned service_record_get_dep_depth(service_record_t *svc)
{
    return svc->dep_depth;
}

void service_record_set_dep_depth(service_record_t *svc, unsigned dep_depth)
{
    svc->dep_depth = dep_depth;
}

/* Depth of a service = 1 + depth of its deepest dependency, 0 when it has none. Only
 * "downward" edges count: 'before'/'after' record ordering (a service that merely has to
 * start later is not nested inside us), and counting them inflates the
 * depth and can trip MAX_DEP_DEPTH for a graph whose real nesting is shallow.
 *
 * The point of the number is to bound load recursion and dependency-chain walking, so the
 * *longest* path is what matters. Taking the shortest branch instead would let a graph whose
 * shallowest branch is short through no matter how deep the rest is. */
unsigned service_record_compute_dep_depth(service_record_t *svc)
{
    unsigned depth = 0;
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dep = svc->depends_on[i];
        if (dep->dep_type == DT_BEFORE || dep->dep_type == DT_AFTER) {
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

bool service_record_add_listener(service_record_t *svc, service_listener_t *listener)
{
    for (size_t i = 0; i < svc->listener_count; i++) {
        if (svc->listeners[i] == listener) {
            return true;
        }
    }
    if (!ensure_listener_capacity(svc, svc->listener_count + 1)) {
        return false;
    }
    svc->listeners[svc->listener_count++] = listener;
    return true;
}

void service_record_remove_listener(service_record_t *svc, service_listener_t *listener)
{
    for (size_t i = 0; i < svc->listener_count; i++) {
        if (svc->listeners[i] == listener) {
            memmove(&svc->listeners[i], &svc->listeners[i + 1],
                    (svc->listener_count - i - 1) * sizeof(service_listener_t *));
            svc->listener_count--;
            return;
        }
    }
}

/* --------------------------------------------------------------------------
 * Reference / unload helpers
 * -------------------------------------------------------------------------- */

bool service_record_has_lone_ref(service_record_t *svc, bool check_deps)
{
    if (check_deps) {
        for (size_t i = 0; i < svc->dependents_count; i++) {
            service_dep_t *dept = svc->dependents[i];
            if (dept->dep_type != DT_BEFORE && dept->dep_type != DT_AFTER) {
                return false;
            }
        }
    }
    return svc->listener_count == 1;
}

bool service_record_has_listener(const service_record_t *svc, const service_listener_t *listener)
{
    if (listener == nullptr) {
        return false;
    }
    for (size_t i = 0; i < svc->listener_count; i++) {
        if (svc->listeners[i] == listener) {
            return true;
        }
    }
    return false;
}

bool service_record_is_unrefd(service_record_t *svc)
{
    return svc->depends_on_count == 0 && svc->dependents_count == 0
            && svc->log_consumer == nullptr;
}

/* Drop `dep` from `to->dependents`. Returns false when it was not there, which means the two
 * sides of the link already disagreed before anyone asked for the removal. */
static bool dep_remove_ref(service_record_t *to, service_dep_t *dep)
{
    for (size_t j = 0; j < to->dependents_count; j++) {
        if (to->dependents[j] == dep) {
            memmove(&to->dependents[j], &to->dependents[j + 1],
                    (to->dependents_count - j - 1) * sizeof(service_dep_t *));
            to->dependents_count--;
            return true;
        }
    }
    return false;
}

static bool dependents_contains(const service_record_t *to, const service_dep_t *dep)
{
    for (size_t j = 0; j < to->dependents_count; j++) {
        if (to->dependents[j] == dep) return true;
    }
    return false;
}

static bool depends_on_contains(const service_record_t *from, const service_dep_t *dep)
{
    for (size_t j = 0; j < from->depends_on_count; j++) {
        if (from->depends_on[j] == dep) return true;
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
bool service_record_unload_preconditions_ok(service_record_t *svc, const char **why)
{
    const char *unused = nullptr;
    if (why == nullptr) {
        why = &unused;
    }
    *why = nullptr;

    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dep = svc->depends_on[i];
        if (dep == nullptr) { *why = "null dependency in depends_on"; return false; }
        if (dep->from != svc) { *why = "dependency owner is not the record being unloaded"; return false; }
        if (dep->to == nullptr) { *why = "dependency with no target"; return false; }
        if (!dependents_contains(dep->to, dep)) {
            *why = "target does not reference the dependency";
            return false;
        }
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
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
    service_set_t *set = svc->services;
    if (set != nullptr) {
        for (size_t r = 0; r < set->records_count; r++) {
            service_record_t *rec = set->records[r];
            if (rec == nullptr) {
                *why = "null record in service set";
                return false;
            }
            for (size_t i = 0; i < rec->depends_on_count; i++) {
                service_dep_t *dep = rec->depends_on[i];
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
                service_dep_t *dept = rec->dependents[i];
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

void service_record_prepare_for_unload(service_record_t *svc)
{
    /* Remove all dependencies, and free the link objects with the links.
     *
     * dep_remove_ref() only drops the back pointer from the target's `dependents` array; the
     * service_dep_t itself belongs to this record and was reached through `depends_on`. The
     * count is zeroed below so that the later destroy does not walk the array twice, and that
     * same zeroing used to be the only thing that happened to these objects: the destroy loop
     * is bounded by `depends_on_count`, so every detached link leaked. Unload/reload cycles
     * grew memory in proportion to the number of removed links. */
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dep = svc->depends_on[i];
        service_record_t *dependency = dep->to;

        if (dependency == nullptr) {
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: dependency with no target");
            free(dep);
            continue;
        }
        if (!dep_remove_ref(dependency, dep)) {
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: target did not reference the dependency");
        }

        if (dep->dep_type == DT_AFTER && dependency->record_type == ST_PLACEHOLDER
                && service_record_is_unrefd(dependency)) {
            service_set_remove_service(svc->services, dependency);
            /* The vtable destroy owns the release: placeholder_service_destroy() ends with
             * free() on the record it is given, exactly like service_record_destroy_record().
             * Freeing here as well was a double free -- reached only when the unloaded record is
             * the placeholder's last referrer, which is why nothing caught it until a chain was
             * built on purpose. */
            service_record_destroy_record(dependency);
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
    _cleanup_free_ service_dep_t **snapshot = svc->dependents;
    size_t n_snapshot = svc->dependents_count;
    svc->dependents = nullptr;
    svc->dependents_count = 0;
    svc->dependents_capacity = 0;

    for (size_t i = n_snapshot; i > 0; i--) {
        service_dep_t *dept = snapshot[i - 1];
        if (dept == nullptr) {
            log_simple(DLOG_WARN,
                    "Dependency graph inconsistency during unload: null dependent link");
            continue;
        }

        service_record_t *before_svc = dept->from;
        if (before_svc == nullptr) {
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
        for (size_t k = 0; k < before_svc->depends_on_count; k++) {
            if (before_svc->depends_on[k] == dept) { idx = k; found = true; break; }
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
        remove_dep_at_index(before_svc, idx);

        if (before_svc->record_type == ST_PLACEHOLDER && service_record_is_unrefd(before_svc)) {
            service_set_remove_service(svc->services, before_svc);
            service_record_destroy_record(before_svc);   /* frees the record itself too */
        }
    }
}

/* --------------------------------------------------------------------------
 * State machine
 * -------------------------------------------------------------------------- */

void service_record_start(service_record_t *svc)
{
    if (svc->pinned_stopped) {
        return;
    }
    /* One user-visible reference. start_explicit is a one-shot token: it marks
     * that this reference has not been released yet, so the decrement happens
     * exactly once even when several teardown paths inspect the record.
     * Clearing the token never implies a decrement by itself; only
     * service_record_stop() / service_record_release() drop the count. */
    if (!svc->start_explicit) {
        svc->required_by++;
        svc->start_explicit = true;
    }
    service_record_do_start(svc);
}

void service_record_stop(service_record_t *svc, bool bring_down)
{
    if (svc->start_explicit) {
        /* Consume the token and drop its reference together, so a later
         * teardown path that finds start_explicit clear will not release it a
         * second time. */
        svc->start_explicit = false;
        svc->required_by--;
    }

    if (bring_down || svc->required_by == 0) {
        svc->desired_state = SS_STOPPED;
    }

    if (service_record_is_start_pinned(svc)) {
        return;
    }

    if (svc->required_by == 0) {
        bring_down = true;
        svc->prop_release = !svc->prop_require;
        if (svc->prop_release) {
            service_set_add_prop_queue(svc->services, svc);
        }
    }

    if (bring_down && svc->service_state != SS_STOPPED) {
        svc->stop_reason = SRD_NORMAL;
        service_record_do_stop(svc, false);
    }
}

bool service_record_restart(service_record_t *svc)
{
    if (svc->service_state == SS_STARTED) {
        svc->stop_reason = SRD_NORMAL;
        svc->force_stop = true;
        service_record_do_stop(svc, true);
        return true;
    }
    return false;
}

void service_record_forced_stop(service_record_t *svc)
{
    if (svc->force_stop) {
        return;
    }
    if (svc->service_state != SS_STOPPED) {
        svc->force_stop = true;
        if (!service_record_is_start_pinned(svc)) {
            svc->prop_stop = true;
            service_set_add_prop_queue(svc->services, svc);
        }
    }
}

void service_record_pin_start(service_record_t *svc)
{
    if (!svc->pinned_started) {
        if (!svc->dept_pinned_started) {
            for (size_t i = 0; i < svc->depends_on_count; i++) {
                service_dep_t *dep = svc->depends_on[i];
                if (service_dep_is_hard(dep) && !dep->to->dept_pinned_started) {
                    dep->to->prop_pin_dpt = true;
                    service_set_add_prop_queue(svc->services, dep->to);
                }
            }
        }
        svc->pinned_started = true;
    }
}

void service_record_pin_stop(service_record_t *svc)
{
    svc->pinned_stopped = true;
}

void service_record_unpin(service_record_t *svc)
{
    if (svc->pinned_started) {
        svc->pinned_started = false;

        if (svc->dept_pinned_started) {
            return;
        }

        for (size_t i = 0; i < svc->depends_on_count; i++) {
            service_dep_t *dep = svc->depends_on[i];
            if (service_dep_is_hard(dep) && dep->to->dept_pinned_started) {
                dep->to->prop_pin_dpt = true;
                service_set_add_prop_queue(svc->services, dep->to);
            }
        }

        if (svc->service_state == SS_STARTED) {
            if (svc->required_by == 0) {
                svc->prop_release = true;
                service_set_add_prop_queue(svc->services, svc);
            }

            if (svc->desired_state == SS_STOPPED || svc->force_stop) {
                service_record_do_stop(svc, false);
                service_set_process_queues(svc->services);
            }
        }
    }

    if (svc->pinned_stopped) {
        svc->pinned_stopped = false;
    }
}

bool service_record_is_start_pinned(service_record_t *svc)
{
    return svc->pinned_started || svc->dept_pinned_started;
}

bool service_record_is_stop_pinned(service_record_t *svc)
{
    return svc->pinned_stopped;
}



bool service_record_was_start_skipped(service_record_t *svc)
{
    return svc->start_skipped;
}

void service_record_require(service_record_t *svc)
{
    if (svc->required_by++ == 0) {
        if (svc->service_state != SS_STARTING && svc->service_state != SS_STARTED) {
            svc->prop_start = true;
            service_set_add_prop_queue(svc->services, svc);
        }
    }
}

void service_record_release(service_record_t *svc, bool issue_stop)
{
    if (--svc->required_by == 0) {
        if (svc->service_state == SS_STOPPING) {
            if (svc->desired_state == SS_STARTED && !service_record_is_start_pinned(svc)) {
                service_record_notify_listeners(svc, SEVT_STARTCANCELLED);
            }
        }
        svc->desired_state = SS_STOPPED;

        if (service_record_is_start_pinned(svc)) {
            return;
        }

        svc->prop_release = !svc->prop_require;
        svc->prop_require = false;
        if (svc->prop_release) {
            service_set_add_prop_queue(svc->services, svc);
        }

        if (svc->service_state != SS_STOPPED && svc->service_state != SS_STOPPING && issue_stop) {
            svc->stop_reason = SRD_NORMAL;
            service_record_do_stop(svc, false);
        }
    }
}

static void service_record_release_dependencies(service_record_t *svc)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dependency = svc->depends_on[i];
        service_record_t *dep_to = dependency->to;
        if (dependency->holding_acq) {
            dependency->holding_acq = false;
            service_record_release(dep_to, true);
        }
    }
}

static void service_record_do_start(service_record_t *svc)
{
    bool was_active = svc->service_state != SS_STOPPED;

    svc->desired_state = SS_STARTED;

    if (svc->pinned_stopped) {
        if (!was_active) {
            svc->stop_reason = SRD_FAILED;
            service_record_failed_to_start(svc, false, false);
        }
        return;
    }

    if (!was_active) {
        for (size_t i = 0; i < svc->dependents_count; i++) {
            service_dep_t *dept = svc->dependents[i];
            /* Ordering-only links (`before`/`after`) constrain the order two services start
             * in; they do not make the ordered service depend on the dependent staying up.
             * Reacquiring a hold for them would keep a service running that nothing actually
             * requires — upstream #609. */
            if (!service_dep_is_hard(dept) && !service_dep_is_only_ordering(dept)) {
                service_state_t dept_state = dept->from->service_state;
                if (!dept->holding_acq
                        && (dept_state == SS_STARTED || dept_state == SS_STARTING)) {
                    dept->holding_acq = true;
                    svc->required_by++;
                }
            }
        }
    }

    if (was_active) {
        if (svc->service_state != SS_STOPPING) {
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
            service_dep_t *dept = svc->dependents[i];
            if (dept->waiting_on) {
                service_record_dependency_started(dept->from);
                dept->waiting_on = false;
            }
        }
        return;
    }
    else {
        service_set_service_active(svc->services, svc);
        svc->prop_require = !svc->prop_release;
        svc->prop_release = false;
        if (svc->prop_require) {
            service_set_add_prop_queue(svc->services, svc);
        }
    }

    service_record_initiate_start(svc);
}

static void service_record_initiate_start(service_record_t *svc)
{
    svc->chain_to_issued = false;

    if (svc->service_state == SS_STOPPING
            && (svc->stop_reason == SRD_TERMINATED || svc->stop_reason == SRD_TERMINATED_FAILED)
            && !svc->start_failed) {
        svc->start_kind = SVC_START_AUTO_RESTART;
    }

    svc->start_failed = false;
    svc->start_skipped = false;
    service_set_state(svc, SS_STARTING);
    svc->waiting_for_deps = true;

    if (service_record_start_check_dependencies(svc)) {
        service_set_add_transition_queue(svc->services, svc);
    }
}

static void service_record_dependency_started(service_record_t *svc)
{
    if ((svc->service_state == SS_STARTING || svc->service_state == SS_STARTED)
            && svc->waiting_for_deps) {
        service_set_add_transition_queue(svc->services, svc);
    }
}

static bool service_record_start_check_dependencies(service_record_t *svc)
{
    bool all_deps_started = true;

    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dep = svc->depends_on[i];
        service_record_t *to = dep->to;
        if (service_dep_is_only_ordering(dep) && to->service_state != SS_STARTING) {
            continue;
        }
        if (to->service_state != SS_STARTED) {
            dep->waiting_on = true;
            all_deps_started = false;
        }
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
        if (!dept->waiting_on && service_dep_is_only_ordering(dept)) {
            service_record_t *from = dept->from;
            if (from->service_state == SS_STARTING && from->waiting_for_deps) {
                dept->waiting_on = true;
            }
        }
    }

    return all_deps_started;
}

static bool service_record_check_deps_started(service_record_t *svc)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        if (svc->depends_on[i]->waiting_on) {
            return false;
        }
    }
    return true;
}

static void service_record_all_deps_started(service_record_t *svc)
{
    svc->waiting_for_deps = false;

    if (svc->onstart_flags.starts_on_console && !svc->have_console) {
        service_record_queue_for_console(svc);
        return;
    }

    svc->vtable->bring_up(svc);
}

void service_record_acquired_console(service_record_t *svc)
{
    svc->waiting_for_console = false;
    svc->have_console = true;

    if (svc->service_state != SS_STARTING) {
        service_record_release_console(svc);
    }
    else if (service_record_check_deps_started(svc)) {
        service_record_all_deps_started(svc);
    }
    else {
        service_record_release_console(svc);
    }
}

void service_record_started(service_record_t *svc)
{
    if (svc->have_console && !svc->onstart_flags.runs_on_console) {
        bp_tcsetpgrp(0, bp_getpgrp());
        service_record_release_console(svc);
    }

    log_service_started(svc->service_name);
    service_set_state(svc, SS_STARTED);
    service_record_notify_listeners(svc, SEVT_STARTED);

    if (svc->onstart_flags.rw_ready) {
        rootfs_is_rw();
    }
    if (svc->onstart_flags.log_ready) {
        setup_external_log();
    }

    if (svc->force_stop || svc->desired_state == SS_STOPPED) {
        service_record_do_stop(svc, false);
        return;
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
        if (dept->waiting_on) {
            service_record_dependency_started(dept->from);
            dept->waiting_on = false;
        }
    }
}

void service_record_failed_to_start(service_record_t *svc, bool dep_failed,
        bool immediate_stop)
{
    svc->desired_state = SS_STOPPED;

    if (svc->waiting_for_console) {
        service_set_unqueue_console(svc->services, svc);
        svc->waiting_for_console = false;
    }

    if (svc->start_explicit) {
        svc->start_explicit = false;
        service_record_release(svc, false);
    }

    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
        switch (dept->dep_type) {
        case DT_REGULAR:
        case DT_PREPARED_BY:
        case DT_MILESTONE:
            if (dept->from->service_state == SS_STARTING) {
                dept->from->prop_failure = true;
                service_set_add_prop_queue(svc->services, dept->from);
            }
            break;
        case DT_WAITS_FOR:
        case DT_SOFT:
        case DT_BEFORE:
        case DT_AFTER:
            if (dept->waiting_on) {
                dept->waiting_on = false;
                service_record_dependency_started(dept->from);
            }
            break;
        }

        if (dept->holding_acq) {
            dept->holding_acq = false;
            service_record_release(svc, false);
        }
    }

    if (svc->service_state != SS_STOPPED) {
        service_set_state(svc, SS_STOPPING);
    }

    svc->start_failed = true;
    log_service_failed(svc->service_name, dep_failed);
    service_record_notify_listeners(svc, SEVT_FAILEDSTART);
    svc->pinned_started = false;

    if (immediate_stop) {
        service_record_stopped(svc);
    }
}

void service_record_unrecoverable_stop(service_record_t *svc)
{
    svc->desired_state = SS_STOPPED;
    svc->force_stop = true;
    service_record_do_stop(svc, false);
}

static void service_record_dependent_stopped(service_record_t *svc)
{
    if (svc->service_state == SS_STOPPING && svc->waiting_for_deps) {
        service_set_add_transition_queue(svc->services, svc);
    }
}

void service_record_do_stop(service_record_t *svc, bool with_restart)
{
    if (service_record_is_start_pinned(svc)) {
        return;
    }

    svc->start_kind = SVC_START_NORMAL;

    bool do_auto_restart = false;
    if (svc->desired_state == SS_STARTED) {
        if (svc->auto_restart == ARM_ALWAYS) {
            do_auto_restart = true;
        }
        else if (svc->auto_restart == ARM_ON_FAILURE) {
            if (svc->stop_reason == SRD_FAILED || svc->stop_reason == SRD_DEPFAILED
                    || svc->stop_reason == SRD_TERMINATED_FAILED) {
                do_auto_restart = true;
            }
        }
    }
    bool keep_soft_links = with_restart || do_auto_restart;

    if (!keep_soft_links) {
        if (svc->start_explicit) {
            svc->start_explicit = false;
            service_record_release(svc, false);
        }
    }

    bool all_deps_stopped = service_record_stop_dependents(svc, keep_soft_links, with_restart);

    if (svc->service_state == SS_STOPPING) {
        return;
    }

    if (svc->service_state == SS_STARTING) {
        if (!svc->waiting_for_deps && !svc->waiting_for_console) {
            if (!svc->vtable->can_interrupt_start(svc)) {
                return;
            }

            if (!svc->vtable->issue_start_interrupt(svc)) {
                service_record_notify_listeners(svc, SEVT_STARTCANCELLED);
                return;
            }
        }
        else if (svc->waiting_for_console) {
            service_set_unqueue_console(svc->services, svc);
            svc->waiting_for_console = false;
        }

        service_record_notify_listeners(svc, SEVT_STARTCANCELLED);
    }

    service_set_state(svc, SS_STOPPING);
    svc->waiting_for_deps = !all_deps_stopped;
    if (all_deps_stopped) {
        service_set_add_transition_queue(svc->services, svc);
    }
}

bool service_record_stop_check_dependents(service_record_t *svc)
{
    bool all_deps_stopped = true;

    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
        if (service_dep_is_hard(dept) && dept->from->service_state != SS_STOPPED
                && !dept->waiting_on) {
            all_deps_stopped = false;
            break;
        }
    }

    return all_deps_stopped;
}

static bool service_record_stop_dependents(service_record_t *svc, bool keep_soft_links,
        bool restart_deps)
{
    bool all_deps_stopped = true;

    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
        if (service_dep_is_hard(dept)) {
            service_record_t *dep_from = dept->from;

            if (!service_record_is_fundamentally_stopped(dep_from)) {
                all_deps_stopped = false;
            }

            if (dep_from->service_state == SS_STOPPED) {
                continue;
            }

            if (svc->force_stop) {
                if (svc->desired_state == SS_STOPPED) {
                    bool is_dept_failure = svc->stop_reason == SRD_FAILED
                            || svc->stop_reason == SRD_DEPFAILED
                            || svc->stop_reason == SRD_TERMINATED_FAILED;

                    dep_from->stop_reason = is_dept_failure ? SRD_DEPFAILED : SRD_NORMAL;
                    dep_from->desired_state = SS_STOPPED;
                    service_record_forced_stop(dep_from);
                }
                else if (dep_from->desired_state == SS_STARTED
                        && dep_from->service_state != SS_STOPPING
                        && (dep_from->service_state != SS_STARTING
                                || !service_record_is_fundamentally_stopped(dep_from))) {
                    if (restart_deps) {
                        dep_from->stop_reason = SRD_DEPRESTART;
                        dep_from->start_kind = SVC_START_USER_RESTART;
                    }
                    else {
                        bool did_fail = svc->stop_reason == SRD_FAILED
                                || svc->stop_reason == SRD_DEPFAILED
                                || svc->stop_reason == SRD_TERMINATED_FAILED;
                        dep_from->stop_reason = did_fail ? SRD_DEPFAILED : SRD_NORMAL;
                    }
                    service_record_forced_stop(dep_from);
                }
            }
            else if (svc->desired_state == SS_STOPPED) {
                if (dep_from->desired_state != SS_STOPPED) {
                    if (dep_from->service_state != SS_STOPPING) {
                        dep_from->stop_reason = SRD_NORMAL;
                    }
                    dep_from->desired_state = SS_STOPPED;
                    dep_from->prop_stop = true;
                    service_set_add_prop_queue(svc->services, dep_from);
                }
            }
        }
        else if (!keep_soft_links) {
            if (dept->waiting_on) {
                dept->waiting_on = false;
                service_record_dependency_started(dept->from);
            }
            if (dept->holding_acq) {
                dept->holding_acq = false;
                service_record_release(svc, false);
            }
        }
    }

    return all_deps_stopped;
}

#ifndef NDEBUG
/* Structural checks for the four-state model. It has no state for "stopping
 * while a start has already been requested", so those situations live in side
 * flags; the assertions below pin down combinations that must never occur. */
static void service_record_check_invariants(const service_record_t *svc)
{
    if (svc->service_state == SS_STOPPED) {
        assert(!svc->waiting_for_deps);
        assert(!svc->waiting_for_console);
    }
    assert(svc->required_by >= 0);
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
static void release_console_on_stop(service_record_t *svc)
{
    if (svc->have_console) {
        bp_tcsetpgrp(0, bp_getpgrp());
        service_record_release_console(svc);
    }
}

/* Step 2. A soft dependency (waits-for, or a milestone) does not keep the service up,
 * so when it stops without coming back the dependents that were waiting on it may
 * proceed and the acquisition they held must be dropped. Doing this on the restart path
 * would tell them "it stopped" and then immediately start it again. */
static void wake_soft_dependents(service_record_t *svc)
{
    for (size_t i = 0; i < svc->dependents_count; i++) {
        service_dep_t *dept = svc->dependents[i];
        if (!service_dep_is_hard(dept)) {
            if (dept->waiting_on) {
                dept->waiting_on = false;
                service_record_dependency_started(dept->from);
            }
            if (dept->holding_acq) {
                dept->holding_acq = false;
                service_record_release(svc, false);
            }
        }
    }
}

/* Step 3. */
static void notify_dependencies_stopped(service_record_t *svc)
{
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_record_dependent_stopped(svc->depends_on[i]->to);
    }
}

/* Step 4a. The service is going to be started again: its own start sequence is re-run
 * from the stopped state, and the prepared-by dependencies are restarted first. */
static void restart_after_stop(service_record_t *svc)
{
    /* Load-bearing: prepared_by dependencies are restarted below and their
     * prepare step re-checks this record's state, so the record has to
     * look stopped while that happens (see the prepared_by_restart unit
     * test). Keep the window minimal and assert the surrounding states so
     * a future reordering fails loudly instead of silently skipping the
     * re-prepare. */
    assert(svc->service_state == SS_STOPPING);
    service_set_state(svc, SS_STOPPED);

    for (size_t i = 0; i < svc->depends_on_count; i++) {
        service_dep_t *dependency = svc->depends_on[i];
        if (dependency->dep_type == DT_PREPARED_BY) {
            service_record_restart(dependency->to);
        }
    }

    service_set_state(svc, SS_STOPPING);
    service_record_initiate_start(svc);
}

/* Step 4b. The service is really stopping: drop the transitional flags, decide whether
 * the record becomes inactive, and let go of the acquisition its own start held. */
static void settle_stopped(service_record_t *svc)
{
    service_set_state(svc, SS_STOPPED);
    /* Transitional flags must not survive into the stopped state; a stale
     * waiting_for_deps would be read by the next start before it is
     * recomputed. */
    svc->waiting_for_deps = false;
    svc->waiting_for_console = false;
    svc->vtable->becoming_inactive(svc);

    if (svc->start_explicit) {
        svc->start_explicit = false;
        service_record_release(svc, false);
    }
    else if (svc->required_by == 0) {
        service_set_service_inactive(svc->services, svc);
    }
}

/* Step 5. Log the stop and, if the description asks for it, chain to another service.
 * A start that failed is not a stop worth logging and never chains. */
static void chain_to_after_stop(service_record_t *svc, bool will_restart)
{
    if (svc->start_failed) return;

    log_service_stopped(svc->service_name);

    if (!svc->chain_to_issued && (svc->onstart_flags.always_chain
                    || (did_finish(svc->stop_reason) && !will_restart
                            && svc->vtable->did_exit_clean(svc)))
            && svc->start_on_completion != nullptr && svc->start_on_completion[0] != '\0'
            && !service_set_is_shutting_down(svc->services)) {
        service_record_t *chain_to = service_set_load_service(svc->services,
                svc->start_on_completion);
        if (chain_to != nullptr) {
            service_record_start(chain_to);
        }
        else {
            log_parts(DLOG_ERROR, "Couldn't chain to service ", svc->start_on_completion,
                    ": couldn't load", nullptr);
        }
    }
}

void service_record_stopped(service_record_t *svc)
{
    release_console_on_stop(svc);

    svc->force_stop = false;

    /* Whether the service comes back decides which of the two halves below runs, and
     * both of them need the answer before they touch the record. */
    const bool will_restart = svc->desired_state == SS_STARTED && !svc->pinned_stopped;

    if (!will_restart) {
        wake_soft_dependents(svc);
    }

    notify_dependencies_stopped(svc);

    if (will_restart) {
        restart_after_stop(svc);
    }
    else {
        settle_stopped(svc);
    }

    chain_to_after_stop(svc, will_restart);

    service_record_check_invariants(svc);
    service_record_notify_listeners(svc, SEVT_STOPPED);
}

void service_record_execute_transition(service_record_t *svc)
{
    if (svc->service_state == SS_STARTING) {
        if (!svc->waiting_for_deps || service_record_check_deps_started(svc)) {
            svc->waiting_for_deps = false;
            service_record_all_deps_started(svc);
        }
    }
    else if (svc->service_state == SS_STOPPING) {
        if (!svc->waiting_for_deps || service_record_stop_check_dependents(svc)) {
            svc->waiting_for_deps = false;
            if (svc->onstart_flags.kill_all_on_stop) {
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
            svc->vtable->bring_down(svc);
        }
    }
}

void service_record_do_propagation(service_record_t *svc)
{
    if (svc->prop_require) {
        for (size_t i = 0; i < svc->depends_on_count; i++) {
            service_dep_t *dep = svc->depends_on[i];
            if (!service_dep_is_only_ordering(dep)) {
                service_record_require(dep->to);
                dep->holding_acq = true;
            }
        }
        svc->prop_require = false;
    }

    if (svc->prop_release) {
        service_record_release_dependencies(svc);
        svc->prop_release = false;
    }

    if (svc->prop_failure) {
        svc->prop_failure = false;
        svc->stop_reason = SRD_DEPFAILED;
        service_record_failed_to_start(svc, true, true);
    }

    if (svc->prop_start) {
        svc->prop_start = false;
        service_record_do_start(svc);
    }

    if (svc->prop_stop) {
        svc->prop_stop = false;
        service_record_do_stop(svc, svc->start_kind == SVC_START_USER_RESTART);
    }

    if (svc->prop_pin_dpt) {
        bool dept_pin = false;
        for (size_t i = 0; i < svc->dependents_count; i++) {
            service_dep_t *dept = svc->dependents[i];
            if (service_dep_is_hard(dept) && service_record_is_start_pinned(dept->from)) {
                dept_pin = true;
                break;
            }
        }

        if (dept_pin != svc->dept_pinned_started) {
            svc->dept_pinned_started = dept_pin;
            for (size_t i = 0; i < svc->depends_on_count; i++) {
                service_dep_t *dep = svc->depends_on[i];
                if (service_dep_is_hard(dep) && dep->to->dept_pinned_started != dept_pin) {
                    dep->to->prop_pin_dpt = true;
                    service_set_add_prop_queue(svc->services, dep->to);
                }
            }

            if (!svc->dept_pinned_started && !svc->pinned_started) {
                if ((svc->desired_state == SS_STOPPED || svc->force_stop)
                        && svc->service_state == SS_STARTED) {
                    service_record_do_stop(svc, false);
                }
            }
        }
    }
}

static void service_record_queue_for_console(service_record_t *svc)
{
    if (!svc->waiting_for_console) {
        svc->waiting_for_console = true;
        service_set_append_console_queue(svc->services, svc);
    }
}

static void service_record_release_console(service_record_t *svc)
{
    svc->have_console = false;
    service_set_pull_console_queue(svc->services);
}

/* --------------------------------------------------------------------------
 * service_set
 * -------------------------------------------------------------------------- */

/* Tombstone in the name index. A real record pointer is never 1 (and never NULL, which is the
 * empty-slot marker). */
#define SERVICE_INDEX_TOMBSTONE ((service_record_t *)(uintptr_t)1)

/* The name index is built once a set holds enough records for the linear scan to hurt
 * control-command latency (measured ~65 us for a tail service at 4000 records). Smaller sets
 * keep the plain scan and never allocate it. */
#define SERVICE_INDEX_THRESHOLD 32

static size_t service_name_hash(const char *name)
{
    size_t h = (size_t)1469598103934665603ULL;
    while (*name != '\0') {
        h ^= (unsigned char)*name++;
        h *= (size_t)1099511628211ULL;
    }
    return h;
}

static bool service_index_rebuild(service_set_t *sset, size_t min_cap)
{
    /* Always leave room for every record plus a half-empty remainder; a table rebuilt at the
     * same size it was crowded at would probe without ever finding an empty slot. */
    size_t need = sset->records_count * 2 + 8;
    if (min_cap < need) min_cap = need;
    size_t cap = SERVICE_INDEX_THRESHOLD * 2;
    while (cap < min_cap) cap <<= 1;
    service_record_t **idx = calloc(cap, sizeof(*idx));
    if (idx == nullptr) return false;
    free(sset->name_index);
    sset->name_index = idx;
    sset->name_index_cap = cap;
    sset->name_index_used = 0;
    for (size_t i = 0; i < sset->records_count; i++) {
        service_record_t *svc = sset->records[i];
        const char *name = service_record_get_name(svc);
        if (name == nullptr) continue;
        size_t slot = service_name_hash(name) & (cap - 1);
        while (idx[slot] != nullptr) slot = (slot + 1) & (cap - 1);
        idx[slot] = svc;
        sset->name_index_used++;
    }
    return true;
}

static void service_index_insert(service_set_t *sset, service_record_t *svc)
{
    const char *name = service_record_get_name(svc);
    if (name == nullptr) return;
    if (sset->name_index == nullptr) {
        if (sset->records_count < SERVICE_INDEX_THRESHOLD) return;
        if (!service_index_rebuild(sset, sset->records_count * 2)) return;
        return;   /* the rebuild included svc */
    }
    /* Grow before the table gets crowded (tombstones count toward the limit). */
    if ((sset->name_index_used + 1) * 4 >= sset->name_index_cap * 2) {
        if (!service_index_rebuild(sset, sset->name_index_cap * 2)) {
            /* Out of memory: drop the index and fall back to the linear scan. */
            free(sset->name_index);
            sset->name_index = nullptr;
            sset->name_index_cap = 0;
            sset->name_index_used = 0;
            return;
        }
        return;
    }
    size_t mask = sset->name_index_cap - 1;
    size_t slot = service_name_hash(name) & mask;
    while (sset->name_index[slot] != nullptr
            && sset->name_index[slot] != SERVICE_INDEX_TOMBSTONE) {
        slot = (slot + 1) & mask;
    }
    sset->name_index[slot] = svc;
    sset->name_index_used++;
}

static void service_index_remove(service_set_t *sset, service_record_t *svc)
{
    if (sset->name_index == nullptr) return;
    const char *name = service_record_get_name(svc);
    if (name == nullptr) return;
    size_t mask = sset->name_index_cap - 1;
    size_t slot = service_name_hash(name) & mask;
    while (sset->name_index[slot] != nullptr) {
        if (sset->name_index[slot] == svc) {
            sset->name_index[slot] = SERVICE_INDEX_TOMBSTONE;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

static service_record_t *find_service_internal(service_set_t *sset, const char *name)
{
    if (sset->name_index != nullptr) {
        size_t mask = sset->name_index_cap - 1;
        size_t slot = service_name_hash(name) & mask;
        while (sset->name_index[slot] != nullptr) {
            service_record_t *svc = sset->name_index[slot];
            if (svc != SERVICE_INDEX_TOMBSTONE) {
                const char *rname = service_record_get_name(svc);
                if (rname != nullptr && strcmp(rname, name) == 0) {
                    return svc;
                }
            }
            slot = (slot + 1) & mask;
        }
        return nullptr;
    }
    for (size_t i = 0; i < sset->records_count; i++) {
        /* A record can only be nameless if an allocation failed while it was being built; it
         * is skipped here rather than crashing the lookup, and callers never add one. */
        const char *rname = service_record_get_name(sset->records[i]);
        if (rname != nullptr && strcmp(rname, name) == 0) {
            return sset->records[i];
        }
    }
    return nullptr;
}

void service_set_init(service_set_t *sset)
{
    memset(sset, 0, sizeof(*sset));
    sset->set_type = SSET_TYPE_NONE;
    sset->restart_enabled = true;
    sset->shutdown_type = SDT_NONE;
}

void service_set_destroy(service_set_t *sset)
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
        service_record_t *svc = sset->records[i];
        if (svc != nullptr && service_record_can_consume(svc)) {
            process_service_set_consumer_for((process_service_t *)svc, nullptr);
        }
    }

    for (size_t i = 0; i < sset->records_count; i++) {
        service_record_t *svc = sset->records[i];
        service_record_destroy_record(svc);
    }
    free(sset->records);
    free(sset->name_index);
    memset(sset, 0, sizeof(*sset));
}

void service_set_start_service(service_set_t *sset, service_record_t *svc)
{
    service_record_start(svc);
    service_set_process_queues(sset);
}

void service_set_stop_service(service_set_t *sset, service_record_t *svc)
{
    service_record_stop(svc, true);
    service_set_process_queues(sset);
}

service_record_t *service_set_find_service(service_set_t *sset, const char *name,
        bool find_placeholders)
{
    service_record_t *r = find_service_internal(sset, name);
    if (r != nullptr && !find_placeholders && service_record_get_type(r) == ST_PLACEHOLDER) {
        return nullptr;
    }
    return r;
}

service_record_t *service_set_load_service_with_arg(service_set_t *sset, const char *name,
        const char *service_arg)
{
    if (sset->load_fn != nullptr) {
        return sset->load_fn(sset, name, service_arg);
    }
    /* Base service_set: find an existing record only. */
    return service_set_find_service(sset, name, false);
}

service_record_t *service_set_load_service(service_set_t *sset, const char *name)
{
    return service_set_load_service_with_arg(sset, name, nullptr);
}

service_record_t *service_set_reload_service(service_set_t *sset, service_record_t *service)
{
    if (sset->reload_fn != nullptr) {
        return sset->reload_fn(sset, service);
    }
    return service;
}

bool service_set_add_service(service_set_t *sset, service_record_t *svc)
{
    if (sset->records_count == sset->records_capacity
            && !c23_array_grow(sset->records, sset->records_capacity, 4)) {
        log_simple(DLOG_ERROR, "Out of memory adding service to set");
        return false;
    }
    sset->records[sset->records_count++] = svc;
    service_index_insert(sset, svc);
    return true;
}

void service_set_remove_service(service_set_t *sset, service_record_t *svc)
{
    for (size_t i = 0; i < sset->records_count; i++) {
        if (sset->records[i] == svc) {
            memmove(&sset->records[i], &sset->records[i + 1],
                    (sset->records_count - i - 1) * sizeof(service_record_t *));
            sset->records_count--;
            service_index_remove(sset, svc);
            return;
        }
    }
}

static placeholder_service_t *create_placeholder(service_set_t *sset, const char *name)
{
    _cleanup_free_ placeholder_service_t *ph = malloc(sizeof(placeholder_service_t));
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
        placeholder_service_t *owned = ph;
        ph = nullptr;   /* vtable destroy owns the release (frees the record itself) */
        service_record_destroy_record(&owned->base);
        return nullptr;
    }
    placeholder_service_t *result = ph;
    ph = nullptr;   /* ownership transferred to the service set */
    return result;
}

/* Find the record for `name`, creating a placeholder when nothing is loaded under that name.
 *
 * A consumer-of relationship has to survive its producer not being loaded yet: upstream resolves
 * the name with a placeholder-aware lookup and builds a placeholder, so that the link is carried
 * until the producer arrives and absorbs it. Returning NULL instead discarded the relationship. */
service_record_t *service_set_get_or_create_placeholder(service_set_t *sset, const char *name)
{
    service_record_t *existing = service_set_find_service(sset, name, true);
    if (existing != nullptr) {
        return existing;
    }
    placeholder_service_t *ph = create_placeholder(sset, name);
    return (service_record_t *)ph;
}

void service_record_count_ordering_links(service_record_t *svc, size_t *n_after, size_t *n_before)
{
    size_t after = 0;
    size_t before = 0;
    for (size_t i = 0; i < svc->dependents_count; i++) {
        if (svc->dependents[i]->dep_type == DT_AFTER) after++;
    }
    for (size_t i = 0; i < svc->depends_on_count; i++) {
        if (svc->depends_on[i]->dep_type == DT_BEFORE) before++;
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
bool service_record_migrate_ordering_links(service_record_t *svc, service_record_t *ph,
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
        service_dep_t *dept = svc->dependents[i];
        if (dept->dep_type != DT_AFTER) {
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
        ph->dependents[ph->dependents_count++] = dept;
        memmove(&svc->dependents[i], &svc->dependents[i + 1],
                (svc->dependents_count - i - 1) * sizeof(service_dep_t *));
        svc->dependents_count--;
        moved_after++;
    }

    if (!ran_out) {
        for (size_t i = 0; i < svc->depends_on_count; ) {
            service_dep_t *dep = svc->depends_on[i];
            if (dep->dep_type != DT_BEFORE) {
                i++;
                continue;
            }
            if (ph->depends_on_count == ph->depends_on_capacity) {
                ran_out = true;
                break;
            }
            dep->from = ph;
            ph->depends_on[ph->depends_on_count++] = dep;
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
        service_dep_t *dept = ph->dependents[--ph->dependents_count];
        dept->to = svc;
        svc->dependents[svc->dependents_count++] = dept;
        moved_after--;
    }
    while (moved_before > 0) {
        service_dep_t *dep = ph->depends_on[--ph->depends_on_count];
        dep->from = svc;
        svc->depends_on[svc->depends_on_count++] = dep;
        moved_before--;
    }

    log_simple(DLOG_ERROR, "Ordering-link migration ran out of reserved space; unload abandoned");
    return false;
}

bool service_set_unload_service(service_set_t *sset, service_record_t *svc)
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

    process_service_t *consumer = service_record_get_log_consumer(svc);
    placeholder_service_t *placeholder = nullptr;

    if (consumer != nullptr || n_after > 0 || n_before > 0) {
        placeholder = create_placeholder(sset, service_record_get_name(svc));
        if (placeholder == nullptr) {
            log_simple(DLOG_ERROR, "Out of memory creating placeholder during unload");
            return false;
        }

        /* The last fallible step. It reserves the capacity it needs and moves the links in one
         * go, undoing itself if it cannot: on false the graph is exactly as it was found, and the
         * placeholder -- which owns nothing at that point -- is dropped. */
        if (!service_record_migrate_ordering_links(svc, &placeholder->base, n_after, n_before)) {
            service_set_remove_service(sset, &placeholder->base);
            service_record_destroy_record(&placeholder->base);
            return false;
        }
    }

    /* Nothing below can fail. That is the reason the consumer hand-off sits here and not before
     * the migration: re-pointing the consumer at a placeholder that then had to be thrown away
     * would leave the process service reading from a record that no longer exists. */
    if (consumer != nullptr) {
        int read_fd = -1;
        int write_fd = -1;
        svc->vtable->transfer_output_pipe(svc, &read_fd, &write_fd);
        placeholder_service_set_output_pipe(placeholder, read_fd, write_fd);
        service_record_set_log_consumer(&placeholder->base, consumer);
        /* The consumer must now read from the placeholder, which owns the pipe until the
         * service is loaded again. */
        process_service_set_consumer_for(consumer, &placeholder->base);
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
bool service_set_list_services(service_set_t *sset, service_record_t ***out_records,
        size_t *out_count)
{
    *out_count = 0;
    *out_records = nullptr;

    if (sset->records_count == 0) {
        return true;
    }

    service_record_t **copy = (service_record_t **)malloc(
            sset->records_count * sizeof(service_record_t *));
    if (copy == nullptr) {
        return false;
    }

    memcpy(copy, sset->records, sset->records_count * sizeof(service_record_t *));
    *out_records = copy;
    *out_count = sset->records_count;
    return true;
}

/* --------------------------------------------------------------------------
 * Dependency-graph invariant check (tests only)
 * --------------------------------------------------------------------------
 *
 * The graph has exactly one owner per link: the service_dep_t lives in from->depends_on and is
 * merely referenced by to->dependents. Every operation that moves or removes a link therefore
 * has to keep two arrays in step, and a mistake in one of them is invisible until something
 * later walks the wrong side -- which is why unload had the bugs described in item 184.
 *
 * This walks the whole set and reports the first disagreement by category so a failing test
 * names the invariant instead of just crashing later under ASan.
 */
static size_t count_ptr(service_dep_t **arr, size_t n, service_dep_t *needle)
{
    size_t hits = 0;
    for (size_t i = 0; i < n; i++) {
        if (arr[i] == needle) hits++;
    }
    return hits;
}

size_t service_set_check_dependency_invariants(service_set_t *sset, const char **first_error)
{
    size_t bad = 0;
    size_t owning = 0;
    size_t referencing = 0;
    const char *err = nullptr;

    for (size_t r = 0; r < sset->records_count; r++) {
        service_record_t *svc = sset->records[r];
        if (svc == nullptr) {
            bad++;
            if (err == nullptr) err = "null record in service set";
            continue;
        }

        for (size_t i = 0; i < svc->depends_on_count; i++) {
            service_dep_t *dep = svc->depends_on[i];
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
            size_t back = count_ptr(dep->to->dependents, dep->to->dependents_count, dep);
            if (back != 1) {
                bad++;
                if (err == nullptr) {
                    err = back == 0 ? "dependency missing from the target's dependents"
                                    : "dependency listed twice by the target";
                }
            }
            if (count_ptr(svc->depends_on, svc->depends_on_count, dep) != 1) {
                bad++;
                if (err == nullptr) err = "dependency listed twice in depends_on";
            }
        }

        for (size_t i = 0; i < svc->dependents_count; i++) {
            service_dep_t *dept = svc->dependents[i];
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
            size_t fwd = count_ptr(dept->from->depends_on, dept->from->depends_on_count, dept);
            if (fwd != 1) {
                bad++;
                if (err == nullptr) {
                    err = fwd == 0 ? "dependents entry not owned by its from record"
                                   : "dependents entry owned twice";
                }
            }
            if (count_ptr(svc->dependents, svc->dependents_count, dept) != 1) {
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

void service_set_add_prop_queue(service_set_t *sset, service_record_t *service)
{
    if (!dlist_node_is_queued(service, offsetof(service_record_t, prop_queue_node))) {
        dlist_append(&sset->prop_queue, service, offsetof(service_record_t, prop_queue_node));
    }
}

void service_set_add_transition_queue(service_set_t *sset, service_record_t *service)
{
    if (!dlist_node_is_queued(service, offsetof(service_record_t, stop_queue_node))) {
        dlist_append(&sset->stop_queue, service, offsetof(service_record_t, stop_queue_node));
    }
}

void service_set_process_queues(service_set_t *sset)
{
    while (!dlist_is_empty(&sset->stop_queue) || !dlist_is_empty(&sset->prop_queue)) {
        while (!dlist_is_empty(&sset->prop_queue)) {
            service_record_t *next = dlist_pop_front(&sset->prop_queue,
                    offsetof(service_record_t, prop_queue_node));
            service_record_do_propagation(next);
        }
        if (!dlist_is_empty(&sset->stop_queue)) {
            service_record_t *next = dlist_pop_front(&sset->stop_queue,
                    offsetof(service_record_t, stop_queue_node));
            service_record_execute_transition(next);
        }
    }
}

void service_set_append_console_queue(service_set_t *sset, service_record_t *new_tail)
{
    bool was_empty = dlist_is_empty(&sset->console_queue);
    dlist_append(&sset->console_queue, new_tail, offsetof(service_record_t, console_queue_node));
    if (was_empty) {
        enable_console_log(false);
    }
}

void service_set_pull_console_queue(service_set_t *sset)
{
    if (dlist_is_empty(&sset->console_queue)) {
        discard_console_log_buffer();
        enable_console_log(true);
    }
    else {
        service_record_t *front = dlist_pop_front(&sset->console_queue,
                offsetof(service_record_t, console_queue_node));
        /* pop_front() returns NULL only when the list is empty, which the branch above has
         * just ruled out -- but nothing in the code says so to a reader or to an analyser.
         * Checking keeps the invariant local instead of spread across two calls. */
        if (front != nullptr) {
            service_record_acquired_console(front);
        }
    }
}

void service_set_unqueue_console(service_set_t *sset, service_record_t *service)
{
    if (dlist_node_is_queued(service, offsetof(service_record_t, console_queue_node))) {
        dlist_unlink(&sset->console_queue, service, offsetof(service_record_t, console_queue_node));
    }
}

bool service_set_is_console_queue_empty(service_set_t *sset)
{
    return dlist_is_empty(&sset->console_queue);
}

bool service_set_is_queued_for_console([[maybe_unused]] service_set_t *sset,
        service_record_t *service)
{
    return dlist_node_is_queued(service, offsetof(service_record_t, console_queue_node));
}

void service_set_service_active(service_set_t *sset, [[maybe_unused]] service_record_t *svc)
{
    sset->active_services++;
}

void service_set_service_inactive(service_set_t *sset, [[maybe_unused]] service_record_t *svc)
{
    sset->active_services--;
}

int service_set_count_active_services(service_set_t *sset)
{
    return sset->active_services;
}

void service_set_stop_all_services(service_set_t *sset, shutdown_type_t type)
{
    sset->restart_enabled = false;
    sset->shutdown_type = type;
    for (size_t i = 0; i < sset->records_count; i++) {
        service_record_stop(sset->records[i], false);
        service_record_unpin(sset->records[i]);
    }
    service_set_process_queues(sset);
}

bool service_set_is_shutting_down(service_set_t *sset)
{
    return !sset->restart_enabled;
}

shutdown_type_t service_set_get_shutdown_type(service_set_t *sset)
{
    return sset->shutdown_type;
}

int service_set_get_set_type_id(service_set_t *sset)
{
    return sset->set_type;
}

/* --------------------------------------------------------------------------
 * Placeholder service
 * -------------------------------------------------------------------------- */

bool placeholder_service_init(placeholder_service_t *svc, service_set_t *set, const char *name)
{
    if (!service_record_init(&svc->base, set, name)) {
        return false;
    }
    svc->base.vtable = &placeholder_service_vtable;
    svc->log_output_fd = -1;
    svc->log_input_fd = -1;
    return true;
}

void placeholder_service_destroy(service_record_t *svc_p)
{
    placeholder_service_t *svc = (placeholder_service_t *)svc_p;
    if (svc->log_output_fd != -1) {
        bp_close(svc->log_output_fd);
        bp_close(svc->log_input_fd);
    }
    service_record_destroy(&svc->base);
    free(svc);
}

int placeholder_service_get_output_pipe_fd(service_record_t *svc_p)
{
    placeholder_service_t *svc = (placeholder_service_t *)svc_p;
    if (svc->log_input_fd != -1) {
        return svc->log_input_fd;
    }

    int pipefds[2];
    if (bp_sys_pipe2(pipefds, O_CLOEXEC) == -1) {
        log_parts(DLOG_ERROR, service_record_get_name(&svc->base),
                " (placeholder): Can't open output pipe: ", strerror(errno), nullptr);
        return -1;
    }

    svc->log_input_fd = pipefds[0];
    svc->log_output_fd = pipefds[1];
    return svc->log_input_fd;
}

void placeholder_service_transfer_output_pipe(service_record_t *svc_p, int *read_fd,
        int *write_fd)
{
    placeholder_service_t *svc = (placeholder_service_t *)svc_p;
    *read_fd = svc->log_input_fd;
    *write_fd = svc->log_output_fd;
    svc->log_input_fd = -1;
    svc->log_output_fd = -1;
}

void placeholder_service_set_output_pipe(placeholder_service_t *svc, int read_fd, int write_fd)
{
    svc->log_input_fd = read_fd;
    svc->log_output_fd = write_fd;
}

/* --------------------------------------------------------------------------
 * Triggered service
 * -------------------------------------------------------------------------- */

bool triggered_service_init(triggered_service_t *svc, service_set_t *set, const char *name)
{
    if (!service_record_init(&svc->base, set, name)) {
        return false;
    }
    svc->base.record_type = ST_TRIGGERED;
    svc->base.vtable = &triggered_service_vtable;
    svc->is_triggered = false;
    return true;
}

bool triggered_service_bring_up(service_record_t *svc_p)
{
    triggered_service_t *svc = (triggered_service_t *)svc_p;
    if (svc->is_triggered) {
        service_record_started(&svc->base);
    }
    return true;
}

bool triggered_service_can_interrupt_start([[maybe_unused]] service_record_t *svc)
{
    return true;
}

void triggered_service_set_trigger(triggered_service_t *svc, bool new_trigger)
{
    svc->is_triggered = new_trigger;
    if (svc->is_triggered && svc->base.service_state == SS_STARTING
            && !svc->base.waiting_for_deps) {
        service_record_started(&svc->base);
    }
}

/* --------------------------------------------------------------------------
 * Dependency depth updater
 * -------------------------------------------------------------------------- */

#define DEP_DEPTH_UPDATER_INITIAL_CAPACITY 16

void dep_depth_updater_init(dep_depth_updater_t *updater)
{
    updater->updates = nullptr;
    updater->count = 0;
    updater->capacity = 0;
    updater->committed = false;
    updater->processed_count = 0;
    updater->failed_oom = false;
}

void dep_depth_updater_destroy(dep_depth_updater_t *updater)
{
    if (!updater->committed) {
        /* Roll back every entry this run changed. Tracking it per entry (rather than
         * "the first processed_count entries") keeps the rollback correct now that an
         * entry can be revisited: the queue grows while it is being walked, so processing
         * is not strictly in insertion order. */
        for (size_t i = 0; i < updater->count; i++) {
            if (updater->updates[i].modified) {
                service_record_set_dep_depth(updater->updates[i].service,
                        updater->updates[i].orig_depth);
                updater->updates[i].modified = false;
            }
        }
    }
    free(updater->updates);
    updater->updates = nullptr;
    updater->count = 0;
    updater->capacity = 0;
}

static bool dep_depth_updater_contains(dep_depth_updater_t *updater, service_record_t *svc)
{
    for (size_t i = 0; i < updater->count; i++) {
        if (updater->updates[i].service == svc) return true;
    }
    return false;
}

bool dep_depth_updater_add_potential_update(dep_depth_updater_t *updater, service_record_t *svc)
{
    if (dep_depth_updater_contains(updater, svc)) return true;
    if (updater->count == updater->capacity
            && !c23_array_grow(updater->updates, updater->capacity,
                    DEP_DEPTH_UPDATER_INITIAL_CAPACITY)) {
        return false;
    }
    updater->updates[updater->count].service = svc;
    updater->updates[updater->count].orig_depth = service_record_get_dep_depth(svc);
    updater->updates[updater->count].modified = false;
    updater->count++;
    return true;
}

bool dep_depth_updater_process_updates(dep_depth_updater_t *updater)
{
    updater->processed_count = 0;
    updater->failed_oom = false;

    /* Processing a service can queue its dependents, and an entry can be queued again after
     * it was already visited (the queue grows while it is walked), so repeat until a whole
     * pass changes nothing. Depths only ever grow here, so a dependency cycle never settles:
     * the pass budget turns that into a reported failure instead of a hang.
     *
     * Returns false when the graph is too deep (MAX_DEP_DEPTH) or when a pass budget is
     * exhausted; the caller must then throw the updates away (destroy without commit) so the
     * partial changes are rolled back. */
    size_t budget = (updater->count + 1) * (MAX_DEP_DEPTH + 2);
    bool changed = true;
    while (changed) {
        if (budget-- == 0) {
            return false;
        }
        changed = false;
        for (size_t i = 0; i < updater->count; i++) {
            service_record_t *svc = updater->updates[i].service;
            unsigned new_depth = service_record_compute_dep_depth(svc);

            if (new_depth > MAX_DEP_DEPTH) {
                return false;
            }
            if (new_depth == service_record_get_dep_depth(svc)) {
                continue;
            }

            service_record_set_dep_depth(svc, new_depth);
            updater->updates[i].modified = true;
            if (i + 1 > updater->processed_count) {
                updater->processed_count = i + 1;
            }
            changed = true;

            _cleanup_free_ service_dep_t **dependents = nullptr;
            size_t dependent_count = 0;
            /* A failed snapshot means this record is already at its new depth while its
             * dependents are still at the old one: a partially applied update that commit()
             * cannot tell from a complete one. */
            if (!service_record_get_dependents(svc, &dependents, &dependent_count)) {
                updater->failed_oom = true;
                return false;
            }
            for (size_t d = 0; d < dependent_count; d++) {
                service_record_t *dept_from = dependents[d]->from;
                if (!dep_depth_updater_add_potential_update(updater, dept_from)) {
                    updater->failed_oom = true;
                    return false;
                }
            }
        }
    }
    return true;
}

void dep_depth_updater_commit(dep_depth_updater_t *updater)
{
    updater->committed = true;
}
