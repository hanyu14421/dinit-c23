/* Server half of the dinit control channel.
 *
 * Accepts Unix stream connections from clients (dinitctl, dinit-monitor,
 * shutdown), decodes their requests, and drives the service set accordingly.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <unistd.h>

#include <control/control.h>
#include <service/service.h>
#include <service/proc-service.h>
#include <core/c23_ext.h>
#include <core/dinit-log.h>
#include <core/dinit-util.h>
#include <service/baseproc-sys.h>

/* Protocol version constants. */
static const uint16_t dc23_min_compat_version = 1;
static const uint16_t dc23_cp_version = DINIT_CP_VERSION;

/* Status buffer sizes matching the original protocol. */
/* STATUS_BUFFER_SIZE / 5 / 6 now live in control.h: the client reads these layouts off the
 * socket, so the daemon and dinitctl must not be able to disagree about them. */

/* We reserve handle 0 to mean "no handle" in this implementation. */
#define BAD_SERVICE_HANDLE ((dinit_handle_t)0)

/* Forward declarations for internal helpers. */
static bool queue_packet_copy(dc23_cmd_link_t *conn, const char *pkt, unsigned size);
static dinit_handle_t dc23_obtain_unit_handle(dc23_cmd_link_t *conn, dc23_unit_entry_t *record);
static dc23_unit_entry_t *dc23_find_unit_for_key(dc23_cmd_link_t *conn, dinit_handle_t key);
static void close_service_handle(dc23_cmd_link_t *conn, dinit_handle_t key);
static size_t count_handles_for_service(const dc23_cmd_link_t *conn, const dc23_unit_entry_t *svc);
static bool is_valid_shutdown_type(dc23_halt_type_t t);
static bool is_valid_control_dep_type(int t);
static bool control_validate_service_name(const char *name);
static bool would_create_cycle(dc23_unit_entry_t *start, dc23_unit_entry_t *target);
static void dc23_fill_phase_buf(char *dc23_buffer, dc23_unit_entry_t *dc23_service);
static void dc23_fill_phase_buffer5(char *dc23_buffer, dc23_unit_entry_t *dc23_service);
static void dc23_fill_phase_buffer6(char *dc23_buffer, dc23_unit_entry_t *dc23_service);
static char dc23_get_stop_reason_code(dc23_unit_entry_t *dc23_service);
static dc23_task_phase_t get_service_exit_status(dc23_unit_entry_t *dc23_service);

/* Per-packet handlers. */
static bool dc23_task_frame(dc23_cmd_link_t *conn);
static bool dc23_task_find_load(dc23_cmd_link_t *conn, dc23_cp_cmd_t dc23_pktType);
static bool dc23_task_close_handle(dc23_cmd_link_t *conn);
static bool dc23_task_start_stop(dc23_cmd_link_t *conn, dc23_cp_cmd_t dc23_pktType);
static bool dc23_task_unpin_unit(dc23_cmd_link_t *conn);
static bool dc23_task_evict_unit(dc23_cmd_link_t *conn);
static bool dc23_task_reparse_unit(dc23_cmd_link_t *conn);
static bool dc23_check_dependents(dc23_cmd_link_t *conn, dc23_unit_entry_t *dc23_service, bool *dc23_had_dependents);
static bool dc23_list_units(dc23_cmd_link_t *conn);
static bool dc23_list_services5(dc23_cmd_link_t *conn);
static bool dc23_task_unit_phase(dc23_cmd_link_t *conn);
static bool dc23_task_unit_status5(dc23_cmd_link_t *conn);
static bool dc23_task_unit_status6(dc23_cmd_link_t *conn);
static bool dc23_add_unit_prereq(dc23_cmd_link_t *conn, bool dc23_do_allow, bool dc23_with_phase_response);
static bool dc23_rm_unit_prereq(dc23_cmd_link_t *conn, bool dc23_with_phase_resp);
static bool dc23_task_query_name(dc23_cmd_link_t *conn);
static bool dc23_task_setenv(dc23_cmd_link_t *conn);
static bool dc23_task_getallenv(dc23_cmd_link_t *conn);
static bool dc23_task_listenenv(dc23_cmd_link_t *conn);
static bool dc23_task_set_trigger(dc23_cmd_link_t *conn);
static bool dc23_task_catlog(dc23_cmd_link_t *conn);
static bool dc23_task_signal(dc23_cmd_link_t *conn);
static bool dc23_task_query_dsc_dir(dc23_cmd_link_t *conn);
static bool process_shutdown(dc23_cmd_link_t *conn);
static bool dc23_query_load_mech(dc23_cmd_link_t *conn);

/* Globals declared in control.h. */
dc23_cmd_link_t *dc23_rollback_handler_link = nullptr;

/* Head of the list of live control connections. */
static dc23_cmd_link_t *conn_list = nullptr;
extern int dc23_live_cmd_conns;  /* defined in the main dinit translation unit */

/* --------------------------------------------------------------------------
 * Packet queue helpers
 * -------------------------------------------------------------------------- */

/* Report an allocation failure the way the protocol does: CP_RPLY_OOM, then close. The request
 * is consumed here so the caller can return "handled" and let the reply reach the wire; returning
 * a handler failure instead would tear the connection down before the OOM byte is flushed, and
 * the client would read that as a transport error rather than as the resource exhaustion it is. */
static bool ctl_reply_oom(dc23_cmd_link_t *conn, unsigned dc23_pkt_size)
{
    control_conn_do_oom_close(conn);
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;
    return true;
}

static bool queue_packet_copy(dc23_cmd_link_t *conn, const char *pkt, unsigned size)
{
    bool dc23_was_empty = dlist_is_empty(&conn->dc23_outbuf);

    /* If the queue is empty, try to write the packet immediately. */
    if (dc23_was_empty) {
        ssize_t wr = dc23_bp_sys.write(conn->fd, pkt, size);
        if (wr < 0) {
            if (errno == EPIPE) {
                return false;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                dc23_log_parts(DLOG_WARN, "Error writing to control connection: ", strerror(errno), nullptr);
                return false;
            }
            /* EAGAIN/EWOULDBLOCK/EINTR: fall through to queue the packet. */
        }
        else if (wr > 0) {
            if ((unsigned)wr == size) {
                return true;
            }
            pkt += wr;
            size -= (unsigned)wr;
        }
    }

    _cleanup_free_ outbuf_packet_t *op = (outbuf_packet_t *)malloc(sizeof(outbuf_packet_t));
    if (op == nullptr || (op->data = (char *)malloc(size)) == nullptr) {
        conn->dc23_bad_link_close = true;
        conn->dc23_oom_close = true;
        return dc23_was_empty ? false : true;
    }
    memcpy(op->data, pkt, size);
    op->size = size;
    op->sent = 0;
    dlist_node_init(&op->link);
    dlist_append(&conn->dc23_outbuf, op, offsetof(outbuf_packet_t, link));
    conn->dc23_outbuf_size += size;
    op = nullptr;   /* ownership transferred to conn->outbuf */
    return true;
}

void control_conn_do_oom_close(dc23_cmd_link_t *conn)
{
    conn->dc23_oom_close = true;
    conn->dc23_bad_link_close = true;
    char oom_pkt[] = { (char)CP_RPLY_OOM };
    /* Queueing can itself fail (this whole path is running out of memory); the write path
     * then falls back to emitting the single indicator byte directly. */
    conn->oom_replied = queue_packet_copy(conn, oom_pkt, 1);
    control_conn_set_watches(conn);
}

/* --------------------------------------------------------------------------
 * Service handle management
 * -------------------------------------------------------------------------- */

static size_t count_handles_for_service(const dc23_cmd_link_t *conn, const dc23_unit_entry_t *svc)
{
    size_t count = 0;
    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].dc23_service == svc) {
            count++;
        }
    }
    return count;
}

/* How many handles refer to `svc`, across every live connection. This is the quantity the unload
 * and reload guards actually need: whether exactly one client can still see the record. It is
 * counted here rather than inferred from `service_record_has_lone_ref()`'s listener count, because
 * that count is a proxy - the correspondence between "this connection holds a handle" and "this
 * connection's listener is registered on the record" is maintained by allocate_service_handle() and
 * close_service_handle(), not by anything in the service layer. */
static size_t count_handles_all_conns(const dc23_unit_entry_t *svc)
{
    size_t total = 0;
    for (const dc23_cmd_link_t *conn = conn_list; conn != nullptr; conn = conn->next_tracked) {
        total += count_handles_for_service(conn, svc);
    }
    return total;
}

/* True when `conn` is the only connection referring to `svc`, and refers to it by exactly one
 * handle. The guards use this rather than trusting that one listener means one holder. */
bool control_conn_is_only_holder(dc23_cmd_link_t *conn, dc23_unit_entry_t *svc)
{
    return count_handles_for_service(conn, svc) == 1 && count_handles_all_conns(svc) == 1;
}

/* Verify the invariant the guards rely on, connection by connection: the two handle maps have one
 * entry each per (connection, record) pair and agree with each other, and every connection that
 * holds a handle is registered as a listener on that record. The other direction - a registration
 * with no handle behind it - cannot be seen from here, because a connection keeps no list of the
 * records it is registered on; pairing has to be checked from the handle side.
 * Exposed for the unit tests, so that a change to handle allocation shows up as a failed case
 * instead of silently changing what unload and reload mean. */
bool control_check_handle_invariants(void)
{
    for (dc23_cmd_link_t *conn = conn_list; conn != nullptr; conn = conn->next_tracked) {
        if (conn->service_keys_count != conn->key_services_count) {
            log_simple(DLOG_ERROR, "control: handle maps have different sizes");
            return false;
        }

        for (size_t i = 0; i < conn->service_keys_count; i++) {
            dc23_unit_entry_t *svc = conn->service_keys[i].dc23_service;
            dinit_handle_t dc23_handle = conn->service_keys[i].dc23_handle;

            /* One entry per record: the allocator deduplicates, and the guards depend on it. */
            size_t seen = 0;
            for (size_t j = 0; j < conn->service_keys_count; j++) {
                if (conn->service_keys[j].dc23_service == svc) seen++;
            }
            if (seen != 1) {
                log_simple(DLOG_ERROR, "control: one record mapped by more than one handle");
                return false;
            }

            /* Both maps describe the same pair. */
            bool mapped = false;
            for (size_t j = 0; j < conn->key_services_count; j++) {
                if (conn->key_services[j].dc23_handle != dc23_handle) continue;
                if (conn->key_services[j].dc23_service != svc) {
                    log_simple(DLOG_ERROR, "control: handle maps disagree about the record");
                    return false;
                }
                mapped = true;
            }
            if (!mapped) {
                log_simple(DLOG_ERROR, "control: handle without a reverse entry");
                return false;
            }

            /* The record knows this connection, so the events for it reach the client holding the
             * handle - which is what makes "one listener" mean "one client". */
            if (!service_record_has_listener(svc, &conn->dc23_unit_watcher)) {
                log_simple(DLOG_ERROR,
                        "control: connection holds a handle but is not registered as a listener");
                return false;
            }
        }

        for (size_t i = 0; i < conn->key_services_count; i++) {
            dinit_handle_t dc23_handle = conn->key_services[i].dc23_handle;
            bool mapped = false;
            for (size_t j = 0; j < conn->service_keys_count; j++) {
                if (conn->service_keys[j].dc23_handle == dc23_handle) {
                    mapped = true;
                    break;
                }
            }
            if (!mapped) {
                log_simple(DLOG_ERROR, "control: reverse entry without a handle");
                return false;
            }
        }
    }

    return true;
}

static dinit_handle_t dc23_obtain_unit_handle(dc23_cmd_link_t *conn, dc23_unit_entry_t *record)
{
    bool have_service = false;
    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].dc23_service == record) {
            have_service = true;
            break;
        }
    }

    if (!have_service) {
        if (!service_record_add_listener(record, &conn->dc23_unit_watcher)) {
            return BAD_SERVICE_HANDLE;
        }
    }

    /* Find the next free handle, starting from the last allocated value. */
    dinit_handle_t candidate = conn->next_handle;
    if (candidate == BAD_SERVICE_HANDLE) {
        candidate++;
    }
    bool collision;
    do {
        collision = false;
        for (size_t i = 0; i < conn->key_services_count; i++) {
            if (conn->key_services[i].dc23_handle == candidate) {
                collision = true;
                candidate++;
                if (candidate == BAD_SERVICE_HANDLE) {
                    candidate++;
                }
                break;
            }
        }
    } while (collision);

    conn->next_handle = candidate + 1;
    if (conn->next_handle == BAD_SERVICE_HANDLE) {
        conn->next_handle++;
    }

    if ((conn->service_keys_count == conn->service_keys_capacity &&
                c23_unlikely(!c23_array_grow(conn->service_keys, conn->service_keys_capacity, 4))) ||
            (conn->key_services_count == conn->key_services_capacity &&
                c23_unlikely(!c23_array_grow(conn->key_services, conn->key_services_capacity, 4)))) {
        if (!have_service) {
            service_record_remove_listener(record, &conn->dc23_unit_watcher);
        }
        return BAD_SERVICE_HANDLE;
    }

    conn->service_keys[conn->service_keys_count++] = (service_key_entry_t){ record, candidate };
    conn->key_services[conn->key_services_count++] = (key_service_entry_t){ candidate, record };
    return candidate;
}

static dc23_unit_entry_t *dc23_find_unit_for_key(dc23_cmd_link_t *conn, dinit_handle_t key)
{
    if (key == BAD_SERVICE_HANDLE) {
        return nullptr;
    }
    for (size_t i = 0; i < conn->key_services_count; i++) {
        if (conn->key_services[i].dc23_handle == key) {
            return conn->key_services[i].dc23_service;
        }
    }
    return nullptr;
}

static void close_service_handle(dc23_cmd_link_t *conn, dinit_handle_t key)
{
    dc23_unit_entry_t *record = nullptr;
    size_t ki;
    for (ki = 0; ki < conn->key_services_count; ki++) {
        if (conn->key_services[ki].dc23_handle == key) {
            record = conn->key_services[ki].dc23_service;
            conn->key_services[ki] = conn->key_services[--conn->key_services_count];
            break;
        }
    }
    if (record == nullptr) {
        return;
    }

    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].dc23_service == record && conn->service_keys[i].dc23_handle == key) {
            conn->service_keys[i] = conn->service_keys[--conn->service_keys_count];
            break;
        }
    }

    /* NB: closing a handle must not release a service reference.  Upstream only
     * drops the listener; references are held by starts (service_record_require)
     * and are released by stop/unload.  Releasing here used to tear down
     * services that the client had merely queried or triggered. */
    if (count_handles_for_service(conn, record) == 0) {
        service_record_remove_listener(record, &conn->dc23_unit_watcher);
    }
}

/* A reload replaced one record with another. Every handle for the old record now names the new
 * one: the alternative is a handle that resolves to a record the loader destroyed, which any
 * later command on that connection would dereference. The listener registration moves with the
 * handles, because a connection only has one and it was attached to the old record. */
void control_conn_replace_service(dc23_unit_entry_t *old_rec, dc23_unit_entry_t *new_rec)
{
    if (old_rec == nullptr || new_rec == nullptr || old_rec == new_rec) return;

    for (dc23_cmd_link_t *conn = conn_list; conn != nullptr; conn = conn->next_tracked) {
        bool had_handles = false;
        for (size_t i = 0; i < conn->key_services_count; i++) {
            if (conn->key_services[i].dc23_service == old_rec) {
                conn->key_services[i].dc23_service = new_rec;
                had_handles = true;
            }
        }
        for (size_t i = 0; i < conn->service_keys_count; i++) {
            if (conn->service_keys[i].dc23_service == old_rec) {
                conn->service_keys[i].dc23_service = new_rec;
                had_handles = true;
            }
        }
        if (had_handles) {
            /* The common path cannot fail: absorb_placeholder() moves the record's listener array
             * onto the replacement, and re-registering an already-registered listener is a no-op.
             * If it does fail anyway - a replacement that arrived with listeners of its own, and
             * no memory to grow the array - then the handles now name a record this connection
             * will not receive events for, and a client waiting on those events has no way to
             * find out. Closing the connection is the answer this layer gives to every other
             * bookkeeping failure; its handles go with it, so no handle outlives its listener. */
            if (!service_record_add_listener(new_rec, &conn->dc23_unit_watcher)) {
                control_conn_do_oom_close(conn);
                continue;
            }
            service_record_remove_listener(old_rec, &conn->dc23_unit_watcher);
        }
    }
}

static void release_all_handles(dc23_cmd_link_t *conn)
{
    while (conn->key_services_count > 0) {
        close_service_handle(conn, conn->key_services[0].dc23_handle);
    }
}

/* --------------------------------------------------------------------------
 * Listener callbacks
 * -------------------------------------------------------------------------- */

void control_conn_service_event(dc23_unit_watcher_t *dc23_observer, dc23_unit_entry_t *dc23_service,
        dc23_unit_note_t event)
{
    dc23_cmd_link_t *conn = (dc23_cmd_link_t *)dc23_observer;

    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].dc23_service != dc23_service) {
            continue;
        }

        dinit_handle_t key = conn->service_keys[i].dc23_handle;

        /* Two notification packets are sent for each event: the v5 variant and the original
         * one. Upstream sends both unconditionally "for backwards compatibility", with the
         * v5 packet first so that a client waiting for an event sees the richer one first. */
        char pkt5[3 + sizeof(key) + STATUS_BUFFER5_SIZE];
        pkt5[0] = (char)CP_INFO_SERVICEEVENT5;
        pkt5[1] = (char)sizeof(pkt5);
        memcpy(pkt5 + 2, &key, sizeof(key));
        pkt5[2 + sizeof(key)] = (char)event;
        dc23_fill_phase_buffer5(pkt5 + 3 + sizeof(key), dc23_service);
        if (!queue_packet_copy(conn, pkt5, sizeof(pkt5))) {
            control_conn_do_oom_close(conn);
            return;
        }

        char pkt[3 + sizeof(key) + STATUS_BUFFER_SIZE];
        pkt[0] = (char)CP_INFO_SERVICEEVENT;
        pkt[1] = (char)sizeof(pkt);
        memcpy(pkt + 2, &key, sizeof(key));
        pkt[2 + sizeof(key)] = (char)event;
        dc23_fill_phase_buf(pkt + 3 + sizeof(key), dc23_service);
        if (!queue_packet_copy(conn, pkt, sizeof(pkt))) {
            control_conn_do_oom_close(conn);
            return;
        }
    }

    control_conn_set_watches(conn);
}

void control_conn_environ_event(dc23_env_watcher_t *dc23_observer, [[maybe_unused]] dc23_envctx_t *env,
        const char *dc23_var_and_val, bool dc23_overridden)
{
    /* env_listener is not the first member of control_conn_t (service_listener is), so the
     * listener pointer has to be adjusted back to the containing object. */
    dc23_cmd_link_t *conn = (dc23_cmd_link_t *)((char *)dc23_observer - offsetof(dc23_cmd_link_t,
            dc23_env_watcher));

    size_t len = strlen(dc23_var_and_val) + 1;
    if (len > UINT16_MAX) {
        /* The length field is 16 bits wide. A value that does not fit cannot be described at
         * all, and cutting it short would drop the terminating NUL that the reader uses to find
         * the end of the value -- so the reader would reject the rest of the stream. Dropping
         * the event loses one notification; truncating it breaks the whole subscription. */
        return;
    }
    unsigned dc23_pktsize = 3 + sizeof(dinit_envvar_len_t) + (unsigned)len;

    char *pkt = (char *)malloc(dc23_pktsize);
    if (pkt == nullptr) {
        control_conn_do_oom_close(conn);
        return;
    }
    pkt[0] = (char)CP_INFO_ENVEVENT;
    /* The length byte counts only the fixed part of the packet (type, length, overridden flag,
     * length field), exactly as upstream does; the NAME=VALUE payload follows, NUL included, and
     * its size is the field below. The payload is therefore not bounded by 255 bytes and must
     * not be truncated to fit that: upstream does not truncate either. */
    pkt[1] = (char)(3 + sizeof(dinit_envvar_len_t));
    pkt[2] = dc23_overridden ? 1 : 0;
    dinit_envvar_len_t ln = (dinit_envvar_len_t)len;
    memcpy(pkt + 3, &ln, sizeof(ln));
    memcpy(pkt + 3 + sizeof(ln), dc23_var_and_val, len);

    bool ok = queue_packet_copy(conn, pkt, dc23_pktsize);
    free(pkt);
    if (!ok) {
        control_conn_do_oom_close(conn);
    }
    control_conn_set_watches(conn);
}

/* --------------------------------------------------------------------------
 * Connection creation / destruction
 * -------------------------------------------------------------------------- */

dc23_cmd_link_t *control_conn_create(dinit_event_loop_t *loop, dc23_unit_set_t *dc23_units_p, int fd)
{
    dc23_cmd_link_t *conn = (dc23_cmd_link_t *)malloc(sizeof(dc23_cmd_link_t));
    if (conn == nullptr) {
        return nullptr;
    }
    memset(conn, 0, sizeof(*conn));

    conn->fd = fd;
    conn->loop = loop;
    conn->dc23_services = dc23_units_p;
    conn->next_handle = 1;
    conn->dc23_fd_watcher = DINIT_WATCHER_INVALID;
    dlist_init(&conn->dc23_outbuf);

    if (!cpbuffer_init(&conn->rbuf, 4096)) {
        free(conn);
        return nullptr;
    }

    conn->dc23_unit_watcher.dc23_unit_note = control_conn_service_event;
    conn->dc23_env_watcher.dc23_environ_note = control_conn_environ_event;

    /* A reload may replace a service record; the loader asks this layer to move the handles
     * across before the old record goes away. Registered here rather than in a separate init
     * because every connection depends on it, and it is idempotent. */
    service_set_replace_notify(control_conn_replace_service);

    conn->dc23_fd_watcher = dinit_event_loop_add_fd(loop, fd, DINIT_EV_READ, dc23_cmd_link_cb, conn);
    if (conn->dc23_fd_watcher == DINIT_WATCHER_INVALID) {
        cpbuffer_free(&conn->rbuf);
        free(conn);
        return nullptr;
    }

    conn->next_tracked = conn_list;
    conn_list = conn;

    dc23_live_cmd_conns++;
    return conn;
}

void control_conn_close_all(void)
{
    for (dc23_cmd_link_t *c = conn_list; c != nullptr; c = c->next_tracked) {
        close(c->fd);
    }

    /* Give the (now unblocked) clients a chance to run and finish their output before we
     * exec the shutdown program, which will start killing processes. Without this the
     * client can lose the race and be killed before it reports "Connection closed." */
    if (conn_list != nullptr) {
        struct timespec ts = { 0, 2000000 }; /* 2 ms */
        nanosleep(&ts, nullptr);
    }
}

void control_conn_free(dc23_cmd_link_t *conn)
{
    if (conn == nullptr) {
        return;
    }

    /* Unlink from the live-connection list. */
    if (conn_list == conn) {
        conn_list = conn->next_tracked;
    }
    else {
        for (dc23_cmd_link_t *c = conn_list; c != nullptr; c = c->next_tracked) {
            if (c->next_tracked == conn) {
                c->next_tracked = conn->next_tracked;
                break;
            }
        }
    }

    if (conn->env_listener_registered) {
        environment_remove_listener(&dc23_main_env, &conn->dc23_env_watcher);
        conn->env_listener_registered = false;
    }

    release_all_handles(conn);

    if (conn->dc23_fd_watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(conn->loop, conn->dc23_fd_watcher);
        close(conn->fd);
        conn->dc23_fd_watcher = DINIT_WATCHER_INVALID;
    }

    outbuf_packet_t *pkt;
    while ((pkt = (outbuf_packet_t *)dlist_pop_front(&conn->dc23_outbuf,
            offsetof(outbuf_packet_t, link))) != nullptr) {
        free(pkt->data);
        free(pkt);
    }

    free(conn->key_services);
    free(conn->service_keys);
    cpbuffer_free(&conn->rbuf);
    free(conn);
    dc23_live_cmd_conns--;
}

/* --------------------------------------------------------------------------
 * Watch management
 * -------------------------------------------------------------------------- */

void control_conn_set_watches(dc23_cmd_link_t *conn)
{
    unsigned dc23_watch_flags = 0;
    if (!conn->dc23_bad_link_close && conn->dc23_outbuf_size < OUTBUF_LIMIT) {
        dc23_watch_flags |= DINIT_EV_READ;
    }
    if (!dlist_is_empty(&conn->dc23_outbuf) || conn->dc23_bad_link_close) {
        dc23_watch_flags |= DINIT_EV_WRITE;
    }
    if (dc23_watch_flags == 0) {
        dinit_event_loop_disable_fd(conn->loop, conn->dc23_fd_watcher);
    }
    else {
        dinit_event_loop_enable_fd(conn->loop, conn->dc23_fd_watcher, dc23_watch_flags);
    }
}

/* --------------------------------------------------------------------------
 * Send data
 * -------------------------------------------------------------------------- */

bool control_conn_send_data(dc23_cmd_link_t *conn)
{
    if (dlist_is_empty(&conn->dc23_outbuf) && conn->dc23_bad_link_close) {
        if (conn->dc23_oom_close && !conn->oom_replied) {
            char oom_pkt[] = { (char)CP_RPLY_OOM };
            (void)dc23_bp_sys.write(conn->fd, oom_pkt, 1);
        }
        return true;
    }

    while (!dlist_is_empty(&conn->dc23_outbuf)) {
        outbuf_packet_t *pkt = (outbuf_packet_t *)conn->dc23_outbuf.first;
        unsigned remaining = pkt->size - pkt->sent;
        ssize_t dc23_written = dc23_bp_sys.write(conn->fd, pkt->data + pkt->sent, remaining);
        if (dc23_written < 0) {
            if (errno == EPIPE) {
                return true;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return false;
            }
            dc23_log_parts(DLOG_ERROR, "Error writing to control connection: ", strerror(errno), nullptr);
            return true;
        }

        pkt->sent += (unsigned)dc23_written;
        if (pkt->sent == pkt->size) {
            conn->dc23_outbuf_size -= pkt->size;
            dlist_unlink(&conn->dc23_outbuf, pkt, offsetof(outbuf_packet_t, link));
            free(pkt->data);
            free(pkt);
        }

        if (conn->dc23_oom_close) {
            /* Stay active to try to send the OOM indicator next time. */
            return false;
        }
        if (dlist_is_empty(&conn->dc23_outbuf) && conn->dc23_bad_link_close) {
            return true;
        }
    }

    return false;
}

/* --------------------------------------------------------------------------
 * Receive data
 * -------------------------------------------------------------------------- */

bool control_conn_data_ready(dc23_cmd_link_t *conn)
{
    int r = cpbuffer_fill(&conn->rbuf, conn->fd);

    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return false;
        }
        if (errno != ECONNRESET) {
            dc23_log_parts(DLOG_WARN, "Error reading from control connection: ", strerror(errno), nullptr);
        }
        return true;
    }

    if (r == 0) {
        return true;
    }

    while (!conn->dc23_bad_link_close && conn->rbuf.length >= conn->dc23_chklen) {
        if (!dc23_task_frame(conn) || conn->dc23_bad_link_close) {
            /* An out-of-memory abort still owes the client a reply: report that instead of
             * dropping the connection, which leaves the caller with nothing to print. The
             * write path closes the connection once the reply has been flushed. */
            if (conn->dc23_oom_close && !conn->oom_replied) {
                return false;
            }
            return true;
        }
        if (conn->dc23_chklen < 1) {
            conn->dc23_chklen = 1;
        }
    }

    if (conn->rbuf.length == conn->rbuf.capacity) {
        dc23_log_parts(DLOG_WARN, "Received too-large control packet; dropping connection", nullptr);
        conn->dc23_bad_link_close = true;
    }

    return false;
}

/* --------------------------------------------------------------------------
 * Event-loop callback
 * -------------------------------------------------------------------------- */

dinit_rearm_t dc23_cmd_link_cb([[maybe_unused]] int fd, unsigned revents, void *user)
{
    dc23_cmd_link_t *conn = (dc23_cmd_link_t *)user;
    bool close_conn = false;

    if (revents & DINIT_EV_READ) {
        close_conn = control_conn_data_ready(conn);
    }
    if (!close_conn && (revents & DINIT_EV_WRITE)) {
        close_conn = control_conn_send_data(conn);
    }

    if (close_conn) {
        control_conn_free(conn);
        return DINIT_REARM_NONE;
    }

    control_conn_set_watches(conn);
    return DINIT_REARM_REARM;
}

/* --------------------------------------------------------------------------
 * Packet dispatcher
 * -------------------------------------------------------------------------- */

static bool dc23_task_frame(dc23_cmd_link_t *conn)
{
    conn->dc23_chklen = 0;

    if (conn->rbuf.length < 1) {
        conn->dc23_chklen = 1;
        return true;
    }

    unsigned char dc23_pkt_type = (unsigned char)cpbuffer_char_at(&conn->rbuf, 0);

    if (cp_cmd_is_info(dc23_pkt_type)) {
        if (conn->rbuf.length < 2) {
            conn->dc23_chklen = 2;
            return true;
        }
        unsigned dc23_pkt_len = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
        if (conn->rbuf.length < dc23_pkt_len) {
            conn->dc23_chklen = dc23_pkt_len;
            return true;
        }
        char nak[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_len);
        return true;
    }

    /* The command byte arrives from the socket: any value at all. Converting a value that is
     * outside the enumeration's range to the enumeration type is unspecified behaviour, and the
     * analyzer refuses the cast for exactly that reason (EnumCastOutOfRange). Reject the
     * out-of-range byte with the same reply the switch's default arm gives, so that whatever the
     * switch sees is a real enumerator -- including a value from a newer protocol version, which
     * still lands in the default arm and gets BADREQ. */
    dc23_cp_cmd_t cmd;
    if (dc23_pkt_type > (unsigned char)CP_CMD_REM_DEP_V7) goto bad_request;
    cmd = (dc23_cp_cmd_t)dc23_pkt_type;
    bool ok;

    switch (cmd) {
    case CP_CMD_QUERYVERSION:
    {
        conn->dc23_proto_version = dc23_cp_version;
        char reply[] = { (char)CP_RPLY_CPVERSION, 0, 0, 0, 0 };
        memcpy(reply + 1, &dc23_min_compat_version, 2);
        memcpy(reply + 3, &dc23_cp_version, 2);
        ok = queue_packet_copy(conn, reply, sizeof(reply));
        cpbuffer_consume(&conn->rbuf, 1);
        break;
    }
    case CP_CMD_FINDSERVICE:
    case CP_CMD_LOADSERVICE:
        ok = dc23_task_find_load(conn, cmd);
        break;
    case CP_CMD_CLOSEHANDLE:
        ok = dc23_task_close_handle(conn);
        break;
    case CP_CMD_STARTSERVICE:
    case CP_CMD_STOPSERVICE:
    case CP_CMD_WAKESERVICE:
    case CP_CMD_RELEASESERVICE:
        ok = dc23_task_start_stop(conn, cmd);
        break;
    case CP_CMD_UNPINSERVICE:
        ok = dc23_task_unpin_unit(conn);
        break;
    case CP_CMD_UNLOADSERVICE:
        ok = dc23_task_evict_unit(conn);
        break;
    case CP_CMD_RELOADSERVICE:
        ok = dc23_task_reparse_unit(conn);
        break;
    case CP_CMD_SHUTDOWN:
        ok = process_shutdown(conn);
        break;
    case CP_CMD_LISTSERVICES:
        ok = dc23_list_units(conn);
        break;
    case CP_CMD_LISTSERVICES5:
        ok = dc23_list_services5(conn);
        break;
    case CP_CMD_SERVICESTATUS:
        ok = dc23_task_unit_phase(conn);
        break;
    case CP_CMD_SERVICESTATUS5:
        ok = dc23_task_unit_status5(conn);
        break;
    case CP_CMD_SERVICESTATUS6:
        ok = dc23_task_unit_status6(conn);
        break;
    case CP_CMD_ADD_DEP:
        ok = dc23_add_unit_prereq(conn, false, false);
        break;
    case CP_CMD_REM_DEP:
        ok = dc23_rm_unit_prereq(conn, false);
        break;
    case CP_CMD_REM_DEP_V7:
        ok = dc23_rm_unit_prereq(conn, true);
        break;
    case CP_CMD_QUERY_LOAD_MECH:
        ok = dc23_query_load_mech(conn);
        break;
    case CP_CMD_ENABLESERVICE:
        ok = dc23_add_unit_prereq(conn, true, false);
        break;
    case CP_CMD_ENABLE_SERVICE_V7:
        ok = dc23_add_unit_prereq(conn, true, true);
        break;
    case CP_CMD_QUERYSERVICENAME:
        ok = dc23_task_query_name(conn);
        break;
    case CP_CMD_SETENV:
        ok = dc23_task_setenv(conn);
        break;
    case CP_CMD_GETALLENV:
        ok = dc23_task_getallenv(conn);
        break;
    case CP_CMD_LISTENENV:
        ok = dc23_task_listenenv(conn);
        break;
    case CP_CMD_SETTRIGGER:
        ok = dc23_task_set_trigger(conn);
        break;
    case CP_CMD_CATLOG:
        ok = dc23_task_catlog(conn);
        break;
    case CP_CMD_SIGNAL:
        ok = dc23_task_signal(conn);
        break;
    case CP_CMD_QUERYSERVICEDSCDIR:
        ok = dc23_task_query_dsc_dir(conn);
        break;
    default:
    bad_request:
    {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        ok = queue_packet_copy(conn, bad, 1);
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, 1);
        break;
    }
    }

    if (!ok) {
        return false;
    }
    control_conn_set_watches(conn);
    return true;
}

/* --------------------------------------------------------------------------
 * Common helpers
 * -------------------------------------------------------------------------- */

static bool is_valid_shutdown_type(dc23_halt_type_t t)
{
    return t == SDT_REMAIN || t == SDT_HALT || t == SDT_POWEROFF
            || t == SDT_REBOOT || t == SDT_SOFTREBOOT || t == SDT_KEXEC;
}

static bool is_valid_control_dep_type(int t)
{
    return t == DT_MILESTONE || t == DT_REGULAR || t == DT_WAITS_FOR;
}

/* Validate a service name as received over the control protocol. The name may carry an instance
 * argument ("svc@arg"), which the loader splits off itself (load_reload_inner), so '@' has to be
 * accepted here or every instance-name request is refused with CP_RPLY_BADREQ.
 *
 * Upstream (load-service.h:437, validate_service_name) documents the rule as "non-empty, not
 * starting with '.' or '@', and before '@' only [A-Za-z0-9._-] (high bytes allowed)". In upstream
 * the loop implementing the charset check is dead code (the function already did `return true`),
 * so in practice anything goes as long as the first three conditions hold.
 *
 * We implement the documented rule rather than the accidental behaviour: the base part is
 * restricted to the documented charset (which also keeps '/' and control bytes out of a string
 * that later gets concatenated into a description-file path), everything after the first '@' is
 * free-form, as documented. This is deliberately stricter than upstream for names that could never
 * be valid service description files anyway. */
static bool control_validate_service_name(const char *name)
{
    if (name[0] == '\0' || name[0] == '.' || name[0] == '@') {
        return false;
    }
    for (size_t i = 0; name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '@') {
            /* anything may follow '@' (the instance argument); upstream even accepts a trailing '@'
             * with an empty argument, and the loader decides whether that is usable */
            return true;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c >= 128) {
            continue;
        }
        return false;
    }
    return true;
}

static char dc23_get_stop_reason_code(dc23_unit_entry_t *dc23_service)
{
    dc23_halted_reason_t reason = dc23_service->dc23_stop_reason;
    if (reason == SRD_TERMINATED_FAILED) {
        reason = SRD_TERMINATED;
    }
    return (char)reason;
}

static dc23_task_phase_t get_service_exit_status(dc23_unit_entry_t *dc23_service)
{
    dc23_unit_type_t type = service_record_get_type(dc23_service);
    if (type == ST_PROCESS || type == ST_BGPROCESS || type == ST_SCRIPTED) {
        dc23_task_base_t *bps = (dc23_task_base_t *)dc23_service;
        return bps->dc23_exit_phase;
    }
    dc23_task_phase_t empty;
    proc_status_init_empty(&empty);
    return empty;
}

static void dc23_fill_phase_buf(char *dc23_buffer, dc23_unit_entry_t *dc23_service)
{
    dc23_buffer[0] = (char)service_record_get_state(dc23_service);
    dc23_buffer[1] = (char)service_record_get_target_state(dc23_service);

    pid_t dc23_task_pid = service_record_get_pid(dc23_service);

    char b0 = service_record_is_waiting_for_console(dc23_service) ? 1 : 0;
    b0 |= service_record_has_console(dc23_service) ? 2 : 0;
    b0 |= service_record_was_start_skipped(dc23_service) ? 4 : 0;
    b0 |= service_record_is_marked_active(dc23_service) ? 8 : 0;
    b0 |= (dc23_task_pid != -1) ? 16 : 0;
    dc23_buffer[2] = b0;
    dc23_buffer[3] = dc23_get_stop_reason_code(dc23_service);

    dc23_buffer[4] = 0;
    dc23_buffer[5] = 0;

    if (dc23_task_pid != -1) {
        memcpy(dc23_buffer + 6, &dc23_task_pid, sizeof(dc23_task_pid));
    }
    else {
        if (dc23_buffer[3] == (char)SRD_EXECFAILED) {
            dc23_task_base_t *bps = (dc23_task_base_t *)dc23_service;
            dc23_spawn_fault_t dc23_exec_err = base_process_service_get_exec_err_info(bps);
            uint16_t stage = (uint16_t)dc23_exec_err.stage;
            memcpy(dc23_buffer + 4, &stage, 2);
            memcpy(dc23_buffer + 6, &dc23_exec_err.dc23_st_errno, sizeof(int));
        }
        else {
            dc23_task_phase_t dc23_exit_phase_ps = get_service_exit_status(dc23_service);
            int dc23_exit_phase = proc_status_did_exit_clean(&dc23_exit_phase_ps) ? 0 : -1;
            memcpy(dc23_buffer + 6, &dc23_exit_phase, sizeof(int));
        }
    }
}

static void dc23_fill_phase_buffer5(char *dc23_buffer, dc23_unit_entry_t *dc23_service)
{
    dc23_buffer[0] = (char)service_record_get_state(dc23_service);
    dc23_buffer[1] = (char)service_record_get_target_state(dc23_service);

    pid_t dc23_task_pid = service_record_get_pid(dc23_service);

    char b0 = service_record_is_waiting_for_console(dc23_service) ? 1 : 0;
    b0 |= service_record_has_console(dc23_service) ? 2 : 0;
    b0 |= service_record_was_start_skipped(dc23_service) ? 4 : 0;
    b0 |= service_record_is_marked_active(dc23_service) ? 8 : 0;
    b0 |= (dc23_task_pid != -1) ? 16 : 0;
    dc23_buffer[2] = b0;
    dc23_buffer[3] = dc23_get_stop_reason_code(dc23_service);

    dc23_buffer[4] = 0;
    dc23_buffer[5] = 0;

    if (dc23_task_pid != -1) {
        memcpy(dc23_buffer + 6, &dc23_task_pid, sizeof(dc23_task_pid));
        unsigned dc23_remains = STATUS_BUFFER5_SIZE - (6 + sizeof(dc23_task_pid));
        memset(dc23_buffer + 6 + sizeof(dc23_task_pid), 0, dc23_remains);
    }
    else {
        if (dc23_buffer[3] == (char)SRD_EXECFAILED) {
            dc23_task_base_t *bps = (dc23_task_base_t *)dc23_service;
            dc23_spawn_fault_t dc23_exec_err = base_process_service_get_exec_err_info(bps);
            uint16_t stage = (uint16_t)dc23_exec_err.stage;
            memcpy(dc23_buffer + 4, &stage, 2);
            memcpy(dc23_buffer + 6, &dc23_exec_err.dc23_st_errno, sizeof(int));
            unsigned dc23_remains = STATUS_BUFFER5_SIZE - (6 + sizeof(int));
            memset(dc23_buffer + 6 + sizeof(dc23_task_pid), 0, dc23_remains);
        }
        else {
            dc23_task_phase_t dc23_exit_phase = get_service_exit_status(dc23_service);
            int dc23_xs_si_code;
            int dc23_xs_si_phase;
            if (dc23_exit_phase.dc23_did_exit) {
                dc23_xs_si_code = CLD_EXITED;
                dc23_xs_si_phase = dc23_exit_phase.dc23_exit_phase;
            }
            else if (dc23_exit_phase.dc23_was_signalled) {
                dc23_xs_si_code = CLD_KILLED;
                dc23_xs_si_phase = dc23_exit_phase.signal_num;
            }
            else {
                dc23_xs_si_code = 0;
                dc23_xs_si_phase = 0;
            }
            memcpy(dc23_buffer + 6, &dc23_xs_si_code, sizeof(dc23_xs_si_code));
            memcpy(dc23_buffer + 6 + sizeof(dc23_xs_si_code), &dc23_xs_si_phase, sizeof(dc23_xs_si_phase));
        }
    }
}

static void dc23_fill_phase_buffer6(char *dc23_buffer, dc23_unit_entry_t *dc23_service)
{
    dc23_fill_phase_buffer5(dc23_buffer, dc23_service);
    struct timespec dc23_mod_time = dc23_service->dc23_sdf_mod_time;
    memcpy(dc23_buffer + 6 + 2 * sizeof(int), &dc23_mod_time, sizeof(dc23_mod_time));
}

static bool would_create_cycle(dc23_unit_entry_t *start, dc23_unit_entry_t *target)
{
    _cleanup_free_ dc23_unit_entry_t **stack = nullptr;
    size_t scount = 0, scap = 0;
    _cleanup_free_ dc23_unit_entry_t **dc23_visited = nullptr;
    size_t vcount = 0, vcap = 0;
    bool cycle = false;

#define PUSH(s) do { \
    if (scount == scap && \
            c23_unlikely(!c23_array_grow(stack, scap, 4))) { cycle = true; } \
    else { stack[scount++] = (s); } \
} while (0)

    PUSH(start);

    while (scount > 0 && !cycle) {
        dc23_unit_entry_t *sr = stack[--scount];

        bool seen = false;
        for (size_t i = 0; i < vcount; i++) {
            if (dc23_visited[i] == sr) {
                seen = true;
                break;
            }
        }
        if (seen) {
            continue;
        }

        if (vcount == vcap &&
                c23_unlikely(!c23_array_grow(dc23_visited, vcap, 4))) {
            cycle = true;
            break;
        }
        dc23_visited[vcount++] = sr;

        dc23_unit_edge_t **deps;
        size_t dcount;
        service_record_get_dependencies(sr, &deps, &dcount);
        for (size_t i = 0; i < dcount && !cycle; i++) {
            dc23_unit_entry_t *dc23_prereq_to = deps[i]->to;
            if (dc23_prereq_to == target) {
                cycle = true;
                break;
            }
            PUSH(dc23_prereq_to);
        }
    }

#undef PUSH

    return cycle;
}

/* --------------------------------------------------------------------------
 * Per-packet handlers
 * -------------------------------------------------------------------------- */

static bool dc23_task_find_load(dc23_cmd_link_t *conn, dc23_cp_cmd_t dc23_pktType)
{
    if (conn->rbuf.length < 4) {
        conn->dc23_chklen = 4;
        return true;
    }

    dinit_srvname_len_t dc23_srvname_len;
    cpbuffer_extract(&conn->rbuf, &dc23_srvname_len, 1, sizeof(dc23_srvname_len));
    if (dc23_srvname_len == 0 || dc23_srvname_len > (1024 - 3)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, 4);
        return true;
    }

    conn->dc23_chklen = dc23_srvname_len + 3;
    if (conn->rbuf.length < conn->dc23_chklen) {
        return true;
    }

    char *dc23_unit_name = cpbuffer_extract_string(&conn->rbuf, 3, dc23_srvname_len);
    if (dc23_unit_name == nullptr) {
        control_conn_do_oom_close(conn);
        return false;
    }

    if (!control_validate_service_name(dc23_unit_name)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
            free(dc23_unit_name);
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        free(dc23_unit_name);
        cpbuffer_consume(&conn->rbuf, conn->dc23_chklen);
        conn->dc23_chklen = 0;
        return true;
    }

    dc23_cp_rply_t dc23_fail_code = CP_RPLY_NOSERVICE;
    dc23_unit_entry_t *record = nullptr;

    if (dc23_pktType == CP_CMD_LOADSERVICE) {
        unsigned errs_before = load_service_description_errors();
        record = service_set_load_service(conn->dc23_services, dc23_unit_name);
        if (record == nullptr && load_service_description_errors() != errs_before) {
            /* The description exists but is invalid; report that rather than
             * claiming the service was not found. */
            dc23_fail_code = load_service_last_error_was_dependency()
                    ? CP_RPLY_SERVICE_LOAD_ERR : CP_RPLY_SERVICE_DESC_ERR;
        }
    }
    else {
        record = service_set_find_service(conn->dc23_services, dc23_unit_name, false);
    }
    free(dc23_unit_name);

    if (record == nullptr) {
        char rp[1] = { (char)dc23_fail_code };
        if (!queue_packet_copy(conn, rp, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, conn->dc23_chklen);
        conn->dc23_chklen = 0;
        return true;
    }

    dinit_handle_t dc23_handle = dc23_obtain_unit_handle(conn, record);
    if (dc23_handle == BAD_SERVICE_HANDLE) {
        control_conn_do_oom_close(conn);
        return false;
    }

    char reply[2 + sizeof(dc23_handle) + 1];
    reply[0] = (char)CP_RPLY_SERVICERECORD;
    reply[1] = (char)service_record_get_state(record);
    memcpy(reply + 2, &dc23_handle, sizeof(dc23_handle));
    reply[2 + sizeof(dc23_handle)] = (char)service_record_get_target_state(record);
    if (!queue_packet_copy(conn, reply, sizeof(reply))) {
        close_service_handle(conn, dc23_handle);
            control_conn_do_oom_close(conn);
        return false;
    }

    cpbuffer_consume(&conn->rbuf, conn->dc23_chklen);
    conn->dc23_chklen = 0;
    return true;
}

static bool dc23_task_close_handle(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    close_service_handle(conn, dc23_handle);
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool dc23_check_dependents(dc23_cmd_link_t *conn, dc23_unit_entry_t *dc23_service, bool *dc23_had_dependents)
{
    _cleanup_free_ dc23_unit_edge_t **dc23_dependents = nullptr;
    size_t count;
    /* A failed snapshot looks exactly like "no dependents". Answering that would let a gentle
     * stop take down a service that active services still hold, so fail the request instead. */
    if (!service_record_get_dependents(dc23_service, &dc23_dependents, &count)) {
        return false;
    }

    size_t dc23_num_depts = 0;
    for (size_t i = 0; i < count; i++) {
        dc23_unit_edge_t *dep = dc23_dependents[i];
        if ((dep->dc23_prereq_type == DT_REGULAR || dep->dc23_prereq_type == DT_PREPARED_BY) && dep->dc23_holding_acq) {
            dc23_num_depts++;
        }
    }

    if (dc23_num_depts != 0) {
        *dc23_had_dependents = true;
        size_t reply_size = 1 + sizeof(size_t) + dc23_num_depts * sizeof(dinit_handle_t);
        _cleanup_free_ char *reply = (char *)malloc(reply_size);
        if (reply == nullptr) return false;
        reply[0] = (char)CP_RPLY_DEPENDENTS;
        memcpy(reply + 1, &dc23_num_depts, sizeof(dc23_num_depts));
        size_t pos = 1 + sizeof(dc23_num_depts);
        for (size_t i = 0; i < count; i++) {
            dc23_unit_edge_t *dep = dc23_dependents[i];
            if ((dep->dc23_prereq_type == DT_REGULAR || dep->dc23_prereq_type == DT_PREPARED_BY) && dep->dc23_holding_acq) {
                dinit_handle_t h = dc23_obtain_unit_handle(conn, dep->from);
                if (h == BAD_SERVICE_HANDLE) return false;
                memcpy(reply + pos, &h, sizeof(h));
                pos += sizeof(h);
            }
        }
        return queue_packet_copy(conn, reply, (unsigned)reply_size);
    }

    *dc23_had_dependents = false;
    return true;
}

static bool dc23_task_start_stop(dc23_cmd_link_t *conn, dc23_cp_cmd_t dc23_pktType)
{
    const unsigned dc23_pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    unsigned char flags = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    bool dc23_do_pin = (flags & 1) != 0;
    bool dc23_gentle = (flags & 2) != 0;
    bool dc23_do_reboot = (flags & 4) != 0;
    bool dc23_preack = (flags & 128) != 0;

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 2, sizeof(dc23_handle));

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    char ack_byte = (char)CP_RPLY_PREACK;
    if (dc23_preack) {
        if (!queue_packet_copy(conn, &ack_byte, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }

    ack_byte = (char)CP_RPLY_ACK;

    switch (dc23_pktType) {
    case CP_CMD_STARTSERVICE:
        if (service_set_is_shutting_down(conn->dc23_services)) {
            ack_byte = (char)CP_RPLY_SHUTTINGDOWN;
            break;
        }
        if ((service_record_get_state(dc23_service) == SS_STOPPED
                || service_record_get_state(dc23_service) == SS_STOPPING)
                && service_record_is_stop_pinned(dc23_service)) {
            ack_byte = (char)CP_RPLY_PINNEDSTOPPED;
            break;
        }
        if (dc23_do_pin) {
            service_record_pin_start(dc23_service);
        }
        service_record_start(dc23_service);
        service_set_process_queues(conn->dc23_services);
        if (service_record_get_state(dc23_service) == SS_STARTED) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;

    case CP_CMD_STOPSERVICE:
    {
        if (dc23_do_reboot && service_set_is_shutting_down(conn->dc23_services)) {
            ack_byte = (char)CP_RPLY_SHUTTINGDOWN;
            break;
        }
        if ((service_record_get_state(dc23_service) == SS_STARTED
                || service_record_get_state(dc23_service) == SS_STARTING)
                && service_record_is_start_pinned(dc23_service)) {
            ack_byte = (char)CP_RPLY_PINNEDSTARTED;
            break;
        }
        if (dc23_gentle) {
            bool dc23_has_dependents;
            if (!dc23_check_dependents(conn, dc23_service, &dc23_has_dependents)) {
                /* Nothing was decided about the request: tell the client the daemon ran out of
                 * memory and drop the connection, rather than leaving the packet unanswered. */
                control_conn_do_oom_close(conn);
                return false;
            }
            if (dc23_has_dependents) {
                cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
                conn->dc23_chklen = 0;
                return true;
            }
        }
        dc23_unit_state_t dc23_wanted_state;
        if (dc23_do_reboot) {
            if (!service_record_restart(dc23_service)) {
                ack_byte = (char)CP_RPLY_NAK;
                break;
            }
            dc23_wanted_state = SS_STARTED;
        }
        else {
            if (dc23_do_pin) {
                service_record_pin_stop(dc23_service);
            }
            service_record_stop(dc23_service, true);
            service_record_forced_stop(dc23_service);
            dc23_wanted_state = SS_STOPPED;
        }
        service_set_process_queues(conn->dc23_services);
        if (service_record_get_state(dc23_service) == dc23_wanted_state) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;
    }

    case CP_CMD_WAKESERVICE:
    {
        if (service_set_is_shutting_down(conn->dc23_services)) {
            ack_byte = (char)CP_RPLY_SHUTTINGDOWN;
            break;
        }
        if ((service_record_get_state(dc23_service) == SS_STOPPED
                || service_record_get_state(dc23_service) == SS_STOPPING)
                && service_record_is_stop_pinned(dc23_service)) {
            ack_byte = (char)CP_RPLY_PINNEDSTOPPED;
            break;
        }
        bool dc23_found_dpt = false;
        _cleanup_free_ dc23_unit_edge_t **dc23_dependents = nullptr;
        size_t count = 0;
        if (!service_record_get_dependents(dc23_service, &dc23_dependents, &count)) {
            /* The dependents could not be listed, so nothing was decided about the wake.
             * Pinning the service now would record a start that never happened; answer with
             * the protocol's OOM reply before anything is mutated. */
            control_conn_do_oom_close(conn);
            return false;
        }
        for (size_t i = 0; i < count; i++) {
            dc23_unit_edge_t *dpt = dc23_dependents[i];
            if (service_dep_is_only_ordering(dpt)) {
                continue;
            }
            dc23_unit_entry_t *from = dpt->from;
            dc23_unit_state_t dc23_from_state = service_record_get_state(from);
            if (dc23_from_state == SS_STARTED || dc23_from_state == SS_STARTING) {
                dc23_found_dpt = true;
                if (!dpt->dc23_holding_acq) {
                    service_record_start_dep(from, dpt);
                }
            }
        }
        if (!dc23_found_dpt) {
            ack_byte = (char)CP_RPLY_NAK;
        }
        if (dc23_do_pin) {
            service_record_pin_start(dc23_service);
        }
        service_set_process_queues(conn->dc23_services);
        if (service_record_get_state(dc23_service) == SS_STARTED) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;
    }

    case CP_CMD_RELEASESERVICE:
        if (dc23_do_pin) {
            service_record_pin_stop(dc23_service);
        }
        service_record_stop(dc23_service, false);
        service_set_process_queues(conn->dc23_services);
        if (service_record_get_state(dc23_service) == SS_STOPPED) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;

    default:
        return false;
    }

    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;
    return queue_packet_copy(conn, &ack_byte, 1);
}

static bool dc23_task_unpin_unit(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    service_record_unpin(dc23_service);
    service_set_process_queues(conn->dc23_services);
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool dc23_task_evict_unit(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    if (!service_record_has_lone_ref(dc23_service, true)
            || !control_conn_is_only_holder(conn, dc23_service)
            || service_record_get_state(dc23_service) != SS_STOPPED) {
        char nak[1] = { (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    /* Detach the listener first: the record is still alive at this point, and it is
     * destroyed by a successful unload. */
    service_record_remove_listener(dc23_service, &conn->dc23_unit_watcher);

    if (!service_set_unload_service(conn->dc23_services, dc23_service)) {
        /* The unload left the dependency graph untouched. Restore the listener and
         * report the failure, rather than acknowledging an unload that did not
         * happen (the client would then hold handles to a service still in the set). */
        if (!service_record_add_listener(dc23_service, &conn->dc23_unit_watcher)) {
            /* The record stays in the set but this connection can no longer watch it;
             * dropping the connection is the only honest answer (the client would otherwise
             * hold a handle whose events never arrive). */
            control_conn_do_oom_close(conn);
            return false;
        }

        char nak[1] = { (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    /* The record has been destroyed; drop all handles for it.  The handles must not
     * be released here.  The service pointers are dangling now, so they are compared
     * as integers rather than dereferenced. */
    const uintptr_t gone = (uintptr_t)dc23_service;
    for (size_t i = 0; i < conn->service_keys_count; ) {
        if ((uintptr_t)conn->service_keys[i].dc23_service == gone) {
            conn->service_keys[i] = conn->service_keys[--conn->service_keys_count];
        }
        else {
            i++;
        }
    }
    for (size_t i = 0; i < conn->key_services_count; ) {
        if ((uintptr_t)conn->key_services[i].dc23_service == gone) {
            conn->key_services[i] = conn->key_services[--conn->key_services_count];
        }
        else {
            i++;
        }
    }

    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool dc23_task_reparse_unit(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    if (!service_record_has_lone_ref(dc23_service, false)
            || !control_conn_is_only_holder(conn, dc23_service)) {
        char nak[1] = { (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    close_service_handle(conn, dc23_handle);

    dc23_unit_entry_t *new_svc = service_set_reload_service(conn->dc23_services, dc23_service);
    service_set_process_queues(conn->dc23_services);

    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    if (new_svc == nullptr) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool process_shutdown(dc23_cmd_link_t *conn)
{
    if (conn->rbuf.length < 2) {
        conn->dc23_chklen = 2;
        return true;
    }

    unsigned char sd_byte = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dc23_halt_type_t dc23_sd_type = (dc23_halt_type_t)sd_byte;

    if (!is_valid_shutdown_type(dc23_sd_type)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, 2);
        conn->dc23_chklen = 0;
        return true;
    }

    service_set_stop_all_services(conn->dc23_services, dc23_sd_type);
    char ack[1] = { (char)CP_RPLY_ACK };
    if (!queue_packet_copy(conn, ack, 1)) {
            control_conn_do_oom_close(conn);
        return false;
    }
    cpbuffer_consume(&conn->rbuf, 2);
    conn->dc23_chklen = 0;
    return true;
}

static bool dc23_list_units(dc23_cmd_link_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t **dc23_entries;
    size_t count;
    if (!service_set_list_services(conn->dc23_services, &dc23_entries, &count)) {
        /* An empty list would be a successful reply claiming the daemon has no services. */
        control_conn_do_oom_close(conn);
        return true;
    }
    for (size_t i = 0; i < count; i++) {
        dc23_unit_entry_t *sptr = dc23_entries[i];
        if (service_record_get_type(sptr) == ST_PLACEHOLDER) {
            continue;
        }

        const char *name = service_record_get_name(sptr);
        size_t dc23_name_len = strlen(name);
        if (dc23_name_len > 256) {
            dc23_name_len = 256;
        }

        size_t dc23_pkt_size = 2 + STATUS_BUFFER_SIZE + dc23_name_len;
        char *pkt = (char *)malloc(dc23_pkt_size);
        if (pkt == nullptr) {
            free(dc23_entries);
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt[0] = (char)CP_RPLY_SVCINFO;
        pkt[1] = (char)dc23_name_len;
        dc23_fill_phase_buf(pkt + 2, sptr);
        memcpy(pkt + 2 + STATUS_BUFFER_SIZE, name, dc23_name_len);

        bool ok = queue_packet_copy(conn, pkt, (unsigned)dc23_pkt_size);
        free(pkt);
        if (!ok) {
            free(dc23_entries);
            return false;
        }
    }

    free(dc23_entries);
    char done[1] = { (char)CP_RPLY_LISTDONE };
    return queue_packet_copy(conn, done, 1);
}

static bool dc23_list_services5(dc23_cmd_link_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->dc23_chklen = 0;

    _cleanup_free_ dc23_unit_entry_t **dc23_entries = nullptr;
    size_t count;
    if (!service_set_list_services(conn->dc23_services, &dc23_entries, &count)) {
        control_conn_do_oom_close(conn);
        return true;
    }

    for (size_t i = 0; i < count; i++) {
        dc23_unit_entry_t *sptr = dc23_entries[i];
        if (service_record_get_type(sptr) == ST_PLACEHOLDER) {
            continue;
        }

        const char *name = service_record_get_name(sptr);
        size_t dc23_name_len = strlen(name);
        if (dc23_name_len > 256) {
            dc23_name_len = 256;
        }

        size_t dc23_pkt_size = 2 + STATUS_BUFFER5_SIZE + dc23_name_len;
        _cleanup_free_ char *pkt = (char *)malloc(dc23_pkt_size);
        if (pkt == nullptr) {
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt[0] = (char)CP_RPLY_SVCINFO;
        pkt[1] = (char)dc23_name_len;
        dc23_fill_phase_buffer5(pkt + 2, sptr);
        memcpy(pkt + 2 + STATUS_BUFFER5_SIZE, name, dc23_name_len);

        if (!queue_packet_copy(conn, pkt, (unsigned)dc23_pkt_size)) return false;
    }

    char done[1] = { (char)CP_RPLY_LISTDONE };
    return queue_packet_copy(conn, done, 1);
}

static bool dc23_task_unit_phase(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr || strlen(service_record_get_name(dc23_service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char pkt[2 + STATUS_BUFFER_SIZE];
    pkt[0] = (char)CP_RPLY_SERVICESTATUS;
    pkt[1] = 0;
    dc23_fill_phase_buf(pkt + 2, dc23_service);
    return queue_packet_copy(conn, pkt, sizeof(pkt));
}

static bool dc23_task_unit_status5(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr || strlen(service_record_get_name(dc23_service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char pkt[2 + STATUS_BUFFER5_SIZE];
    pkt[0] = (char)CP_RPLY_SERVICESTATUS;
    pkt[1] = 0;
    dc23_fill_phase_buffer5(pkt + 2, dc23_service);
    return queue_packet_copy(conn, pkt, sizeof(pkt));
}

static bool dc23_task_unit_status6(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr || strlen(service_record_get_name(dc23_service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char pkt[2 + STATUS_BUFFER6_SIZE];
    pkt[0] = (char)CP_RPLY_SERVICESTATUS;
    pkt[1] = 0;
    dc23_fill_phase_buffer6(pkt + 2, dc23_service);
    return queue_packet_copy(conn, pkt, sizeof(pkt));
}

static bool dc23_add_unit_prereq(dc23_cmd_link_t *conn, bool dc23_do_allow, bool dc23_with_phase_response)
{
    const unsigned dc23_pkt_size = 2 + 2 * sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    int dc23_prereq_type_int = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dinit_handle_t dc23_from_handle;
    dinit_handle_t dc23_to_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_from_handle, 2, sizeof(dc23_from_handle));
    cpbuffer_extract(&conn->rbuf, &dc23_to_handle, 2 + sizeof(dc23_from_handle), sizeof(dc23_to_handle));

    dc23_unit_entry_t *dc23_from_unit = dc23_find_unit_for_key(conn, dc23_from_handle);
    dc23_unit_entry_t *dc23_to_unit = dc23_find_unit_for_key(conn, dc23_to_handle);

    if (dc23_from_unit == nullptr || dc23_to_unit == nullptr || dc23_from_unit == dc23_to_unit) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    if (!is_valid_control_dep_type(dc23_prereq_type_int)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }
    dc23_prereq_kind_t dc23_prereq_type = (dc23_prereq_kind_t)dc23_prereq_type_int;

    if (dc23_prereq_type == DT_REGULAR) {
        if (service_record_get_state(dc23_from_unit) != SS_STOPPED
                && service_record_get_state(dc23_to_unit) != SS_STARTED) {
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                    control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
            conn->dc23_chklen = 0;
            return true;
        }
    }

    bool dc23_prereq_exists = false;
    dc23_unit_edge_t *dc23_prereq_entry = nullptr;

    dc23_unit_edge_t **deps;
    size_t dep_count;
    service_record_get_dependencies(dc23_from_unit, &deps, &dep_count);
    for (size_t i = 0; i < dep_count; i++) {
        if (deps[i]->to == dc23_to_unit && deps[i]->dc23_prereq_type == dc23_prereq_type) {
            dc23_prereq_exists = true;
            dc23_prereq_entry = deps[i];
            break;
        }
    }

    if (!dc23_prereq_exists) {
        if (would_create_cycle(dc23_to_unit, dc23_from_unit)) {
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                    control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
            conn->dc23_chklen = 0;
            return true;
        }

        dc23_prereq_entry = service_record_add_dep(dc23_from_unit, dc23_to_unit, dc23_prereq_type);
        if (dc23_prereq_entry == nullptr) {
            /* The only way service_record_add_dep() fails is an allocation failure: it either
             * cannot grow the record's dependency vector or cannot allocate the edge itself. */
            return ctl_reply_oom(conn, dc23_pkt_size);
        }

        dc23_depth_fixer_t dc23_updater;
        dep_depth_updater_init(&dc23_updater);
        if (!dep_depth_updater_add_potential_update(&dc23_updater, dc23_from_unit)) {
            service_record_rm_dep(dc23_from_unit, dc23_to_unit, dc23_prereq_type);
            dep_depth_updater_destroy(&dc23_updater);
            service_set_process_queues(conn->dc23_services);
            return ctl_reply_oom(conn, dc23_pkt_size);
        }
        if (!dep_depth_updater_process_updates(&dc23_updater)) {
            /* The new edge would put the graph over MAX_DEP_DEPTH, an update pass did not settle,
             * or the update ran out of memory. Undo the edge first: committing a half-updated
             * graph would leave depths that no longer match the links, which is exactly what the
             * limit is supposed to prevent. The three causes are then reported differently -
             * memory exhaustion is the protocol's OOM reply, a depth or cycle rejection is an
             * ordinary NAK. */
            bool failed_oom = dc23_updater.failed_oom;
            service_record_rm_dep(dc23_from_unit, dc23_to_unit, dc23_prereq_type);
            dep_depth_updater_destroy(&dc23_updater);
            service_set_process_queues(conn->dc23_services);
            if (failed_oom) {
                return ctl_reply_oom(conn, dc23_pkt_size);
            }
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
            conn->dc23_chklen = 0;
            return true;
        }
        dep_depth_updater_commit(&dc23_updater);
        dep_depth_updater_destroy(&dc23_updater);
    }

    if (dc23_do_allow && (service_record_get_state(dc23_from_unit) == SS_STARTED
            || service_record_get_state(dc23_from_unit) == SS_STARTING)) {
        if (!service_set_is_shutting_down(conn->dc23_services)) {
            if (!dc23_prereq_entry->dc23_holding_acq) {
                service_record_start_dep(dc23_from_unit, dc23_prereq_entry);
                service_set_process_queues(conn->dc23_services);
            }
        }
    }

    if (dc23_with_phase_response) {
        char pkt[2 + STATUS_BUFFER6_SIZE];
        pkt[0] = (char)CP_RPLY_SERVICESTATUS;
        pkt[1] = dc23_prereq_exists ? 1 : 0;
        dc23_fill_phase_buffer6(pkt + 2, dc23_to_unit);
        if (!queue_packet_copy(conn, pkt, sizeof(pkt))) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }
    else {
        char ack[1] = { (char)CP_RPLY_ACK };
        if (!queue_packet_copy(conn, ack, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }

    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;
    return true;
}

static bool dc23_rm_unit_prereq(dc23_cmd_link_t *conn, bool dc23_with_phase_resp)
{
    const unsigned dc23_pkt_size = 2 + 2 * sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    int dc23_prereq_type_int = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dinit_handle_t dc23_from_handle;
    dinit_handle_t dc23_to_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_from_handle, 2, sizeof(dc23_from_handle));
    cpbuffer_extract(&conn->rbuf, &dc23_to_handle, 2 + sizeof(dc23_from_handle), sizeof(dc23_to_handle));

    dc23_unit_entry_t *dc23_from_unit = dc23_find_unit_for_key(conn, dc23_from_handle);
    dc23_unit_entry_t *dc23_to_unit = dc23_find_unit_for_key(conn, dc23_to_handle);

    if (dc23_from_unit == nullptr || dc23_to_unit == nullptr || dc23_from_unit == dc23_to_unit) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    if (!is_valid_control_dep_type(dc23_prereq_type_int)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }
    dc23_prereq_kind_t dc23_prereq_type = (dc23_prereq_kind_t)dc23_prereq_type_int;

    unsigned dc23_orig_depth = service_record_get_dep_depth(dc23_from_unit);

    /* Recalculate the depth as if the dependency were already gone. Same rule as
     * service_record_compute_dep_depth(): the deepest remaining dependency wins, and the
     * dependency being removed does not count. (This used to take the *minimum* here while
     * the propagation step took the maximum, so the two steps disagreed about what the
     * number meant.) */
    unsigned dc23_new_depth = 0;
    bool dc23_prereq_seen = false;

    dc23_unit_edge_t **deps;
    size_t dep_count;
    service_record_get_dependencies(dc23_from_unit, &deps, &dep_count);
    for (size_t i = 0; i < dep_count; i++) {
        if (!dc23_prereq_seen && deps[i]->to == dc23_to_unit && deps[i]->dc23_prereq_type == dc23_prereq_type) {
            dc23_prereq_seen = true;
        }
        else if (deps[i]->dc23_prereq_type != DT_BEFORE && deps[i]->dc23_prereq_type != DT_AFTER) {
            unsigned d = service_record_get_dep_depth(deps[i]->to) + 1;
            if (d > dc23_new_depth) {
                dc23_new_depth = d;
            }
        }
    }

    if (dc23_prereq_seen && dc23_new_depth != dc23_orig_depth) {
        /* The edge is still in place (it is removed at the end of this function), so the
         * updater must not recompute from_service's depth - it would read the old graph and
         * put the old number back. Set it here and only let the dependents be recomputed. */
        service_record_set_dep_depth(dc23_from_unit, dc23_new_depth);
        dc23_depth_fixer_t dc23_updater;
        dep_depth_updater_init(&dc23_updater);

        dc23_unit_edge_t **dc23_dependents = nullptr;
        size_t dept_count = 0;
        /* A failed snapshot would let the edge be removed while every service depending on
         * from_service keeps the depth it had before the removal. */
        bool ok = service_record_get_dependents(dc23_from_unit, &dc23_dependents, &dept_count);
        /* Every way this can fail below is an allocation failure - the snapshot, the update
         * vector, or a dependents snapshot taken while propagating - so the reason is tracked
         * separately from "the graph was refused", which cannot happen on this path. */
        bool failed_oom = !ok;
        for (size_t i = 0; ok && i < dept_count; i++) {
            ok = dep_depth_updater_add_potential_update(&dc23_updater, dc23_dependents[i]->from);
            if (!ok) failed_oom = true;
        }
        free(dc23_dependents);

        if (ok) {
            ok = dep_depth_updater_process_updates(&dc23_updater);
            if (!ok) failed_oom = dc23_updater.failed_oom;
        }
        if (ok) {
            dep_depth_updater_commit(&dc23_updater);
        }
        else {
            /* The edge is still in place, so the depth that was just written here has to go
             * back: the rollback inside the updater only covers the records it touched, and
             * from_service was set directly. */
            service_record_set_dep_depth(dc23_from_unit, dc23_orig_depth);
        }
        dep_depth_updater_destroy(&dc23_updater);
        if (!ok) {
            if (failed_oom) {
                return ctl_reply_oom(conn, dc23_pkt_size);
            }
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
            conn->dc23_chklen = 0;
            return true;
        }
    }

    bool dc23_did_remove = service_record_rm_dep(dc23_from_unit, dc23_to_unit, dc23_prereq_type);
    service_set_process_queues(conn->dc23_services);

    if (dc23_with_phase_resp) {
        char pkt[2 + STATUS_BUFFER6_SIZE];
        pkt[0] = (char)CP_RPLY_SERVICESTATUS;
        pkt[1] = dc23_did_remove ? 1 : 0;
        dc23_fill_phase_buffer6(pkt + 2, dc23_to_unit);
        if (!queue_packet_copy(conn, pkt, sizeof(pkt))) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }
    else {
        char reply[1] = { dc23_did_remove ? (char)CP_RPLY_ACK : (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, reply, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }

    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;
    return true;
}

static bool dc23_task_query_name(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 2, sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr || strlen(service_record_get_name(dc23_service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    const char *name = service_record_get_name(dc23_service);
    uint16_t dc23_name_size = (uint16_t)strlen(name);
    size_t reply_size = 2 + sizeof(uint16_t) + dc23_name_size;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        /* Dropping the connection is indistinguishable from a transport failure; answer with
         * the protocol's OOM reply instead. */
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_SERVICENAME;
    reply[1] = 0;
    memcpy(reply + 2, &dc23_name_size, sizeof(dc23_name_size));
    memcpy(reply + 2 + sizeof(dc23_name_size), name, dc23_name_size);

    return queue_packet_copy(conn, reply, (unsigned)reply_size);
}

static bool send_badreq(dc23_cmd_link_t *conn)
{
    char bad[1] = { (char)CP_RPLY_BADREQ };
    if (!queue_packet_copy(conn, bad, 1)) {
        control_conn_do_oom_close(conn);
        return false;
    }
    conn->dc23_bad_link_close = true;
    return true;
}

static bool dc23_task_setenv(dc23_cmd_link_t *conn)
{
    if (conn->rbuf.length < 3) {
        conn->dc23_chklen = 3;
        return true;
    }

    dinit_envvar_len_t dc23_envvar_len;
    cpbuffer_extract(&conn->rbuf, &dc23_envvar_len, 1, sizeof(dc23_envvar_len));
    if (dc23_envvar_len == 0 || dc23_envvar_len > (1024 - 3)) {
        return send_badreq(conn);
    }

    conn->dc23_chklen = (unsigned)(dc23_envvar_len + 1 + sizeof(dc23_envvar_len));
    if (conn->rbuf.length < conn->dc23_chklen) {
        return true;
    }

    _cleanup_free_ char *dc23_envVar = cpbuffer_extract_string(&conn->rbuf, 3, dc23_envvar_len);
    if (dc23_envVar == nullptr) {
        control_conn_do_oom_close(conn);
        return false;
    }

    char *eq = strchr(dc23_envVar, '=');
    bool applied;
    if (eq == nullptr) {
        applied = environment_undefine_var(&dc23_main_env, dc23_envVar, true);
    }
    else if (eq != dc23_envVar) {
        applied = environment_set_var(&dc23_main_env, dc23_envVar, true);
    }
    else {
        return send_badreq(conn);
    }

    if (!applied) {
        /* Acknowledging a variable change that did not happen would leave the client
         * believing the daemon's environment changed. Same handling as any other
         * allocation failure in this connection. */
        control_conn_do_oom_close(conn);
        return false;
    }
    char ok[1] = { (char)CP_RPLY_ACK };
    if (!queue_packet_copy(conn, ok, 1)) {
        control_conn_do_oom_close(conn);
        return false;
    }
    cpbuffer_consume(&conn->rbuf, conn->dc23_chklen);
    conn->dc23_chklen = 0;
    return true;
}

static bool dc23_task_getallenv(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 2;

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    unsigned char dc23_reserved_byte = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    if (dc23_reserved_byte != 0) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->dc23_bad_link_close = true;
        cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
        conn->dc23_chklen = 0;
        return true;
    }

    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);

    dc23_env_table_t env = environment_build(&dc23_main_env);
    if (env_map_failed(&env)) {
        env_map_free(&env);
        control_conn_do_oom_close(conn);
        return false;
    }
    size_t dc23_data_size = 0;
    for (const char **p = env.dc23_env_list; p != nullptr && *p != nullptr; p++) {
        dc23_data_size += strlen(*p) + 1;
    }

    /* The queue carries packet lengths as unsigned, and the reply header's data_size field is
     * sizeof(size_t) - a mismatch that cannot be resolved here: an environment larger than
     * UINT_MAX cannot be queued, and truncating the length while the header describes the full
     * payload would hand the client a packet it cannot parse. Refuse instead, through the same
     * out-of-memory path the protocol uses for a reply that cannot be built. */
    if (dc23_data_size > (size_t)UINT_MAX - 1 - sizeof(size_t)) {
        env_map_free(&env);
        control_conn_do_oom_close(conn);
        return true;
    }

    size_t reply_size = 1 + sizeof(size_t) + dc23_data_size;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        env_map_free(&env);
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_ALLENV;
    memcpy(reply + 1, &dc23_data_size, sizeof(dc23_data_size));
    size_t pos = 1 + sizeof(size_t);
    for (const char **p = env.dc23_env_list; p != nullptr && *p != nullptr; p++) {
        size_t l = strlen(*p) + 1;
        memcpy(reply + pos, *p, l);
        pos += l;
    }
    env_map_free(&env);

    return queue_packet_copy(conn, reply, (unsigned)reply_size);
}

static bool dc23_task_listenenv(dc23_cmd_link_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->dc23_chklen = 0;

    if (!conn->env_listener_registered) {
        if (!environment_add_listener(&dc23_main_env, &conn->dc23_env_watcher)) {
            /* Returning false makes the dispatcher drop the connection, which the client
             * cannot tell from a transport failure; answer with the OOM reply instead. */
            control_conn_do_oom_close(conn);
            return true;
        }
        conn->env_listener_registered = true;
    }

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool dc23_task_set_trigger(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_handle_t dc23_handle;
    dinit_trigger_val_t dc23_trigger_val;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1, sizeof(dc23_handle));
    cpbuffer_extract(&conn->rbuf, &dc23_trigger_val, 1 + sizeof(dc23_handle), sizeof(dc23_trigger_val));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr || service_record_get_type(dc23_service) != ST_TRIGGERED) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    dc23_triggered_unit_t *dc23_tservice = (dc23_triggered_unit_t *)dc23_service;
    triggered_service_set_trigger(dc23_tservice, dc23_trigger_val != 0);
    service_set_process_queues(conn->dc23_services);

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool dc23_task_catlog(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    unsigned char flags = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 2, sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    dc23_unit_type_t type = service_record_get_type(dc23_service);
    if (type != ST_PROCESS && type != ST_BGPROCESS && type != ST_SCRIPTED) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    dc23_task_base_t *bps = (dc23_task_base_t *)dc23_service;
    if (base_process_service_get_log_mode(bps) != LT_BUFFER) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    const char *dc23_bufaddr;
    unsigned dc23_buflen;
    base_process_service_get_log_buffer(bps, &dc23_bufaddr, &dc23_buflen);

    size_t reply_size = 2 + sizeof(dc23_buflen) + dc23_buflen;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_SERVICE_LOG;
    reply[1] = 0; /* flags; reserved for future use */
    memcpy(reply + 2, &dc23_buflen, sizeof(dc23_buflen));
    memcpy(reply + 2 + sizeof(dc23_buflen), dc23_bufaddr, dc23_buflen);

    bool ok = queue_packet_copy(conn, reply, (unsigned)reply_size);
    if ((flags & 1) != 0) {
        base_process_service_clear_log_buffer(bps);
    }
    return ok;
}

static bool dc23_task_signal(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 1 + sizeof(dinit_sig_num_t) + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    dinit_sig_num_t dc23_sig_num;
    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_sig_num, 1, sizeof(dc23_sig_num));
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 1 + sizeof(dc23_sig_num), sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    pid_t spid = service_record_get_pid(dc23_service);
    if (spid == -1 || spid == 0) {
        char nak[1] = { (char)CP_RPLY_SIGNAL_NOPID };
        return queue_packet_copy(conn, nak, 1);
    }

    if (dc23_bp_sys.kill(spid, dc23_sig_num) != 0) {
        if (errno == EINVAL) {
            dc23_log_parts(DLOG_ERROR, "Requested signal not in valid signal range.", nullptr);
            char nak[1] = { (char)CP_RPLY_SIGNAL_BADSIG };
            return queue_packet_copy(conn, nak, 1);
        }
        dc23_log_parts(DLOG_ERROR, "Error sending signal to process: ", strerror(errno), nullptr);
        char nak[1] = { (char)CP_RPLY_SIGNAL_KILLERR };
        return queue_packet_copy(conn, nak, 1);
    }

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool dc23_task_query_dsc_dir(dc23_cmd_link_t *conn)
{
    const unsigned dc23_pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < dc23_pkt_size) {
        conn->dc23_chklen = dc23_pkt_size;
        return true;
    }

    bool dc23_spare_ok = (cpbuffer_char_at(&conn->rbuf, 1) == 0);
    dinit_handle_t dc23_handle;
    cpbuffer_extract(&conn->rbuf, &dc23_handle, 2, sizeof(dc23_handle));
    cpbuffer_consume(&conn->rbuf, dc23_pkt_size);
    conn->dc23_chklen = 0;

    dc23_unit_entry_t *dc23_service = dc23_find_unit_for_key(conn, dc23_handle);
    if (dc23_service == nullptr || !dc23_spare_ok) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    /* Not every record has a description directory (a service can come from a file, and the
     * field is only set by the directory loader), so strlen() on it is not safe: gcc's
     * -fanalyzer flagged exactly this line. Reply with an empty path instead of crashing. */
    const char *sdir_const = dc23_service->dc23_unit_dsc_dir;
    const char *sdir = (sdir_const != nullptr) ? sdir_const : "";
    uint32_t dc23_sdir_len = (uint32_t)strlen(sdir);
    size_t reply_size = 1 + sizeof(uint32_t) + dc23_sdir_len;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_SVCDSCDIR;
    memcpy(reply + 1, &dc23_sdir_len, sizeof(dc23_sdir_len));
    memcpy(reply + 1 + sizeof(dc23_sdir_len), sdir, dc23_sdir_len);

    return queue_packet_copy(conn, reply, (unsigned)reply_size);
}

static bool dc23_query_load_mech(dc23_cmd_link_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->dc23_chklen = 0;

    if (service_set_get_set_type_id(conn->dc23_services) == SSET_TYPE_DIRLOAD) {
        dc23_dirscan_unit_set_t *dss = (dc23_dirscan_unit_set_t *)conn->dc23_services;

        size_t size = 2 + 2 * sizeof(uint32_t);
        char *pkt = (char *)malloc(size);
        if (pkt == nullptr) {
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt[0] = (char)CP_RPLY_LOADER_MECH;
        pkt[1] = (char)SSET_TYPE_DIRLOAD;

        uint32_t sdirs = (uint32_t)dirload_service_set_get_service_dir_count(dss);
        memcpy(pkt + 2 + sizeof(uint32_t), &sdirs, sizeof(sdirs));

        /* Daemon current working directory. */
        char *cwd = getcwd(nullptr, 0);
        uint32_t dc23_wd_len = cwd ? (uint32_t)strlen(cwd) : 0;
        /* Two additions on a size_t that later becomes a 32-bit protocol length: check both,
         * and check the 32-bit narrowing below, since a truncated length would hand the client a
         * packet whose header disagrees with its payload. */
        size_t dc23_new_size;
        if (!dinit_checked_add(size, sizeof(uint32_t), &dc23_new_size)
                || !dinit_checked_add(dc23_new_size, dc23_wd_len, &dc23_new_size)
                || dc23_new_size > UINT32_MAX) {
            free(cwd);
            free(pkt);
            return false;
        }
        char *npkt = realloc(pkt, dc23_new_size);
        if (npkt == nullptr) {
            free(cwd);
            free(pkt);
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt = npkt;
        memcpy(pkt + size, &dc23_wd_len, sizeof(dc23_wd_len));
        if (cwd != nullptr) {
            memcpy(pkt + size + sizeof(dc23_wd_len), cwd, dc23_wd_len);
        }
        free(cwd);
        size = dc23_new_size;

        for (uint32_t i = 0; i < sdirs; i++) {
            const char *sdir = dirload_service_set_get_service_dir(dss, (int)i);
            uint32_t dlen = (uint32_t)strlen(sdir);
            if (!dinit_checked_add(size, sizeof(uint32_t), &dc23_new_size)
                    || !dinit_checked_add(dc23_new_size, dlen, &dc23_new_size)
                    || dc23_new_size > UINT32_MAX) {
                free(pkt);
                return false;
            }
            npkt = realloc(pkt, dc23_new_size);
            if (npkt == nullptr) {
                free(pkt);
                control_conn_do_oom_close(conn);
                return true;
            }
            pkt = npkt;
            memcpy(pkt + size, &dlen, sizeof(dlen));
            memcpy(pkt + size + sizeof(dlen), sdir, dlen);
            size = dc23_new_size;
        }

        uint32_t fsize = (uint32_t)size;
        memcpy(pkt + 2, &fsize, sizeof(fsize));

        bool ok = queue_packet_copy(conn, pkt, (unsigned)size);
        free(pkt);
        return ok;
    }

    char nak[1] = { (char)CP_RPLY_NAK };
    return queue_packet_copy(conn, nak, 1);
}
