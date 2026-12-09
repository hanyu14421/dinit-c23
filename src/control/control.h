#ifndef DINIT_CONTROL_H
#define DINIT_CONTROL_H 1

/* Control connection for dinit.
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted to C23 for the dinit-c23 project.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>

#include <unistd.h>

#include <daemon/dinit.h>
#include <core/event-loop.h>
#include <core/dinit-log.h>
#include <env/dinit-env.h>
#include <control/control-cmds.h>
#include <service/service-listener.h>
#include <core/cpbuffer.h>
#include <control/control-datatypes.h>
#include <core/dinit-ll.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Output buffer high-water mark. */
#define OUTBUF_LIMIT 16384

struct service_record;
struct service_set;

typedef struct control_conn control_conn_t;

/* Forward declaration of callback used by the event loop. */
dinit_rearm_t control_conn_cb(int fd, unsigned revents, void *user);

/* Pointer to the control connection that is listening for rollback completion. */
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
    bool oom_close;      /* send final 'out of memory' indicator */

    /* The packet length before we need to re-check if the packet is complete. */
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

/* Process service event broadcast.
 * Note that this can potentially be called during packet processing. */
void control_conn_service_event(service_listener_t *listener, struct service_record *service,
        service_event_t event);

/* Process environment event broadcast. */
void control_conn_environ_event(env_listener_t *listener, environment_t *env,
        const char *var_and_val, bool overridden);

/* Notify that data is ready to be read from the socket. Returns true if the connection should
 * be closed. */
bool control_conn_data_ready(control_conn_t *conn);

/* Write queued outgoing data. Returns true if the connection should be closed. */
bool control_conn_send_data(control_conn_t *conn);

/* Queue a packet to be sent. Returns false if the packet could not be queued and a suitable
 * error packet could not be sent/queued (the connection should be closed). See the original
 * control_conn_t::queue_packet() for detailed semantics. */
bool control_conn_queue_packet(control_conn_t *conn, const char *pkt, unsigned size);
bool control_conn_queue_packet_copy(control_conn_t *conn, const char *pkt, unsigned size);

/* Set input/output watches appropriately. */
void control_conn_set_watches(control_conn_t *conn);

/* Mark connection for closure due to out-of-memory condition. */
void control_conn_do_oom_close(control_conn_t *conn);

#ifdef __cplusplus
}
#endif

#endif
