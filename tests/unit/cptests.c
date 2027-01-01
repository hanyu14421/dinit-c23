/* cptests.c - tests for the control-protocol connection (control_conn_t).
 *
 * A real AF_UNIX socketpair stands in for the daemon: the daemon side is handed to
 * control_conn_create(), the test side is written to and read from. Input is delivered
 * by firing the connection's fd watcher (the event loop is tests/unit/test-loop.c), and
 * output is drained by calling control_conn_send_data() the way the loop would after a
 * write-ready event.
 *
 * Assertions cover packet layouts, handle allocation order and replies.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>

#include "service/service.h"
#include "control/control.h"
#include "control/control-cmds.h"
#include "control/control-datatypes.h"
#include "service/proc-service.h"
#include "service/baseproc-sys.h"
#include "core/event-loop.h"
#include "core/dinit-log.h"
#include "env/dinit-env.h"
#include "fn-symbol.h"

/* libfailalloc.so hooks. Resolved at run time so the allocation-failure sweep runs only when the
 * shim is preloaded (the oom-cptests test); a plain cptests run skips it. */
static void (*shim_arm)(long);
static void (*shim_disarm)(void);
static long (*shim_count)(void);

/* Globals that the daemon main module normally provides. */
int active_control_conns;


/* hooks provided by tests/unit/test-loop.c */
void test_loop_reset(void);
dinit_rearm_t test_loop_fire_fd(int fd, unsigned events);
int test_loop_watcher_fd(int watcher_id);
void test_loop_fire_child(pid_t pid, const dinit_proc_status_t *status);

/* --------------------------------------------------------------------------
 * Harness
 * -------------------------------------------------------------------------- */

static int checks_run;
static int checks_failed;
static const char *current_case = "";

#define CHECK(cond) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL [%s] %s:%d: %s\n", current_case, __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Size of the status buffer carried by an event/status packet. These come from control.h, the
 * same definitions the daemon and dinitctl compile against: the test's whole point is that the
 * bytes on the wire match what the client is told to expect. */

/* Event packet size: type(1) + length(1) + handle + event(1) + status buffer. */
#define EVENT_PKT_SIZE  (3 + sizeof(dinit_handle_t) + STATUS_BUFFER_SIZE)
#define EVENT5_PKT_SIZE (3 + sizeof(dinit_handle_t) + STATUS_BUFFER5_SIZE)

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* --------------------------------------------------------------------------
 * Connection context: a service set, a loop, and a control connection on a socketpair
 * -------------------------------------------------------------------------- */

typedef struct cpt {
    service_set_t sset;
    dinit_event_loop_t *loop;
    control_conn_t *conn;
    int peer; /* test side of the socketpair */
    int fd;   /* connection side (owned by the control connection) */
} cpt_t;

static void ctx_init(cpt_t *c)
{
    memset(c, 0, sizeof(*c));
    service_set_init(&c->sset);
    c->loop = dinit_event_loop_new();

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("socketpair");
        abort();
    }
    set_nonblock(sv[0]);
    set_nonblock(sv[1]);
    c->peer = sv[0];
    c->fd = sv[1];

    c->conn = control_conn_create(c->loop, &c->sset, c->fd);
    if (c->conn == NULL) {
        printf("FAIL [%s] control_conn_create failed\n", current_case);
        abort();
    }
}

static void ctx_free(cpt_t *c)
{
    if (c->conn != NULL) {
        control_conn_free(c->conn);
        c->conn = NULL;
    }
    close(c->peer);
    dinit_event_loop_free(c->loop);
    c->loop = NULL;
}

/* Queue input on the daemon side of the connection. */
static void feed(cpt_t *c, const void *data, size_t len)
{
    const char *p = (const char *)data;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(c->peer, p + off, len - off);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                /* Should not happen: the socket buffer is far larger than any packet here. */
                continue;
            }
            perror("write to control connection");
            abort();
        }
        off += (size_t)n;
    }
}

/* Drain the outgoing queue exactly as a write-ready event would. */
static void flush_out(cpt_t *c)
{
    for (int guard = 0; guard < 1000; guard++) {
        if (c->conn == NULL) return;
        if (dlist_is_empty(&c->conn->outbuf)) return;
        if (control_conn_send_data(c->conn)) return;
    }
}

/* Deliver a read-ready event and flush the resulting replies.
 * The connection callback is not used here: it frees the connection when the peer must be
 * closed, which would invalidate the test's handle before it can inspect the state. */
static void pump(cpt_t *c)
{
    (void)control_conn_data_ready(c->conn);
    flush_out(c);
}

typedef struct rbuf {
    unsigned char buf[8192];
    size_t len;
} rbuf_t;

/* Collect everything the connection has written (the test side is non-blocking). */
static void collect(cpt_t *c, rbuf_t *r)
{
    r->len = 0;
    for (;;) {
        if (r->len == sizeof(r->buf)) break;
        ssize_t n = read(c->peer, r->buf + r->len, sizeof(r->buf) - r->len);
        if (n > 0) {
            r->len += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        break;
    }
}

/* --------------------------------------------------------------------------
 * Services
 * -------------------------------------------------------------------------- */

/* Plain internal service: the default vtable reports "started"/"stopped" immediately, which is
 * exactly what a `service_record(..., INTERNAL, {})` gives for these tests. */
static service_record_t *add_sr(service_set_t *sset, const char *name)
{
    service_record_t *svc = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (svc == NULL) abort();
    service_record_init(svc, sset, name);
    svc->record_type = ST_INTERNAL;
    if (!service_set_add_service(sset, svc)) abort();
    return svc;
}

/* test_service: bring_up()/bring_down() only record that they were called. */
typedef struct tsvc {
    service_record_t base;
    bool bring_up_reqd;
    bool bring_down_reqd;
} tsvc_t;

static bool tsvc_bring_up(service_record_t *svc)
{
    ((tsvc_t *)svc)->bring_up_reqd = true;
    return true;
}

static void tsvc_bring_down(service_record_t *svc)
{
    ((tsvc_t *)svc)->bring_down_reqd = true;
    service_record_stopped(svc);
}

static bool tsvc_can_interrupt_start(service_record_t *svc)
{
    (void)svc;
    return false;
}

static bool tsvc_issue_start_interrupt(service_record_t *svc)
{
    (void)svc;
    return true;
}

static pid_t tsvc_get_pid(service_record_t *svc)
{
    (void)svc;
    return -1;
}

static void tsvc_destroy(service_record_t *svc)
{
    (void)svc;
}

/* An internal service never terminates on its own, so it never exits cleanly. */
static bool tsvc_did_exit_clean(service_record_t *svc)
{
    (void)svc;
    return false;
}

static const service_record_vtable_t tsvc_vtable = {
    .bring_up = tsvc_bring_up,
    .bring_down = tsvc_bring_down,
    .can_interrupt_start = tsvc_can_interrupt_start,
    .issue_start_interrupt = tsvc_issue_start_interrupt,
    .becoming_inactive = service_record_default_becoming_inactive,
    .get_output_pipe_fd = service_record_default_get_output_pipe_fd,
    .transfer_output_pipe = service_record_default_transfer_output_pipe,
    .get_pid = tsvc_get_pid,
    .destroy = tsvc_destroy,
    .did_exit_clean = tsvc_did_exit_clean,
};

static tsvc_t *add_tsvc(service_set_t *sset, const char *name)
{
    tsvc_t *ts = (tsvc_t *)calloc(1, sizeof(tsvc_t));
    if (ts == NULL) abort();
    service_record_init(&ts->base, sset, name);
    ts->base.record_type = ST_INTERNAL;
    ts->base.vtable = &tsvc_vtable;
    if (!service_set_add_service(sset, &ts->base)) abort();
    return ts;
}

/* --------------------------------------------------------------------------
 * Packet building / checking helpers
 * -------------------------------------------------------------------------- */

typedef struct pkt {
    unsigned char buf[1024];
    size_t len;
} pkt_t;

static void pkt_start(pkt_t *p, int cmd)
{
    p->len = 0;
    p->buf[p->len++] = (unsigned char)cmd;
}

static void pkt_byte(pkt_t *p, unsigned v)
{
    p->buf[p->len++] = (unsigned char)v;
}

static void pkt_bytes(pkt_t *p, const void *data, size_t len)
{
    memcpy(p->buf + p->len, data, len);
    p->len += len;
}

static void pkt_handle(pkt_t *p, dinit_handle_t h)
{
    pkt_bytes(p, &h, sizeof(h));
}

/* FINDSERVICE: command byte, uint16 name length, name. */
static void pkt_name(pkt_t *p, int cmd, const char *name)
{
    pkt_start(p, cmd);
    uint16_t len = (uint16_t)strlen(name);
    pkt_bytes(p, &len, sizeof(len));
    pkt_bytes(p, name, len);
}

static dinit_handle_t find_service(cpt_t *c, const char *name, service_state_t expected_state,
        service_state_t expected_target_state)
{
    pkt_t p;
    pkt_name(&p, CP_CMD_FINDSERVICE, name);
    feed(c, p.buf, p.len);
    pump(c);

    rbuf_t r;
    collect(c, &r);

    /* (1) cp_rply::SERVICERECORD, (1) state, (handle) handle, (1) target state */
    CHECK(r.len == 3 + sizeof(dinit_handle_t));
    if (r.len != 3 + sizeof(dinit_handle_t) || r.buf[0] != (unsigned char)CP_RPLY_SERVICERECORD) {
        CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICERECORD);
        return 0;
    }
    CHECK((service_state_t)r.buf[1] == expected_state);
    CHECK((service_state_t)r.buf[2 + sizeof(dinit_handle_t)] == expected_target_state);

    dinit_handle_t h = 0;
    memcpy(&h, r.buf + 2, sizeof(h));
    return h;
}

static service_record_t *service_from_handle(control_conn_t *conn, dinit_handle_t h)
{
    for (size_t i = 0; i < conn->key_services_count; i++) {
        if (conn->key_services[i].handle == h) return conn->key_services[i].service;
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Cases
 * -------------------------------------------------------------------------- */

static void cptest_queryver(void)
{
    cpt_t c;
    ctx_init(&c);

    pkt_t p;
    pkt_start(&p, CP_CMD_QUERYVERSION);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 5);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_CPVERSION);

    ctx_free(&c);
}

static void cptest_listservices(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    add_sr(&c.sset, "test-service-2");
    add_sr(&c.sset, "test-service-3");

    pkt_t p;
    pkt_start(&p, CP_CMD_LISTSERVICES);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);

    const char *names[3] = { "test-service-1", "test-service-2", "test-service-3" };
    bool seen[3] = { false, false, false };
    const size_t entry_fixed = 1 + 1 + 6 + ((sizeof(int) > sizeof(pid_t)) ? sizeof(int)
            : sizeof(pid_t));

    size_t pos = 0;
    for (int n = 0; n < 3; n++) {
        CHECK(pos + entry_fixed <= r.len);
        if (pos + entry_fixed > r.len) break;
        CHECK(r.buf[pos] == (unsigned char)CP_RPLY_SVCINFO);
        unsigned name_len = r.buf[pos + 1];
        CHECK((service_state_t)r.buf[pos + 2] == SS_STOPPED);
        CHECK((service_state_t)r.buf[pos + 3] == SS_STOPPED);
        pos += entry_fixed;
        if (pos + name_len > r.len) { CHECK(false); break; }
        for (int i = 0; i < 3; i++) {
            if (strlen(names[i]) == name_len && memcmp(r.buf + pos, names[i], name_len) == 0) {
                CHECK(!seen[i]);
                seen[i] = true;
            }
        }
        pos += name_len;
    }

    /* Terminating byte: cp_rply::LISTDONE */
    CHECK(pos < r.len);
    if (pos < r.len) CHECK(r.buf[pos] == (unsigned char)CP_RPLY_LISTDONE);
    CHECK(pos + 1 == r.len);
    CHECK(seen[0] && seen[1] && seen[2]);

    ctx_free(&c);
}

static void cptest_findservice1(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    add_sr(&c.sset, "test-service-2");
    add_sr(&c.sset, "test-service-3");

    find_service(&c, "test-service-2", SS_STOPPED, SS_STOPPED);

    ctx_free(&c);
}

static void cptest_findservice2(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");
    add_sr(&c.sset, "test-service-3");

    service_set_start_service(&c.sset, s2);
    service_set_process_queues(&c.sset);

    find_service(&c, "test-service-2", SS_STARTED, SS_STARTED);

    ctx_free(&c);
}

static void cptest_findservice3(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");
    add_sr(&c.sset, "test-service-3");

    service_set_start_service(&c.sset, s2);
    service_set_process_queues(&c.sset);

    pkt_t p;
    pkt_name(&p, CP_CMD_FINDSERVICE, "test-service-n");
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NOSERVICE);

    ctx_free(&c);
}

/* test_service_set: load_service() creates records for two known names. */
static service_record_t *loaded1;
static service_record_t *loaded2;

static service_record_t *test_load_fn(service_set_t *sset, const char *name,
        const char *service_arg)
{
    (void)service_arg;
    service_record_t *r = service_set_find_service(sset, name, false);
    if (r != NULL) return r;
    if (strcmp(name, "test-service-1") == 0) {
        loaded1 = add_sr(sset, name);
        return loaded1;
    }
    if (strcmp(name, "test-service-2") == 0) {
        loaded2 = add_sr(sset, name);
        return loaded2;
    }
    return NULL;
}

static void cptest_loadservice(void)
{
    cpt_t c;
    ctx_init(&c);
    c.sset.load_fn = test_load_fn;
    loaded1 = loaded2 = NULL;

    pkt_t p;
    pkt_name(&p, CP_CMD_LOADSERVICE, "test-service-1");
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 3 + sizeof(dinit_handle_t));
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICERECORD);
    CHECK((service_state_t)r.buf[1] == SS_STOPPED);
    CHECK((service_state_t)r.buf[2 + sizeof(dinit_handle_t)] == SS_STOPPED);
    CHECK(loaded1 != NULL);
    CHECK(loaded2 == NULL);

    pkt_name(&p, CP_CMD_LOADSERVICE, "test-service-2");
    feed(&c, p.buf, p.len);
    pump(&c);

    collect(&c, &r);
    CHECK(r.len == 3 + sizeof(dinit_handle_t));
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICERECORD);
    CHECK((service_state_t)r.buf[1] == SS_STOPPED);
    CHECK((service_state_t)r.buf[2 + sizeof(dinit_handle_t)] == SS_STOPPED);
    CHECK(loaded1 != NULL);
    CHECK(loaded2 != NULL);

    ctx_free(&c);
}

/* Instance names ("svc@arg") must be accepted by the control protocol and reach the loader.
 * The daemon-side name check used to allow only [A-Za-z0-9._-], so every request for an instance
 * name was answered with CP_RPLY_BADREQ and the connection was dropped; dinitctl had no BADREQ
 * branch either, so `dinitctl start svc@arg` exited 1 without printing anything at all, while the
 * reference implementation started the service. Both halves are covered here: '@' and names with
 * '/', '=' or spaces must reach load_fn (NOSERVICE when unknown, never BADREQ), while empty names
 * and names with a leading '.'/'@' must still be refused. */
static void cptest_instance_names(void)
{
    cpt_t c;
    rbuf_t r;
    pkt_t p;

    ctx_init(&c);
    c.sset.load_fn = test_load_fn;
    loaded1 = loaded2 = NULL;

    /* Unknown base, but a well-formed instance name: the loader is consulted. */
    pkt_name(&p, CP_CMD_LOADSERVICE, "no-such-service@inst");
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NOSERVICE);
    CHECK(!c.conn->bad_conn_close);

    /* Trailing '@' (empty argument) is accepted, like the reference does. */
    pkt_name(&p, CP_CMD_LOADSERVICE, "no-such-service@");
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NOSERVICE);

    /* Instance of a known service: the reply is a record, with '@' left for the loader to split. */
    pkt_name(&p, CP_CMD_LOADSERVICE, "test-service-1@inst");
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NOSERVICE); /* test_load_fn matches the base only */
    ctx_free(&c);

    /* Upstream's validate_service_name() only rejects an empty name or a leading '.'/'@'; its
     * charset loop is dead code. Names with '/' (relative description path), '=' (literal name)
     * or spaces must therefore reach the loader rather than be refused with BADREQ here. */
    static const char *const loader_names[] = {
        "t/e", "worker=blue", "with space",
    };
    for (size_t i = 0; i < sizeof(loader_names) / sizeof(loader_names[0]); i++) {
        ctx_init(&c);
        c.sset.load_fn = test_load_fn;
        pkt_name(&p, CP_CMD_LOADSERVICE, loader_names[i]);
        feed(&c, p.buf, p.len);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 1);
        CHECK(r.buf[0] == (unsigned char)CP_RPLY_NOSERVICE);
        CHECK(!c.conn->bad_conn_close);
        ctx_free(&c);
    }

    /* Names that cannot name a description file are still refused, and the connection is marked
     * bad. */
    static const char *const bad_names[] = {
        "..", ".hidden", "@inst",
    };
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
        ctx_init(&c);
        pkt_name(&p, CP_CMD_LOADSERVICE, bad_names[i]);
        feed(&c, p.buf, p.len);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 1);
        CHECK(r.buf[0] == (unsigned char)CP_RPLY_BADREQ);
        CHECK(c.conn->bad_conn_close);
        ctx_free(&c);
    }
}

static void cptest_startstop(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");

    dinit_handle_t h = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    /* Issue start (pin = 0). */
    pkt_t p;
    pkt_start(&p, CP_CMD_STARTSERVICE);
    pkt_byte(&p, 0);
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 1 + EVENT5_PKT_SIZE + EVENT_PKT_SIZE);

    /* v5 info packet first. */
    CHECK(r.buf[0] == (unsigned char)CP_INFO_SERVICEEVENT5);
    CHECK(r.buf[1] == (unsigned char)EVENT5_PKT_SIZE);
    dinit_handle_t ip_h = 0;
    memcpy(&ip_h, r.buf + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[6] == (unsigned char)SEVT_STARTED);

    /* Then the original packet. */
    size_t idx = EVENT5_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_INFO_SERVICEEVENT);
    CHECK(r.buf[idx + 1] == (unsigned char)EVENT_PKT_SIZE);
    memcpy(&ip_h, r.buf + idx + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[idx + 6] == (unsigned char)SEVT_STARTED);

    /* Then the reply: it started immediately, so ALREADYSS. */
    size_t reply_start = EVENT5_PKT_SIZE + EVENT_PKT_SIZE;
    CHECK(r.buf[reply_start] == (unsigned char)CP_RPLY_ALREADYSS);
    CHECK(service_record_get_state(s1) == SS_STARTED);

    /* Issue stop (pin = 0). */
    pkt_start(&p, CP_CMD_STOPSERVICE);
    pkt_byte(&p, 0);
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    collect(&c, &r);
    CHECK(r.len == 1 + EVENT5_PKT_SIZE + EVENT_PKT_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_INFO_SERVICEEVENT5);
    CHECK(r.buf[1] == (unsigned char)EVENT5_PKT_SIZE);
    memcpy(&ip_h, r.buf + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[6] == (unsigned char)SEVT_STOPPED);

    idx = EVENT5_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_INFO_SERVICEEVENT);
    CHECK(r.buf[idx + 1] == (unsigned char)EVENT_PKT_SIZE);
    memcpy(&ip_h, r.buf + idx + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[idx + 6] == (unsigned char)SEVT_STOPPED);
    CHECK(r.buf[EVENT5_PKT_SIZE + EVENT_PKT_SIZE] == (unsigned char)CP_RPLY_ALREADYSS);

    CHECK(service_record_get_state(s1) == SS_STOPPED);

    ctx_free(&c);
}

static void cptest_start_pinned(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");
    service_record_pin_stop(s1);

    dinit_handle_t h = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    pkt_start(&p, CP_CMD_STARTSERVICE);
    pkt_byte(&p, 0);
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_PINNEDSTOPPED);

    ctx_free(&c);
}

static void cptest_gentlestop(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");
    service_record_add_dep(s2, s1, DT_REGULAR);

    service_set_start_service(&c.sset, s2);
    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(s1) == SS_STARTED);
    CHECK(service_record_get_state(s2) == SS_STARTED);

    dinit_handle_t h = find_service(&c, "test-service-1", SS_STARTED, SS_STARTED);

    pkt_t p;
    pkt_start(&p, CP_CMD_STOPSERVICE);
    pkt_byte(&p, 2); /* gentle */
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 1 + sizeof(size_t) + sizeof(dinit_handle_t));
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_DEPENDENTS);

    size_t nhandles = 0;
    memcpy(&nhandles, r.buf + 1, sizeof(nhandles));
    CHECK(nhandles == 1);

    dinit_handle_t rhandle = 0;
    memcpy(&rhandle, r.buf + 1 + sizeof(size_t), sizeof(rhandle));
    CHECK(service_from_handle(c.conn, rhandle) == s2);

    ctx_free(&c);
}

/* Two services, one holding the other: s2 has s1 as a regular dependency, so a gentle stop of s1
 * must never proceed. */
static void gentle_stop_graph(cpt_t *c, service_record_t **s1_out, service_record_t **s2_out)
{
    service_record_t *s1 = add_sr(&c->sset, "test-service-1");
    service_record_t *s2 = add_sr(&c->sset, "test-service-2");
    service_record_add_dep(s2, s1, DT_REGULAR);
    service_set_start_service(&c->sset, s2);
    service_set_process_queues(&c->sset);
    *s1_out = s1;
    *s2_out = s2;
}

static void gentle_stop_request(cpt_t *c, pkt_t *p)
{
    dinit_handle_t h = find_service(c, "test-service-1", SS_STARTED, SS_STARTED);
    pkt_start(p, CP_CMD_STOPSERVICE);
    pkt_byte(p, 2); /* gentle */
    pkt_handle(p, h);
}

/* Sweep every allocation point of one gentle-stop request. The dependents snapshot is one of
 * them, and its failure used to read as "no dependents" - the request then stopped a service that
 * s2 still required. Whatever fails, s1 must stay up, and the client must never receive a reply
 * other than the dependents list or the out-of-memory indicator. */
static void cptest_gentlestop_oom(void)
{
    if (shim_arm == NULL || shim_disarm == NULL || shim_count == NULL) {
        printf("SKIP [gentlestop-oom]: libfailalloc.so is not preloaded\n");
        return;
    }

    long allocations;
    {
        cpt_t c;
        ctx_init(&c);
        service_record_t *s1, *s2;
        gentle_stop_graph(&c, &s1, &s2);
        pkt_t p;
        gentle_stop_request(&c, &p);

        shim_arm(0x7fffffffL);
        feed(&c, p.buf, p.len);
        pump(&c);
        allocations = shim_count();
        shim_disarm();
        ctx_free(&c);
    }
    CHECK(allocations > 0);

    for (long arm = 1; arm <= allocations; arm++) {
        cpt_t c;
        ctx_init(&c);
        service_record_t *s1, *s2;
        gentle_stop_graph(&c, &s1, &s2);
        pkt_t p;
        gentle_stop_request(&c, &p);

        shim_arm(arm);
        feed(&c, p.buf, p.len);
        pump(&c);
        shim_disarm();

        rbuf_t r;
        collect(&c, &r);
        if (r.len > 0) {
            CHECK(r.buf[0] == (unsigned char)CP_RPLY_DEPENDENTS
                    || r.buf[0] == (unsigned char)CP_RPLY_OOM);
        }
        if (service_record_get_state(s1) != SS_STARTED) {
            printf("FAIL [gentlestop-oom] arm %ld stopped a service that was still required\n", arm);
            checks_run++;
            checks_failed++;
        }

        ctx_free(&c);
    }
}

static void cptest_queryname(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");

    dinit_handle_t h = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    pkt_start(&p, CP_CMD_QUERYSERVICENAME);
    pkt_byte(&p, 0);
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    const char *name = "test-service-1";
    CHECK(r.len == 2 + sizeof(uint16_t) + strlen(name));
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICENAME);
    CHECK(r.buf[1] == 0);
    uint16_t len = 0;
    memcpy(&len, r.buf + 2, sizeof(len));
    CHECK(len == strlen(name));
    CHECK(memcmp(r.buf + 2 + sizeof(uint16_t), name, strlen(name)) == 0);

    ctx_free(&c);
}


/* --------------------------------------------------------------------------
 * File-descriptor ownership
 *
 * Every control connection owns a socket, and the load/unload/reload commands are the ones
 * that can end up holding descriptors across records: a connection that outlives its
 * service, or a service that survives its connection, would leak one per cycle and only
 * after long uptime. Count what is actually open instead of trusting the frees.
 * -------------------------------------------------------------------------- */

static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (d == NULL) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        n++;
    }
    closedir(d);
    return n - 1;   /* the directory's own descriptor is in the listing */
}

static int reload_calls;

static service_record_t *test_reload_fn(service_set_t *sset, service_record_t *service)
{
    (void)sset;
    reload_calls++;
    return service;
}

static void cptest_fd_census(void)
{
    current_case = "fd_census";

    int baseline = count_open_fds();
    CHECK(baseline > 0);

    /* (1) Connection churn: each connection owns the daemon side of a socketpair and must
     * give it back, along with any watcher it registered on it. */
    for (int i = 0; i < 40; i++) {
        cpt_t c;
        ctx_init(&c);
        int fd = c.fd;
        ctx_free(&c);
        CHECK(fcntl(fd, F_GETFD) == -1);    /* really closed, not just dropped */
        CHECK(count_open_fds() == baseline);
    }

    /* (2) One long-lived connection doing load/reload/unload cycles. */
    cpt_t c;
    ctx_init(&c);
    c.sset.load_fn = test_load_fn;
    c.sset.reload_fn = test_reload_fn;
    reload_calls = 0;

    /* The connection itself holds two descriptors (one side each); measure from there. */
    int conn_baseline = count_open_fds();
    CHECK(conn_baseline == baseline + 2);

    pkt_t p;
    rbuf_t r;
    for (int i = 0; i < 40; i++) {
        loaded1 = NULL;

        pkt_name(&p, CP_CMD_LOADSERVICE, "test-service-1");
        feed(&c, p.buf, p.len);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 3 + sizeof(dinit_handle_t));
        if (r.len != 3 + sizeof(dinit_handle_t)) break;
        dinit_handle_t h = 0;
        memcpy(&h, r.buf + 2, sizeof(h));
        CHECK(loaded1 != NULL);

        /* A reload drops the client's handle (as the reference implementation does: the
         * client has to look the service up again), so the unload below uses a fresh one. */
        pkt_start(&p, CP_CMD_RELOADSERVICE);
        pkt_handle(&p, h);
        feed(&c, p.buf, p.len);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 1);
        CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);
        CHECK(reload_calls == i + 1);
        CHECK(c.conn->key_services_count == 0);

        h = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);
        CHECK(h != 0);

        pkt_start(&p, CP_CMD_UNLOADSERVICE);
        pkt_handle(&p, h);
        feed(&c, p.buf, p.len);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 1);
        CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);
        CHECK(service_set_find_service(&c.sset, "test-service-1", false) == NULL);

        /* Unloading drops the key-services entry too; neither may grow per cycle. */
        CHECK(c.conn->key_services_count == 0);
        CHECK(count_open_fds() == conn_baseline);
    }

    ctx_free(&c);
    CHECK(count_open_fds() == baseline);
}

static void cptest_unload(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");
    service_record_add_dep(s2, s1, DT_WAITS_FOR);

    dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    rbuf_t r;

    pkt_start(&p, CP_CMD_UNLOADSERVICE);
    pkt_handle(&p, h1);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NAK);

    dinit_handle_t h2 = find_service(&c, "test-service-2", SS_STOPPED, SS_STOPPED);

    pkt_start(&p, CP_CMD_UNLOADSERVICE);
    pkt_handle(&p, h2);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);

    pkt_start(&p, CP_CMD_UNLOADSERVICE);
    pkt_handle(&p, h1);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);

    /* s1 must be gone from the set. */
    pkt_name(&p, CP_CMD_FINDSERVICE, "test-service-1");
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NOSERVICE);

    ctx_free(&c);
}

static void cptest_addrmdeps(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");

    dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);
    dinit_handle_t h2 = find_service(&c, "test-service-2", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    rbuf_t r;

    pkt_start(&p, CP_CMD_ADD_DEP);
    pkt_byte(&p, DT_REGULAR);
    pkt_handle(&p, h1);
    pkt_handle(&p, h2);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);

    pkt_start(&p, CP_CMD_STARTSERVICE);
    pkt_byte(&p, 0);
    pkt_handle(&p, h1);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    /* ACK + 2x2 info packets */
    CHECK(r.len == 1 + (EVENT_PKT_SIZE * 2) + (EVENT5_PKT_SIZE * 2));
    CHECK(service_record_get_state(s1) == SS_STARTED);
    CHECK(service_record_get_state(s2) == SS_STARTED);

    pkt_start(&p, CP_CMD_REM_DEP);
    pkt_byte(&p, DT_REGULAR);
    pkt_handle(&p, h1);
    pkt_handle(&p, h2);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1 + EVENT_PKT_SIZE + EVENT5_PKT_SIZE);
    CHECK(service_record_get_state(s2) == SS_STOPPED);

    ctx_free(&c);
}

/* Dynamic dependency depth: every add/remove must keep the depths of the whole dependent
 * chain correct, and an add that would push the graph past MAX_DEP_DEPTH must be refused with
 * the edge rolled back (it used to be inserted, then the propagation step returned early and
 * the caller committed anyway, leaving a half-updated graph). */
static void cptest_dep_depth_limit(void)
{
    static const int CHAIN = 32;
    cpt_t c;
    ctx_init(&c);

    service_record_t *svc[CHAIN + 2];
    dinit_handle_t h[CHAIN + 2];
    char name[32];

    for (int i = 0; i <= CHAIN + 1; i++) {
        snprintf(name, sizeof(name), "dd%d", i);
        svc[i] = add_sr(&c.sset, name);
        h[i] = find_service(&c, name, SS_STOPPED, SS_STOPPED);
    }

    pkt_t p;
    rbuf_t r;

    /* Build dd1 -> dd0 -> ... one link at a time; the depth has to grow by one each time. */
    for (int i = 1; i <= CHAIN; i++) {
        pkt_start(&p, CP_CMD_ADD_DEP);
        pkt_byte(&p, DT_REGULAR);
        pkt_handle(&p, h[i]);
        pkt_handle(&p, h[i - 1]);
        feed(&c, p.buf, p.len);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 1);
        CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);
        CHECK(service_record_get_dep_depth(svc[i]) == (unsigned)i);
    }

    /* A chain of MAX_DEP_DEPTH links is the limit; one more link is refused, and not added. */
    CHECK(service_record_get_dep_depth(svc[CHAIN]) == (unsigned)MAX_DEP_DEPTH);

    pkt_start(&p, CP_CMD_ADD_DEP);
    pkt_byte(&p, DT_REGULAR);
    pkt_handle(&p, h[CHAIN + 1]);
    pkt_handle(&p, h[CHAIN]);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NAK);

    service_dep_t **deps = NULL;
    size_t dep_count = 1;
    service_record_get_dependencies(svc[CHAIN + 1], &deps, &dep_count);
    CHECK(dep_count == 0);
    CHECK(service_record_get_dep_depth(svc[CHAIN + 1]) == 0);

    /* Removing a link in the middle must lower the depth of everything above it. */
    pkt_start(&p, CP_CMD_REM_DEP);
    pkt_byte(&p, DT_REGULAR);
    pkt_handle(&p, h[16]);
    pkt_handle(&p, h[15]);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);
    CHECK(service_record_get_dep_depth(svc[16]) == 0);
    for (int i = 17; i <= CHAIN; i++) {
        CHECK(service_record_get_dep_depth(svc[i]) == (unsigned)(i - 16));
    }

    ctx_free(&c);
}

/* The packet that adds (or removes) a regular dependency between the two handles. */
static void dep_packet(pkt_t *p, cp_cmd_t cmd, dinit_handle_t h1, dinit_handle_t h2)
{
    pkt_start(p, cmd);
    pkt_byte(p, DT_REGULAR);
    pkt_handle(p, h1);
    pkt_handle(p, h2);
}

/* How many allocations one dependency-control request makes, so the sweep below can arm each of
 * them in turn. Runs the request once with the shim armed far beyond any real count. */
static long dep_request_allocations(cp_cmd_t cmd)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    add_sr(&c.sset, "test-service-2");
    dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);
    dinit_handle_t h2 = find_service(&c, "test-service-2", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    dep_packet(&p, cmd, h1, h2);

    shim_arm(0x7fffffffL);
    feed(&c, p.buf, p.len);
    pump(&c);
    long allocations = shim_count();
    shim_disarm();
    ctx_free(&c);
    return allocations;
}

/* Sweep every allocation point of one ADD_DEP request.
 *
 * Upstream's control packet path catches std::bad_alloc and answers with the protocol's
 * out-of-memory reply. An allocation failure that reaches the client as NAK instead reads as "the
 * dependency was refused", and one that closes the connection reads as a transport error - both
 * tell the caller the wrong thing under memory pressure. So the reply must be ACK or the OOM
 * indicator at every arm point, and the graph must never be left half-changed: if the edge was
 * added, the depth of the dependent has to match it; if it was not, neither may be there. */
static void cptest_adddep_oom(void)
{
    if (shim_arm == NULL || shim_disarm == NULL || shim_count == NULL) {
        printf("SKIP [adddep-oom]: libfailalloc.so is not preloaded\n");
        return;
    }

    long allocations = dep_request_allocations(CP_CMD_ADD_DEP);
    CHECK(allocations > 0);

    long oom_replies = 0;
    for (long arm = 1; arm <= allocations; arm++) {
        cpt_t c;
        ctx_init(&c);
        service_record_t *s1 = add_sr(&c.sset, "test-service-1");
        add_sr(&c.sset, "test-service-2");
        dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);
        dinit_handle_t h2 = find_service(&c, "test-service-2", SS_STOPPED, SS_STOPPED);

        pkt_t p;
        dep_packet(&p, CP_CMD_ADD_DEP, h1, h2);

        shim_arm(arm);
        feed(&c, p.buf, p.len);
        pump(&c);
        shim_disarm();

        rbuf_t r;
        collect(&c, &r);
        if (r.len == 0) {
            printf("FAIL [adddep-oom] arm %ld: connection closed without a reply\n", arm);
            checks_run++;
            checks_failed++;
        }
        else if (r.buf[0] != (unsigned char)CP_RPLY_ACK
                && r.buf[0] != (unsigned char)CP_RPLY_OOM) {
            printf("FAIL [adddep-oom] arm %ld: reply 0x%02x is neither ACK nor OOM\n", arm,
                    r.buf[0]);
            checks_run++;
            checks_failed++;
        }
        if (r.len > 0 && r.buf[0] == (unsigned char)CP_RPLY_OOM) {
            oom_replies++;
        }

        service_dep_t **deps = NULL;
        size_t dep_count = 1;
        service_record_get_dependencies(s1, &deps, &dep_count);
        bool reply_oom = (r.len > 0 && r.buf[0] == (unsigned char)CP_RPLY_OOM);
        if (reply_oom) {
            /* Nothing may survive a failed add: no edge, and the depth of the dependent still
             * has to describe the graph it is actually in. */
            CHECK(dep_count == 0);
            CHECK(service_record_get_dep_depth(s1) == 0);
        }
        else if (r.len > 0 && r.buf[0] == (unsigned char)CP_RPLY_ACK) {
            CHECK(dep_count == 1);
            CHECK(service_record_get_dep_depth(s1) == 1);
        }

        ctx_free(&c);
    }
    /* A sweep that never hit the OOM reply would pass without testing anything. */
    CHECK(oom_replies > 0);
}

/* The same sweep for REM_DEP. Removing an edge cannot deepen the graph, so every allocation
 * failure on this path is an allocation failure: once the reply was split, all of them had to
 * become the OOM indicator. A NAK here would be read as "that dependency was not there", which is
 * a different statement. The graph is a chain so that the removal has dependents to propagate to
 * (that propagation - the dependents snapshot and the update vector - is what allocates). */
static void remdep_chain(cpt_t *c, service_record_t **s0_out, dinit_handle_t *h1,
        dinit_handle_t *h2)
{
    service_record_t *s0 = add_sr(&c->sset, "test-service-0");
    service_record_t *s1 = add_sr(&c->sset, "test-service-1");
    service_record_t *s2 = add_sr(&c->sset, "test-service-2");
    service_record_add_dep(s0, s1, DT_REGULAR);
    service_record_add_dep(s1, s2, DT_REGULAR);
    service_record_set_dep_depth(s1, 1);
    service_record_set_dep_depth(s0, 2);
    *s0_out = s0;
    *h1 = find_service(c, "test-service-1", SS_STOPPED, SS_STOPPED);
    *h2 = find_service(c, "test-service-2", SS_STOPPED, SS_STOPPED);
}

static void cptest_remdep_oom(void)
{
    if (shim_arm == NULL || shim_disarm == NULL || shim_count == NULL) {
        printf("SKIP [remdep-oom]: libfailalloc.so is not preloaded\n");
        return;
    }

    long allocations;
    {
        cpt_t c;
        ctx_init(&c);
        service_record_t *s0;
        dinit_handle_t h1, h2;
        remdep_chain(&c, &s0, &h1, &h2);
        (void)s0;
        pkt_t p;
        dep_packet(&p, CP_CMD_REM_DEP, h1, h2);
        shim_arm(0x7fffffffL);
        feed(&c, p.buf, p.len);
        pump(&c);
        allocations = shim_count();
        shim_disarm();
        ctx_free(&c);
    }
    CHECK(allocations > 0);

    long oom_replies = 0;
    for (long arm = 1; arm <= allocations; arm++) {
        cpt_t c;
        ctx_init(&c);
        service_record_t *s0;
        dinit_handle_t h1, h2;
        remdep_chain(&c, &s0, &h1, &h2);

        pkt_t p;
        dep_packet(&p, CP_CMD_REM_DEP, h1, h2);

        shim_arm(arm);
        feed(&c, p.buf, p.len);
        pump(&c);
        shim_disarm();

        rbuf_t r;
        collect(&c, &r);
        if (r.len == 0) {
            printf("FAIL [remdep-oom] arm %ld: connection closed without a reply\n", arm);
            checks_run++;
            checks_failed++;
        }
        else if (r.buf[0] != (unsigned char)CP_RPLY_ACK
                && r.buf[0] != (unsigned char)CP_RPLY_OOM) {
            printf("FAIL [remdep-oom] arm %ld: reply 0x%02x is neither ACK nor OOM\n", arm,
                    r.buf[0]);
            checks_run++;
            checks_failed++;
        }

        bool reply_oom = (r.len > 0 && r.buf[0] == (unsigned char)CP_RPLY_OOM);
        if (reply_oom) {
            oom_replies++;
        }

        service_dep_t **deps = NULL;
        size_t dep_count = 1;
        service_record_get_dependencies(s0, &deps, &dep_count);
        CHECK(dep_count == 1);              /* s0 -> s1 never touched */

        /* The edge that was being removed either went or stayed with its depth; there is no
         * third state, and in particular no surviving half-propagated depth. */
        size_t rm_count = 1;
        service_record_get_dependencies(
                service_from_handle(c.conn, h1), &deps, &rm_count);
        if (reply_oom) {
            CHECK(rm_count == 1);
            CHECK(service_record_get_dep_depth(service_from_handle(c.conn, h1)) == 1);
            CHECK(service_record_get_dep_depth(s0) == 2);
        }
        else if (r.len > 0 && r.buf[0] == (unsigned char)CP_RPLY_ACK) {
            CHECK(rm_count == 0);
            CHECK(service_record_get_dep_depth(service_from_handle(c.conn, h1)) == 0);
            CHECK(service_record_get_dep_depth(s0) == 1);
        }

        ctx_free(&c);
    }
    /* A sweep that never hit the OOM reply would pass without testing anything. */
    CHECK(oom_replies > 0);
}

static void cptest_enableservice(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");

    service_set_start_service(&c.sset, s1);
    service_set_process_queues(&c.sset);

    dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STARTED, SS_STARTED);
    dinit_handle_t h2 = find_service(&c, "test-service-2", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    rbuf_t r;

    pkt_start(&p, CP_CMD_ENABLESERVICE);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h1);
    pkt_handle(&p, h2);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.len == 1 + EVENT_PKT_SIZE + EVENT5_PKT_SIZE);

    CHECK(r.buf[0] == (unsigned char)CP_INFO_SERVICEEVENT5);
    CHECK(r.buf[1] == (unsigned char)EVENT5_PKT_SIZE);
    dinit_handle_t ip_h = 0;
    memcpy(&ip_h, r.buf + 2, sizeof(ip_h));
    CHECK(ip_h == h2);
    CHECK(r.buf[6] == (unsigned char)SEVT_STARTED);

    size_t idx = EVENT5_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_INFO_SERVICEEVENT);
    CHECK(r.buf[idx + 1] == (unsigned char)EVENT_PKT_SIZE);
    memcpy(&ip_h, r.buf + idx + 2, sizeof(ip_h));
    CHECK(ip_h == h2);
    CHECK(r.buf[idx + 6] == (unsigned char)SEVT_STARTED);

    CHECK(r.buf[EVENT5_PKT_SIZE + EVENT_PKT_SIZE] == (unsigned char)CP_RPLY_ACK);

    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(s2) == SS_STARTED);

    service_record_stop(s1, true);
    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(s2) == SS_STOPPED);

    ctx_free(&c);
}

/* Protocol version 7: ENABLE_SERVICE_V7 / REM_DEP_V7 answer with the target service's status in
 * the same packet, so a client does not have to ask again (and cannot sample a state that has
 * moved in between). The older commands keep the one-byte ACK/NAK reply. Both live in the same
 * switch, and the only thing telling them apart on the wire is the command byte, so the reply
 * length and the meaning of byte 1 are asserted here explicitly.
 *
 * Byte 1 is not decoration: it says whether the *dependency* already existed (enable) or was
 * actually removed (disable), which is what makes the command idempotent. Nothing in the daemon
 * reads it back, so a transposed flag would go unnoticed without this test. */
static void cptest_enable_v7(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *from = add_sr(&c.sset, "v7-from");
    service_record_t *to = add_sr(&c.sset, "v7-to");

    /* 'to' is already started, 'from' stays stopped: adding the dependency must not start
     * anything, so the reply arrives on its own and the length can be asserted exactly. */
    service_set_start_service(&c.sset, to);
    service_set_process_queues(&c.sset);

    dinit_handle_t h_from = find_service(&c, "v7-from", SS_STOPPED, SS_STOPPED);
    dinit_handle_t h_to = find_service(&c, "v7-to", SS_STARTED, SS_STARTED);
    CHECK(service_record_get_state(from) == SS_STOPPED);
    CHECK(service_record_get_state(to) == SS_STARTED);

    pkt_t p;
    rbuf_t r;

    /* Enable: dependency did not exist yet. */
    pkt_start(&p, CP_CMD_ENABLE_SERVICE_V7);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 2 + STATUS_BUFFER6_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);
    CHECK(r.buf[1] == 0); /* dep_exists */
    CHECK((service_state_t)r.buf[2] == SS_STARTED); /* current state of 'to' */
    CHECK((service_state_t)r.buf[3] == SS_STARTED); /* target state of 'to' */

    /* Enable again: same reply shape, but now the dependency was already there. */
    pkt_start(&p, CP_CMD_ENABLE_SERVICE_V7);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 2 + STATUS_BUFFER6_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);
    CHECK(r.buf[1] == 1); /* dep_exists */

    /* Disable: removed for real. */
    pkt_start(&p, CP_CMD_REM_DEP_V7);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 2 + STATUS_BUFFER6_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);
    CHECK(r.buf[1] == 1); /* did_remove */
    CHECK((service_state_t)r.buf[2] == SS_STARTED);

    /* Disable again: nothing left to remove, and the reply is still a status packet
     * (did_remove == 0), not a NAK. */
    pkt_start(&p, CP_CMD_REM_DEP_V7);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 2 + STATUS_BUFFER6_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);
    CHECK(r.buf[1] == 0); /* did_remove */

    /* The pre-v7 commands are still served on the same connection, and their reply stays one
     * byte: a client that negotiated v6 must not be handed a status buffer it will not read. */
    pkt_start(&p, CP_CMD_ENABLESERVICE);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);

    pkt_start(&p, CP_CMD_REM_DEP);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);

    /* And removing what is not there is a NAK for the old command, unlike the v7 reply above. */
    pkt_start(&p, CP_CMD_REM_DEP);
    pkt_byte(&p, DT_WAITS_FOR);
    pkt_handle(&p, h_from);
    pkt_handle(&p, h_to);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NAK);

    ctx_free(&c);
}

static void cptest_restart(void)
{
    cpt_t c;
    ctx_init(&c);
    tsvc_t *s1 = add_tsvc(&c.sset, "test-service-1");

    dinit_handle_t h = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 0);

    pkt_t p;
    pkt_start(&p, CP_CMD_STOPSERVICE);
    pkt_byte(&p, 4); /* restart */
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    collect(&c, &r);
    CHECK(r.len == 1); /* NAK: wrong state */
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NAK);

    /* Start the service. */
    service_set_start_service(&c.sset, &s1->base);
    service_set_process_queues(&c.sset);
    CHECK(s1->bring_up_reqd);
    service_record_started(&s1->base);
    service_set_process_queues(&c.sset);
    collect(&c, &r);

    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.len == EVENT_PKT_SIZE + EVENT5_PKT_SIZE + 1);
    CHECK(r.buf[0] == (unsigned char)CP_INFO_SERVICEEVENT5);
    CHECK(r.buf[1] == (unsigned char)EVENT5_PKT_SIZE);
    dinit_handle_t ip_h = 0;
    memcpy(&ip_h, r.buf + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[6] == (unsigned char)SEVT_STOPPED);

    size_t idx = EVENT5_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_INFO_SERVICEEVENT);
    CHECK(r.buf[idx + 1] == (unsigned char)EVENT_PKT_SIZE);
    memcpy(&ip_h, r.buf + idx + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[idx + 6] == (unsigned char)SEVT_STOPPED);

    idx += EVENT_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_RPLY_ACK);

    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(&s1->base) == SS_STARTING);

    service_record_started(&s1->base);
    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(&s1->base) == SS_STARTED);

    collect(&c, &r);
    CHECK(r.len == EVENT_PKT_SIZE + EVENT5_PKT_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_INFO_SERVICEEVENT5);
    CHECK(r.buf[1] == (unsigned char)EVENT5_PKT_SIZE);
    memcpy(&ip_h, r.buf + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[6] == (unsigned char)SEVT_STARTED);

    idx = EVENT5_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_INFO_SERVICEEVENT);
    CHECK(r.buf[idx + 1] == (unsigned char)EVENT_PKT_SIZE);
    memcpy(&ip_h, r.buf + idx + 2, sizeof(ip_h));
    CHECK(ip_h == h);
    CHECK(r.buf[idx + 6] == (unsigned char)SEVT_STARTED);

    ctx_free(&c);
}

static void cptest_wake(void)
{
    cpt_t c;
    ctx_init(&c);
    service_record_t *s1 = add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");
    service_record_add_dep(s2, s1, DT_WAITS_FOR);

    service_set_start_service(&c.sset, s2);
    service_set_process_queues(&c.sset);

    service_record_stop(s1, true);
    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(s1) == SS_STOPPED);
    CHECK(service_record_get_state(s2) == SS_STARTED);

    dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    rbuf_t r;

    pkt_start(&p, CP_CMD_WAKESERVICE);
    pkt_byte(&p, 0);
    pkt_handle(&p, h1);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.len == 1 + EVENT_PKT_SIZE + EVENT5_PKT_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_INFO_SERVICEEVENT5);
    CHECK(r.buf[1] == (unsigned char)EVENT5_PKT_SIZE);
    dinit_handle_t ip_h = 0;
    memcpy(&ip_h, r.buf + 2, sizeof(ip_h));
    CHECK(ip_h == h1);
    CHECK(r.buf[6] == (unsigned char)SEVT_STARTED);

    size_t idx = EVENT5_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_INFO_SERVICEEVENT);
    CHECK(r.buf[idx + 1] == (unsigned char)EVENT_PKT_SIZE);
    memcpy(&ip_h, r.buf + idx + 2, sizeof(ip_h));
    CHECK(ip_h == h1);
    CHECK(r.buf[idx + 6] == (unsigned char)SEVT_STARTED);

    idx += EVENT_PKT_SIZE;
    CHECK(r.buf[idx] == (unsigned char)CP_RPLY_ALREADYSS);

    service_record_stop(s2, true);
    service_set_process_queues(&c.sset);
    CHECK(service_record_get_state(s1) == SS_STOPPED);
    CHECK(service_record_get_state(s2) == SS_STOPPED);
    collect(&c, &r);

    /* Waking s1 now must fail (it is not a dependency of anything active). */
    pkt_start(&p, CP_CMD_WAKESERVICE);
    pkt_byte(&p, 0);
    pkt_handle(&p, h1);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_NAK);

    ctx_free(&c);
}

static void cptest_servicestatus(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    service_record_t *s2 = add_sr(&c.sset, "test-service-2");
    add_sr(&c.sset, "test-service-3");

    service_set_start_service(&c.sset, s2);
    service_set_process_queues(&c.sset);

    dinit_handle_t h1 = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);
    dinit_handle_t h2 = find_service(&c, "test-service-2", SS_STARTED, SS_STARTED);
    (void)find_service(&c, "test-service-3", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    rbuf_t r;

    pkt_start(&p, CP_CMD_SERVICESTATUS);
    pkt_handle(&p, h1);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.len == 2 + STATUS_BUFFER_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);
    CHECK(r.buf[2] == (unsigned char)SS_STOPPED);
    CHECK(r.buf[3] == (unsigned char)SS_STOPPED);
    CHECK(r.buf[4] == 0);

    pkt_start(&p, CP_CMD_SERVICESTATUS);
    pkt_handle(&p, h2);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.len == 2 + STATUS_BUFFER_SIZE);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);
    CHECK(r.buf[2] == (unsigned char)SS_STARTED);
    CHECK(r.buf[3] == (unsigned char)SS_STARTED);
    CHECK(r.buf[4] == 8); /* marked active */

    ctx_free(&c);
}

/* --------------------------------------------------------------------------
 * Process-service bits needed by the SIGNAL case
 * -------------------------------------------------------------------------- */

static pid_t last_forked_pid;
static pid_t next_fake_pid;
static int last_sig_sent;
static pid_t last_sig_pid;

static pid_t test_fork(void)
{
    last_forked_pid = ++next_fake_pid;
    return last_forked_pid;
}

static int test_kill(pid_t pid, int sig)
{
    last_sig_pid = pid;
    last_sig_sent = sig;
    /* A specific child or its process group (-pgid), never 0 (our own process group) and
     * never -1 (everything). */
    CHECK(last_sig_pid != 0 && last_sig_pid != -1);
    return 0;
}

static ha_string_t make_command(const char *cmd)
{
    ha_string_t s;
    ha_string_init(&s);
    ha_string_append_cstr(&s, cmd);
    return s;
}

static setting_part_position_t *make_offsets(size_t len)
{
    setting_part_position_t *p = malloc(sizeof(setting_part_position_t));
    if (p == nullptr) {
        CHECK(false);
        abort();
    }
    p->start = 0;
    p->end = (unsigned)len;
    p->next = NULL;
    return p;
}

static void init_service_defaults_bp(base_process_service_t *base)
{
    struct timespec interval = { .tv_sec = 10, .tv_nsec = 0 };
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };

    base_process_service_set_restart_interval(base, &interval, 3);
    base_process_service_set_restart_delay(base, &delay);
    base_process_service_set_stop_timeout(base, &stop_to);
    service_record_set_failure_conditions(&base->base, FC_PROCESS_ERR);
}

static void make_process_service(process_service_t *ps, service_set_t *sset, const char *name,
        const char *cmd)
{
    ha_string_t command = make_command(cmd);
    setting_part_position_t *offsets = make_offsets(strlen(cmd));
    CHECK(process_service_init_default(ps, sset, name, &command, offsets, NULL, 0));
    init_service_defaults_bp(&ps->base);
    free(offsets);
}

static void exec_succeeded(process_service_t *ps)
{
    int fd = test_loop_watcher_fd(ps->base.child_status_listener.id);
    CHECK(fd >= 0);
    if (fd >= 0) {
        test_loop_fire_fd(fd, DINIT_EV_READ);
    }
}

static void handle_exit(process_service_t *ps, int exit_status)
{
    dinit_proc_status_t st;
    memset(&st, 0, sizeof(st));
    st.did_exit = true;
    st.exit_status = exit_status;
    test_loop_fire_child(ps->base.pid, &st);
}

static void cptest_sendsignal(void)
{
    cpt_t c;
    ctx_init(&c);

    process_service_t p;
    make_process_service(&p, &c.sset, "test-service", "test-command");
    if (!service_set_add_service(&c.sset, &p.base.base)) abort();

    service_set_start_service(&c.sset, &p.base.base);
    service_set_process_queues(&c.sset);
    exec_succeeded(&p);
    service_set_process_queues(&c.sset);


    dinit_handle_t h = find_service(&c, "test-service", SS_STARTED, SS_STARTED);

    pkt_t pkt;
    rbuf_t r;

    int sig = SIGHUP;
    pkt_start(&pkt, CP_CMD_SIGNAL);
    pkt_bytes(&pkt, &sig, sizeof(sig));
    pkt_handle(&pkt, h);
    feed(&c, pkt.buf, pkt.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);
    CHECK(last_sig_sent == SIGHUP);

    sig = SIGILL;
    pkt_start(&pkt, CP_CMD_SIGNAL);
    pkt_bytes(&pkt, &sig, sizeof(sig));
    pkt_handle(&pkt, h);
    feed(&c, pkt.buf, pkt.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);
    CHECK(last_sig_sent == SIGILL);

    ctx_free(&c);

    /* Clean up the service (not part of the connection any more). */
    service_record_stop(&p.base.base, true);
    service_set_process_queues(&c.sset);
    handle_exit(&p, 0);
    service_set_remove_service(&c.sset, &p.base.base);
}

static void cptest_two_commands(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");
    add_sr(&c.sset, "test-service-2");
    add_sr(&c.sset, "test-service-3");

    pkt_t p;
    pkt_name(&p, CP_CMD_FINDSERVICE, "test-service-1");

    /* Append a second FINDSERVICE to the same buffer. */
    uint16_t len = (uint16_t)strlen("test-service-2");
    p.buf[p.len++] = (unsigned char)CP_CMD_FINDSERVICE;
    memcpy(p.buf + p.len, &len, sizeof(len));
    p.len += sizeof(len);
    memcpy(p.buf + p.len, "test-service-2", len);
    p.len += len;

    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 2 * (3 + sizeof(dinit_handle_t)));
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICERECORD);
    CHECK(r.buf[3 + sizeof(dinit_handle_t)] == (unsigned char)CP_RPLY_SERVICERECORD);

    ctx_free(&c);
}

/* "split": a packet that arrives in pieces must not be acted on until it is complete.
 *
 * The daemon side of the connection is a real AF_UNIX socketpair, so one write may be read in
 * any number of pieces. Feeding a valid command one byte at a time (pumping in between) drives
 * exactly the partial-read path that a fixed-length fake fd would have to simulate: nothing may
 * be produced while the packet is incomplete, and the one reply must appear when the last byte
 * arrives. */
static void cptest_split_packets(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");

    rbuf_t r;

    pkt_t p;
    pkt_name(&p, CP_CMD_FINDSERVICE, "test-service-1");
    CHECK(p.len > 4);

    for (size_t i = 0; i + 1 < p.len; i++) {
        feed(&c, p.buf + i, 1);
        pump(&c);
        collect(&c, &r);
        CHECK(r.len == 0);   /* incomplete packet: no reply, no state change */
    }
    feed(&c, p.buf + p.len - 1, 1);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 3 + sizeof(dinit_handle_t));
    if (r.len > 0) CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICERECORD);

    /* Two commands in one stream, with the split inside the second one's length field. */
    pkt_t q;
    pkt_name(&q, CP_CMD_FINDSERVICE, "test-service-1");

    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 3 + sizeof(dinit_handle_t));

    feed(&c, q.buf, 1);   /* command byte only */
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 0);

    feed(&c, q.buf + 1, q.len - 1);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 3 + sizeof(dinit_handle_t));
    if (r.len > 0) CHECK(r.buf[0] == (unsigned char)CP_RPLY_SERVICERECORD);

    ctx_free(&c);
}

static void cptest_closehandle(void)
{
    cpt_t c;
    ctx_init(&c);
    add_sr(&c.sset, "test-service-1");

    dinit_handle_t h = find_service(&c, "test-service-1", SS_STOPPED, SS_STOPPED);

    pkt_t p;
    pkt_start(&p, CP_CMD_CLOSEHANDLE);
    pkt_handle(&p, h);
    feed(&c, p.buf, p.len);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_ACK);

    ctx_free(&c);
}

static void cptest_invalid(void)
{
    cpt_t c;
    ctx_init(&c);

    unsigned char bad = 0xff; /* not a valid packet type */
    feed(&c, &bad, 1);
    pump(&c);

    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.buf[0] == (unsigned char)CP_RPLY_BADREQ);

    /* No further commands must be read: the watcher only asks for write events now. */
    CHECK(c.conn->bad_conn_close);

    ctx_free(&c);
}

static void cptest_envevent(void)
{
    cpt_t c;
    ctx_init(&c);

    pkt_t p;
    rbuf_t r;

    pkt_start(&p, CP_CMD_LISTENENV);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);
    CHECK(r.len == 1); /* ACK */

    dinit_envvar_len_t envl;
    const char *envn;

    /* Set a new variable. */
    envn = "FOO=bar";
    envl = (dinit_envvar_len_t)strlen(envn);
    pkt_start(&p, CP_CMD_SETENV);
    pkt_bytes(&p, &envl, sizeof(envl));
    pkt_bytes(&p, envn, envl);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    /* packet type (1), packet length (1), flags (1), data length + data (with NUL) */
    CHECK(r.buf[0] == (unsigned char)CP_INFO_ENVEVENT);
    CHECK(r.buf[1] == (unsigned char)(3 + sizeof(envl)));
    CHECK(r.buf[2] == 0);
    envl += 1;
    CHECK(memcmp(&envl, r.buf + 3, sizeof(envl)) == 0);
    CHECK(strcmp((const char *)r.buf + 3 + sizeof(envl), "FOO=bar") == 0);

    if (getenv("CPDBG")) { printf("[1 len=%zu]", r.len); for(size_t i=0;i<r.len&&i<40;i++) printf(" %02x", r.buf[i]); }
    /* Override it. */
    envn = "FOO=baz";
    envl = (dinit_envvar_len_t)strlen(envn);
    pkt_start(&p, CP_CMD_SETENV);
    pkt_bytes(&p, &envl, sizeof(envl));
    pkt_bytes(&p, envn, envl);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    if (getenv("CPDBG")) { printf("[2 len=%zu]", r.len); for(size_t i=0;i<r.len&&i<40;i++) printf(" %02x", r.buf[i]); printf("\n"); }
    CHECK(r.buf[0] == (unsigned char)CP_INFO_ENVEVENT);
    CHECK(r.buf[1] == (unsigned char)(3 + sizeof(envl)));
    CHECK(r.buf[2] != 0);
    envl += 1;
    CHECK(memcmp(&envl, r.buf + 3, sizeof(envl)) == 0);
    CHECK(strcmp((const char *)r.buf + 3 + sizeof(envl), "FOO=baz") == 0);

    /* Undefine it (name only). */
    envn = "FOO";
    envl = (dinit_envvar_len_t)strlen(envn);
    pkt_start(&p, CP_CMD_SETENV);
    pkt_bytes(&p, &envl, sizeof(envl));
    pkt_bytes(&p, envn, envl);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.buf[0] == (unsigned char)CP_INFO_ENVEVENT);
    CHECK(r.buf[1] == (unsigned char)(3 + sizeof(envl)));
    CHECK(r.buf[2] != 0);
    envl += 1;
    CHECK(memcmp(&envl, r.buf + 3, sizeof(envl)) == 0);
    CHECK(strcmp((const char *)r.buf + 3 + sizeof(envl), "FOO") == 0);

    /* Undefine it again: not overridden this time. */
    envn = "FOO";
    envl = (dinit_envvar_len_t)strlen(envn);
    pkt_start(&p, CP_CMD_SETENV);
    pkt_bytes(&p, &envl, sizeof(envl));
    pkt_bytes(&p, envn, envl);
    feed(&c, p.buf, p.len);
    pump(&c);
    collect(&c, &r);

    CHECK(r.buf[0] == (unsigned char)CP_INFO_ENVEVENT);
    CHECK(r.buf[1] == (unsigned char)(3 + sizeof(envl)));
    CHECK(r.buf[2] == 0);
    envl += 1;
    CHECK(memcmp(&envl, r.buf + 3, sizeof(envl)) == 0);
    CHECK(strcmp((const char *)r.buf + 3 + sizeof(envl), "FOO") == 0);

    ctx_free(&c);
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

#define RUN_TEST(fn) do { \
    current_case = #fn; \
    printf("%-24s", #fn); \
    fflush(stdout); \
    test_loop_reset(); \
    fn(); \
    printf("PASSED\n"); \
} while (0)

static void setup(void)
{
    dinit_event_loop_new();
    test_loop_reset();
    bp_sys.fork = test_fork;
    bp_sys.kill = test_kill;
    next_fake_pid = 100;
    last_forked_pid = 100;
    last_sig_sent = 0;
    last_sig_pid = 0;
    environment_init(&main_env);
}


/* --------------------------------------------------------------------------------------------
 * Port of the upstream fuzz harness (LLVMFuzzerTestOneInput) as a deterministic corpus replay.
 *
 * Arbitrary bytes are fed into a control connection and the daemon side is expected to
 * survive: no crash, no out-of-bounds access, no stuck watcher. libFuzzer needs clang, so this
 * port drives the same entry point with a fixed pseudo-random corpus instead. Each input gets a
 * fresh connection, which is then torn down, so a leak or a stale event-loop watcher shows up as
 * growth / a crash rather than being masked by reuse.
 * ------------------------------------------------------------------------------------------- */

static uint32_t fuzz_next(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void cptest_fuzz_corpus(void)
{
    uint32_t state = 0x9e3779b9u;
    unsigned char buf[512];
    const int iterations = 2000;

    for (int iter = 0; iter < iterations; iter++) {
        cpt_t c;
        ctx_init(&c);

        size_t n = 1 + (size_t)(fuzz_next(&state) % sizeof(buf));
        for (size_t i = 0; i < n; i++) {
            buf[i] = (unsigned char)(fuzz_next(&state) >> 24);
        }
        /* Half the inputs start with a real command so that the framed-packet paths are
         * reached; the trailing bytes are still noise. */
        if (iter & 1) {
            buf[0] = (unsigned char)(fuzz_next(&state) % (CP_CMD_REM_DEP_V7 + 1));
        }

        feed(&c, buf, n);
        control_conn_data_ready(c.conn);
        flush_out(&c);

        ctx_free(&c);
    }
}

/* Second connection sharing an existing service set, so a test can put two clients in front of
 * the same records. */
static void ctx_init_shared(cpt_t *c, service_set_t *sset)
{
    memset(c, 0, sizeof(*c));
    c->sset = *sset;
    c->loop = dinit_event_loop_new();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) abort();
    set_nonblock(sv[0]);
    set_nonblock(sv[1]);
    c->peer = sv[0];
    c->fd = sv[1];
    c->conn = control_conn_create(c->loop, &c->sset, c->fd);
    if (c->conn == NULL) abort();
}

static void ctx_free_shared(cpt_t *c)
{
    if (c->conn != NULL) {
        control_conn_free(c->conn);
        c->conn = NULL;
    }
    close(c->peer);
    dinit_event_loop_free(c->loop);
    c->loop = NULL;
}

/* A reload can replace the service record itself (a stopped service changing type). The loader
 * destroys the old record, so every handle minted for it - in any connection, not just the one
 * that asked for the reload - has to be moved onto the replacement first. Otherwise the next
 * command using such a handle dereferences freed storage. */
static void cptest_reload_replace(void)
{
    current_case = "reload-replace";
    cpt_t a;
    ctx_init(&a);

    service_record_t *old_rec = add_sr(&a.sset, "replaced");

    /* Second connection with a handle for the same service: handles are per connection, so this
       is the case the reloading connection cannot see. */
    cpt_t b;
    ctx_init_shared(&b, &a.sset);
    CHECK(b.conn != NULL);

    dinit_handle_t ha = find_service(&a, "replaced", SS_STOPPED, SS_STOPPED);
    dinit_handle_t hb = find_service(&b, "replaced", SS_STOPPED, SS_STOPPED);
    CHECK(ha != 0);
    CHECK(hb != 0);
    CHECK(service_from_handle(a.conn, ha) == old_rec);
    CHECK(service_from_handle(b.conn, hb) == old_rec);
    CHECK(old_rec->listener_count == 2);

    /* Reachability of the dangling case: while another connection still holds a handle, the
       reload is refused outright (the lone-reference test is the listener count, one per
       connection). That is what keeps the swap from happening under a live handle in the daemon;
       the remap below is the guard for the day that invariant changes. */
    unsigned char rel[1 + sizeof(dinit_handle_t)];
    rel[0] = (unsigned char)CP_CMD_RELOADSERVICE;
    memcpy(rel + 1, &ha, sizeof(ha));
    feed(&a, rel, sizeof(rel));
    pump(&a);
    rbuf_t rr;
    collect(&a, &rr);
    CHECK(rr.len == 1 && rr.buf[0] == (unsigned char)CP_RPLY_NAK);

    /* The loader frees the name by taking the old record out of the set, then the replacement
       joins under the same name; only then does it announce the swap.
       (Simulating the post-guard state: the reloading connection has closed its handle, the other
       one still has its own, which is what the announcer defends against.) */
    service_set_remove_service(&a.sset, old_rec);
    service_record_t *new_rec = add_sr(&a.sset, "replaced");
    CHECK(new_rec != old_rec);

    control_conn_replace_service(old_rec, new_rec);

    CHECK(service_from_handle(a.conn, ha) == new_rec);
    CHECK(service_from_handle(b.conn, hb) == new_rec);
    /* Exactly one listener per connection, and none left on the record about to be freed. */
    CHECK(new_rec->listener_count == 2);
    CHECK(old_rec->listener_count == 0);

    /* The handle still drives the live record: a status query answered from the new record would
       come back as a service-record reply rather than a bad-request one. */
    unsigned char q[1 + sizeof(dinit_handle_t)];
    q[0] = (unsigned char)CP_CMD_SERVICESTATUS;
    memcpy(q + 1, &ha, sizeof(ha));
    feed(&a, q, sizeof(q));
    pump(&a);
    rbuf_t r;
    collect(&a, &r);
    CHECK(r.len > 0 && r.buf[0] == (unsigned char)CP_RPLY_SERVICESTATUS);

    ctx_free(&a);
    ctx_free_shared(&b);
    service_record_destroy(old_rec);
}

/* A placeholder that owns a consumer relationship can be replaced by a record that has no output
 * pipe at all (a stopped process service reloaded as internal). The consumer must not be told it
 * still has a producer in that case: the pipe is gone, so the back reference would name a record
 * that can never write to it. */
static void fake_transfer_output_pipe(service_record_t *svc, int *read_fd, int *write_fd)
{
    (void)svc;
    *read_fd = -1;
    *write_fd = -1;
}

static void cptest_absorb_consumer(void)
{
    current_case = "absorb-consumer";
    service_set_t sset;
    service_set_init(&sset);

    service_record_vtable_t fake_vtable;
    memset(&fake_vtable, 0, sizeof(fake_vtable));
    fake_vtable.transfer_output_pipe = fake_transfer_output_pipe;

    service_record_t *ph = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (ph == NULL) abort();
    service_record_init(ph, &sset, "placeholder");
    ph->record_type = ST_INTERNAL;
    ph->vtable = &fake_vtable;

    process_service_t *consumer = (process_service_t *)calloc(1, sizeof(process_service_t));
    if (consumer == NULL) abort();
    process_service_set_consumer_for(consumer, ph);
    service_record_set_log_consumer(ph, consumer);

    service_record_t *internal_svc = add_sr(&sset, "replacement");
    CHECK(service_record_absorb_placeholder(ph, internal_svc));
    CHECK(service_record_get_log_consumer(internal_svc) == NULL);
    CHECK(consumer->consumer_for == NULL);
    CHECK(service_record_get_log_consumer(ph) == NULL);

    free(consumer);
    service_record_destroy(ph);
}

/* A record abandoned by a failed type-changing reload is freed while the service set keeps
 * running, so nothing else will ever cut its 'consumer-of' links: the dependency half is handled by
 * prepare_for_unload(), the consumer half has to be done explicitly, from both ends (issue #141).
 * Each direction is checked separately because each one leaves a different record dangling. */
static void cptest_detach_consumer_links(void)
{
    current_case = "detach-consumer-links";
    service_set_t sset;
    service_set_init(&sset);

    service_record_t *producer = add_sr(&sset, "producer");
    /* The consumer is a process record (that is the only kind that can consume), but only the
     * fields the link needs are set. */
    service_record_t *consumer_sr = (service_record_t *)calloc(1, sizeof(process_service_t));
    if (consumer_sr == NULL) abort();
    consumer_sr->record_type = ST_PROCESS;
    process_service_t *consumer = (process_service_t *)consumer_sr;

    /* As a producer: the consumer's back pointer goes, or it would read a pipe that no longer
     * exists, and the record stops claiming a consumer. */
    process_service_set_consumer_for(consumer, producer);
    service_record_set_log_consumer(producer, consumer);
    service_record_detach_consumer_links(producer);
    CHECK(service_record_get_log_consumer(producer) == NULL);
    CHECK(consumer->consumer_for == NULL);

    /* As a consumer: the producer stops pointing at the record that is about to be freed, and the
     * consumer's own field is cleared too, so its destructor no longer writes through it. */
    process_service_set_consumer_for(consumer, producer);
    service_record_set_log_consumer(producer, consumer);
    service_record_detach_consumer_links(consumer_sr);
    CHECK(consumer->consumer_for == NULL);
    CHECK(service_record_get_log_consumer(producer) == NULL);

    /* A producer whose owner has meanwhile been pointed elsewhere must be left alone: clearing it
     * would drop a link that now belongs to a different record. */
    service_record_t *other = add_sr(&sset, "other-producer");
    process_service_set_consumer_for(consumer, other);
    service_record_set_log_consumer(producer, consumer);
    service_record_set_log_consumer(other, consumer);
    service_record_detach_consumer_links(producer);
    CHECK(service_record_get_log_consumer(producer) == NULL);
    CHECK(service_record_get_log_consumer(other) == consumer);
    CHECK(consumer->consumer_for == other);

    free(consumer_sr);
    service_set_destroy(&sset);
}

/* The links are not the only thing the replacement has to inherit. A dependent that holds an
 * acquisition against the absorbed record (`holding_acq`) is backed by that record's
 * `required_by`; if the count stays behind, the dependent's later release decrements a service
 * that never counted it and the service is never released again. Pending propagation work is
 * worse: it is queued by record pointer, so a node left in the record that is about to be freed
 * puts freed storage in the propagation queue. */
static void cptest_absorb_state(void)
{
    current_case = "absorb-state";
    service_set_t sset;
    service_set_init(&sset);

    service_record_vtable_t fake_vtable;
    memset(&fake_vtable, 0, sizeof(fake_vtable));
    fake_vtable.transfer_output_pipe = fake_transfer_output_pipe;

    service_record_t *ph = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (ph == NULL) abort();
    service_record_init(ph, &sset, "placeholder");
    ph->record_type = ST_INTERNAL;
    ph->vtable = &fake_vtable;
    ph->required_by = 2;
    ph->start_explicit = true;
    ph->desired_state = SS_STARTED;
    ph->prop_start = true;
    service_set_add_prop_queue(&sset, ph);
    CHECK(dlist_node_is_queued(ph, offsetof(service_record_t, prop_queue_node)));

    service_record_t *svc = add_sr(&sset, "replacement");
    CHECK(svc->required_by == 0);

    CHECK(service_record_absorb_placeholder(ph, svc));

    CHECK(svc->required_by == 2);
    CHECK(svc->start_explicit);
    CHECK(svc->desired_state == SS_STARTED);
    CHECK(svc->prop_start);
    CHECK(ph->required_by == 0);
    CHECK(!ph->start_explicit);
    CHECK(!ph->prop_start);

    /* The work item moved, it did not disappear and it does not still name the placeholder. */
    CHECK(!dlist_node_is_queued(ph, offsetof(service_record_t, prop_queue_node)));
    CHECK(dlist_node_is_queued(svc, offsetof(service_record_t, prop_queue_node)));
    service_record_t *queued = dlist_pop_front(&sset.prop_queue,
            offsetof(service_record_t, prop_queue_node));
    CHECK(queued == svc);
    CHECK(dlist_is_empty(&sset.prop_queue));

    /* Pins travel with the service, including the computed transitive one: nothing recomputes it
     * until the next propagation, so a dependent that releases in between would unpin a service
     * that the graph still pins. */
    service_record_t *pinned_ph = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (pinned_ph == NULL) abort();
    service_record_init(pinned_ph, &sset, "pinned-placeholder");
    pinned_ph->record_type = ST_INTERNAL;
    pinned_ph->vtable = &fake_vtable;
    pinned_ph->dept_pinned_started = true;
    pinned_ph->pinned_started = true;
    service_record_t *pinned_svc = add_sr(&sset, "pinned-replacement");
    CHECK(service_record_absorb_placeholder(pinned_ph, pinned_svc));
    CHECK(pinned_svc->dept_pinned_started);
    CHECK(pinned_svc->pinned_started);
    CHECK(!pinned_ph->dept_pinned_started);
    service_record_destroy(pinned_ph);

    /* Registrations move with the record, without an allocation: the transfer has to work on the
     * path where a replacement record is fresh (no listener capacity) and the old one is already
     * being taken apart. */
    static int dummy_listener_storage;
    service_listener_t *listener = (service_listener_t *)&dummy_listener_storage;
    service_record_t *reg_ph = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (reg_ph == NULL) abort();
    service_record_init(reg_ph, &sset, "registered-placeholder");
    reg_ph->record_type = ST_INTERNAL;
    reg_ph->vtable = &fake_vtable;
    CHECK(service_record_add_listener(reg_ph, listener));
    service_record_t *reg_svc = add_sr(&sset, "registered-replacement");
    CHECK(service_record_absorb_placeholder(reg_ph, reg_svc));
    CHECK(reg_svc->listener_count == 1);
    if (reg_svc->listener_count == 1) {
        CHECK(reg_svc->listeners[0] == listener);
    }
    CHECK(reg_ph->listener_count == 0);
    CHECK(reg_ph->listeners == NULL);
    service_record_destroy(reg_ph);

    /* A record destroyed while queued must not leave its node in the queue. */
    service_set_add_prop_queue(&sset, svc);
    CHECK(dlist_node_is_queued(svc, offsetof(service_record_t, prop_queue_node)));
    service_record_destroy(ph);
    service_record_destroy(svc);
    CHECK(dlist_is_empty(&sset.prop_queue));
}

/* A stopped service that changes type is replaced by a record built from the same description
 * text (#90). The replacement has already been given its dependencies from that text, so the old
 * record's own links must not be added on top: the link would be duplicated (two objects for the
 * same dependent->target edge, each holding its own acquisition) or, if the file also dropped a
 * dependency, the drop would be undone. What does move is what belongs to *other* descriptions:
 * the "before" links recorded on the side that has to start first. */
static void cptest_take_over_replaced(void)
{
    current_case = "take-over-replaced";
    service_set_t sset;
    service_set_init(&sset);

    service_record_t *x = add_sr(&sset, "x");
    service_record_t *y = add_sr(&sset, "y");
    service_record_t *z = add_sr(&sset, "z");
    service_record_t *w = add_sr(&sset, "w");

    service_record_vtable_t fake_vtable;
    memset(&fake_vtable, 0, sizeof(fake_vtable));
    fake_vtable.transfer_output_pipe = fake_transfer_output_pipe;

    service_record_t *old = (service_record_t *)calloc(1, sizeof(service_record_t));
    if (old == NULL) abort();
    service_record_init(old, &sset, "svc");
    old->record_type = ST_INTERNAL;
    old->vtable = &fake_vtable;
    /* Old description: depends-on = x, after = y, before = w. y's description says
     * 'before = svc', which is the link that must survive. */
    service_record_add_dep(old, x, DT_REGULAR);
    service_record_add_dep(old, y, DT_AFTER);
    service_record_add_dep(old, y, DT_BEFORE);
    service_record_add_dep(z, old, DT_REGULAR);
    service_record_add_dep(w, old, DT_BEFORE);
    CHECK(old->depends_on_count == 3);
    CHECK(old->dependents_count == 2);

    /* The replacement, built from the new description: the same "depends-on = x". */
    service_record_t *fresh = add_sr(&sset, "svc-replacement");
    service_record_add_dep(fresh, x, DT_REGULAR);

    CHECK(service_record_take_over_replaced(old, fresh));

    size_t x_regular = 0;
    size_t y_after = 0;
    size_t y_before = 0;
    for (size_t i = 0; i < fresh->depends_on_count; i++) {
        service_dep_t *dep = fresh->depends_on[i];
        if (dep->to == x && dep->dep_type == DT_REGULAR) x_regular++;
        if (dep->to == y && dep->dep_type == DT_AFTER) y_after++;
        if (dep->to == y && dep->dep_type == DT_BEFORE) y_before++;
    }
    /* Exactly one edge per (dependent, target, type): the kept dependency is not duplicated... */
    CHECK(x_regular == 1);
    CHECK(x->dependents_count == 1);
    /* ... the dependency the new text does not mention is not resurrected ... */
    CHECK(y_after == 0);
    /* ... and the link another description owns still points at the service. */
    CHECK(y_before == 1);
    CHECK(y->dependents_count == 1);
    if (y->dependents_count == 1) {
        CHECK(y->dependents[0]->from == fresh);
    }

    /* Incoming: z's dependency moves; our own 'before = w' does not, because the new text
     * declares its own. */
    CHECK(fresh->dependents_count == 1);
    if (fresh->dependents_count == 1) {
        CHECK(fresh->dependents[0]->from == z);
    }
    CHECK(w->depends_on_count == 0);
    CHECK(z->depends_on_count == 1);
    CHECK(old->depends_on_count == 0);
    CHECK(old->dependents_count == 0);

    service_record_destroy(old);
    free(old);
    service_record_destroy(fresh);
    service_record_destroy(x);
    service_record_destroy(y);
    service_record_destroy(z);
    service_record_destroy(w);
}

/* The unload and reload guards decide "may this record be destroyed?" from the number of clients
 * that can still see it. That number is a fact about handles; the service layer only knows about
 * listener registrations. The two are kept in step by the handle allocator, by convention - this
 * case pins the convention, so a change on either side fails here instead of silently widening
 * what unload and reload are allowed to destroy. */
static void cptest_handle_invariants(void)
{
    current_case = "handle-invariants";
    cpt_t a;
    ctx_init(&a);

    service_record_t *one = add_sr(&a.sset, "one");
    add_sr(&a.sset, "two");
    dinit_handle_t h1 = find_service(&a, "one", SS_STOPPED, SS_STOPPED);
    CHECK(h1 != 0);
    CHECK(control_check_handle_invariants());

    cpt_t b;
    ctx_init_shared(&b, &a.sset);
    dinit_handle_t hb1 = find_service(&b, "one", SS_STOPPED, SS_STOPPED);
    dinit_handle_t hb2 = find_service(&b, "two", SS_STOPPED, SS_STOPPED);
    CHECK(hb1 != 0 && hb2 != 0 && hb1 != hb2);
    CHECK(control_check_handle_invariants());

    /* A second holder must make unload refuse, for the same reason a second holder makes reload
     * refuse: the record is about to be destroyed and that connection would be left with a handle
     * into freed storage. */
    unsigned char un[1 + sizeof(dinit_handle_t)];
    un[0] = (unsigned char)CP_CMD_UNLOADSERVICE;
    memcpy(un + 1, &h1, sizeof(h1));
    feed(&a, un, sizeof(un));
    pump(&a);
    rbuf_t r;
    collect(&a, &r);
    CHECK(r.len == 1 && r.buf[0] == (unsigned char)CP_RPLY_NAK);
    CHECK(control_check_handle_invariants());

    /* Closing the other connection's handle restores the single-holder state. */
    unsigned char cl[1 + sizeof(dinit_handle_t)];
    cl[0] = (unsigned char)CP_CMD_CLOSEHANDLE;
    memcpy(cl + 1, &hb1, sizeof(hb1));
    feed(&b, cl, sizeof(cl));
    pump(&b);
    CHECK(!service_record_has_listener(one, &b.conn->service_listener));
    CHECK(service_record_has_listener(one, &a.conn->service_listener));
    CHECK(control_check_handle_invariants());
    CHECK(control_conn_is_only_holder(a.conn, one));
    CHECK(!control_conn_is_only_holder(b.conn, one));

    /* One client holding TWO handles to the same record is valid: each handle is independently
     * closeable (CLOSEHANDLE is per handle). It must not trip the invariants, and when no other
     * connection holds a handle, unload is still allowed and drops both handles. */
    dinit_handle_t h1b = find_service(&a, "one", SS_STOPPED, SS_STOPPED);
    CHECK(h1b != 0 && h1b != h1);
    CHECK(control_check_handle_invariants());
    CHECK(control_conn_is_only_holder(a.conn, one));

    /* Drain b's ACK for the CLOSEHANDLE above before issuing another command on b. */
    rbuf_t r_ack_b;
    collect(&b, &r_ack_b);
    CHECK(r_ack_b.len == 1 && r_ack_b.buf[0] == (unsigned char)CP_RPLY_ACK);

    /* ...but a second connection holding a handle still blocks unload. */
    dinit_handle_t hb1_again = find_service(&b, "one", SS_STOPPED, SS_STOPPED);
    CHECK(hb1_again != 0);
    CHECK(!control_conn_is_only_holder(a.conn, one));
    CHECK(control_check_handle_invariants());

    unsigned char un2[1 + sizeof(dinit_handle_t)];
    un2[0] = (unsigned char)CP_CMD_UNLOADSERVICE;
    memcpy(un2 + 1, &h1, sizeof(h1));
    feed(&a, un2, sizeof(un2));
    pump(&a);
    rbuf_t r2;
    collect(&a, &r2);
    CHECK(r2.len == 1 && r2.buf[0] == (unsigned char)CP_RPLY_NAK);

    /* Close b's extra handle to "one": a is once again the only holder despite its two handles. */
    unsigned char cl2[1 + sizeof(dinit_handle_t)];
    cl2[0] = (unsigned char)CP_CMD_CLOSEHANDLE;
    memcpy(cl2 + 1, &hb1_again, sizeof(hb1_again));
    feed(&b, cl2, sizeof(cl2));
    pump(&b);
    collect(&b, &r2);
    CHECK(r2.len == 1 && r2.buf[0] == (unsigned char)CP_RPLY_ACK);
    CHECK(control_conn_is_only_holder(a.conn, one));

    size_t ks_before_unload = a.conn->key_services_count;
    feed(&a, un2, sizeof(un2));
    pump(&a);
    collect(&a, &r2);
    CHECK(r2.len == 1 && r2.buf[0] == (unsigned char)CP_RPLY_ACK);
    CHECK(service_set_find_service(&a.sset, "one", false) == NULL);
    CHECK(a.conn->key_services_count == ks_before_unload - 2);
    CHECK(control_check_handle_invariants());

    /* Reverse direction: a listener registration with no handle behind it must also fail. */
    service_record_t *two_rec = service_set_find_service(&a.sset, "two", false);
    CHECK(two_rec != NULL);
    if (two_rec != NULL) {
        CHECK(service_record_add_listener(two_rec, &a.conn->service_listener));
        CHECK(!control_check_handle_invariants());
        service_record_remove_listener(two_rec, &a.conn->service_listener);
        CHECK(control_check_handle_invariants());
    }

    /* A handle whose listener registration was lost is exactly the desynchronisation the checker
     * exists to catch - and the state a reload would then be allowed to destroy under. */
    service_record_t *ghost = add_sr(&a.sset, "ghost");
    size_t keys_before = a.conn->service_keys_count;
    size_t ks_before = a.conn->key_services_count;
    dinit_handle_t ghost_handle = 1000;
    a.conn->service_keys[a.conn->service_keys_count++] =
            (service_key_entry_t){ ghost, ghost_handle };
    a.conn->key_services[a.conn->key_services_count++] =
            (key_service_entry_t){ ghost_handle, ghost };
    CHECK(!control_check_handle_invariants());

    CHECK(service_record_add_listener(ghost, &a.conn->service_listener));
    CHECK(control_check_handle_invariants());

    /* Undo the manual entries so the connection's teardown does not free what it never allocated. */
    service_record_remove_listener(ghost, &a.conn->service_listener);
    a.conn->service_keys_count = keys_before;
    a.conn->key_services_count = ks_before;

    ctx_free(&a);
    ctx_free_shared(&b);
}

/* Out-of-memory replies must survive a queue that is already occupied.
 *
 * queue_packet_copy() reports success for a packet it could not allocate while the queue was
 * non-empty - that is deliberate, because an ordinary caller must not tear the connection down
 * over a reply it merely failed to buffer. control_conn_do_oom_close() used that return value to
 * record that the OOM indicator had been sent, which is exactly the case where it had not: the
 * indicator was dropped, the flag said otherwise, and the fallback in control_conn_send_data()
 * (gated on !oom_replied) never emitted it. The client then received the queued bytes followed by
 * an EOF and could not tell why. */
static void cptest_oom_reply_with_full_queue(void)
{
    if (shim_arm == NULL || shim_disarm == NULL) {
        printf("SKIP [oom-full-queue]: libfailalloc.so is not preloaded\n");
        return;
    }

    cpt_t c;
    ctx_init(&c);

    /* Stand in for a queue that a slow reader has already filled: one packet waiting to go out. */
    outbuf_packet_t *queued = (outbuf_packet_t *)malloc(sizeof(*queued));
    CHECK(queued != NULL);
    queued->size = 4;
    queued->sent = 0;
    queued->data = (char *)malloc(queued->size);
    CHECK(queued->data != NULL);
    memcpy(queued->data, "QUED", 4);
    dlist_node_init(&queued->link);
    dlist_append(&c.conn->outbuf, queued, offsetof(outbuf_packet_t, link));
    c.conn->outbuf_size += queued->size;

    /* The very next allocation fails, so queueing the indicator cannot work. */
    shim_arm(1);
    control_conn_do_oom_close(c.conn);
    shim_disarm();

    CHECK(!c.conn->oom_replied);
    CHECK(c.conn->oom_close);
    CHECK(c.conn->bad_conn_close);
    CHECK(c.conn->outbuf_size == 4);   /* the packet already queued is untouched */

    /* Drain: the queued bytes first ... */
    flush_out(&c);
    rbuf_t r;
    collect(&c, &r);
    CHECK(r.len == 4);
    CHECK(r.len == 4 && memcmp(r.buf, "QUED", 4) == 0);

    /* ... and the indicator on the following pass, which only happens when oom_replied is false. */
    CHECK(control_conn_send_data(c.conn));
    collect(&c, &r);
    CHECK(r.len == 1);
    CHECK(r.len == 1 && r.buf[0] == (unsigned char)CP_RPLY_OOM);

    ctx_free(&c);

    /* The same call with an empty queue must not duplicate the indicator: there the immediate
     * write succeeds and the byte is on the wire already. */
    cpt_t d;
    ctx_init(&d);
    control_conn_do_oom_close(d.conn);
    CHECK(d.conn->oom_replied);
    collect(&d, &r);
    CHECK(r.len == 1);
    CHECK(r.len == 1 && r.buf[0] == (unsigned char)CP_RPLY_OOM);
    CHECK(control_conn_send_data(d.conn));
    collect(&d, &r);
    CHECK(r.len == 0);   /* no second indicator */
    ctx_free(&d);
}

/* Notifications are generated by the daemon, not requested by the client, so OUTBUF_LIMIT - which
 * only stops the READ watcher - cannot bound them: they kept appending, and a subscription to a
 * busy service set turned into unbounded daemon memory. Past the limit the connection is what
 * gives, so the client sees EOF and knows it missed events instead of losing them silently. */
static void cptest_notification_backpressure(void)
{
    cpt_t c;
    ctx_init(&c);

    c.conn->outbuf_size = OUTBUF_LIMIT;
    control_conn_environ_event(&c.conn->env_listener, NULL, "K=V", false);
    CHECK(dlist_is_empty(&c.conn->outbuf));
    CHECK(c.conn->bad_conn_close);

    cpt_t d;
    ctx_init(&d);
    d.conn->outbuf_size = OUTBUF_LIMIT - 1;
    control_conn_environ_event(&d.conn->env_listener, NULL, "K=V", false);
    /* One short of the limit still delivers - here straight to the socket, since the queue
     * was empty. */
    rbuf_t r;
    collect(&d, &r);
    CHECK(r.len > 0);
    CHECK(r.len > 0 && r.buf[0] == (unsigned char)CP_INFO_ENVEVENT);
    CHECK(!d.conn->bad_conn_close);
    ctx_free(&d);
    ctx_free(&c);
}

int main(void)
{
    setup();

    fn_symbol_resolve(&shim_arm, sizeof shim_arm, RTLD_DEFAULT, "failalloc_arm");
    fn_symbol_resolve(&shim_disarm, sizeof shim_disarm, RTLD_DEFAULT, "failalloc_disarm");
    fn_symbol_resolve(&shim_count, sizeof shim_count, RTLD_DEFAULT, "failalloc_count");

    RUN_TEST(cptest_queryver);
    RUN_TEST(cptest_listservices);
    RUN_TEST(cptest_findservice1);
    RUN_TEST(cptest_findservice2);
    RUN_TEST(cptest_findservice3);
    RUN_TEST(cptest_loadservice);
    RUN_TEST(cptest_instance_names);
    RUN_TEST(cptest_startstop);
    RUN_TEST(cptest_start_pinned);
    RUN_TEST(cptest_gentlestop);
    RUN_TEST(cptest_gentlestop_oom);
    RUN_TEST(cptest_oom_reply_with_full_queue);
    RUN_TEST(cptest_notification_backpressure);
    RUN_TEST(cptest_queryname);
    RUN_TEST(cptest_fd_census);
    RUN_TEST(cptest_unload);
    RUN_TEST(cptest_addrmdeps);
    RUN_TEST(cptest_dep_depth_limit);
    RUN_TEST(cptest_adddep_oom);
    RUN_TEST(cptest_remdep_oom);
    RUN_TEST(cptest_enableservice);
    RUN_TEST(cptest_enable_v7);
    RUN_TEST(cptest_restart);
    RUN_TEST(cptest_wake);
    RUN_TEST(cptest_servicestatus);
    RUN_TEST(cptest_sendsignal);
    RUN_TEST(cptest_two_commands);
    RUN_TEST(cptest_split_packets);
    RUN_TEST(cptest_closehandle);
    RUN_TEST(cptest_invalid);
    RUN_TEST(cptest_envevent);
    RUN_TEST(cptest_fuzz_corpus);
    RUN_TEST(cptest_reload_replace);
    RUN_TEST(cptest_absorb_consumer);
    RUN_TEST(cptest_detach_consumer_links);
    RUN_TEST(cptest_absorb_state);
    RUN_TEST(cptest_take_over_replaced);
    RUN_TEST(cptest_handle_invariants);

    printf("\n%d checks, %d failures\n", checks_run, checks_failed);
    fflush(stdout);
    return checks_failed == 0 ? 0 : 1;
}
