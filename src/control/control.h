#ifndef DINIT_CONTROL_H
#define DINIT_CONTROL_H 1

/* Control connection for dinit.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <time.h>

#include <unistd.h>
#include <sys/types.h>

#include <daemon/dinit.h>
#include <core/event-loop.h>
#include <core/dinit-log.h>
#include <env/dinit-env.h>
#include <control/control-cmds.h>
#include <service/service-listener.h>
#include <core/cpbuffer.h>
#include <control/control-datatypes.h>
#include <core/dinit-ll.h>

/* Output buffer high-water mark. */
#define OUTBUF_LIMIT 16384

/* Sizes of the service status buffers. These are protocol constants: they are part of what a
 * client reads off the socket, not an internal detail of the daemon. dinitctl used to carry its
 * own copies of the same three expressions, so a change here would have silently desynchronised
 * the two sides (and the unit tests could not assert the reply length at all). Both now include
 * this header. */
#define SIZEOF_INT_PIDT_UNION ((sizeof(pid_t) > sizeof(int)) ? sizeof(pid_t) : sizeof(int))
#define STATUS_BUFFER_SIZE    (6 + SIZEOF_INT_PIDT_UNION)
#define STATUS_BUFFER5_SIZE   (6 + 2 * sizeof(int))
#define STATUS_BUFFER6_SIZE   (6 + 2 * sizeof(int) + sizeof(struct timespec))

struct service_record;
struct service_set;

typedef struct control_conn control_conn_t;

/* Forward declaration of callback used by the event loop. */
dinit_rearm_t control_conn_cb(int fd, unsigned revents, void *user);

extern control_conn_t *rollback_handler_conn;

extern int active_control_conns;

/* Outgoing packet. Each packet is represented as a dynamically allocated byte buffer. */
typedef struct outbuf_packet {
    lld_node_t link;
    char *data;
    unsigned size;
    unsigned sent;
} outbuf_packet_t;

/* Entry mapping a service record to one or more handles allocated by this connection. */
typedef struct service_key_entry {
    struct service_record *service;
    dinit_handle_t handle;
} service_key_entry_t;

/* Entry mapping a handle back to a service record. */
typedef struct key_service_entry {
    dinit_handle_t handle;
    struct service_record *service;
} key_service_entry_t;

struct control_conn {
    service_listener_t service_listener;
    env_listener_t env_listener;

    dinit_fd_watcher_t fd_watcher;
    dinit_event_loop_t *loop;
    struct service_set *services;
    int fd;

    bool bad_conn_close; /* close when finished output? */
    bool oom_close;      /* emit a final OOM status once before closing */
    bool oom_replied;    /* the OOM reply has been queued or written */

    unsigned chklen;

    /* Receive buffer. */
    cpbuffer_t rbuf;

    /* Service <-> handle mappings. */
    service_key_entry_t *service_keys;
    size_t service_keys_count;
    size_t service_keys_capacity;

    key_service_entry_t *key_services;
    size_t key_services_count;
    size_t key_services_capacity;

    /* Next handle to allocate. */
    dinit_handle_t next_handle;

    /* Outgoing packet list and total buffered size. */
    dlist_t outbuf;
    unsigned outbuf_size;

    /* Whether this connection is registered as an environment listener. */
    bool env_listener_registered;

    /* Control protocol version negotiated by this client (0 until QUERYVERSION).
     * Selects which packet variant is sent for unsolicited notifications. */
    unsigned proto_version;

    /* Link in the daemon-wide list of live control connections. */
    struct control_conn *next_tracked;
};

/* Create a new control connection and register its fd watcher.
 * Returns nullptr on failure. */
/* Close the fd of every live control connection, so clients observe end-of-connection
 * (used just before exec'ing the shutdown program). */
void control_conn_close_all(void);

control_conn_t *control_conn_create(dinit_event_loop_t *loop, struct service_set *services_p,
        int fd);

/* Free a control connection (closes fd, removes watcher, releases handles). */
void control_conn_free(control_conn_t *conn);

/* Relay a service state change to a registered watcher.
 * May run re-entrantly while an incoming packet is being decoded. */
void control_conn_service_event(service_listener_t *listener, struct service_record *service,
        service_event_t event);

/* Process environment event broadcast. */
void control_conn_environ_event(env_listener_t *listener, environment_t *env,
        const char *var_and_val, bool overridden);

bool control_conn_data_ready(control_conn_t *conn);

/* Write queued outgoing data. Returns true if the connection should be closed. */
bool control_conn_send_data(control_conn_t *conn);

/* Set input/output watches appropriately. */
void control_conn_set_watches(control_conn_t *conn);

/* Whether `conn` is the only connection referring to `svc`, and refers to it by exactly one
 * handle. Unload and a replacing reload destroy the record, so they need this as a fact about
 * holders, not as an inference from the service layer's listener count. */
bool control_conn_is_only_holder(control_conn_t *conn, struct service_record *svc);

/* Verify that the per-connection handle maps and the records' listener sets describe the same set
 * of (connection, record) pairs. Exposed for the unit tests. */
bool control_check_handle_invariants(void);

/* A reload replaced one service record with another: every handle that referred to `old_rec`
 * refers to `new_rec` afterwards, for every live connection, and the listener registration moves
 * with the handles. Called before the old record is destroyed, so no handle is left pointing at
 * freed storage. */
void control_conn_replace_service(struct service_record *old_rec, struct service_record *new_rec);

/* Mark connection for closure due to out-of-memory condition. */
void control_conn_do_oom_close(control_conn_t *conn);

#endif
