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
static const uint16_t min_compat_version = 1;
static const uint16_t cp_version = DINIT_CP_VERSION;

/* Status buffer sizes matching the original protocol. */
/* STATUS_BUFFER_SIZE / 5 / 6 now live in control.h: the client reads these layouts off the
 * socket, so the daemon and dinitctl must not be able to disagree about them. */

/* We reserve handle 0 to mean "no handle" in this implementation. */
#define BAD_SERVICE_HANDLE ((dinit_handle_t)0)

/* Forward declarations for internal helpers. */
static bool queue_packet_copy(control_conn_t *conn, const char *pkt, unsigned size);
static dinit_handle_t allocate_service_handle(control_conn_t *conn, service_record_t *record);
static service_record_t *find_service_for_key(control_conn_t *conn, dinit_handle_t key);
static void close_service_handle(control_conn_t *conn, dinit_handle_t key);
static size_t count_handles_for_service(const control_conn_t *conn, const service_record_t *svc);
static bool is_valid_shutdown_type(shutdown_type_t t);
static bool is_valid_control_dep_type(int t);
static bool control_validate_service_name(const char *name);
/* Three outcomes, because two were not enough: an allocation failure inside the walk is not a
 * cycle, and reporting it as one told the client its dependency was refused. */
typedef enum cycle_check {
    CYCLE_NONE,
    CYCLE_FOUND,
    CYCLE_OOM
} cycle_check_t;

static cycle_check_t would_create_cycle(service_record_t *start, service_record_t *target);
static void fill_status_buffer(char *buffer, service_record_t *service);
static void fill_status_buffer5(char *buffer, service_record_t *service);
static void fill_status_buffer6(char *buffer, service_record_t *service);
static char get_stop_reason_code(service_record_t *service);
static proc_status_t get_service_exit_status(service_record_t *service);

/* Per-packet handlers. */
static bool process_packet(control_conn_t *conn);
static bool process_find_load(control_conn_t *conn, cp_cmd_t pktType);
static bool process_close_handle(control_conn_t *conn);
static bool process_start_stop(control_conn_t *conn, cp_cmd_t pktType);
static bool process_unpin_service(control_conn_t *conn);
static bool process_unload_service(control_conn_t *conn);
static bool process_reload_service(control_conn_t *conn);
static bool check_dependents(control_conn_t *conn, service_record_t *service, bool *had_dependents);
static bool list_services(control_conn_t *conn);
static bool list_services5(control_conn_t *conn);
static bool process_service_status(control_conn_t *conn);
static bool process_service_status5(control_conn_t *conn);
static bool process_service_status6(control_conn_t *conn);
static bool add_service_dep(control_conn_t *conn, bool do_enable, bool with_status_response);
static bool rm_service_dep(control_conn_t *conn, bool with_status_resp);
static bool process_query_name(control_conn_t *conn);
static bool process_setenv(control_conn_t *conn);
static bool process_getallenv(control_conn_t *conn);
static bool process_listenenv(control_conn_t *conn);
static bool process_set_trigger(control_conn_t *conn);
static bool process_catlog(control_conn_t *conn);
static bool process_signal(control_conn_t *conn);
static bool process_query_dsc_dir(control_conn_t *conn);
static bool process_shutdown(control_conn_t *conn);
static bool query_load_mech(control_conn_t *conn);

/* Globals declared in control.h. */
control_conn_t *rollback_handler_conn = nullptr;

/* Head of the list of live control connections. */
static control_conn_t *conn_list = nullptr;
extern int active_control_conns;  /* defined in the main dinit translation unit */

/* --------------------------------------------------------------------------
 * Packet queue helpers
 * -------------------------------------------------------------------------- */

/* Report an allocation failure the way the protocol does: CP_RPLY_OOM, then close. The request
 * is consumed here so the caller can return "handled" and let the reply reach the wire; returning
 * a handler failure instead would tear the connection down before the OOM byte is flushed, and
 * the client would read that as a transport error rather than as the resource exhaustion it is. */
static bool ctl_reply_oom(control_conn_t *conn, unsigned pkt_size)
{
    control_conn_do_oom_close(conn);
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;
    return true;
}

/* OUTBUF_LIMIT bounds what can be queued for a reader that is not draining. It already stops
 * the READ watcher, so requests stop arriving, but notifications are generated by the daemon
 * rather than requested by the client: they keep arriving asynchronously and would keep
 * appending past the limit, so a subscription to a busy service set becomes unbounded daemon
 * memory. There is nothing to refuse them with - the client has no call outstanding that a NAK
 * could answer - so the connection is what gives: delivery stops here, the queue is flushed, and
 * the client sees EOF and knows it missed events instead of quietly losing them to a buffer that
 * keeps growing. */
static bool outbuf_overflowed(control_conn_t *conn)
{
    if (conn->outbuf_size < OUTBUF_LIMIT) {
        return false;
    }
    conn->bad_conn_close = true;
    return true;
}

/* Queue (or write) a packet. *delivered, when given, says whether the bytes are on their way:
 * written out in full by the immediate attempt, or appended to the queue. It is false on the two
 * paths that lose them - a write error, and an allocation failure. The distinction matters only
 * for the OOM indicator, whose fallback in control_conn_send_data() must not be suppressed by a
 * packet that was never queued. */
static bool queue_packet_copy_ex(control_conn_t *conn, const char *pkt, unsigned size,
        bool *delivered)
{
    bool was_empty = dlist_is_empty(&conn->outbuf);
    if (delivered != nullptr) *delivered = false;

    /* If the queue is empty, try to write the packet immediately. */
    if (was_empty) {
        ssize_t wr = bp_sys.write(conn->fd, pkt, size);
        if (wr < 0) {
            if (errno == EPIPE) {
                return false;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                log_parts(DLOG_WARN, "Error writing to control connection: ", strerror(errno), nullptr);
                return false;
            }
            /* EAGAIN/EWOULDBLOCK/EINTR: fall through to queue the packet. */
        }
        else if (wr > 0) {
            if ((unsigned)wr == size) {
                if (delivered != nullptr) *delivered = true;
                return true;
            }
            pkt += wr;
            size -= (unsigned)wr;
        }
    }

    _cleanup_free_ outbuf_packet_t *op = (outbuf_packet_t *)malloc(sizeof(outbuf_packet_t));
    if (op == nullptr || (op->data = (char *)malloc(size)) == nullptr) {
        conn->bad_conn_close = true;
        conn->oom_close = true;
        return was_empty ? false : true;
    }
    memcpy(op->data, pkt, size);
    op->size = size;
    op->sent = 0;
    dlist_node_init(&op->link);
    dlist_append(&conn->outbuf, op, offsetof(outbuf_packet_t, link));
    conn->outbuf_size += size;
    op = nullptr;   /* ownership transferred to conn->outbuf */
    if (delivered != nullptr) *delivered = true;
    return true;
}

static bool queue_packet_copy(control_conn_t *conn, const char *pkt, unsigned size)
{
    return queue_packet_copy_ex(conn, pkt, size, nullptr);
}

void control_conn_do_oom_close(control_conn_t *conn)
{
    conn->oom_close = true;
    conn->bad_conn_close = true;
    char oom_pkt[] = { (char)CP_RPLY_OOM };
    /* Queueing can itself fail (this whole path is running out of memory); the write path then
     * falls back to emitting the single indicator byte directly, which it decides on
     * 'oom_replied'. queue_packet_copy() cannot be asked: it reports success when it fails to
     * allocate but the queue was already non-empty, so taking its return value here marked the
     * reply as sent when it had been dropped, and the fallback in control_conn_send_data() -
     * gated on !oom_replied - never ran, leaving the client with a truncated stream and no
     * explanation. Ask for the delivery result instead. */
    bool delivered = false;
    queue_packet_copy_ex(conn, oom_pkt, 1, &delivered);
    conn->oom_replied = delivered;
    control_conn_set_watches(conn);
}

/* --------------------------------------------------------------------------
 * Service handle management
 * -------------------------------------------------------------------------- */

static size_t count_handles_for_service(const control_conn_t *conn, const service_record_t *svc)
{
    size_t count = 0;
    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].service == svc) {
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
static size_t count_handles_all_conns(const service_record_t *svc)
{
    size_t total = 0;
    for (const control_conn_t *conn = conn_list; conn != nullptr; conn = conn->next_tracked) {
        total += count_handles_for_service(conn, svc);
    }
    return total;
}

/* True when `conn` holds at least one handle to `svc` and no OTHER connection holds any handle
 * to it. A connection may hold several handles to the same record (each LOADSERVICE/FINDSERVICE
 * grants a fresh handle so that CLOSEHANDLE is per-handle, as in upstream's multimap); that is
 * still a single client holding the record, and unload drops all of them together. Guards pair
 * this with service_record_has_lone_ref(), which requires the sole registered listener on the
 * record (i.e. no other connection watching it either). */
bool control_conn_is_only_holder(control_conn_t *conn, service_record_t *svc)
{
    size_t own = count_handles_for_service(conn, svc);
    return own > 0 && count_handles_all_conns(svc) == own;
}

/* Verify the invariants the handle users rely on, connection by connection:
 *  - service_keys and key_services are two directions of the same bijection of handles
 *    (each handle appears exactly once in each map and names the same record);
 *  - a record has this connection's listener registered if and only if the connection holds
 *    at least one handle to that record.
 * Several handles for one record on one connection is valid (see allocate_service_handle).
 * Exposed for the unit tests, so that a change to handle allocation shows up as a failed case
 * instead of silently changing what unload and reload mean. */
bool control_check_handle_invariants(void)
{
    for (control_conn_t *conn = conn_list; conn != nullptr; conn = conn->next_tracked) {
        if (conn->service_keys_count != conn->key_services_count) {
            log_simple(DLOG_ERROR, "control: handle maps have different sizes");
            return false;
        }

        for (size_t i = 0; i < conn->key_services_count; i++) {
            dinit_handle_t handle = conn->key_services[i].handle;
            service_record_t *svc = conn->key_services[i].service;
            size_t forward_seen = 0;
            size_t reverse_seen = 0;
            for (size_t j = 0; j < conn->key_services_count; j++) {
                if (conn->key_services[j].handle == handle) reverse_seen++;
            }
            for (size_t j = 0; j < conn->service_keys_count; j++) {
                if (conn->service_keys[j].handle == handle) {
                    forward_seen++;
                    if (conn->service_keys[j].service != svc) {
                        log_simple(DLOG_ERROR, "control: handle maps disagree about the record");
                        return false;
                    }
                }
            }
            if (reverse_seen != 1 || forward_seen != 1) {
                log_simple(DLOG_ERROR, "control: handle entry is duplicated or has no unique partner");
                return false;
            }
        }

        for (size_t i = 0; i < conn->service_keys_count; i++) {
            service_record_t *svc = conn->service_keys[i].service;
            if (!service_record_has_listener(svc, &conn->service_listener)) {
                log_simple(DLOG_ERROR,
                        "control: connection holds a handle but is not registered as a listener");
                return false;
            }
        }

        /* Also the reverse direction: no stale listener left behind after the last handle went. */
        if (conn->services != nullptr) {
            for (size_t i = 0; i < conn->services->records_count; i++) {
                service_record_t *rec = conn->services->records[i];
                bool has_handle = count_handles_for_service(conn, rec) > 0;
                bool has_listener = service_record_has_listener(rec, &conn->service_listener);
                if (has_handle != has_listener) {
                    log_simple(DLOG_ERROR,
                            "control: listener registration and held handles disagree");
                    return false;
                }
            }
        }
    }

    return true;
}

static dinit_handle_t allocate_service_handle(control_conn_t *conn, service_record_t *record)
{
    bool have_service = false;
    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].service == record) {
            have_service = true;
            break;
        }
    }

    if (!have_service) {
        if (!service_record_add_listener(record, &conn->service_listener)) {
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
            if (conn->key_services[i].handle == candidate) {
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
            service_record_remove_listener(record, &conn->service_listener);
        }
        return BAD_SERVICE_HANDLE;
    }

    conn->service_keys[conn->service_keys_count++] = (service_key_entry_t){ record, candidate };
    conn->key_services[conn->key_services_count++] = (key_service_entry_t){ candidate, record };
    return candidate;
}

static service_record_t *find_service_for_key(control_conn_t *conn, dinit_handle_t key)
{
    if (key == BAD_SERVICE_HANDLE) {
        return nullptr;
    }
    for (size_t i = 0; i < conn->key_services_count; i++) {
        if (conn->key_services[i].handle == key) {
            return conn->key_services[i].service;
        }
    }
    return nullptr;
}

static void close_service_handle(control_conn_t *conn, dinit_handle_t key)
{
    service_record_t *record = nullptr;
    size_t ki;
    for (ki = 0; ki < conn->key_services_count; ki++) {
        if (conn->key_services[ki].handle == key) {
            record = conn->key_services[ki].service;
            conn->key_services[ki] = conn->key_services[--conn->key_services_count];
            break;
        }
    }
    if (record == nullptr) {
        return;
    }

    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].service == record && conn->service_keys[i].handle == key) {
            conn->service_keys[i] = conn->service_keys[--conn->service_keys_count];
            break;
        }
    }

    /* NB: closing a handle must not release a service reference.  Upstream only
     * drops the listener; references are held by starts (service_record_require)
     * and are released by stop/unload.  Releasing here used to tear down
     * services that the client had merely queried or triggered. */
    if (count_handles_for_service(conn, record) == 0) {
        service_record_remove_listener(record, &conn->service_listener);
    }
}

/* A reload replaced one record with another. Every handle for the old record now names the new
 * one: the alternative is a handle that resolves to a record the loader destroyed, which any
 * later command on that connection would dereference. The listener registration moves with the
 * handles, because a connection only has one and it was attached to the old record. */
void control_conn_replace_service(service_record_t *old_rec, service_record_t *new_rec)
{
    if (old_rec == nullptr || new_rec == nullptr || old_rec == new_rec) return;

    for (control_conn_t *conn = conn_list; conn != nullptr; conn = conn->next_tracked) {
        bool had_handles = false;
        for (size_t i = 0; i < conn->key_services_count; i++) {
            if (conn->key_services[i].service == old_rec) {
                conn->key_services[i].service = new_rec;
                had_handles = true;
            }
        }
        for (size_t i = 0; i < conn->service_keys_count; i++) {
            if (conn->service_keys[i].service == old_rec) {
                conn->service_keys[i].service = new_rec;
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
            if (!service_record_add_listener(new_rec, &conn->service_listener)) {
                control_conn_do_oom_close(conn);
                continue;
            }
            service_record_remove_listener(old_rec, &conn->service_listener);
        }
    }
}

static void release_all_handles(control_conn_t *conn)
{
    while (conn->key_services_count > 0) {
        close_service_handle(conn, conn->key_services[0].handle);
    }
}

/* --------------------------------------------------------------------------
 * Listener callbacks
 * -------------------------------------------------------------------------- */

void control_conn_service_event(service_listener_t *listener, service_record_t *service,
        service_event_t event)
{
    control_conn_t *conn = (control_conn_t *)listener;

    for (size_t i = 0; i < conn->service_keys_count; i++) {
        if (conn->service_keys[i].service != service) {
            continue;
        }

        dinit_handle_t key = conn->service_keys[i].handle;

        if (outbuf_overflowed(conn)) {
            return;
        }

        /* Two notification packets are sent for each event: the v5 variant and the original
         * one. Upstream sends both unconditionally "for backwards compatibility", with the
         * v5 packet first so that a client waiting for an event sees the richer one first. */
        char pkt5[3 + sizeof(key) + STATUS_BUFFER5_SIZE];
        pkt5[0] = (char)CP_INFO_SERVICEEVENT5;
        pkt5[1] = (char)sizeof(pkt5);
        memcpy(pkt5 + 2, &key, sizeof(key));
        pkt5[2 + sizeof(key)] = (char)event;
        fill_status_buffer5(pkt5 + 3 + sizeof(key), service);
        if (!queue_packet_copy(conn, pkt5, sizeof(pkt5))) {
            control_conn_do_oom_close(conn);
            return;
        }

        char pkt[3 + sizeof(key) + STATUS_BUFFER_SIZE];
        pkt[0] = (char)CP_INFO_SERVICEEVENT;
        pkt[1] = (char)sizeof(pkt);
        memcpy(pkt + 2, &key, sizeof(key));
        pkt[2 + sizeof(key)] = (char)event;
        fill_status_buffer(pkt + 3 + sizeof(key), service);
        if (!queue_packet_copy(conn, pkt, sizeof(pkt))) {
            control_conn_do_oom_close(conn);
            return;
        }
    }

    control_conn_set_watches(conn);
}

void control_conn_environ_event(env_listener_t *listener, [[maybe_unused]] environment_t *env,
        const char *var_and_val, bool overridden)
{
    /* env_listener is not the first member of control_conn_t (service_listener is), so the
     * listener pointer has to be adjusted back to the containing object. */
    control_conn_t *conn = (control_conn_t *)((char *)listener - offsetof(control_conn_t,
            env_listener));

    size_t len = strlen(var_and_val) + 1;
    if (len > UINT16_MAX) {
        /* The length field is 16 bits wide. A value that does not fit cannot be described at
         * all, and cutting it short would drop the terminating NUL that the reader uses to find
         * the end of the value -- so the reader would reject the rest of the stream. Dropping
         * the event loses one notification; truncating it breaks the whole subscription. */
        return;
    }
    unsigned pktsize = 3 + sizeof(dinit_envvar_len_t) + (unsigned)len;

    if (outbuf_overflowed(conn)) {
        return;
    }

    char *pkt = (char *)malloc(pktsize);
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
    pkt[2] = overridden ? 1 : 0;
    dinit_envvar_len_t ln = (dinit_envvar_len_t)len;
    memcpy(pkt + 3, &ln, sizeof(ln));
    memcpy(pkt + 3 + sizeof(ln), var_and_val, len);

    bool ok = queue_packet_copy(conn, pkt, pktsize);
    free(pkt);
    if (!ok) {
        control_conn_do_oom_close(conn);
    }
    control_conn_set_watches(conn);
}

/* --------------------------------------------------------------------------
 * Connection creation / destruction
 * -------------------------------------------------------------------------- */

control_conn_t *control_conn_create(dinit_event_loop_t *loop, service_set_t *services_p, int fd)
{
    control_conn_t *conn = (control_conn_t *)malloc(sizeof(control_conn_t));
    if (conn == nullptr) {
        return nullptr;
    }
    memset(conn, 0, sizeof(*conn));

    conn->fd = fd;
    conn->loop = loop;
    conn->services = services_p;
    conn->next_handle = 1;
    conn->fd_watcher = DINIT_WATCHER_INVALID;
    dlist_init(&conn->outbuf);

    if (!cpbuffer_init(&conn->rbuf, 4096)) {
        free(conn);
        return nullptr;
    }

    conn->service_listener.service_event = control_conn_service_event;
    conn->env_listener.environ_event = control_conn_environ_event;

    /* A reload may replace a service record; the loader asks this layer to move the handles
     * across before the old record goes away. Registered here rather than in a separate init
     * because every connection depends on it, and it is idempotent. */
    service_set_replace_notify(control_conn_replace_service);

    conn->fd_watcher = dinit_event_loop_add_fd(loop, fd, DINIT_EV_READ, control_conn_cb, conn);
    if (conn->fd_watcher == DINIT_WATCHER_INVALID) {
        cpbuffer_free(&conn->rbuf);
        free(conn);
        return nullptr;
    }

    conn->next_tracked = conn_list;
    conn_list = conn;

    active_control_conns++;
    return conn;
}

void control_conn_close_all(void)
{
    for (control_conn_t *c = conn_list; c != nullptr; c = c->next_tracked) {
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

void control_conn_free(control_conn_t *conn)
{
    if (conn == nullptr) {
        return;
    }

    /* Unlink from the live-connection list. */
    if (conn_list == conn) {
        conn_list = conn->next_tracked;
    }
    else {
        for (control_conn_t *c = conn_list; c != nullptr; c = c->next_tracked) {
            if (c->next_tracked == conn) {
                c->next_tracked = conn->next_tracked;
                break;
            }
        }
    }

    if (conn->env_listener_registered) {
        environment_remove_listener(&main_env, &conn->env_listener);
        conn->env_listener_registered = false;
    }

    release_all_handles(conn);

    if (conn->fd_watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(conn->loop, conn->fd_watcher);
        close(conn->fd);
        conn->fd_watcher = DINIT_WATCHER_INVALID;
    }

    outbuf_packet_t *pkt;
    while ((pkt = (outbuf_packet_t *)dlist_pop_front(&conn->outbuf,
            offsetof(outbuf_packet_t, link))) != nullptr) {
        free(pkt->data);
        free(pkt);
    }

    free(conn->key_services);
    free(conn->service_keys);
    cpbuffer_free(&conn->rbuf);
    free(conn);
    active_control_conns--;
}

/* --------------------------------------------------------------------------
 * Watch management
 * -------------------------------------------------------------------------- */

void control_conn_set_watches(control_conn_t *conn)
{
    unsigned watch_flags = 0;
    if (!conn->bad_conn_close && conn->outbuf_size < OUTBUF_LIMIT) {
        watch_flags |= DINIT_EV_READ;
    }
    if (!dlist_is_empty(&conn->outbuf) || conn->bad_conn_close) {
        watch_flags |= DINIT_EV_WRITE;
    }
    if (watch_flags == 0) {
        dinit_event_loop_disable_fd(conn->loop, conn->fd_watcher);
    }
    else {
        dinit_event_loop_enable_fd(conn->loop, conn->fd_watcher, watch_flags);
    }
}

/* --------------------------------------------------------------------------
 * Send data
 * -------------------------------------------------------------------------- */

bool control_conn_send_data(control_conn_t *conn)
{
    if (dlist_is_empty(&conn->outbuf) && conn->bad_conn_close) {
        if (conn->oom_close && !conn->oom_replied) {
            char oom_pkt[] = { (char)CP_RPLY_OOM };
            (void)bp_sys.write(conn->fd, oom_pkt, 1);
        }
        return true;
    }

    while (!dlist_is_empty(&conn->outbuf)) {
        outbuf_packet_t *pkt = (outbuf_packet_t *)conn->outbuf.first;
        unsigned remaining = pkt->size - pkt->sent;
        ssize_t written = bp_sys.write(conn->fd, pkt->data + pkt->sent, remaining);
        if (written < 0) {
            if (errno == EPIPE) {
                return true;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return false;
            }
            log_parts(DLOG_ERROR, "Error writing to control connection: ", strerror(errno), nullptr);
            return true;
        }

        pkt->sent += (unsigned)written;
        if (pkt->sent == pkt->size) {
            conn->outbuf_size -= pkt->size;
            dlist_unlink(&conn->outbuf, pkt, offsetof(outbuf_packet_t, link));
            free(pkt->data);
            free(pkt);
        }

        if (conn->oom_close) {
            /* Stay active to try to send the OOM indicator next time. */
            return false;
        }
        if (dlist_is_empty(&conn->outbuf) && conn->bad_conn_close) {
            return true;
        }
    }

    return false;
}

/* --------------------------------------------------------------------------
 * Receive data
 * -------------------------------------------------------------------------- */

bool control_conn_data_ready(control_conn_t *conn)
{
    int r = cpbuffer_fill(&conn->rbuf, conn->fd);

    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return false;
        }
        if (errno != ECONNRESET) {
            log_parts(DLOG_WARN, "Error reading from control connection: ", strerror(errno), nullptr);
        }
        return true;
    }

    if (r == 0) {
        return true;
    }

    while (!conn->bad_conn_close && conn->rbuf.length >= conn->chklen) {
        if (!process_packet(conn) || conn->bad_conn_close) {
            /* An out-of-memory abort still owes the client a reply: report that instead of
             * dropping the connection, which leaves the caller with nothing to print. The
             * write path closes the connection once the reply has been flushed. */
            if (conn->oom_close && !conn->oom_replied) {
                return false;
            }
            return true;
        }
        if (conn->chklen < 1) {
            conn->chklen = 1;
        }
    }

    if (conn->rbuf.length == conn->rbuf.capacity) {
        log_parts(DLOG_WARN, "Received too-large control packet; dropping connection", nullptr);
        conn->bad_conn_close = true;
    }

    return false;
}

/* --------------------------------------------------------------------------
 * Event-loop callback
 * -------------------------------------------------------------------------- */

dinit_rearm_t control_conn_cb([[maybe_unused]] int fd, unsigned revents, void *user)
{
    control_conn_t *conn = (control_conn_t *)user;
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

static bool process_packet(control_conn_t *conn)
{
    conn->chklen = 0;

    if (conn->rbuf.length < 1) {
        conn->chklen = 1;
        return true;
    }

    unsigned char pkt_type = (unsigned char)cpbuffer_char_at(&conn->rbuf, 0);

    if (cp_cmd_is_info(pkt_type)) {
        if (conn->rbuf.length < 2) {
            conn->chklen = 2;
            return true;
        }
        unsigned pkt_len = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
        if (conn->rbuf.length < pkt_len) {
            conn->chklen = pkt_len;
            return true;
        }
        char nak[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_len);
        return true;
    }

    /* The command byte arrives from the socket: any value at all. Converting a value that is
     * outside the enumeration's range to the enumeration type is unspecified behaviour, and the
     * analyzer refuses the cast for exactly that reason (EnumCastOutOfRange). Reject the
     * out-of-range byte with the same reply the switch's default arm gives, so that whatever the
     * switch sees is a real enumerator -- including a value from a newer protocol version, which
     * still lands in the default arm and gets BADREQ. */
    cp_cmd_t cmd;
    if (pkt_type > (unsigned char)CP_CMD_REM_DEP_V7) goto bad_request;
    cmd = (cp_cmd_t)pkt_type;
    bool ok;

    switch (cmd) {
    case CP_CMD_QUERYVERSION:
    {
        conn->proto_version = cp_version;
        char reply[] = { (char)CP_RPLY_CPVERSION, 0, 0, 0, 0 };
        memcpy(reply + 1, &min_compat_version, 2);
        memcpy(reply + 3, &cp_version, 2);
        ok = queue_packet_copy(conn, reply, sizeof(reply));
        cpbuffer_consume(&conn->rbuf, 1);
        break;
    }
    case CP_CMD_FINDSERVICE:
    case CP_CMD_LOADSERVICE:
        ok = process_find_load(conn, cmd);
        break;
    case CP_CMD_CLOSEHANDLE:
        ok = process_close_handle(conn);
        break;
    case CP_CMD_STARTSERVICE:
    case CP_CMD_STOPSERVICE:
    case CP_CMD_WAKESERVICE:
    case CP_CMD_RELEASESERVICE:
        ok = process_start_stop(conn, cmd);
        break;
    case CP_CMD_UNPINSERVICE:
        ok = process_unpin_service(conn);
        break;
    case CP_CMD_UNLOADSERVICE:
        ok = process_unload_service(conn);
        break;
    case CP_CMD_RELOADSERVICE:
        ok = process_reload_service(conn);
        break;
    case CP_CMD_SHUTDOWN:
        ok = process_shutdown(conn);
        break;
    case CP_CMD_LISTSERVICES:
        ok = list_services(conn);
        break;
    case CP_CMD_LISTSERVICES5:
        ok = list_services5(conn);
        break;
    case CP_CMD_SERVICESTATUS:
        ok = process_service_status(conn);
        break;
    case CP_CMD_SERVICESTATUS5:
        ok = process_service_status5(conn);
        break;
    case CP_CMD_SERVICESTATUS6:
        ok = process_service_status6(conn);
        break;
    case CP_CMD_ADD_DEP:
        ok = add_service_dep(conn, false, false);
        break;
    case CP_CMD_REM_DEP:
        ok = rm_service_dep(conn, false);
        break;
    case CP_CMD_REM_DEP_V7:
        ok = rm_service_dep(conn, true);
        break;
    case CP_CMD_QUERY_LOAD_MECH:
        ok = query_load_mech(conn);
        break;
    case CP_CMD_ENABLESERVICE:
        ok = add_service_dep(conn, true, false);
        break;
    case CP_CMD_ENABLE_SERVICE_V7:
        ok = add_service_dep(conn, true, true);
        break;
    case CP_CMD_QUERYSERVICENAME:
        ok = process_query_name(conn);
        break;
    case CP_CMD_SETENV:
        ok = process_setenv(conn);
        break;
    case CP_CMD_GETALLENV:
        ok = process_getallenv(conn);
        break;
    case CP_CMD_LISTENENV:
        ok = process_listenenv(conn);
        break;
    case CP_CMD_SETTRIGGER:
        ok = process_set_trigger(conn);
        break;
    case CP_CMD_CATLOG:
        ok = process_catlog(conn);
        break;
    case CP_CMD_SIGNAL:
        ok = process_signal(conn);
        break;
    case CP_CMD_QUERYSERVICEDSCDIR:
        ok = process_query_dsc_dir(conn);
        break;
    default:
    bad_request:
    {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        ok = queue_packet_copy(conn, bad, 1);
        conn->bad_conn_close = true;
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

static bool is_valid_shutdown_type(shutdown_type_t t)
{
    return t == SDT_REMAIN || t == SDT_HALT || t == SDT_POWEROFF
            || t == SDT_REBOOT || t == SDT_SOFTREBOOT || t == SDT_KEXEC;
}

static bool is_valid_control_dep_type(int t)
{
    return t == DT_MILESTONE || t == DT_REGULAR || t == DT_WAITS_FOR;
}

/* Validate a service name as received over the control protocol. Keep this in step with
 * validate_service_name() (load-service.h) and with upstream's control.cc: non-empty and not
 * starting with '.' or '@'. Upstream's documented charset loop is unreachable dead code, so
 * upstream actually accepts any other characters, including '/' (relative service description
 * paths) and '=' (literal service names), and its control protocol forwards them to the loader.
 * Restricting them here made names that the loader can legitimately resolve - e.g.
 * "custom/worker" or "worker=blue" - un-loadable over the control protocol with BADREQ. */
static bool control_validate_service_name(const char *name)
{
    return name[0] != '\0' && name[0] != '.' && name[0] != '@';
}

static char get_stop_reason_code(service_record_t *service)
{
    stopped_reason_t reason = service->stop_reason;
    if (reason == SRD_TERMINATED_FAILED) {
        reason = SRD_TERMINATED;
    }
    return (char)reason;
}

static proc_status_t get_service_exit_status(service_record_t *service)
{
    service_type_t type = service_record_get_type(service);
    if (type == ST_PROCESS || type == ST_BGPROCESS || type == ST_SCRIPTED) {
        base_process_service_t *bps = (base_process_service_t *)service;
        return bps->exit_status;
    }
    proc_status_t empty;
    proc_status_init_empty(&empty);
    return empty;
}

static void fill_status_buffer(char *buffer, service_record_t *service)
{
    buffer[0] = (char)service_record_get_state(service);
    buffer[1] = (char)service_record_get_target_state(service);

    pid_t proc_pid = service_record_get_pid(service);

    char b0 = service_record_is_waiting_for_console(service) ? 1 : 0;
    b0 |= service_record_has_console(service) ? 2 : 0;
    b0 |= service_record_was_start_skipped(service) ? 4 : 0;
    b0 |= service_record_is_marked_active(service) ? 8 : 0;
    b0 |= (proc_pid != -1) ? 16 : 0;
    buffer[2] = b0;
    buffer[3] = get_stop_reason_code(service);

    buffer[4] = 0;
    buffer[5] = 0;

    if (proc_pid != -1) {
        memcpy(buffer + 6, &proc_pid, sizeof(proc_pid));
    }
    else {
        if (buffer[3] == (char)SRD_EXECFAILED) {
            base_process_service_t *bps = (base_process_service_t *)service;
            run_proc_err_t exec_err = base_process_service_get_exec_err_info(bps);
            uint16_t stage = (uint16_t)exec_err.stage;
            memcpy(buffer + 4, &stage, 2);
            memcpy(buffer + 6, &exec_err.st_errno, sizeof(int));
        }
        else {
            proc_status_t exit_status_ps = get_service_exit_status(service);
            int exit_status = proc_status_did_exit_clean(&exit_status_ps) ? 0 : -1;
            memcpy(buffer + 6, &exit_status, sizeof(int));
        }
    }
}

static void fill_status_buffer5(char *buffer, service_record_t *service)
{
    buffer[0] = (char)service_record_get_state(service);
    buffer[1] = (char)service_record_get_target_state(service);

    pid_t proc_pid = service_record_get_pid(service);

    char b0 = service_record_is_waiting_for_console(service) ? 1 : 0;
    b0 |= service_record_has_console(service) ? 2 : 0;
    b0 |= service_record_was_start_skipped(service) ? 4 : 0;
    b0 |= service_record_is_marked_active(service) ? 8 : 0;
    b0 |= (proc_pid != -1) ? 16 : 0;
    buffer[2] = b0;
    buffer[3] = get_stop_reason_code(service);

    buffer[4] = 0;
    buffer[5] = 0;

    if (proc_pid != -1) {
        memcpy(buffer + 6, &proc_pid, sizeof(proc_pid));
        unsigned remains = STATUS_BUFFER5_SIZE - (6 + sizeof(proc_pid));
        memset(buffer + 6 + sizeof(proc_pid), 0, remains);
    }
    else {
        if (buffer[3] == (char)SRD_EXECFAILED) {
            base_process_service_t *bps = (base_process_service_t *)service;
            run_proc_err_t exec_err = base_process_service_get_exec_err_info(bps);
            uint16_t stage = (uint16_t)exec_err.stage;
            memcpy(buffer + 4, &stage, 2);
            memcpy(buffer + 6, &exec_err.st_errno, sizeof(int));
            unsigned remains = STATUS_BUFFER5_SIZE - (6 + sizeof(int));
            memset(buffer + 6 + sizeof(proc_pid), 0, remains);
        }
        else {
            proc_status_t exit_status = get_service_exit_status(service);
            int xs_si_code;
            int xs_si_status;
            if (exit_status.did_exit) {
                xs_si_code = CLD_EXITED;
                xs_si_status = exit_status.exit_status;
            }
            else if (exit_status.was_signalled) {
                xs_si_code = CLD_KILLED;
                xs_si_status = exit_status.signal_num;
            }
            else {
                xs_si_code = 0;
                xs_si_status = 0;
            }
            memcpy(buffer + 6, &xs_si_code, sizeof(xs_si_code));
            memcpy(buffer + 6 + sizeof(xs_si_code), &xs_si_status, sizeof(xs_si_status));
        }
    }
}

static void fill_status_buffer6(char *buffer, service_record_t *service)
{
    fill_status_buffer5(buffer, service);
    struct timespec mod_time = service->sdf_mod_time;
    memcpy(buffer + 6 + 2 * sizeof(int), &mod_time, sizeof(mod_time));
}

static cycle_check_t would_create_cycle(service_record_t *start, service_record_t *target)
{
    _cleanup_free_ service_record_t **stack = nullptr;
    size_t scount = 0, scap = 0;
    _cleanup_free_ service_record_t **visited = nullptr;
    size_t vcount = 0, vcap = 0;
    cycle_check_t result = CYCLE_NONE;

/* Growing either array can fail, and that is a separate outcome from "this edge would close a
 * loop": the caller answers it with the protocol's out-of-memory reply, not with a NAK. */
#define PUSH(s) do { \
    if (scount == scap && \
            c23_unlikely(!c23_array_grow(stack, scap, 4))) { result = CYCLE_OOM; } \
    else { stack[scount++] = (s); } \
} while (0)

    PUSH(start);

    while (scount > 0 && result == CYCLE_NONE) {
        service_record_t *sr = stack[--scount];

        bool seen = false;
        for (size_t i = 0; i < vcount; i++) {
            if (visited[i] == sr) {
                seen = true;
                break;
            }
        }
        if (seen) {
            continue;
        }

        if (vcount == vcap &&
                c23_unlikely(!c23_array_grow(visited, vcap, 4))) {
            result = CYCLE_OOM;
            break;
        }
        visited[vcount++] = sr;

        service_dep_t **deps;
        size_t dcount;
        service_record_get_dependencies(sr, &deps, &dcount);
        for (size_t i = 0; i < dcount && result == CYCLE_NONE; i++) {
            service_record_t *dep_to = deps[i]->to;
            if (dep_to == target) {
                result = CYCLE_FOUND;
                break;
            }
            PUSH(dep_to);
        }
    }

#undef PUSH

    return result;
}

/* --------------------------------------------------------------------------
 * Per-packet handlers
 * -------------------------------------------------------------------------- */

static bool process_find_load(control_conn_t *conn, cp_cmd_t pktType)
{
    if (conn->rbuf.length < 4) {
        conn->chklen = 4;
        return true;
    }

    dinit_srvname_len_t srvname_len;
    cpbuffer_extract(&conn->rbuf, &srvname_len, 1, sizeof(srvname_len));
    if (srvname_len == 0 || srvname_len > (1024 - 3)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, 4);
        return true;
    }

    conn->chklen = srvname_len + 3;
    if (conn->rbuf.length < conn->chklen) {
        return true;
    }

    char *service_name = cpbuffer_extract_string(&conn->rbuf, 3, srvname_len);
    if (service_name == nullptr) {
        control_conn_do_oom_close(conn);
        return false;
    }

    if (!control_validate_service_name(service_name)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
            free(service_name);
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        free(service_name);
        cpbuffer_consume(&conn->rbuf, conn->chklen);
        conn->chklen = 0;
        return true;
    }

    cp_rply_t fail_code = CP_RPLY_NOSERVICE;
    service_record_t *record = nullptr;

    if (pktType == CP_CMD_LOADSERVICE) {
        unsigned errs_before = load_service_description_errors();
        record = service_set_load_service(conn->services, service_name);
        if (record == nullptr) {
            if (load_service_description_errors() != errs_before) {
                /* The description exists but is invalid; report that rather than
                 * claiming the service was not found. */
                fail_code = load_service_last_error_external()
                        ? CP_RPLY_SERVICE_LOAD_ERR : CP_RPLY_SERVICE_DESC_ERR;
            }
            /* Upstream logs the failure here, in the connection handler, not in the loader:
             *   control.cc  "Could not load service <svc>: <desc>"
             *   dinit.cc    "<svc>: error loading: <desc>"   (service started from the command line)
             *   dinit-check "Unable to load service '<svc>': <desc>"
             * A setting-level failure was already printed with its file/line by the loader, and
             * upstream logs nothing further for it; a missing description has its own wording. */
            if (load_service_last_error_not_found()) {
                log_fmt_unknown(DLOG_ERROR, "Could not load service %s: service description"
                        " not found.", service_name);
            }
            else if (load_service_last_error_external()) {
                /* Finalise failures carry no position, so their plain form is the message
                 * itself; dependency failures carry it in the exception message. */
                const char *desc = load_service_peek_plain_error();
                if (desc != nullptr) {
                    log_fmt_unknown(DLOG_ERROR, "Could not load service %s: %s", service_name,
                            desc);
                }
            }
        }
    }
    else {
        record = service_set_find_service(conn->services, service_name, false);
    }
    free(service_name);

    if (record == nullptr) {
        char rp[1] = { (char)fail_code };
        if (!queue_packet_copy(conn, rp, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, conn->chklen);
        conn->chklen = 0;
        return true;
    }

    dinit_handle_t handle = allocate_service_handle(conn, record);
    if (handle == BAD_SERVICE_HANDLE) {
        control_conn_do_oom_close(conn);
        return false;
    }

    char reply[2 + sizeof(handle) + 1];
    reply[0] = (char)CP_RPLY_SERVICERECORD;
    reply[1] = (char)service_record_get_state(record);
    memcpy(reply + 2, &handle, sizeof(handle));
    reply[2 + sizeof(handle)] = (char)service_record_get_target_state(record);
    if (!queue_packet_copy(conn, reply, sizeof(reply))) {
        close_service_handle(conn, handle);
            control_conn_do_oom_close(conn);
        return false;
    }

    cpbuffer_consume(&conn->rbuf, conn->chklen);
    conn->chklen = 0;
    return true;
}

static bool process_close_handle(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    close_service_handle(conn, handle);
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool check_dependents(control_conn_t *conn, service_record_t *service, bool *had_dependents)
{
    _cleanup_free_ service_dep_t **dependents = nullptr;
    size_t count;
    /* A failed snapshot looks exactly like "no dependents". Answering that would let a gentle
     * stop take down a service that active services still hold, so fail the request instead. */
    if (!service_record_get_dependents(service, &dependents, &count)) {
        return false;
    }

    size_t num_depts = 0;
    for (size_t i = 0; i < count; i++) {
        service_dep_t *dep = dependents[i];
        if ((dep->dep_type == DT_REGULAR || dep->dep_type == DT_PREPARED_BY) && dep->holding_acq) {
            num_depts++;
        }
    }

    if (num_depts != 0) {
        *had_dependents = true;
        size_t reply_size = 1 + sizeof(size_t) + num_depts * sizeof(dinit_handle_t);
        _cleanup_free_ char *reply = (char *)malloc(reply_size);
        if (reply == nullptr) return false;
        reply[0] = (char)CP_RPLY_DEPENDENTS;
        memcpy(reply + 1, &num_depts, sizeof(num_depts));
        size_t pos = 1 + sizeof(num_depts);
        for (size_t i = 0; i < count; i++) {
            service_dep_t *dep = dependents[i];
            if ((dep->dep_type == DT_REGULAR || dep->dep_type == DT_PREPARED_BY) && dep->holding_acq) {
                dinit_handle_t h = allocate_service_handle(conn, dep->from);
                if (h == BAD_SERVICE_HANDLE) return false;
                memcpy(reply + pos, &h, sizeof(h));
                pos += sizeof(h);
            }
        }
        return queue_packet_copy(conn, reply, (unsigned)reply_size);
    }

    *had_dependents = false;
    return true;
}

static bool process_start_stop(control_conn_t *conn, cp_cmd_t pktType)
{
    const unsigned pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    unsigned char flags = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    bool do_pin = (flags & 1) != 0;
    bool gentle = (flags & 2) != 0;
    bool do_restart = (flags & 4) != 0;
    bool preack = (flags & 128) != 0;

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 2, sizeof(handle));

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    char ack_byte = (char)CP_RPLY_PREACK;
    if (preack) {
        if (!queue_packet_copy(conn, &ack_byte, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }

    ack_byte = (char)CP_RPLY_ACK;

    switch (pktType) {
    case CP_CMD_STARTSERVICE:
        if (service_set_is_shutting_down(conn->services)) {
            ack_byte = (char)CP_RPLY_SHUTTINGDOWN;
            break;
        }
        if ((service_record_get_state(service) == SS_STOPPED
                || service_record_get_state(service) == SS_STOPPING)
                && service_record_is_stop_pinned(service)) {
            ack_byte = (char)CP_RPLY_PINNEDSTOPPED;
            break;
        }
        if (do_pin) {
            service_record_pin_start(service);
        }
        service_record_start(service);
        service_set_process_queues(conn->services);
        if (service_record_get_state(service) == SS_STARTED) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;

    case CP_CMD_STOPSERVICE:
    {
        if (do_restart && service_set_is_shutting_down(conn->services)) {
            ack_byte = (char)CP_RPLY_SHUTTINGDOWN;
            break;
        }
        if ((service_record_get_state(service) == SS_STARTED
                || service_record_get_state(service) == SS_STARTING)
                && service_record_is_start_pinned(service)) {
            ack_byte = (char)CP_RPLY_PINNEDSTARTED;
            break;
        }
        if (gentle) {
            bool has_dependents;
            if (!check_dependents(conn, service, &has_dependents)) {
                /* Nothing was decided about the request: tell the client the daemon ran out of
                 * memory and drop the connection, rather than leaving the packet unanswered. */
                control_conn_do_oom_close(conn);
                return false;
            }
            if (has_dependents) {
                cpbuffer_consume(&conn->rbuf, pkt_size);
                conn->chklen = 0;
                return true;
            }
        }
        service_state_t wanted_state;
        if (do_restart) {
            if (!service_record_restart(service)) {
                ack_byte = (char)CP_RPLY_NAK;
                break;
            }
            wanted_state = SS_STARTED;
        }
        else {
            if (do_pin) {
                service_record_pin_stop(service);
            }
            service_record_stop(service, true);
            service_record_forced_stop(service);
            wanted_state = SS_STOPPED;
        }
        service_set_process_queues(conn->services);
        if (service_record_get_state(service) == wanted_state) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;
    }

    case CP_CMD_WAKESERVICE:
    {
        if (service_set_is_shutting_down(conn->services)) {
            ack_byte = (char)CP_RPLY_SHUTTINGDOWN;
            break;
        }
        if ((service_record_get_state(service) == SS_STOPPED
                || service_record_get_state(service) == SS_STOPPING)
                && service_record_is_stop_pinned(service)) {
            ack_byte = (char)CP_RPLY_PINNEDSTOPPED;
            break;
        }
        bool found_dpt = false;
        _cleanup_free_ service_dep_t **dependents = nullptr;
        size_t count = 0;
        if (!service_record_get_dependents(service, &dependents, &count)) {
            /* The dependents could not be listed, so nothing was decided about the wake.
             * Pinning the service now would record a start that never happened; answer with
             * the protocol's OOM reply before anything is mutated. */
            control_conn_do_oom_close(conn);
            return false;
        }
        for (size_t i = 0; i < count; i++) {
            service_dep_t *dpt = dependents[i];
            if (service_dep_is_only_ordering(dpt)) {
                continue;
            }
            service_record_t *from = dpt->from;
            service_state_t from_state = service_record_get_state(from);
            if (from_state == SS_STARTED || from_state == SS_STARTING) {
                found_dpt = true;
                if (!dpt->holding_acq) {
                    service_record_start_dep(from, dpt);
                }
            }
        }
        if (!found_dpt) {
            ack_byte = (char)CP_RPLY_NAK;
        }
        if (do_pin) {
            service_record_pin_start(service);
        }
        service_set_process_queues(conn->services);
        if (service_record_get_state(service) == SS_STARTED) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;
    }

    case CP_CMD_RELEASESERVICE:
        if (do_pin) {
            service_record_pin_stop(service);
        }
        service_record_stop(service, false);
        service_set_process_queues(conn->services);
        if (service_record_get_state(service) == SS_STOPPED) {
            ack_byte = (char)CP_RPLY_ALREADYSS;
        }
        break;

    default:
        return false;
    }

    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;
    return queue_packet_copy(conn, &ack_byte, 1);
}

static bool process_unpin_service(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    service_record_unpin(service);
    service_set_process_queues(conn->services);
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool process_unload_service(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    if (!service_record_has_lone_ref(service, true)
            || !control_conn_is_only_holder(conn, service)
            || service_record_get_state(service) != SS_STOPPED) {
        char nak[1] = { (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    /* Detach the listener first: the record is still alive at this point, and it is
     * destroyed by a successful unload. */
    service_record_remove_listener(service, &conn->service_listener);

    if (!service_set_unload_service(conn->services, service)) {
        /* The unload left the dependency graph untouched. Restore the listener and
         * report the failure, rather than acknowledging an unload that did not
         * happen (the client would then hold handles to a service still in the set). */
        if (!service_record_add_listener(service, &conn->service_listener)) {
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
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    /* The record has been destroyed; drop all handles for it.  The handles must not
     * be released here.  The service pointers are dangling now, so they are compared
     * as integers rather than dereferenced. */
    const uintptr_t gone = (uintptr_t)service;
    for (size_t i = 0; i < conn->service_keys_count; ) {
        if ((uintptr_t)conn->service_keys[i].service == gone) {
            conn->service_keys[i] = conn->service_keys[--conn->service_keys_count];
        }
        else {
            i++;
        }
    }
    for (size_t i = 0; i < conn->key_services_count; ) {
        if ((uintptr_t)conn->key_services[i].service == gone) {
            conn->key_services[i] = conn->key_services[--conn->key_services_count];
        }
        else {
            i++;
        }
    }

    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool process_reload_service(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    if (!service_record_has_lone_ref(service, false)
            || !control_conn_is_only_holder(conn, service)) {
        char nak[1] = { (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    close_service_handle(conn, handle);

    load_service_set_caller_reload(true);
    service_record_t *new_svc = service_set_reload_service(conn->services, service);
    load_service_set_caller_reload(false);
    service_set_process_queues(conn->services);

    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    if (new_svc == nullptr) {
        /* Upstream logs this from the reload handler (control.cc), with the message alone:
         *   "Could not reload service <svc>: <msg>" */
        const char *desc = load_service_peek_plain_error();
        if (desc != nullptr) {
            const char *sname = service_record_get_name(service);
            log_fmt_unknown(DLOG_ERROR, "Could not reload service %s: %s", sname, desc);
        }
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool process_shutdown(control_conn_t *conn)
{
    if (conn->rbuf.length < 2) {
        conn->chklen = 2;
        return true;
    }

    unsigned char sd_byte = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    shutdown_type_t sd_type = (shutdown_type_t)sd_byte;

    if (!is_valid_shutdown_type(sd_type)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, 2);
        conn->chklen = 0;
        return true;
    }

    service_set_stop_all_services(conn->services, sd_type);
    char ack[1] = { (char)CP_RPLY_ACK };
    if (!queue_packet_copy(conn, ack, 1)) {
            control_conn_do_oom_close(conn);
        return false;
    }
    cpbuffer_consume(&conn->rbuf, 2);
    conn->chklen = 0;
    return true;
}

static bool list_services(control_conn_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->chklen = 0;

    service_record_t **records;
    size_t count;
    if (!service_set_list_services(conn->services, &records, &count)) {
        /* An empty list would be a successful reply claiming the daemon has no services. */
        control_conn_do_oom_close(conn);
        return true;
    }
    for (size_t i = 0; i < count; i++) {
        service_record_t *sptr = records[i];
        if (service_record_get_type(sptr) == ST_PLACEHOLDER) {
            continue;
        }

        const char *name = service_record_get_name(sptr);
        size_t name_len = strlen(name);
        if (name_len > 256) {
            name_len = 256;
        }

        size_t pkt_size = 2 + STATUS_BUFFER_SIZE + name_len;
        char *pkt = (char *)malloc(pkt_size);
        if (pkt == nullptr) {
            free(records);
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt[0] = (char)CP_RPLY_SVCINFO;
        pkt[1] = (char)name_len;
        fill_status_buffer(pkt + 2, sptr);
        memcpy(pkt + 2 + STATUS_BUFFER_SIZE, name, name_len);

        bool ok = queue_packet_copy(conn, pkt, (unsigned)pkt_size);
        free(pkt);
        if (!ok) {
            free(records);
            return false;
        }
    }

    free(records);
    char done[1] = { (char)CP_RPLY_LISTDONE };
    return queue_packet_copy(conn, done, 1);
}

static bool list_services5(control_conn_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->chklen = 0;

    _cleanup_free_ service_record_t **records = nullptr;
    size_t count;
    if (!service_set_list_services(conn->services, &records, &count)) {
        control_conn_do_oom_close(conn);
        return true;
    }

    for (size_t i = 0; i < count; i++) {
        service_record_t *sptr = records[i];
        if (service_record_get_type(sptr) == ST_PLACEHOLDER) {
            continue;
        }

        const char *name = service_record_get_name(sptr);
        size_t name_len = strlen(name);
        if (name_len > 256) {
            name_len = 256;
        }

        size_t pkt_size = 2 + STATUS_BUFFER5_SIZE + name_len;
        _cleanup_free_ char *pkt = (char *)malloc(pkt_size);
        if (pkt == nullptr) {
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt[0] = (char)CP_RPLY_SVCINFO;
        pkt[1] = (char)name_len;
        fill_status_buffer5(pkt + 2, sptr);
        memcpy(pkt + 2 + STATUS_BUFFER5_SIZE, name, name_len);

        if (!queue_packet_copy(conn, pkt, (unsigned)pkt_size)) return false;
    }

    char done[1] = { (char)CP_RPLY_LISTDONE };
    return queue_packet_copy(conn, done, 1);
}

static bool process_service_status(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr || strlen(service_record_get_name(service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char pkt[2 + STATUS_BUFFER_SIZE];
    pkt[0] = (char)CP_RPLY_SERVICESTATUS;
    pkt[1] = 0;
    fill_status_buffer(pkt + 2, service);
    return queue_packet_copy(conn, pkt, sizeof(pkt));
}

static bool process_service_status5(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr || strlen(service_record_get_name(service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char pkt[2 + STATUS_BUFFER5_SIZE];
    pkt[0] = (char)CP_RPLY_SERVICESTATUS;
    pkt[1] = 0;
    fill_status_buffer5(pkt + 2, service);
    return queue_packet_copy(conn, pkt, sizeof(pkt));
}

static bool process_service_status6(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr || strlen(service_record_get_name(service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    char pkt[2 + STATUS_BUFFER6_SIZE];
    pkt[0] = (char)CP_RPLY_SERVICESTATUS;
    pkt[1] = 0;
    fill_status_buffer6(pkt + 2, service);
    return queue_packet_copy(conn, pkt, sizeof(pkt));
}

static bool add_service_dep(control_conn_t *conn, bool do_enable, bool with_status_response)
{
    const unsigned pkt_size = 2 + 2 * sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    int dep_type_int = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dinit_handle_t from_handle;
    dinit_handle_t to_handle;
    cpbuffer_extract(&conn->rbuf, &from_handle, 2, sizeof(from_handle));
    cpbuffer_extract(&conn->rbuf, &to_handle, 2 + sizeof(from_handle), sizeof(to_handle));

    service_record_t *from_service = find_service_for_key(conn, from_handle);
    service_record_t *to_service = find_service_for_key(conn, to_handle);

    if (from_service == nullptr || to_service == nullptr || from_service == to_service) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    if (!is_valid_control_dep_type(dep_type_int)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }
    dependency_type_t dep_type = (dependency_type_t)dep_type_int;

    if (dep_type == DT_REGULAR) {
        if (service_record_get_state(from_service) != SS_STOPPED
                && service_record_get_state(to_service) != SS_STARTED) {
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                    control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, pkt_size);
            conn->chklen = 0;
            return true;
        }
    }

    bool dep_exists = false;
    service_dep_t *dep_record = nullptr;

    service_dep_t **deps;
    size_t dep_count;
    service_record_get_dependencies(from_service, &deps, &dep_count);
    for (size_t i = 0; i < dep_count; i++) {
        if (deps[i]->to == to_service && deps[i]->dep_type == dep_type) {
            dep_exists = true;
            dep_record = deps[i];
            break;
        }
    }

    if (!dep_exists) {
        cycle_check_t cycle = would_create_cycle(to_service, from_service);
        if (cycle == CYCLE_OOM) {
            return ctl_reply_oom(conn, pkt_size);
        }
        if (cycle == CYCLE_FOUND) {
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, pkt_size);
            conn->chklen = 0;
            return true;
        }

        dep_record = service_record_add_dep(from_service, to_service, dep_type);
        if (dep_record == nullptr) {
            /* The only way service_record_add_dep() fails is an allocation failure: it either
             * cannot grow the record's dependency vector or cannot allocate the edge itself. */
            return ctl_reply_oom(conn, pkt_size);
        }

        dep_depth_updater_t updater;
        dep_depth_updater_init(&updater);
        if (!dep_depth_updater_add_potential_update(&updater, from_service)) {
            service_record_rm_dep(from_service, to_service, dep_type);
            dep_depth_updater_destroy(&updater);
            service_set_process_queues(conn->services);
            return ctl_reply_oom(conn, pkt_size);
        }
        if (!dep_depth_updater_process_updates(&updater)) {
            /* The new edge would put the graph over MAX_DEP_DEPTH, an update pass did not settle,
             * or the update ran out of memory. Undo the edge first: committing a half-updated
             * graph would leave depths that no longer match the links, which is exactly what the
             * limit is supposed to prevent. The three causes are then reported differently -
             * memory exhaustion is the protocol's OOM reply, a depth or cycle rejection is an
             * ordinary NAK. */
            bool failed_oom = updater.failed_oom;
            service_record_rm_dep(from_service, to_service, dep_type);
            dep_depth_updater_destroy(&updater);
            service_set_process_queues(conn->services);
            if (failed_oom) {
                return ctl_reply_oom(conn, pkt_size);
            }
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, pkt_size);
            conn->chklen = 0;
            return true;
        }
        dep_depth_updater_commit(&updater);
        dep_depth_updater_destroy(&updater);
    }

    if (do_enable && (service_record_get_state(from_service) == SS_STARTED
            || service_record_get_state(from_service) == SS_STARTING)) {
        if (!service_set_is_shutting_down(conn->services)) {
            if (!dep_record->holding_acq) {
                service_record_start_dep(from_service, dep_record);
                service_set_process_queues(conn->services);
            }
        }
    }

    if (with_status_response) {
        char pkt[2 + STATUS_BUFFER6_SIZE];
        pkt[0] = (char)CP_RPLY_SERVICESTATUS;
        pkt[1] = dep_exists ? 1 : 0;
        fill_status_buffer6(pkt + 2, to_service);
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

    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;
    return true;
}

static bool rm_service_dep(control_conn_t *conn, bool with_status_resp)
{
    const unsigned pkt_size = 2 + 2 * sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    int dep_type_int = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dinit_handle_t from_handle;
    dinit_handle_t to_handle;
    cpbuffer_extract(&conn->rbuf, &from_handle, 2, sizeof(from_handle));
    cpbuffer_extract(&conn->rbuf, &to_handle, 2 + sizeof(from_handle), sizeof(to_handle));

    service_record_t *from_service = find_service_for_key(conn, from_handle);
    service_record_t *to_service = find_service_for_key(conn, to_handle);

    if (from_service == nullptr || to_service == nullptr || from_service == to_service) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    if (!is_valid_control_dep_type(dep_type_int)) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }
    dependency_type_t dep_type = (dependency_type_t)dep_type_int;

    unsigned orig_depth = service_record_get_dep_depth(from_service);

    /* Recalculate the depth as if the dependency were already gone. Same rule as
     * service_record_compute_dep_depth(): the deepest remaining dependency wins, and the
     * dependency being removed does not count. (This used to take the *minimum* here while
     * the propagation step took the maximum, so the two steps disagreed about what the
     * number meant.) */
    unsigned new_depth = 0;
    bool dep_seen = false;

    service_dep_t **deps;
    size_t dep_count;
    service_record_get_dependencies(from_service, &deps, &dep_count);
    for (size_t i = 0; i < dep_count; i++) {
        if (!dep_seen && deps[i]->to == to_service && deps[i]->dep_type == dep_type) {
            dep_seen = true;
        }
        else if (deps[i]->dep_type != DT_BEFORE && deps[i]->dep_type != DT_AFTER) {
            unsigned d = service_record_get_dep_depth(deps[i]->to) + 1;
            if (d > new_depth) {
                new_depth = d;
            }
        }
    }

    if (dep_seen && new_depth != orig_depth) {
        /* The edge is still in place (it is removed at the end of this function), so the
         * updater must not recompute from_service's depth - it would read the old graph and
         * put the old number back. Set it here and only let the dependents be recomputed. */
        service_record_set_dep_depth(from_service, new_depth);
        dep_depth_updater_t updater;
        dep_depth_updater_init(&updater);

        service_dep_t **dependents = nullptr;
        size_t dept_count = 0;
        /* A failed snapshot would let the edge be removed while every service depending on
         * from_service keeps the depth it had before the removal. */
        bool ok = service_record_get_dependents(from_service, &dependents, &dept_count);
        /* Every way this can fail below is an allocation failure - the snapshot, the update
         * vector, or a dependents snapshot taken while propagating - so the reason is tracked
         * separately from "the graph was refused", which cannot happen on this path. */
        bool failed_oom = !ok;
        for (size_t i = 0; ok && i < dept_count; i++) {
            ok = dep_depth_updater_add_potential_update(&updater, dependents[i]->from);
            if (!ok) failed_oom = true;
        }
        free(dependents);

        if (ok) {
            ok = dep_depth_updater_process_updates(&updater);
            if (!ok) failed_oom = updater.failed_oom;
        }
        if (ok) {
            dep_depth_updater_commit(&updater);
        }
        else {
            /* The edge is still in place, so the depth that was just written here has to go
             * back: the rollback inside the updater only covers the records it touched, and
             * from_service was set directly. */
            service_record_set_dep_depth(from_service, orig_depth);
        }
        dep_depth_updater_destroy(&updater);
        if (!ok) {
            if (failed_oom) {
                return ctl_reply_oom(conn, pkt_size);
            }
            char nak[1] = { (char)CP_RPLY_NAK };
            if (!queue_packet_copy(conn, nak, 1)) {
                control_conn_do_oom_close(conn);
                return false;
            }
            cpbuffer_consume(&conn->rbuf, pkt_size);
            conn->chklen = 0;
            return true;
        }
    }

    bool did_remove = service_record_rm_dep(from_service, to_service, dep_type);
    service_set_process_queues(conn->services);

    if (with_status_resp) {
        char pkt[2 + STATUS_BUFFER6_SIZE];
        pkt[0] = (char)CP_RPLY_SERVICESTATUS;
        pkt[1] = did_remove ? 1 : 0;
        fill_status_buffer6(pkt + 2, to_service);
        if (!queue_packet_copy(conn, pkt, sizeof(pkt))) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }
    else {
        char reply[1] = { did_remove ? (char)CP_RPLY_ACK : (char)CP_RPLY_NAK };
        if (!queue_packet_copy(conn, reply, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
    }

    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;
    return true;
}

static bool process_query_name(control_conn_t *conn)
{
    const unsigned pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 2, sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr || strlen(service_record_get_name(service)) > UINT16_MAX) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    const char *name = service_record_get_name(service);
    uint16_t name_length = (uint16_t)strlen(name);
    size_t reply_size = 2 + sizeof(uint16_t) + name_length;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        /* Dropping the connection is indistinguishable from a transport failure; answer with
         * the protocol's OOM reply instead. */
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_SERVICENAME;
    reply[1] = 0;
    memcpy(reply + 2, &name_length, sizeof(name_length));
    memcpy(reply + 2 + sizeof(name_length), name, name_length);

    return queue_packet_copy(conn, reply, (unsigned)reply_size);
}

static bool send_badreq(control_conn_t *conn)
{
    char bad[1] = { (char)CP_RPLY_BADREQ };
    if (!queue_packet_copy(conn, bad, 1)) {
        control_conn_do_oom_close(conn);
        return false;
    }
    conn->bad_conn_close = true;
    return true;
}

static bool process_setenv(control_conn_t *conn)
{
    if (conn->rbuf.length < 3) {
        conn->chklen = 3;
        return true;
    }

    dinit_envvar_len_t envvar_len;
    cpbuffer_extract(&conn->rbuf, &envvar_len, 1, sizeof(envvar_len));
    if (envvar_len == 0 || envvar_len > (1024 - 3)) {
        return send_badreq(conn);
    }

    conn->chklen = (unsigned)(envvar_len + 1 + sizeof(envvar_len));
    if (conn->rbuf.length < conn->chklen) {
        return true;
    }

    _cleanup_free_ char *envVar = cpbuffer_extract_string(&conn->rbuf, 3, envvar_len);
    if (envVar == nullptr) {
        control_conn_do_oom_close(conn);
        return false;
    }

    char *eq = strchr(envVar, '=');
    bool applied;
    if (eq == nullptr) {
        applied = environment_undefine_var(&main_env, envVar, true);
    }
    else if (eq != envVar) {
        applied = environment_set_var(&main_env, envVar, true);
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
    cpbuffer_consume(&conn->rbuf, conn->chklen);
    conn->chklen = 0;
    return true;
}

static bool process_getallenv(control_conn_t *conn)
{
    const unsigned pkt_size = 2;

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    unsigned char reserved_byte = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    if (reserved_byte != 0) {
        char bad[1] = { (char)CP_RPLY_BADREQ };
        if (!queue_packet_copy(conn, bad, 1)) {
                control_conn_do_oom_close(conn);
            return false;
        }
        conn->bad_conn_close = true;
        cpbuffer_consume(&conn->rbuf, pkt_size);
        conn->chklen = 0;
        return true;
    }

    cpbuffer_consume(&conn->rbuf, pkt_size);

    env_map_t env = environment_build(&main_env);
    if (env_map_failed(&env)) {
        env_map_free(&env);
        control_conn_do_oom_close(conn);
        return false;
    }
    size_t data_size = 0;
    for (const char **p = env.env_list; p != nullptr && *p != nullptr; p++) {
        data_size += strlen(*p) + 1;
    }

    /* The queue carries packet lengths as unsigned, and the reply header's data_size field is
     * sizeof(size_t) - a mismatch that cannot be resolved here: an environment larger than
     * UINT_MAX cannot be queued, and truncating the length while the header describes the full
     * payload would hand the client a packet it cannot parse. Refuse instead, through the same
     * out-of-memory path the protocol uses for a reply that cannot be built. */
    if (data_size > (size_t)UINT_MAX - 1 - sizeof(size_t)) {
        env_map_free(&env);
        control_conn_do_oom_close(conn);
        return true;
    }

    size_t reply_size = 1 + sizeof(size_t) + data_size;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        env_map_free(&env);
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_ALLENV;
    memcpy(reply + 1, &data_size, sizeof(data_size));
    size_t pos = 1 + sizeof(size_t);
    for (const char **p = env.env_list; p != nullptr && *p != nullptr; p++) {
        size_t l = strlen(*p) + 1;
        memcpy(reply + pos, *p, l);
        pos += l;
    }
    env_map_free(&env);

    return queue_packet_copy(conn, reply, (unsigned)reply_size);
}

static bool process_listenenv(control_conn_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->chklen = 0;

    if (!conn->env_listener_registered) {
        if (!environment_add_listener(&main_env, &conn->env_listener)) {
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

static bool process_set_trigger(control_conn_t *conn)
{
    const unsigned pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_handle_t handle;
    dinit_trigger_val_t trigger_val;
    cpbuffer_extract(&conn->rbuf, &handle, 1, sizeof(handle));
    cpbuffer_extract(&conn->rbuf, &trigger_val, 1 + sizeof(handle), sizeof(trigger_val));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr || service_record_get_type(service) != ST_TRIGGERED) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    triggered_service_t *tservice = (triggered_service_t *)service;
    triggered_service_set_trigger(tservice, trigger_val != 0);
    service_set_process_queues(conn->services);

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool process_catlog(control_conn_t *conn)
{
    const unsigned pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    unsigned char flags = (unsigned char)cpbuffer_char_at(&conn->rbuf, 1);
    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 2, sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    service_type_t type = service_record_get_type(service);
    if (type != ST_PROCESS && type != ST_BGPROCESS && type != ST_SCRIPTED) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    base_process_service_t *bps = (base_process_service_t *)service;
    if (base_process_service_get_log_mode(bps) != LT_BUFFER) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    const char *bufaddr;
    unsigned buflen;
    base_process_service_get_log_buffer(bps, &bufaddr, &buflen);

    size_t reply_size = 2 + sizeof(buflen) + buflen;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_SERVICE_LOG;
    reply[1] = 0; /* flags; reserved for future use */
    memcpy(reply + 2, &buflen, sizeof(buflen));
    memcpy(reply + 2 + sizeof(buflen), bufaddr, buflen);

    bool ok = queue_packet_copy(conn, reply, (unsigned)reply_size);
    if ((flags & 1) != 0) {
        base_process_service_clear_log_buffer(bps);
    }
    return ok;
}

static bool process_signal(control_conn_t *conn)
{
    const unsigned pkt_size = 1 + sizeof(dinit_sig_num_t) + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    dinit_sig_num_t sig_num;
    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &sig_num, 1, sizeof(sig_num));
    cpbuffer_extract(&conn->rbuf, &handle, 1 + sizeof(sig_num), sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    pid_t spid = service_record_get_pid(service);
    if (spid == -1 || spid == 0) {
        char nak[1] = { (char)CP_RPLY_SIGNAL_NOPID };
        return queue_packet_copy(conn, nak, 1);
    }

    if (bp_sys.kill(spid, sig_num) != 0) {
        if (errno == EINVAL) {
            log_parts(DLOG_ERROR, "Requested signal not in valid signal range.", nullptr);
            char nak[1] = { (char)CP_RPLY_SIGNAL_BADSIG };
            return queue_packet_copy(conn, nak, 1);
        }
        log_parts(DLOG_ERROR, "Error sending signal to process: ", strerror(errno), nullptr);
        char nak[1] = { (char)CP_RPLY_SIGNAL_KILLERR };
        return queue_packet_copy(conn, nak, 1);
    }

    char ack[1] = { (char)CP_RPLY_ACK };
    return queue_packet_copy(conn, ack, 1);
}

static bool process_query_dsc_dir(control_conn_t *conn)
{
    const unsigned pkt_size = 2 + sizeof(dinit_handle_t);

    if (conn->rbuf.length < pkt_size) {
        conn->chklen = pkt_size;
        return true;
    }

    bool spare_ok = (cpbuffer_char_at(&conn->rbuf, 1) == 0);
    dinit_handle_t handle;
    cpbuffer_extract(&conn->rbuf, &handle, 2, sizeof(handle));
    cpbuffer_consume(&conn->rbuf, pkt_size);
    conn->chklen = 0;

    service_record_t *service = find_service_for_key(conn, handle);
    if (service == nullptr || !spare_ok) {
        char nak[1] = { (char)CP_RPLY_NAK };
        return queue_packet_copy(conn, nak, 1);
    }

    /* Not every record has a description directory (a service can come from a file, and the
     * field is only set by the directory loader), so strlen() on it is not safe: gcc's
     * -fanalyzer flagged exactly this line. Reply with an empty path instead of crashing. */
    const char *sdir_const = service->service_dsc_dir;
    const char *sdir = (sdir_const != nullptr) ? sdir_const : "";
    uint32_t sdir_len = (uint32_t)strlen(sdir);
    size_t reply_size = 1 + sizeof(uint32_t) + sdir_len;
    _cleanup_free_ char *reply = (char *)malloc(reply_size);
    if (reply == nullptr) {
        control_conn_do_oom_close(conn);
        return true;
    }
    reply[0] = (char)CP_RPLY_SVCDSCDIR;
    memcpy(reply + 1, &sdir_len, sizeof(sdir_len));
    memcpy(reply + 1 + sizeof(sdir_len), sdir, sdir_len);

    return queue_packet_copy(conn, reply, (unsigned)reply_size);
}

static bool query_load_mech(control_conn_t *conn)
{
    cpbuffer_consume(&conn->rbuf, 1);
    conn->chklen = 0;

    if (service_set_get_set_type_id(conn->services) == SSET_TYPE_DIRLOAD) {
        dirload_service_set_t *dss = (dirload_service_set_t *)conn->services;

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
        uint32_t wd_len = cwd ? (uint32_t)strlen(cwd) : 0;
        /* Two additions on a size_t that later becomes a 32-bit protocol length: check both,
         * and check the 32-bit narrowing below, since a truncated length would hand the client a
         * packet whose header disagrees with its payload. */
        size_t new_size;
        if (!dinit_checked_add(size, sizeof(uint32_t), &new_size)
                || !dinit_checked_add(new_size, wd_len, &new_size)
                || new_size > UINT32_MAX) {
            free(cwd);
            free(pkt);
            return false;
        }
        char *npkt = realloc(pkt, new_size);
        if (npkt == nullptr) {
            free(cwd);
            free(pkt);
            control_conn_do_oom_close(conn);
            return true;
        }
        pkt = npkt;
        memcpy(pkt + size, &wd_len, sizeof(wd_len));
        if (cwd != nullptr) {
            memcpy(pkt + size + sizeof(wd_len), cwd, wd_len);
        }
        free(cwd);
        size = new_size;

        for (uint32_t i = 0; i < sdirs; i++) {
            const char *sdir = dirload_service_set_get_service_dir(dss, (int)i);
            uint32_t dlen = (uint32_t)strlen(sdir);
            if (!dinit_checked_add(size, sizeof(uint32_t), &new_size)
                    || !dinit_checked_add(new_size, dlen, &new_size)
                    || new_size > UINT32_MAX) {
                free(pkt);
                return false;
            }
            npkt = realloc(pkt, new_size);
            if (npkt == nullptr) {
                free(pkt);
                control_conn_do_oom_close(conn);
                return true;
            }
            pkt = npkt;
            memcpy(pkt + size, &dlen, sizeof(dlen));
            memcpy(pkt + size + sizeof(dlen), sdir, dlen);
            size = new_size;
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
