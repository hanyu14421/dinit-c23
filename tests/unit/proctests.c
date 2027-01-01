/* proctests.c - tests for the process-service state machine.
 *
 * The system-call layer (bp_sys) is driven through its function table and the event
 * loop is replaced by tests/unit/test-loop.c, so the state machine can be stepped
 * deterministically and states, stop reasons, signals sent and armed timers asserted
 * after each step. Process start-up is faked (fork() returns a fixed pid) and the
 * fd/child events are delivered by calling the corresponding process_service_*
 * handlers directly - they are exactly the callbacks those events would invoke.
 *
 * The behaviour pinned here is the behaviour documented in CONVERSION-REPORT.md.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "fn-symbol.h"
#include <stdbool.h>
#include <stdarg.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "service/service.h"
#include "service/proc-service.h"
#include "service/baseproc-sys.h"
#include "core/event-loop.h"
#include "core/dinit-log.h"
#include "core/dinit-util.h"
#include "service/load-service.h"

/* hooks provided by tests/unit/test-loop.c */
void test_loop_reset(void);
size_t test_loop_active_timers(void);
dinit_rearm_t test_loop_fire_fd(int fd, unsigned events);
bool test_loop_has_fd(int fd);
int test_loop_watcher_fd(int watcher_id);
void test_loop_fire_child(pid_t pid, const dinit_proc_status_t *status);
unsigned test_loop_advance(int64_t sec, int64_t nsec);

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

static const char *state_name(dc23_unit_state_t st)
{
    switch (st) {
    case SS_STOPPED: return "STOPPED";
    case SS_STARTING: return "STARTING";
    case SS_STARTED: return "STARTED";
    case SS_STOPPING: return "STOPPING";
    default: return "?";
    }
}

static void check_state_at(service_record_t *svc, dc23_unit_state_t expected, int line)
{
    checks_run++;
    if (svc->dc23_unit_state != expected) {
        checks_failed++;
        printf("FAIL [%s] line %d: %s state is %s, expected %s\n", current_case, line,
                svc->dc23_unit_name ? svc->dc23_unit_name : "?", state_name(svc->dc23_unit_state),
                state_name(expected));
    }
}

static const char *reason_name(dc23_halted_reason_t r)
{
    switch (r) {
    case SRD_NORMAL: return "NORMAL";
    case SRD_DEPRESTART: return "DEPRESTART";
    case SRD_DEPFAILED: return "DEPFAILED";
    case SRD_FAILED: return "FAILED";
    case SRD_EXECFAILED: return "EXECFAILED";
    case SRD_TIMEDOUT: return "TIMEDOUT";
    case SRD_TERMINATED: return "TERMINATED";
    case SRD_TERMINATED_FAILED: return "TERMINATED_FAILED";
    default: return "?";
    }
}

__attribute__((unused)) static void check_reason_at(service_record_t *svc, dc23_halted_reason_t expected, int line)
{
    checks_run++;
    if (svc->dc23_stop_reason != expected) {
        checks_failed++;
        printf("FAIL [%s] line %d: %s stop reason is %s, expected %s\n", current_case, line,
                svc->dc23_unit_name ? svc->dc23_unit_name : "?", reason_name(svc->dc23_stop_reason),
                reason_name(expected));
    }
}

#define STATE(svc, st) check_state_at((svc), (st), __LINE__)
#define REASON(svc, r) check_reason_at((svc), (r), __LINE__)

/* --------------------------------------------------------------------------
 * Faked system layer
 * -------------------------------------------------------------------------- */

static pid_t next_fake_pid = 1000;
static int (*real_fcntl_fn)(int, int, ...);
static pid_t last_forked_pid;
static int last_sig_sent;
static pid_t last_sig_pid;

static bool sig_recording;
static size_t sig_record_count;

static void sig_record_start(void)
{
    sig_record_count = 0;
    sig_recording = true;
}

static void sig_record_stop(void)
{
    sig_recording = false;
}

static pid_t test_fork(void)
{
    last_forked_pid = ++next_fake_pid;
    return last_forked_pid;
}

/* Data queued for a file descriptor, to stand in for bytes written by a (non-existent)
 * child process - the same contract bp_sys::supply_read_data() gives. */
typedef struct supply_ent {
    int fd;
    unsigned char *data;
    size_t len;
    size_t pos;
} supply_ent_t;

#define MAX_SUPPLY 16
#define SUPPLY_MAX_LEN 512
static supply_ent_t supplies[MAX_SUPPLY];
static size_t supply_count;

/* Static backing for the supplied bytes: the allocation-failure runs arm the shim across
 * whole start/stop sequences, and a harness allocation failing in the middle of "the child
 * wrote an error to the status pipe" would test the harness, not the daemon. */
static unsigned char supply_pool[MAX_SUPPLY][SUPPLY_MAX_LEN];

static ssize_t (*real_read_fn)(int, void *, size_t);
static int (*real_close_fn)(int);
static int (*real_open_fn)(const char *dc23_pathname, int flags, ...);

/* Fake pid file contents (as bp_sys::supply_file_content() provides). */
static void supply_read_data(int fd, const void *data, size_t len);

static char supply_file_path[512];
static unsigned char *supply_file_data;
static size_t supply_file_data_len;

static unsigned char supply_file_pool[4096];

static void supply_file_content(const char *path, const char *content, size_t len)
{
    snprintf(supply_file_path, sizeof(supply_file_path), "%s", path);
    if (len > sizeof(supply_file_pool)) abort();
    supply_file_data = supply_file_pool;
    memcpy(supply_file_data, content, len);
    supply_file_data_len = len;
}

/* F_SETFD fails; everything else (F_GETFD) goes through, so a caller that ignores the
 * result is testable in isolation. */
static int test_fcntl_fail_setfd(int fd, int cmd, ...)
{
    if (cmd == F_SETFD) {
        errno = EBADF;
        return -1;
    }
    return fcntl(fd, cmd);
}

static int test_open(const char *dc23_pathname, int flags, ...)
{
    /* Forward the mode argument: a test double that drops it is exactly the bug the
     * wrapper split in baseproc-sys.h was meant to remove. */
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
    }
    if (supply_file_path[0] != '\0' && strcmp(dc23_pathname, supply_file_path) == 0) {
        int fd = real_open_fn("/dev/null", O_RDONLY);
        if (fd != -1) {
            supply_read_data(fd, supply_file_data, supply_file_data_len);
        }
        return fd;
    }
    return real_open_fn(dc23_pathname, flags, mode);
}

static void supply_read_data(int fd, const void *data, size_t len)
{
    if (len > SUPPLY_MAX_LEN) abort();
    for (size_t i = 0; i < supply_count; i++) {
        if (supplies[i].fd == fd) {
            memcpy(supplies[i].data, data, len);
            supplies[i].len = len;
            supplies[i].pos = 0;
            return;
        }
    }
    if (supply_count >= MAX_SUPPLY) abort();
    supply_ent_t *e = &supplies[supply_count];
    e->fd = fd;
    e->data = supply_pool[supply_count];
    memcpy(e->data, data, len);
    e->len = len;
    e->pos = 0;
    supply_count++;
}

static ssize_t test_read(int fd, void *buf, size_t count)
{
    for (size_t i = 0; i < supply_count; i++) {
        if (supplies[i].fd == fd) {
            size_t avail = supplies[i].len - supplies[i].pos;
            if (avail == 0) return 0;   /* end of file */
            size_t n = avail < count ? avail : count;
            memcpy(buf, supplies[i].data + supplies[i].pos, n);
            supplies[i].pos += n;
            return (ssize_t)n;
        }
    }
    return real_read_fn(fd, buf, count);
}

static int test_close(int fd)
{
    for (size_t i = 0; i < supply_count; i++) {
        if (supplies[i].fd == fd) {
            supplies[i] = supplies[--supply_count];
            break;
        }
    }
    return real_close_fn(fd);
}

/* Fake: report "still running" for any pid (waitid success with si_pid == 0). */
static int test_waitid(idtype_t dc23_idtype, id_t id, siginfo_t *info_p, int dc23_options)
{
    (void)dc23_idtype; (void)id; (void)dc23_options;
    if (info_p != nullptr) info_p->si_pid = 0;
    return 0;
}

static int test_kill(pid_t pid, int sig)
{
    if (sig_recording) sig_record_count++;
    last_sig_pid = pid;
    last_sig_sent = sig;
    /* A specific child or its process group (-pgid), never 0 (our own process group) and
     * never -1 (everything). */
    CHECK(last_sig_pid != 0 && last_sig_pid != -1);
    return 0;
}

/* Signal listeners, as bp_sys::signal_listener provides (not used yet). */
typedef struct signal_listener {
    void (*signal_sent)(pid_t pid, int signo, void *user);
    void *user;
} signal_listener_t;

#define MAX_SIGNAL_LISTENERS 8
static signal_listener_t signal_listeners[MAX_SIGNAL_LISTENERS];
static size_t signal_listener_count;

__attribute__((unused)) static void add_signal_listener(signal_listener_t *l)
{
    if (signal_listener_count < MAX_SIGNAL_LISTENERS) {
        signal_listeners[signal_listener_count++] = *l;
    }
}

__attribute__((unused)) static void notify_signal(pid_t pid, int signo)
{
    for (size_t i = 0; i < signal_listener_count; i++) {
        signal_listeners[i].signal_sent(pid, signo, signal_listeners[i].user);
    }
}

/* --------------------------------------------------------------------------
 * Service construction helpers
 * -------------------------------------------------------------------------- */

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
    if (p == NULL) {
        /* Only reachable when the allocation-failure shim is armed over the harness
         * itself; the harness must not crash, it must report. */
        CHECK(p != NULL);
        return NULL;
    }
    p->start = 0;
    p->end = (unsigned)len;
    p->next = nullptr;
    return p;
}

/* Defaults applied to every test service. */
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

static void init_service_defaults(process_service_t *ps)
{
    init_service_defaults_bp(&ps->base);
}

static void setup_loop(void)
{
    dinit_event_loop_new();
    test_loop_reset();
    signal_listener_count = 0;
    last_forked_pid = next_fake_pid;
    last_sig_sent = 0;
    last_sig_pid = 0;
    supply_count = 0;
    real_read_fn = dc23_bp_sys.read;
    real_close_fn = dc23_bp_sys.close;
    real_open_fn = dc23_bp_sys.open;
    supply_file_path[0] = '\0';
    dc23_bp_sys.fork = test_fork;
    dc23_bp_sys.kill = test_kill;
    dc23_bp_sys.read = test_read;
    dc23_bp_sys.close = test_close;
    dc23_bp_sys.open = test_open;
    dc23_bp_sys.waitid = test_waitid;
}

static void teardown_loop(void)
{
    dinit_event_loop_free(dinit_event_loop);
    dc23_bp_sys.fork = fork;
    dc23_bp_sys.kill = kill;
    dc23_bp_sys.read = real_read_fn;
    dc23_bp_sys.close = real_close_fn;
    dc23_bp_sys.open = real_open_fn;
    supply_file_path[0] = '\0';
    for (size_t i = 0; i < supply_count; i++) free(supplies[i].data);
    supply_count = 0;
}

/* Create a process service with the given command and register it with the set. */
static void make_process_service(process_service_t *ps, dc23_unit_set_t *sset, const char *name,
        const char *cmd)
{
    ha_string_t dc23_command = make_command(cmd);
    setting_part_position_t *dc23_offsets = make_offsets(strlen(cmd));
    CHECK(process_service_init_default(ps, sset, name, &dc23_command, dc23_offsets, nullptr, 0));
    init_service_defaults(ps);
    free(dc23_offsets);
}


static void make_bgproc_service(bgproc_service_t *bs, dc23_unit_set_t *sset, const char *name,
        const char *cmd, const char *dc23_pid_file)
{
    ha_string_t dc23_command = make_command(cmd);
    setting_part_position_t *dc23_offsets = make_offsets(strlen(cmd));
    CHECK(bgproc_service_init(bs, sset, name, &dc23_command, dc23_offsets, nullptr, 0));
    init_service_defaults(&bs->base);
    bgproc_service_set_pid_file(bs, strdup(dc23_pid_file));
    free(dc23_offsets);
}

/* supply_pid_contents(): the launcher forks a daemon, whose pid goes into the pid file. */
static pid_t supply_pid_contents(const char *dc23_pid_file)
{
    pid_t daemon_instance = ++next_fake_pid;
    last_forked_pid = daemon_instance;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%d", (int)daemon_instance);
    supply_file_content(dc23_pid_file, buf, (size_t)n);
    return daemon_instance;
}

static void make_scripted_service(scripted_service_t *ss, dc23_unit_set_t *sset, const char *name,
        const char *cmd)
{
    ha_string_t dc23_command = make_command(cmd);
    setting_part_position_t *dc23_offsets = make_offsets(strlen(cmd));
    CHECK(scripted_service_init(ss, sset, name, &dc23_command, dc23_offsets, nullptr, 0));
    free(dc23_offsets);
}

/* Report exec success (the child status pipe reaching EOF after a successful exec). */
static void exec_succeeded_bp(base_process_service_t *base)
{
    int fd = test_loop_watcher_fd(base->dc23_child_phase_watcher.id);
    CHECK(fd >= 0);
    if (fd >= 0) {
        test_loop_fire_fd(fd, DINIT_EV_READ);
    }
}

static void exec_succeeded(process_service_t *ps)
{
    /* Exec succeeded: the child's status pipe write end was closed on exec, so the read end
     * sees end-of-file. Deliver that to the watcher exactly as the loop would. */
    int fd = test_loop_watcher_fd(ps->base.dc23_child_phase_watcher.id);
    CHECK(fd >= 0);
    if (fd >= 0) {
        test_loop_fire_fd(fd, DINIT_EV_READ);
    }
}

/* Report the main process exiting with the given status. */
/* Report exec failure: the child wrote a run_proc_err_t to the status pipe before exiting. */
static void exec_failed(process_service_t *ps, int dc23_errcode)
{
    int fd = test_loop_watcher_fd(ps->base.dc23_child_phase_watcher.id);
    CHECK(fd >= 0);
    if (fd < 0) return;

    run_proc_err_t err;
    err.stage = ES_DO_EXEC;
    err.dc23_st_errno = dc23_errcode;
    supply_read_data(fd, &err, sizeof(err));
    test_loop_fire_fd(fd, DINIT_EV_READ);
}

/* The stop command's exec succeeded (its status pipe reached EOF). */
static void stop_exec_succeeded(process_service_t *ps)
{
    int fd = test_loop_watcher_fd(ps->dc23_stop_pipe_watcher.id);
    CHECK(fd >= 0);
    if (fd >= 0) {
        test_loop_fire_fd(fd, DINIT_EV_READ);
    }
}

static void handle_stop_exit(process_service_t *ps, int dc23_exit_phase)
{
    dinit_proc_status_t st;
    memset(&st, 0, sizeof(st));
    st.dc23_did_exit = true;
    st.dc23_exit_phase = dc23_exit_phase;
    test_loop_fire_child(ps->dc23_stop_pid, &st);
}

static void set_stop_command(process_service_t *ps, const char *cmd)
{
    ha_string_t dc23_command = make_command(cmd);
    setting_part_position_t *dc23_offsets = make_offsets(strlen(cmd));
    const char **parts = dc23_disjoin_args(&dc23_command, dc23_offsets);
    if (parts != nullptr) {
        /* The setter takes ownership of both the array and the string. */
        base_process_service_set_stop_command(&ps->base, &dc23_command, parts);
    }
    else {
        /* The vector could not be built, so the setter is not called and the string is still
         * ours to release. */
        ha_string_free(&dc23_command);
    }
    free(dc23_offsets);
}

static void handle_exit_bp(base_process_service_t *base, int dc23_exit_phase)
{
    dinit_proc_status_t st;
    memset(&st, 0, sizeof(st));
    st.dc23_did_exit = true;
    st.dc23_exit_phase = dc23_exit_phase;
    test_loop_fire_child(base->pid, &st);
}

static void handle_exit(process_service_t *ps, int dc23_exit_phase)
{
    handle_exit_bp(&ps->base, dc23_exit_phase);
}

/* Report the main process dying from a signal. */
__attribute__((unused)) static void handle_signal_exit_bp(base_process_service_t *base, int signo)
{
    dinit_proc_status_t st;
    memset(&st, 0, sizeof(st));
    st.did_term = true;
    st.dc23_term_signal = signo;
    test_loop_fire_child(base->pid, &st);
}

static void handle_signal_exit(process_service_t *ps, int signo)
{
    handle_signal_exit_bp(&ps->base, signo);
}

static void pq(dc23_unit_set_t *sset)
{
    service_set_process_queues(sset);
}

static void start(dc23_unit_set_t *sset, process_service_t *ps)
{
    service_set_start_service(sset, &ps->base.base);
    pq(sset);
}

static void stop(dc23_unit_set_t *sset, process_service_t *ps)
{
    service_set_stop_service(sset, &ps->base.base);
    pq(sset);
}

/* Plain service with a dependency on the process service. */
static service_record_t *add_internal(dc23_unit_set_t *sset, const char *name,
        process_service_t *dc23_prereq_unit)
{
    service_record_t *svc = calloc(1, sizeof(service_record_t));
    if (svc == nullptr) abort();
    service_record_init(svc, sset, name);
    svc->dc23_entry_type = ST_INTERNAL;
    service_set_add_service(sset, svc);
    if (dc23_prereq_unit != nullptr) {
        service_record_add_dep(svc, &dc23_prereq_unit->base.base, DT_REGULAR);
    }
    return svc;
}


/* test_listener: records whether the service stopped. */
typedef struct {
    service_listener_t l;
    bool got_started;
    bool got_stopped;
} test_listener_t;

static void test_listener_event(service_listener_t *dc23_observer, service_record_t *svc,
        dc23_unit_note_t event)
{
    (void)svc;
    test_listener_t *tl = (test_listener_t *)dc23_observer;
    if (event == SEVT_STARTED) tl->got_started = true;
    if (event == SEVT_STOPPED) tl->got_stopped = true;
}

/* --------------------------------------------------------------------------
 * Cases
 * -------------------------------------------------------------------------- */

/* The cycle search stamps records with a generation number instead of carrying a visited set,
 * which is what lets it walk a wide graph without a capacity limit. The counter is unsigned, so
 * it wraps eventually; a record stamped in the epoch that just ended carries the number the new
 * epoch is about to reuse, would look already visited, and would hide a cycle through it.
 * Reaching the wrap takes four billion searches, so the counter is driven there directly. */
/* dirload_cycle_check() also reports a search that ran out of memory before it could finish.
 * None of the cases below injects an allocation failure, so the flag is only something to pass. */
static bool cycle_check_test(service_record_t *svc)
{
    bool unchecked = false;
    bool found = dirload_cycle_check(svc, &unchecked);
    CHECK(!unchecked);
    return found;
}

static void case_cycle_search_gen_wrap(void)
{
    current_case = "cycle_search_gen_wrap";

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t a;
    process_service_t b;
    make_process_service(&a, &sset, "gena", "test-command");
    make_process_service(&b, &sset, "genb", "test-command");
    /* The reset at the wrap walks the set's records, so both have to be in it. */
    service_set_add_service(&sset, &a.base.base);
    service_set_add_service(&sset, &b.base.base);

    /* a -> b -> a */
    CHECK(service_record_add_dep(&a.base.base, &b.base.base, DT_REGULAR) != nullptr);
    CHECK(service_record_add_dep(&b.base.base, &a.base.base, DT_REGULAR) != nullptr);

    /* Both records already carry the stamp the next generation will use. Without the reset that
     * the wrap performs, the search stops at `a` as "already visited" and reports no cycle. */
    a.base.base.cycle_check_gen = 1;
    b.base.base.cycle_check_gen = 1;

    sset.cycle_search_gen = UINT_MAX;   /* the next advance wraps through zero to 1 */

    CHECK(cycle_check_test(&a.base.base));
}

/* The generation belongs to the set, not to the process. A stamp is only ever written by searches
 * in its own set, so a wrap has to invalidate exactly that set's records - and one set driving its
 * counter to the wrap has no business moving another set's counter or clearing its stamps. */
static void case_cycle_search_gen_wrap_two_sets(void)
{
    current_case = "cycle_search_gen_wrap_two_sets";

    dc23_unit_set_t aset;
    service_set_init(&aset);
    dc23_unit_set_t bset;
    service_set_init(&bset);

    process_service_t a1;
    process_service_t a2;
    make_process_service(&a1, &aset, "seta1", "test-command");
    make_process_service(&a2, &aset, "seta2", "test-command");
    service_set_add_service(&aset, &a1.base.base);
    service_set_add_service(&aset, &a2.base.base);
    CHECK(service_record_add_dep(&a1.base.base, &a2.base.base, DT_REGULAR) != nullptr);
    CHECK(service_record_add_dep(&a2.base.base, &a1.base.base, DT_REGULAR) != nullptr);

    process_service_t b1;
    process_service_t b2;
    make_process_service(&b1, &bset, "setb1", "test-command");
    make_process_service(&b2, &bset, "setb2", "test-command");
    service_set_add_service(&bset, &b1.base.base);
    service_set_add_service(&bset, &b2.base.base);
    CHECK(service_record_add_dep(&b1.base.base, &b2.base.base, DT_REGULAR) != nullptr);
    CHECK(service_record_add_dep(&b2.base.base, &b1.base.base, DT_REGULAR) != nullptr);

    /* One real search in A, so its records carry a stamp from generation 1. */
    CHECK(cycle_check_test(&a1.base.base));
    CHECK(aset.cycle_search_gen == 1);

    /* Drive B to its wrap: B's own records get cleared, and A must be left alone. */
    bset.cycle_search_gen = UINT_MAX;
    CHECK(cycle_check_test(&b1.base.base));
    CHECK(bset.cycle_search_gen == 1);
    CHECK(aset.cycle_search_gen == 1);
    CHECK(a1.base.base.cycle_check_gen == 1);
    CHECK(a2.base.base.cycle_check_gen == 1);

    /* A continues on its own sequence: generation 2, which no record carries, so the cycle is
     * found again rather than being skipped by a stamp left over from an earlier epoch. */
    CHECK(cycle_check_test(&a1.base.base));
    CHECK(aset.cycle_search_gen == 2);
}

/* A bgproc record owns its pid-file path, and the teardown it inherits from the process service
 * cannot see that field: without a destruction entry of its own, every unload of a bgproc
 * service leaks the path. The assertion here is that the record reaches that entry point; the
 * release itself is what ASan sees when this case runs, since a missing free shows up as a leak
 * whose allocation site is bgproc_service_set_pid_file(). */
static void case_bgproc_pid_file_destroy(void)
{
    current_case = "bgproc_pid_file_destroy";

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t *bs = malloc(sizeof(*bs));
    CHECK(bs != nullptr);
    make_bgproc_service(bs, &sset, "bgpid", "test-command", "/run/bgpid.pid");
    CHECK(bs->dc23_pid_file != nullptr);
    CHECK(service_set_add_service(&sset, &bs->base.base.base));
    CHECK(bs->base.base.base.vtable == &bgproc_service_vtable);

    /* Destroys the record, and with it the owned path. */
    service_set_destroy(&sset);
}

/* A bgprocess whose launcher exits cleanly while a stop is pending, with a pid file that cannot
 * be read: there is no daemon left to signal and nothing that would produce a later event, so the
 * stop has to complete. Returning early left the record in SS_STOPPING for good. */
static void case_bgproc_stop_pidfile_unreadable(void)
{
    current_case = "bgproc_stop_pidfile_unreadable";

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t bs;
    make_bgproc_service(&bs, &sset, "bgstoppid", "test-command", "/nonexistent/dinit-bg.pid");
    service_set_add_service(&sset, &bs.base.base.base);

    base_process_service_t *bps = &bs.base.base;
    bps->dc23_exit_phase.dc23_did_exit = true;
    bps->dc23_exit_phase.dc23_was_signalled = false;
    bps->dc23_exit_phase.dc23_exit_phase = 0;
    bps->base.dc23_waiting_for_execstat = false;
    bps->base.dc23_want_state = SS_STOPPED;
    bs.monitoring_daemon = false;
    bs.base.dc23_stop_pid = -1;
    bps->base.dc23_unit_state = SS_STOPPING;

    bgproc_service_handle_exit_status(&bs);

    STATE(&bps->base, SS_STOPPED);
}

static void case_proc_service_start(void)
{
    current_case = "proc_service_start";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}


static void case_proc_notify_start(void)
{
    current_case = "proc_notify_start";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    base_process_service_set_notification_fd(&p.base, 3);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    /* Still starting: waiting for the readiness notification. */
    STATE(&p.base.base, SS_STARTING);
    CHECK(p.base.dc23_alert_fd > 0);

    int nfd = p.base.dc23_alert_fd;
    /* Readiness needs the newline: whatever the service writes before it (even something that
     * looks like a complete token) must not complete the start. */
    supply_read_data(nfd, "ok", 2);
    test_loop_fire_fd(nfd, DINIT_EV_READ);
    STATE(&p.base.base, SS_STARTING);

    supply_read_data(nfd, " started", 8);
    test_loop_fire_fd(nfd, DINIT_EV_READ);
    STATE(&p.base.base, SS_STARTING);

    supply_read_data(nfd, "\n", 1);
    test_loop_fire_fd(nfd, DINIT_EV_READ);

    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_unexpected_term(void)
{
    current_case = "proc_unexpected_term";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    service_record_t *d1 = add_internal(&sset, "test-service-2", &p);

    service_set_start_service(&sset, d1);
    pq(&sset);
    exec_succeeded(&p);

    STATE(&p.base.base, SS_STARTED);
    STATE(d1, SS_STARTED);

    handle_exit(&p, 0);

    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_TERMINATED);
    CHECK(test_loop_active_timers() == 0);
    STATE(d1, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_start(void)
{
    current_case = "proc_term_start";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    struct timespec interval = { .tv_sec = 1000, .tv_nsec = 0 };
    base_process_service_set_restart_interval(&p.base, &interval, 1);
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    pid_t pre_exit_pid = last_forked_pid;
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    CHECK(last_forked_pid == pre_exit_pid);   /* restart is delayed */

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    CHECK(last_forked_pid == pre_exit_pid + 1);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    /* Second termination: the restart limit is reached, so the service stops. */
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    /* An explicit start works again ... */
    pid_t pre_start_pid = last_forked_pid;
    start(&sset, &p);
    CHECK(last_forked_pid == pre_start_pid + 1);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    /* ... and one automatic restart is allowed again. */
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_restart(void)
{
    current_case = "proc_term_restart";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);

    start(&sset, &p);
    pid_t first_pid = last_forked_pid;

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    CHECK(test_loop_active_timers() == 1);
    CHECK(last_forked_pid == first_pid);

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    CHECK(last_forked_pid == first_pid + 1);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_restart2(void)
{
    current_case = "proc_term_restart2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    service_record_t *b = calloc(1, sizeof(service_record_t));
    service_record_init(b, &sset, "boot");
    b->dc23_entry_type = ST_INTERNAL;
    service_set_add_service(&sset, b);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);
    service_record_add_dep(b, &p.base.base, DT_WAITS_FOR);

    pid_t first_pid = last_forked_pid;
    service_set_start_service(&sset, b);
    pq(&sset);
    STATE(&p.base.base, SS_STARTING);
    CHECK(last_forked_pid == first_pid + 1);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(last_forked_pid == first_pid + 1);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    CHECK(test_loop_active_timers() == 1);
    CHECK(last_forked_pid == first_pid + 1);

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    CHECK(last_forked_pid == first_pid + 2);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(service_set_count_active_services(&sset) == 2);

    /* Request stop: should not restart. */
    service_record_stop(&p.base.base, true);
    pq(&sset);
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(service_set_count_active_services(&sset) == 1);
    CHECK(last_forked_pid == first_pid + 2);

    /* Simulate dinit terminating. */
    service_set_stop_all_services(&sset, SDT_POWEROFF);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(service_set_count_active_services(&sset) == 0);

    teardown_loop();
}

static void case_proc_term_restart3(void)
{
    current_case = "proc_term_restart3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    service_record_t *d1 = add_internal(&sset, "test-service-2", &p);
    service_record_set_auto_restart(d1, ARM_ALWAYS);

    service_set_start_service(&sset, d1);
    exec_succeeded(&p);

    STATE(&p.base.base, SS_STARTED);
    STATE(d1, SS_STARTED);

    handle_exit(&p, 0);

    STATE(&p.base.base, SS_STARTING);
    REASON(&p.base.base, SRD_TERMINATED);
    STATE(d1, SS_STARTING);

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    STATE(d1, SS_STARTED);

    service_record_stop(d1, true);
    pq(&sset);
    STATE(&p.base.base, SS_STOPPING);
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_restart4(void)
{
    current_case = "proc_term_restart4";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);
    struct timespec dc23_start_deadline = { .tv_sec = 5, .tv_nsec = 0 };
    base_process_service_set_start_timeout(&p.base, &dc23_start_deadline);

    start(&sset, &p);
    pid_t first_pid = last_forked_pid;

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    CHECK(test_loop_active_timers() == 1);
    CHECK(last_forked_pid == first_pid);

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    CHECK(test_loop_active_timers() == 1);
    CHECK(last_forked_pid == first_pid + 1);

    test_loop_advance(dc23_start_deadline.tv_sec, dc23_start_deadline.tv_nsec);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(test_loop_active_timers() == 1);   /* stop timeout armed */

    exec_succeeded(&p);                      /* the exec must finally succeed... */
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_term_restart5(void)
{
    current_case = "proc_term_restart5";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_auto_restart(&p.base.base, ARM_ON_FAILURE);

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    handle_exit(&p, 1);
    STATE(&p.base.base, SS_STARTING);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_restart6(void)
{
    current_case = "proc_term_restart6";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_auto_restart(&p.base.base, ARM_ON_FAILURE);

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    /* SIGQUIT is a restart signal. */
    handle_signal_exit(&p, SIGQUIT);
    STATE(&p.base.base, SS_STARTING);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    int dc23_signals[] = { SIGHUP, SIGINT, SIGUSR1, SIGUSR2, SIGTERM };
    for (size_t i = 0; i < sizeof(dc23_signals) / sizeof(dc23_signals[0]); i++) {
        handle_signal_exit(&p, dc23_signals[i]);
        STATE(&p.base.base, SS_STOPPED);

        start(&sset, &p);
        exec_succeeded(&p);
        STATE(&p.base.base, SS_STARTED);
    }

    handle_signal_exit(&p, SIGTERM);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_restart7(void)
{
    current_case = "proc_term_restart7";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    process_service_t p1;
    make_process_service(&p1, &sset, "test-service-2", "test-command");
    service_record_add_dep(&p1.base.base, &p.base.base, DT_REGULAR);
    service_record_set_auto_restart(&p1.base.base, ARM_ALWAYS);

    pid_t orig_pid = last_forked_pid;

    test_listener_t p1_tl = { .l = { .dc23_unit_note = test_listener_event } };
    test_listener_t p_tl = { .l = { .dc23_unit_note = test_listener_event } };
    service_record_add_listener(&p1.base.base, &p1_tl.l);
    service_record_add_listener(&p.base.base, &p_tl.l);

    service_set_start_service(&sset, &p1.base.base);
    pq(&sset);
    CHECK(last_forked_pid == orig_pid + 1);

    exec_succeeded(&p);
    CHECK(last_forked_pid == orig_pid + 2);
    exec_succeeded(&p1);

    STATE(&p.base.base, SS_STARTED);
    STATE(&p1.base.base, SS_STARTED);

    service_record_restart(&p.base.base);
    pq(&sset);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(service_record_get_target_state(&p.base.base) == SS_STARTED);
    STATE(&p1.base.base, SS_STOPPING);
    CHECK(service_record_get_target_state(&p1.base.base) == SS_STARTED);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    CHECK(last_forked_pid == orig_pid + 2);
    STATE(&p1.base.base, SS_STOPPING);

    handle_exit(&p1, 0);
    STATE(&p.base.base, SS_STARTING);
    STATE(&p1.base.base, SS_STARTING);

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
    test_loop_advance(delay.tv_sec, delay.tv_nsec);
    CHECK(last_forked_pid == orig_pid + 3);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(last_forked_pid == orig_pid + 4);
    exec_succeeded(&p1);
    STATE(&p1.base.base, SS_STARTED);

    CHECK(p1_tl.got_stopped);
    CHECK(p_tl.got_stopped);

    service_record_stop(&p1.base.base, true);
    pq(&sset);
    STATE(&p.base.base, SS_STOPPING);
    STATE(&p1.base.base, SS_STOPPING);
    handle_exit(&p, 0);
    handle_exit(&p1, 0);
    STATE(&p.base.base, SS_STOPPED);
    STATE(&p1.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_restart_fail(void)
{
    current_case = "proc_term_restart_fail";
    setup_loop();

    for (int j = 0; j < 2; j++) {
        dc23_unit_set_t sset;
        service_set_init(&sset);

        process_service_t p;
        make_process_service(&p, &sset, "testproc", "test-command");
        service_record_set_auto_restart(&p.base.base, j == 0 ? ARM_ALWAYS : ARM_NEVER);

        service_record_t *p_dpt1 = add_internal(&sset, "dpt1", &p);
        service_record_set_auto_restart(p_dpt1, ARM_ALWAYS);

        service_record_t *p_dpt2 = calloc(1, sizeof(service_record_t));
        service_record_init(p_dpt2, &sset, "dpt2");
        p_dpt2->dc23_entry_type = ST_INTERNAL;
        service_set_add_service(&sset, p_dpt2);
        service_record_add_dep(p_dpt2, p_dpt1, DT_WAITS_FOR);

        service_set_start_service(&sset, p_dpt2);

        for (int i = 0; i < 3; i++) {
            STATE(&p.base.base, SS_STARTING);
            exec_succeeded(&p);
            STATE(&p.base.base, SS_STARTED);
            CHECK(test_loop_active_timers() == 0);

            handle_exit(&p, 0);
            STATE(&p.base.base, SS_STARTING);
            CHECK(test_loop_active_timers() == 1);

            struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
            test_loop_advance(delay.tv_sec, delay.tv_nsec);
        }

        STATE(&p.base.base, SS_STARTING);
        exec_succeeded(&p);
        STATE(&p.base.base, SS_STARTED);
        CHECK(test_loop_active_timers() == 0);

        handle_exit(&p, 0);
        CHECK(test_loop_active_timers() == 0);
        STATE(&p.base.base, SS_STOPPED);
        STATE(p_dpt1, SS_STOPPED);
    }

    teardown_loop();
}

/* The restart limit is counted at the restart itself, not at the check: with
 * restart-limit-count = 2 exactly two restarts happen inside the interval and the third
 * unexpected termination stops the service. */
static void case_proc_restart_limit(void)
{
    current_case = "proc_restart_limit";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);

    struct timespec delay = { .tv_sec = 0, .tv_nsec = 100000000 };   /* 0.1s */
    base_process_service_set_restart_delay(&p.base, &delay);
    struct timespec interval = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_restart_interval(&p.base, &interval, 2);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    for (int i = 0; i < 2; i++) {
        handle_exit(&p, 0);
        STATE(&p.base.base, SS_STARTING);
        CHECK(test_loop_active_timers() == 1);           /* restart delay */

        test_loop_advance(0, 150000000);                  /* restart fires */
        exec_succeeded(&p);
        STATE(&p.base.base, SS_STARTED);
        CHECK(test_loop_active_timers() == 0);
    }

    /* Third termination inside the interval: the limit is reached, no restart. */
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

/* A service that is stopping and waiting for its dependents to stop, whose process then dies
 * without having been signalled, is an unexpected termination - so the restart limit applies to
 * it too. (Upstream only consults the limit from handle_unexpected_termination(); the
 * waiting-for-dependents branch reaches stopped() directly and restarts one time beyond the
 * limit. We check it here.) */
static void case_proc_restart_limit_while_stopping(void)
{
    current_case = "proc_restart_limit_while_stopping";

    for (int limited = 0; limited < 2; limited++) {
        setup_loop();

        dc23_unit_set_t sset;
        service_set_init(&sset);

        process_service_t a;
        make_process_service(&a, &sset, "testproc", "test-command");
        service_record_set_auto_restart(&a.base.base, ARM_ALWAYS);
        struct timespec zero = { .tv_sec = 0, .tv_nsec = 0 };
        base_process_service_set_restart_delay(&a.base, &zero);
        struct timespec interval = { .tv_sec = 10, .tv_nsec = 0 };
        base_process_service_set_restart_interval(&a.base, &interval, 1);

        process_service_t d;
        make_process_service(&d, &sset, "testproc2", "test-command-2");
        service_record_add_dep(&d.base.base, &a.base.base, DT_REGULAR);

        start(&sset, &d);
        exec_succeeded(&a);
        exec_succeeded(&d);
        STATE(&a.base.base, SS_STARTED);
        STATE(&d.base.base, SS_STARTED);

        /* Restart a: it has to wait for its dependent d to stop before it can go down. */
        CHECK(service_record_restart(&a.base.base));
        pq(&sset);
        STATE(&a.base.base, SS_STOPPING);
        STATE(&d.base.base, SS_STOPPING);

        if (limited) {
            /* Pretend one restart already happened in this interval (limit is 1). */
            dinit_event_loop_get_time(dinit_event_loop, &a.base.dc23_reboot_period_time);
            a.base.dc23_reboot_period_cnt = 1;
        }

        /* a's process dies while we are still waiting for d. */
        pid_t before = last_forked_pid;
        handle_exit(&a, 0);

        if (limited) {
            /* The limit is reached, so this unexpected termination must not restart a. */
            STATE(&a.base.base, SS_STOPPED);
            CHECK(before == last_forked_pid);          /* nothing was forked for a */
            STATE(&d.base.base, SS_STOPPING);          /* d's own process is still going */
            /* d was told "your hard dependency is restarting"; a refusing to restart does
             * not rewrite that, and d still wants to run, so it restarts and waits for a. */
            REASON(&d.base.base, SRD_DEPRESTART);

            handle_exit(&d, 0);
            /* d still wants to run: it restarts and waits for a, which stays down. */
            STATE(&d.base.base, SS_STARTING);
            CHECK(test_loop_active_timers() == 0);     /* no leftover timer */
        }
        else {
            STATE(&a.base.base, SS_STARTING);   /* auto restart, as usual */
        }

        teardown_loop();
    }
}

static void case_proc_restart_fail_2(void)
{
    current_case = "proc_restart_fail_2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    service_record_t *p_dpt1 = add_internal(&sset, "dpt1", &p);
    service_record_set_auto_restart(p_dpt1, ARM_ALWAYS);

    service_set_start_service(&sset, p_dpt1);
    pq(&sset);

    for (int i = 0; i < 3; i++) {
        STATE(&p.base.base, SS_STARTING);
        exec_succeeded(&p);
        STATE(&p.base.base, SS_STARTED);
        CHECK(test_loop_active_timers() == 0);

        handle_exit(&p, 0);
        STATE(&p.base.base, SS_STARTING);
        CHECK(test_loop_active_timers() == 1);

        struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
        test_loop_advance(delay.tv_sec, delay.tv_nsec);
    }

    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    handle_exit(&p, 0);
    CHECK(test_loop_active_timers() == 0);
    STATE(&p.base.base, SS_STOPPED);
    STATE(p_dpt1, SS_STOPPED);

    teardown_loop();
}

static void case_secondary_proc_fail(void)
{
    current_case = "secondary_proc_fail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p1;
    make_process_service(&p1, &sset, "testproc", "test-command");
    struct timespec one_sec = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_restart_interval(&p1.base, &one_sec, 2);
    service_record_set_auto_restart(&p1.base.base, ARM_ALWAYS);

    process_service_t p2;
    make_process_service(&p2, &sset, "testproc2", "test-command-2");
    service_record_add_dep(&p2.base.base, &p1.base.base, DT_REGULAR);
    base_process_service_set_restart_interval(&p2.base, &one_sec, 2);
    service_record_set_auto_restart(&p2.base.base, ARM_ALWAYS);

    start(&sset, &p2);
    STATE(&p1.base.base, SS_STARTING);
    STATE(&p2.base.base, SS_STARTING);
    exec_succeeded(&p1);
    STATE(&p1.base.base, SS_STARTED);
    exec_succeeded(&p2);
    STATE(&p2.base.base, SS_STARTED);

    for (int i = 0; i < 2; i++) {
        handle_exit(&p1, 1);
        STATE(&p1.base.base, SS_STARTING);
        STATE(&p2.base.base, SS_STOPPING);
        handle_exit(&p2, 0);
        STATE(&p1.base.base, SS_STARTING);
        STATE(&p2.base.base, SS_STARTING);
        struct timespec delay = { .tv_sec = 0, .tv_nsec = 200000000 };
        test_loop_advance(delay.tv_sec, delay.tv_nsec);
        exec_succeeded(&p1);
        STATE(&p1.base.base, SS_STARTED);
        exec_succeeded(&p2);
        STATE(&p2.base.base, SS_STARTED);
    }

    /* Final time: p2 shouldn't restart, and so p1 neither. */
    handle_exit(&p1, 1);
    STATE(&p1.base.base, SS_STOPPING);   /* NOTE: should go straight to STOPPED */
    STATE(&p2.base.base, SS_STOPPING);
    handle_exit(&p2, 0);
    STATE(&p2.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_proc_term_via_stop1(void)
{
    current_case = "proc_term_via_stop1";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(test_loop_active_timers() == 1);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_term_via_stop2(void)
{
    current_case = "proc_term_via_stop2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    start(&sset, &p);
    exec_failed(&p, ENOENT);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_EXECFAILED);

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_term_via_stop3(void)
{
    current_case = "proc_term_via_stop3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(test_loop_active_timers() == 1);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    CHECK(test_loop_active_timers() == 0);

    start(&sset, &p);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    last_sig_sent = 0;   /* make sure the signal is re-sent */

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(test_loop_active_timers() == 1);
    CHECK(last_sig_sent == SIGTERM);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_start_timeout(void)
{
    current_case = "proc_start_timeout";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testproc", "test-command");
    init_service_defaults_bp(&p.base);
    struct timespec dc23_start_deadline = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_start_timeout(&p.base, &dc23_start_deadline);

    start(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STARTING);

    test_loop_advance(10, 0);
    STATE(&p.base.base, SS_STOPPING);

    handle_signal_exit_bp(&p.base, SIGTERM);

    /* No stop script: STOPPED, with no timer left. */
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_TIMEDOUT);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_start_timeout2(void)
{
    current_case = "proc_start_timeout2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testproc", "test-command");
    struct timespec dc23_start_deadline = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_start_timeout(&p.base, &dc23_start_deadline);
    init_service_defaults_bp(&p.base);

    service_record_t *ts = calloc(1, sizeof(service_record_t));
    service_record_init(ts, &sset, "test-service-1");
    ts->dc23_entry_type = ST_INTERNAL;
    service_set_add_service(&sset, ts);
    service_record_add_dep(ts, &p.base.base, DT_WAITS_FOR);

    service_set_start_service(&sset, ts);
    pq(&sset);

    STATE(&p.base.base, SS_STARTING);
    STATE(ts, SS_STARTING);

    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STARTING);

    test_loop_advance(1, 0);
    STATE(&p.base.base, SS_STOPPING);

    handle_exit_bp(&p.base, 0);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_TIMEDOUT);
    STATE(ts, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_start_execfail(void)
{
    current_case = "proc_start_execfail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);

    exec_failed(&p, ENOENT);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_EXECFAILED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_notify_fail(void)
{
    current_case = "proc_notify_fail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    base_process_service_set_notification_fd(&p.base, 3);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTING);

    int nfd = p.base.dc23_alert_fd;
    CHECK(nfd > 0);

    /* Signal EOF on the notify fd. */
    supply_read_data(nfd, "", 0);
    test_loop_fire_fd(nfd, DINIT_EV_READ);

    STATE(&p.base.base, SS_STOPPING);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_stop_timeout(void)
{
    current_case = "proc_stop_timeout";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base, &stop_to);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGTERM);

    test_loop_advance(10, 0);
    /* SIGKILL sent; state still STOPPING until the process is actually gone. */
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGKILL);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_stop_timeout_2(void)
{
    current_case = "proc_stop_timeout_2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    set_stop_command(&p, "stop-command");
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base, &stop_to);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    pid_t pre_stop_pid = last_forked_pid;
    last_sig_sent = 0;
    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == 0);
    CHECK(last_forked_pid == pre_stop_pid + 1);

    stop_exec_succeeded(&p);
    STATE(&p.base.base, SS_STOPPING);

    sig_record_start();
    test_loop_advance(10, 0);
    sig_record_stop();
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGKILL);
    CHECK(sig_record_count == 2);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPING);

    handle_stop_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    REASON(&p.base.base, SRD_NORMAL);

    teardown_loop();
}

static void case_proc_stop_timeout_3(void)
{
    current_case = "proc_stop_timeout_3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    set_stop_command(&p, "stop-command");
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base, &stop_to);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    pid_t pre_stop_pid = last_forked_pid;
    last_sig_sent = 0;
    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == 0);
    CHECK(last_forked_pid == pre_stop_pid + 1);

    stop_exec_succeeded(&p);
    STATE(&p.base.base, SS_STOPPING);

    handle_stop_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPING);

    sig_record_start();
    test_loop_advance(10, 0);
    sig_record_stop();
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGKILL);
    CHECK(sig_record_count == 1);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    REASON(&p.base.base, SRD_NORMAL);

    teardown_loop();
}

static void case_proc_stop_timeout_4(void)
{
    current_case = "proc_stop_timeout_4";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    set_stop_command(&p, "stop-command");
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base, &stop_to);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    pid_t pre_stop_pid = last_forked_pid;
    last_sig_sent = 0;
    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == 0);
    CHECK(last_forked_pid == pre_stop_pid + 1);

    stop_exec_succeeded(&p);
    STATE(&p.base.base, SS_STOPPING);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPING);

    sig_record_start();
    test_loop_advance(10, 0);
    sig_record_stop();
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGKILL);
    CHECK(sig_record_count == 1);

    handle_stop_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    REASON(&p.base.base, SRD_NORMAL);

    teardown_loop();
}

static void case_proc_stop_timeout_5(void)
{
    current_case = "proc_stop_timeout_5";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    set_stop_command(&p, "stop-command");
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base, &stop_to);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    pid_t pre_stop_pid = last_forked_pid;
    last_sig_sent = 0;
    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == 0);
    CHECK(last_forked_pid == pre_stop_pid + 1);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPING);

    sig_record_start();
    test_loop_advance(10, 0);
    sig_record_stop();
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGKILL);
    CHECK(sig_record_count == 1);

    handle_stop_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPING);

    /* The stop command's status pipe now reaches EOF. */
    stop_exec_succeeded(&p);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    REASON(&p.base.base, SRD_NORMAL);

    teardown_loop();
}

static void case_proc_smooth_recovery1(void)
{
    current_case = "proc_smooth_recovery1";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base, &delay);

    start(&sset, &p);
    exec_succeeded(&p);
    pid_t first_instance = last_forked_pid;
    STATE(&p.base.base, SS_STARTED);

    handle_exit(&p, 0);
    /* Time has not advanced: no relaunch yet. */
    CHECK(first_instance == last_forked_pid);
    STATE(&p.base.base, SS_STARTED);

    test_loop_advance(0, 1000);
    CHECK(first_instance + 1 == last_forked_pid);
    STATE(&p.base.base, SS_STARTED);

    exec_succeeded(&p);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    handle_exit(&p, 0);

    teardown_loop();
}

static void case_proc_smooth_recovery2(void)
{
    current_case = "proc_smooth_recovery2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec zero = { .tv_sec = 0, .tv_nsec = 0 };
    base_process_service_set_restart_delay(&p.base, &zero);

    start(&sset, &p);
    exec_succeeded(&p);
    pid_t first_instance = last_forked_pid;
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    handle_exit(&p, 0);
    CHECK(first_instance + 1 == last_forked_pid);
    STATE(&p.base.base, SS_STARTED);

    exec_succeeded(&p);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    handle_exit(&p, 0);

    teardown_loop();
}

static void case_proc_smooth_recovery3(void)
{
    current_case = "proc_smooth_recovery3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec zero = { .tv_sec = 0, .tv_nsec = 0 };
    base_process_service_set_restart_delay(&p.base, &zero);

    service_record_t *d1 = add_internal(&sset, "test-service-2", &p);
    service_record_set_auto_restart(d1, ARM_ALWAYS);

    service_set_start_service(&sset, d1);
    pq(&sset);

    exec_succeeded(&p);
    pid_t first_instance = last_forked_pid;
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    handle_exit(&p, 0);
    CHECK(first_instance + 1 == last_forked_pid);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 1);   /* restart timer */

    exec_failed(&p, ENOENT);
    STATE(&p.base.base, SS_STOPPED);
    STATE(d1, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_smooth_recovery4(void)
{
    current_case = "proc_smooth_recovery4";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec delay = { .tv_sec = 2, .tv_nsec = 0 };
    base_process_service_set_restart_delay(&p.base, &delay);

    start(&sset, &p);
    exec_succeeded(&p);
    pid_t first_instance = last_forked_pid;
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    handle_exit(&p, 0);

    test_loop_advance(1, 0);
    STATE(&p.base.base, SS_STARTED);

    /* Stopping now cancels the timer and sends no signal. */
    last_sig_sent = -1;
    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(first_instance == last_forked_pid);
    CHECK(last_sig_sent == -1);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_smooth_recovery5(void)
{
    current_case = "proc_smooth_recovery5";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base, &delay);

    start(&sset, &p);
    exec_succeeded(&p);
    pid_t first_instance = last_forked_pid;
    STATE(&p.base.base, SS_STARTED);

    handle_exit(&p, 0);
    CHECK(first_instance == last_forked_pid);
    STATE(&p.base.base, SS_STARTED);

    test_loop_advance(0, 1000);
    CHECK(first_instance + 1 == last_forked_pid);
    STATE(&p.base.base, SS_STARTED);

    /* Exec hasn't succeeded; a stop can't send a signal yet. */
    last_sig_sent = -1;
    stop(&sset, &p);
    CHECK(last_sig_sent == -1);
    STATE(&p.base.base, SS_STOPPING);

    exec_succeeded(&p);
    CHECK(last_sig_sent == SIGTERM);

    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_smooth_recovery6(void)
{
    current_case = "proc_smooth_recovery6";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base, &delay);
    struct timespec dc23_start_deadline = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_start_timeout(&p.base, &dc23_start_deadline);
    base_process_service_set_notification_fd(&p.base, 3);

    start(&sset, &p);
    exec_succeeded(&p);

    int nfd = p.base.dc23_alert_fd;
    CHECK(nfd > 0);
    char notifystr[] = "ok started\n";
    supply_read_data(nfd, notifystr, sizeof(notifystr));
    test_loop_fire_fd(nfd, DINIT_EV_READ);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    pid_t first_instance = last_forked_pid;

    handle_exit(&p, 0);
    test_loop_advance(0, 1000);

    CHECK(first_instance != last_forked_pid);
    STATE(&p.base.base, SS_STARTED);
    CHECK(p.base.pid == last_forked_pid);

    exec_succeeded(&p);

    /* Now time out while waiting for the readiness notification. */
    last_sig_sent = -1;
    test_loop_advance(1, 0);
    CHECK(last_sig_sent == SIGTERM);
    STATE(&p.base.base, SS_STOPPING);

    handle_exit(&p, 1);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_proc_smooth_recovery6a(void)
{
    current_case = "proc_smooth_recovery6a";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_smooth_recovery(&p.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base, &delay);
    struct timespec dc23_start_deadline = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_start_timeout(&p.base, &dc23_start_deadline);
    base_process_service_set_notification_fd(&p.base, 3);

    start(&sset, &p);
    exec_succeeded(&p);

    int nfd = p.base.dc23_alert_fd;
    char notifystr[] = "ok started\n";
    supply_read_data(nfd, notifystr, sizeof(notifystr));
    test_loop_fire_fd(nfd, DINIT_EV_READ);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    pid_t first_instance = last_forked_pid;

    handle_exit(&p, 0);
    test_loop_advance(0, 1000);

    CHECK(first_instance != last_forked_pid);
    STATE(&p.base.base, SS_STARTED);
    CHECK(p.base.pid == last_forked_pid);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    handle_exit(&p, 1);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_start(void)
{
    current_case = "bgproc_start";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");

    start(&sset, &p.base);
    STATE(&p.base.base.base, SS_STARTING);

    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);

    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p.base);
    handle_exit(&p.base, 0);

    teardown_loop();
}

static void case_bgproc_start_fail(void)
{
    current_case = "bgproc_start_fail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");

    start(&sset, &p.base);
    STATE(&p.base.base.base, SS_STARTING);

    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0x1);

    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_start_fail_pid(void)
{
    current_case = "bgproc_start_fail_pid";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/no-exist-daemon.pid");

    start(&sset, &p.base);
    STATE(&p.base.base.base, SS_STARTING);

    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0x0);

    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_restart_x2(void)
{
    current_case = "bgproc_restart_x2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");

    start(&sset, &p.base);
    STATE(&p.base.base.base, SS_STARTING);

    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    last_sig_sent = 0;
    stop(&sset, &p.base);
    STATE(&p.base.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGTERM);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);

    /* Start again. */
    start(&sset, &p.base);
    STATE(&p.base.base.base, SS_STARTING);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);
    supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);

    /* Stop again. */
    last_sig_sent = 0;
    stop(&sset, &p.base);
    STATE(&p.base.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGTERM);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_bgproc_unexpected_term(void)
{
    current_case = "bgproc_unexpected_term";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");

    service_record_t *d1 = add_internal(&sset, "test-service-2", &p.base);

    service_set_start_service(&sset, d1);
    pq(&sset);

    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);
    STATE(d1, SS_STARTING);

    supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);

    STATE(&p.base.base.base, SS_STARTED);
    STATE(d1, SS_STARTED);

    /* Now the backgrounded daemon itself terminates. */
    handle_exit(&p.base, 0);

    STATE(&p.base.base.base, SS_STOPPED);
    REASON(&p.base.base.base, SRD_TERMINATED);
    CHECK(test_loop_active_timers() == 0);
    STATE(d1, SS_STOPPED);

    teardown_loop();
}

static void case_bgproc_smooth_recover(void)
{
    current_case = "bgproc_smooth_recover";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);

    start(&sset, &p.base);
    exec_succeeded(&p.base);

    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0);   /* the launch process exits */
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(daemon_instance == last_forked_pid);

    handle_exit(&p.base, 0);   /* the daemon process exits */
    CHECK(daemon_instance == last_forked_pid);

    test_loop_advance(0, 1000);
    CHECK(daemon_instance + 1 == last_forked_pid);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 1);   /* start timer */

    exec_succeeded(&p.base);
    CHECK(test_loop_active_timers() == 1);

    daemon_instance = supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    /* Again. */
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == -1);
    CHECK(daemon_instance == last_forked_pid);

    test_loop_advance(0, 1000);
    CHECK(daemon_instance + 1 == last_forked_pid);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 1);

    exec_succeeded(&p.base);
    CHECK(test_loop_active_timers() == 1);

    daemon_instance = supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == daemon_instance);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p.base);
    handle_exit(&p.base, 0);

    teardown_loop();
}

static void case_bgproc_smooth_recove2(void)
{
    current_case = "bgproc_smooth_recove2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);

    process_service_t d1;
    make_process_service(&d1, &sset, "testproc-d1", "test-command");
    service_record_add_dep(&d1.base.base, &p.base.base.base, DT_REGULAR);

    start(&sset, &d1);

    exec_succeeded(&p.base);
    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);

    /* The dependent has been forked already. */
    CHECK(last_forked_pid == daemon_instance + 1);

    exec_succeeded(&d1);
    CHECK(last_forked_pid == daemon_instance + 1);

    handle_exit(&p.base, 0);
    CHECK(last_forked_pid == daemon_instance + 1);

    test_loop_advance(0, 1000);
    CHECK(last_forked_pid == daemon_instance + 2);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 1);

    stop(&sset, &p.base);
    STATE(&p.base.base.base, SS_STOPPING);
    STATE(&d1.base.base, SS_STOPPING);

    /* The launcher completes, but with bogus (empty) pid file contents. */
    supply_file_content("/run/daemon.pid", "", 0);
    exec_succeeded(&p.base);
    handle_exit(&p.base, 0);

    STATE(&p.base.base.base, SS_STOPPING);
    STATE(&d1.base.base, SS_STOPPING);

    handle_exit(&d1, 0);
    STATE(&d1.base.base, SS_STOPPED);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_smooth_recove3(void)
{
    current_case = "bgproc_smooth_recove3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);

    handle_exit(&p.base, 0);
    CHECK(last_forked_pid == daemon_instance);

    test_loop_advance(0, 1000);
    CHECK(last_forked_pid == daemon_instance + 1);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 1);

    exec_failed(&p.base, ENOMEM);
    STATE(&p.base.base.base, SS_STOPPED);
    REASON(&p.base.base.base, SRD_FAILED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_smooth_recove4(void)
{
    current_case = "bgproc_smooth_recove4";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);

    handle_exit(&p.base, 0);
    CHECK(last_forked_pid == daemon_instance);

    stop(&sset, &p.base);
    /* Nothing was running, so no need to wait. */
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(last_forked_pid == daemon_instance);

    /* Start again. */
    start(&sset, &p.base);
    /* The pid file is read for its side effect on the fake pid sequence; this case does not
     * observe the new value. */
    (void) supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);
    exec_succeeded(&p.base);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);

    stop(&sset, &p.base);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_bgproc_term_restart(void)
{
    current_case = "bgproc_term_restart";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_auto_restart(&p.base.base.base, ARM_ALWAYS);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == daemon_instance);

    handle_exit(&p.base, 1);
    STATE(&p.base.base.base, SS_STARTING);
    CHECK(p.base.base.pid == -1);
    CHECK(test_loop_active_timers() == 1);

    test_loop_advance(0, 1000);
    CHECK(test_loop_active_timers() == 1);
    CHECK(p.base.base.pid != -1);

    daemon_instance = supply_pid_contents("/run/daemon.pid");
    exec_succeeded(&p.base);
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == daemon_instance);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p.base);
    handle_exit(&p.base, 0);

    teardown_loop();
}

static void case_bgproc_stop(void)
{
    current_case = "bgproc_stop";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_auto_restart(&p.base.base.base, ARM_ALWAYS);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == daemon_instance);

    stop(&sset, &p.base);
    STATE(&p.base.base.base, SS_STOPPING);

    handle_exit(&p.base, 1);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_stop2(void)
{
    current_case = "bgproc_stop2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_auto_restart(&p.base.base.base, ARM_ALWAYS);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");

    stop(&sset, &p.base);
    CHECK(p.base.base.base.dc23_unit_state == SS_STARTING
            || p.base.base.base.dc23_unit_state == SS_STOPPING);

    last_sig_sent = -1;
    handle_exit(&p.base, 0);

    /* The pid file is read, the daemon is signalled immediately, state goes STOPPING. */
    CHECK(p.base.base.pid == daemon_instance);
    CHECK(last_sig_sent == SIGTERM);
    STATE(&p.base.base.base, SS_STOPPING);

    handle_exit(&p.base, 1);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

/* A zero-padded PID field is decimal. With base-0 strtoull, "01234" would be read as octal
 * 668 and the service would supervise (and later signal) the wrong process. */
static void case_bgproc_pid_file_decimal(void)
{
    current_case = "bgproc_pid_file_decimal";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    supply_file_content("/run/daemon.pid", "01234\n", sizeof("01234\n") - 1);
    handle_exit(&p.base, 0);

    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == 1234);

    teardown_loop();
}

/* Only digits followed by whitespace are a PID: "42abc" must not become PID 42. */
static void case_bgproc_pid_file_trailing(void)
{
    current_case = "bgproc_pid_file_trailing";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    supply_file_content("/run/daemon.pid", "42abc\n", sizeof("42abc\n") - 1);
    handle_exit(&p.base, 0);

    STATE(&p.base.base.base, SS_STOPPED);
    REASON(&p.base.base.base, SRD_FAILED);
    CHECK(p.base.base.pid == -1);

    teardown_loop();
}

static void case_bgproc_stop3(void)
{
    current_case = "bgproc_stop3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(daemon_instance == last_forked_pid);

    handle_exit(&p.base, 0);
    CHECK(daemon_instance == last_forked_pid);

    test_loop_advance(0, 1000);
    CHECK(daemon_instance + 1 == last_forked_pid);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 1);

    exec_succeeded(&p.base);
    daemon_instance = supply_pid_contents("/run/daemon.pid");

    /* Now in smooth recovery (state == STARTED) with the launch process running. */
    stop(&sset, &p.base);
    STATE(&p.base.base.base, SS_STOPPING);
    CHECK(test_loop_active_timers() == 1);

    handle_exit(&p.base, 0);
    /* The launch process terminated successfully, so the pid file is read and the daemon
     * is killed too. */
    STATE(&p.base.base.base, SS_STOPPING);
    CHECK(p.base.base.pid == daemon_instance);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(daemon_instance == last_forked_pid);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_stop4(void)
{
    current_case = "bgproc_stop4";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);
    set_stop_command(&p.base, "stop-command");

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(daemon_instance == last_forked_pid);

    stop(&sset, &p.base);
    stop_exec_succeeded(&p.base);
    handle_stop_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPING);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_stop5(void)
{
    current_case = "bgproc_stop5";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);
    set_stop_command(&p.base, "stop-command");

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(daemon_instance == last_forked_pid);

    stop(&sset, &p.base);
    stop_exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STOPPING);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPING);

    handle_stop_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_stop_timeout(void)
{
    current_case = "bgproc_stop_timeout";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_auto_restart(&p.base.base.base, ARM_ALWAYS);
    struct timespec stop_to = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base.base, &stop_to);

    start(&sset, &p.base);
    exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STARTING);

    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(p.base.base.pid == daemon_instance);

    stop(&sset, &p.base);
    STATE(&p.base.base.base, SS_STOPPING);

    last_sig_sent = 0;
    test_loop_advance(1, 0);
    CHECK(last_sig_sent == SIGKILL);
    STATE(&p.base.base.base, SS_STOPPING);

    handle_exit(&p.base, 1);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_bgproc_stop_timeout_2(void)
{
    current_case = "bgproc_stop_timeout_2";
    setup_loop();

    for (int i = 0; i < 2; i++) {
        dc23_unit_set_t sset;
        service_set_init(&sset);

        bgproc_service_t p;
        make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
        service_record_set_smooth_recovery(&p.base.base.base, true);
        struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
        base_process_service_set_restart_delay(&p.base.base, &delay);
        struct timespec stop_to = { .tv_sec = 1, .tv_nsec = 0 };
        base_process_service_set_stop_timeout(&p.base.base, &stop_to);
        set_stop_command(&p.base, "stop-command");

        start(&sset, &p.base);
        exec_succeeded(&p.base);

        pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
        STATE(&p.base.base.base, SS_STARTING);

        handle_exit(&p.base, 0);
        STATE(&p.base.base.base, SS_STARTED);
        CHECK(daemon_instance == last_forked_pid);

        stop(&sset, &p.base);
        stop_exec_succeeded(&p.base);
        STATE(&p.base.base.base, SS_STOPPING);

        last_sig_sent = 0;
        sig_record_start();
        test_loop_advance(1, 0);
        sig_record_stop();
        CHECK(last_sig_sent == SIGKILL);
        STATE(&p.base.base.base, SS_STOPPING);
        /* Two SIGKILLs: one for the main process, one for the stop command. */
        CHECK(sig_record_count == 2);

        if (i == 0) {
            handle_exit(&p.base, 0);
            STATE(&p.base.base.base, SS_STOPPING);
            handle_stop_exit(&p.base, 0);
            STATE(&p.base.base.base, SS_STOPPED);
        }
        else {
            handle_stop_exit(&p.base, 0);
            STATE(&p.base.base.base, SS_STOPPING);
            handle_exit(&p.base, 0);
            STATE(&p.base.base.base, SS_STOPPED);
        }
        CHECK(test_loop_active_timers() == 0);
    }

    teardown_loop();
}

static void case_bgproc_stop_timeout_3(void)
{
    current_case = "bgproc_stop_timeout_3";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    bgproc_service_t p;
    make_bgproc_service(&p, &sset, "testproc", "test-command", "/run/daemon.pid");
    service_record_set_smooth_recovery(&p.base.base.base, true);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000 };
    base_process_service_set_restart_delay(&p.base.base, &delay);
    struct timespec stop_to = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base.base, &stop_to);
    set_stop_command(&p.base, "stop-command");

    start(&sset, &p.base);
    exec_succeeded(&p.base);

    pid_t daemon_instance = supply_pid_contents("/run/daemon.pid");
    STATE(&p.base.base.base, SS_STARTING);

    handle_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STARTED);
    CHECK(daemon_instance == last_forked_pid);

    stop(&sset, &p.base);
    stop_exec_succeeded(&p.base);
    STATE(&p.base.base.base, SS_STOPPING);

    last_sig_sent = 0;

    handle_exit(&p.base, 0);

    sig_record_start();
    test_loop_advance(1, 0);
    sig_record_stop();
    CHECK(last_sig_sent == SIGKILL);

    handle_stop_exit(&p.base, 0);
    STATE(&p.base.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_scripted_stop_timeout(void)
{
    current_case = "scripted_stop_timeout";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);
    set_stop_command((process_service_t *)&p, "stop-command");
    struct timespec stop_to = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_stop_timeout(&p.base, &stop_to);

    start(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded_bp(&p.base);
    handle_exit_bp(&p.base, 0);
    STATE(&p.base.base, SS_STARTED);

    stop(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STOPPING);

    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STOPPING);

    test_loop_advance(10, 0);
    STATE(&p.base.base, SS_STOPPING);
    CHECK(last_sig_sent == SIGKILL);

    handle_exit_bp(&p.base, SIGKILL);
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_scripted_start_fail(void)
{
    current_case = "scripted_start_fail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);
    set_stop_command((process_service_t *)&p, "stop-command");

    service_record_t *s2 = add_internal(&sset, "test-service-2", (process_service_t *)&p);
    service_record_t *s3 = calloc(1, sizeof(service_record_t));
    service_record_init(s3, &sset, "test-service-3");
    s3->dc23_entry_type = ST_INTERNAL;
    service_set_add_service(&sset, s3);
    service_record_add_dep(s3, &p.base.base, DT_REGULAR);
    service_record_add_dep(s3, s2, DT_REGULAR);

    service_set_start_service(&sset, s3);
    pq(&sset);

    STATE(&p.base.base, SS_STARTING);

    exec_succeeded_bp(&p.base);
    handle_exit_bp(&p.base, 0x1);
    STATE(&p.base.base, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s3, SS_STOPPED);
    REASON(&p.base.base, SRD_FAILED);
    REASON(s2, SRD_DEPFAILED);
    REASON(s3, SRD_DEPFAILED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(service_set_count_active_services(&sset) == 0);

    teardown_loop();
}

static void case_scripted_start_race(void)
{
    current_case = "scripted_start_race";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);

    start(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STARTING);

    handle_exit_bp(&p.base, 0);
    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STARTED);

    pid_t ss_pid = last_forked_pid;
    test_loop_advance(DEFAULT_START_TIMEOUT, 0);
    CHECK(ss_pid == last_forked_pid);

    stop(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(service_set_count_active_services(&sset) == 0);

    teardown_loop();
}

/* The child terminates before its exec() status has been read, and the start timer expires
 * while the exec status is still outstanding. Nothing must be re-launched: the script has
 * already run, and the pending exec status is what decides the outcome of the start. */
static void case_scripted_start_timer_window(void)
{
    current_case = "scripted_start_timer_window";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);

    start(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STARTING);

    pid_t first_pid = last_forked_pid;

    /* Termination seen before the exec-status pipe event. */
    handle_exit_bp(&p.base, 0);
    CHECK(p.base.base.dc23_waiting_for_execstat);
    STATE(&p.base.base, SS_STARTING);

    /* Start timer expires in that window. */
    test_loop_advance(DEFAULT_START_TIMEOUT, 0);
    CHECK(last_forked_pid == first_pid);

    /* Now the exec status finally arrives. */
    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STARTED);
    CHECK(last_forked_pid == first_pid);
    CHECK(service_set_count_active_services(&sset) == 1);

    /* A later timer expiry must not re-run the script either. */
    test_loop_advance(DEFAULT_START_TIMEOUT, 0);
    CHECK(last_forked_pid == first_pid);

    stop(&sset, (process_service_t *)&p);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(service_set_count_active_services(&sset) == 0);

    teardown_loop();
}

static void case_scripted_stop_fail(void)
{
    current_case = "scripted_stop_fail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);
    set_stop_command((process_service_t *)&p, "stop-command");

    service_record_t *s2 = add_internal(&sset, "test-service-2", nullptr);
    service_record_t *s3 = add_internal(&sset, "test-service-3", nullptr);
    service_record_add_dep(s3, s2, DT_REGULAR);
    service_record_add_dep(s3, &p.base.base, DT_REGULAR);
    service_record_t *s4 = add_internal(&sset, "test-service-4", nullptr);
    service_record_add_dep(s4, &p.base.base, DT_REGULAR);
    service_record_add_dep(s4, s3, DT_REGULAR);

    service_set_start_service(&sset, s4);
    pq(&sset);

    exec_succeeded_bp(&p.base);
    handle_exit_bp(&p.base, 0x0);
    STATE(&p.base.base, SS_STARTED);
    STATE(s2, SS_STARTED);
    STATE(s3, SS_STARTED);
    STATE(s4, SS_STARTED);

    pid_t last_forked = last_forked_pid;

    service_record_stop(s4, true);
    pq(&sset);

    exec_succeeded_bp(&p.base);
    handle_exit_bp(&p.base, 0x1);
    /* The stop command should be executed once. */
    CHECK((last_forked_pid - last_forked) == 1);

    STATE(&p.base.base, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    STATE(s3, SS_STOPPED);
    STATE(s4, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_scripted_start_skip(void)
{
    current_case = "scripted_start_skip";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);
    dc23_unit_flags_t sflags;
    memset(&sflags, 0, sizeof(sflags));
    sflags.dc23_skippable = true;
    service_record_set_flags(&p.base.base, &sflags);

    service_record_t *s2 = add_internal(&sset, "test-service-2", (process_service_t *)&p);

    service_set_start_service(&sset, s2);
    pq(&sset);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STARTING);

    handle_signal_exit_bp(&p.base, SIGINT);   /* interrupted */
    STATE(&p.base.base, SS_STARTED);
    STATE(s2, SS_STARTED);
    CHECK(service_record_was_start_skipped(&p.base.base));
    CHECK(!service_record_was_start_skipped(s2));
    CHECK(service_set_count_active_services(&sset) == 2);

    service_record_stop(s2, true);
    pq(&sset);

    STATE(&p.base.base, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    REASON(s2, SRD_NORMAL);
    CHECK(service_set_count_active_services(&sset) == 0);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_scripted_start_skip2(void)
{
    current_case = "scripted_start_skip2";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t p;
    make_scripted_service(&p, &sset, "testscripted", "test-command");
    init_service_defaults_bp(&p.base);
    dc23_unit_flags_t sflags;
    memset(&sflags, 0, sizeof(sflags));
    sflags.dc23_skippable = true;
    sflags.dc23_start_interruptible = true;
    service_record_set_flags(&p.base.base, &sflags);

    service_record_t *s2 = add_internal(&sset, "test-service-2", (process_service_t *)&p);

    service_set_start_service(&sset, s2);
    pq(&sset);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded_bp(&p.base);
    STATE(&p.base.base, SS_STARTING);

    service_record_stop(s2, true);   /* abort startup; p should be cancelled */
    pq(&sset);
    STATE(&p.base.base, SS_STOPPING);

    handle_signal_exit_bp(&p.base, SIGINT);
    STATE(&p.base.base, SS_STOPPED);
    STATE(s2, SS_STOPPED);
    REASON(&p.base.base, SRD_NORMAL);
    REASON(s2, SRD_NORMAL);
    CHECK(service_set_count_active_services(&sset) == 0);
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

static void case_waitsfor_restart(void)
{
    current_case = "waitsfor_restart";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    service_record_t *tp = calloc(1, sizeof(service_record_t));
    service_record_init(tp, &sset, "test-service");
    tp->dc23_entry_type = ST_INTERNAL;
    service_set_add_service(&sset, tp);
    service_record_add_dep(tp, &p.base.base, DT_WAITS_FOR);

    start(&sset, &p);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(test_loop_active_timers() == 0);

    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPING);

    service_set_start_service(&sset, tp);
    pq(&sset);

    STATE(tp, SS_STARTING);
    STATE(&p.base.base, SS_STOPPING);

    /* p finishes stopping; it should now restart to satisfy the waits-for dependent. */
    handle_signal_exit(&p, SIGTERM);
    STATE(tp, SS_STARTING);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    STATE(tp, SS_STARTED);
    STATE(&p.base.base, SS_STARTED);

    service_record_stop(tp, true);
    pq(&sset);
    handle_exit(&p, 0);
    STATE(tp, SS_STOPPED);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

static void case_prepared_by_restart(void)
{
    current_case = "prepared_by_restart";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t prep_svc;
    make_scripted_service(&prep_svc, &sset, "prepsvc", "prepare");
    set_stop_command((process_service_t *)&prep_svc, "cleanup");

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_add_dep(&p.base.base, &prep_svc.base.base, DT_PREPARED_BY);
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);

    pid_t first_pid = last_forked_pid;

    start(&sset, &p);

    /* First the preparation service must start: fork for prepare. */
    CHECK(last_forked_pid == first_pid + 1);
    STATE(&prep_svc.base.base, SS_STARTING);

    exec_succeeded_bp(&prep_svc.base);
    STATE(&prep_svc.base.base, SS_STARTING);

    handle_exit_bp(&prep_svc.base, 0);
    STATE(&prep_svc.base.base, SS_STARTED);
    STATE(&p.base.base, SS_STARTING);
    CHECK(last_forked_pid == first_pid + 2);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    /* Both started; now restart the service via auto-restart. */
    handle_exit(&p, 0);
    STATE(&prep_svc.base.base, SS_STOPPING);   /* stopping for restart */
    STATE(&p.base.base, SS_STARTING);
    CHECK(last_forked_pid == first_pid + 3);   /* fork for cleanup */

    exec_succeeded_bp(&prep_svc.base);
    handle_exit_bp(&prep_svc.base, 0);
    STATE(&prep_svc.base.base, SS_STARTING);
    STATE(&p.base.base, SS_STARTING);
    CHECK(last_forked_pid == first_pid + 4);   /* fork for prepare */

    exec_succeeded_bp(&prep_svc.base);
    handle_exit_bp(&prep_svc.base, 0);

    /* The restart delay timer needs to expire. */
    test_loop_advance(0, 200000000);

    CHECK(last_forked_pid == first_pid + 5);   /* fork for p */
    STATE(&prep_svc.base.base, SS_STARTED);
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    STATE(&prep_svc.base.base, SS_STARTED);
    STATE(&p.base.base, SS_STARTED);

    /* Now stop them by stopping p. */
    stop(&sset, &p);
    STATE(&prep_svc.base.base, SS_STOPPING);
    STATE(&p.base.base, SS_STOPPING);

    handle_exit(&p, 0);
    STATE(&prep_svc.base.base, SS_STOPPING);
    STATE(&p.base.base, SS_STOPPED);

    /* Cleanup should have forked now. */
    CHECK(last_forked_pid == first_pid + 6);
    exec_succeeded_bp(&prep_svc.base);
    handle_exit_bp(&prep_svc.base, 0);

    STATE(&prep_svc.base.base, SS_STOPPED);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

/* prepared-by combined with restart-limit: the main service exhausts its limit, so its
 * unexpected exit must not restart it - and the preparation service must still be stopped
 * cleanly (cleanup runs, nothing is left waiting or restarting). */
static void case_prepared_by_restart_limit(void)
{
    current_case = "prepared_by_restart_limit";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t prep;
    make_scripted_service(&prep, &sset, "prepsvc", "prepare");
    set_stop_command((process_service_t *)&prep, "cleanup");

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_add_dep(&p.base.base, &prep.base.base, DT_PREPARED_BY);
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);
    struct timespec zero = { .tv_sec = 0, .tv_nsec = 0 };
    base_process_service_set_restart_delay(&p.base, &zero);
    struct timespec interval = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_restart_interval(&p.base, &interval, 1);

    pid_t p0 = last_forked_pid;

    start(&sset, &p);
    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 0);
    STATE(&prep.base.base, SS_STARTED);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    /* Pretend the limit has already been used up in this interval. */
    dinit_event_loop_get_time(dinit_event_loop, &p.base.dc23_reboot_period_time);
    p.base.dc23_reboot_period_cnt = 1;

    handle_exit(&p, 0);

    /* Limit reached: the main service must not restart, but it still stopped first (it is the
     * dependent), and the preparation service must run its cleanup. */
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_TERMINATED);
    STATE(&prep.base.base, SS_STOPPING);
    CHECK(last_forked_pid == p0 + 3);          /* prepare, main, cleanup - no restart */

    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 0);
    STATE(&prep.base.base, SS_STOPPED);
    STATE(&p.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);     /* no leftover restart timer */

    teardown_loop();
}

/* prepared-by combined with failure-conditions: a failing prepare step must fail the main
 * service (it never gets to run). */
static void case_prepared_by_start_fail(void)
{
    current_case = "prepared_by_start_fail";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t prep;
    make_scripted_service(&prep, &sset, "prepsvc", "prepare");

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_add_dep(&p.base.base, &prep.base.base, DT_PREPARED_BY);

    pid_t p0 = last_forked_pid;

    start(&sset, &p);
    STATE(&prep.base.base, SS_STARTING);
    STATE(&p.base.base, SS_STARTING);

    /* The prepare command runs and exits with an error. */
    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 1);

    /* The failure of the prepare step is propagated to the main service, which never runs. */
    STATE(&p.base.base, SS_STOPPED);
    REASON(&p.base.base, SRD_DEPFAILED);
    STATE(&prep.base.base, SS_STOPPED);
    CHECK(last_forked_pid == p0 + 1);          /* only the prepare command ran */
    CHECK(test_loop_active_timers() == 0);

    teardown_loop();
}

/* Two prepared-by services on the same dependent: both must run their whole lifecycle. */
static void case_prepared_by_two(void)
{
    current_case = "prepared_by_two";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t prep1;
    make_scripted_service(&prep1, &sset, "prep1", "prepare1");
    set_stop_command((process_service_t *)&prep1, "cleanup1");
    scripted_service_t prep2;
    make_scripted_service(&prep2, &sset, "prep2", "prepare2");
    set_stop_command((process_service_t *)&prep2, "cleanup2");

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_add_dep(&p.base.base, &prep1.base.base, DT_PREPARED_BY);
    service_record_add_dep(&p.base.base, &prep2.base.base, DT_PREPARED_BY);
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);
    struct timespec zero = { .tv_sec = 0, .tv_nsec = 0 };
    base_process_service_set_restart_delay(&p.base, &zero);

    pid_t p0 = last_forked_pid;

    start(&sset, &p);
    /* Both preparation services are started before the main service. */
    exec_succeeded_bp(&prep1.base);
    handle_exit_bp(&prep1.base, 0);
    exec_succeeded_bp(&prep2.base);
    handle_exit_bp(&prep2.base, 0);
    STATE(&prep1.base.base, SS_STARTED);
    STATE(&prep2.base.base, SS_STARTED);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    CHECK(last_forked_pid == p0 + 3);          /* prepare1, prepare2, main */

    /* Auto-restart: both preparation services must clean up, then both must re-prepare. */
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STARTING);
    STATE(&prep1.base.base, SS_STOPPING);
    STATE(&prep2.base.base, SS_STOPPING);
    CHECK(last_forked_pid == p0 + 5);          /* + cleanup1, cleanup2 */

    exec_succeeded_bp(&prep1.base);
    handle_exit_bp(&prep1.base, 0);
    exec_succeeded_bp(&prep2.base);
    handle_exit_bp(&prep2.base, 0);

    STATE(&prep1.base.base, SS_STARTING);
    STATE(&prep2.base.base, SS_STARTING);
    CHECK(last_forked_pid == p0 + 7);          /* + prepare1, prepare2 again */

    exec_succeeded_bp(&prep1.base);
    handle_exit_bp(&prep1.base, 0);
    exec_succeeded_bp(&prep2.base);
    handle_exit_bp(&prep2.base, 0);

    STATE(&prep1.base.base, SS_STARTED);
    STATE(&prep2.base.base, SS_STARTED);
    CHECK(last_forked_pid == p0 + 8);          /* + the main service again */
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);

    /* Stopping the main service must clean up both preparation services. */
    stop(&sset, &p);
    handle_exit(&p, 0);
    exec_succeeded_bp(&prep1.base);
    handle_exit_bp(&prep1.base, 0);
    exec_succeeded_bp(&prep2.base);
    handle_exit_bp(&prep2.base, 0);
    STATE(&prep1.base.base, SS_STOPPED);
    STATE(&prep2.base.base, SS_STOPPED);
    STATE(&p.base.base, SS_STOPPED);

    teardown_loop();
}

/* A restart that is cancelled while the restart delay is still running: the service must not
 * start again later, and the preparation service must not be left restarting on its own. */
static void case_prepared_by_cancel_restart(void)
{
    current_case = "prepared_by_cancel_restart";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    scripted_service_t prep;
    make_scripted_service(&prep, &sset, "prepsvc", "prepare");
    set_stop_command((process_service_t *)&prep, "cleanup");

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_add_dep(&p.base.base, &prep.base.base, DT_PREPARED_BY);
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);
    struct timespec delay = { .tv_sec = 1, .tv_nsec = 0 };
    base_process_service_set_restart_delay(&p.base, &delay);

    start(&sset, &p);
    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 0);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    STATE(&prep.base.base, SS_STARTED);

    /* Unexpected exit: cleanup, then prepare, then the restart delay. */
    handle_exit(&p, 0);
    STATE(&prep.base.base, SS_STOPPING);
    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 0);
    STATE(&prep.base.base, SS_STARTING);
    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 0);
    STATE(&prep.base.base, SS_STARTED);
    STATE(&p.base.base, SS_STARTING);
    CHECK(test_loop_active_timers() == 1);     /* the restart delay */

    /* Cancel the restart while the delay is pending. */
    stop(&sset, &p);
    STATE(&p.base.base, SS_STOPPED);
    STATE(&prep.base.base, SS_STOPPING);       /* the preparation service still cleans up */

    exec_succeeded_bp(&prep.base);
    handle_exit_bp(&prep.base, 0);
    STATE(&prep.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);

    pid_t forks_at_cancel = last_forked_pid;

    /* Nothing may start again, even if the restart delay would have expired long ago. */
    test_loop_advance(0, 5000000000);
    STATE(&p.base.base, SS_STOPPED);
    STATE(&prep.base.base, SS_STOPPED);
    CHECK(test_loop_active_timers() == 0);
    CHECK(last_forked_pid == forks_at_cancel);

    teardown_loop();
}

/* The failure-conditions matrix: each setting, each way the process can die. */
static void case_failure_cond_matrix(void)
{
    current_case = "failure_cond_matrix";

    static const struct { dc23_fault_conditions_t fc; int signo; int code; bool fails; } cases[] = {
        { FC_NONE,               0,     0, false },
        { FC_NONE,               SIGTERM, 0, false },
        { FC_NONE,               SIGKILL, 0, false },
        { FC_NONE,               0,     1, false },
        { FC_PROCESS_ERR,        0,     0, false },
        { FC_PROCESS_ERR,        SIGTERM, 0, false },
        { FC_PROCESS_ERR,        SIGHUP,  0, false },
        { FC_PROCESS_ERR,        SIGKILL, 0, true },
        { FC_PROCESS_ERR,        0,     1, true },
        { FC_PROCESS_TERMINATES, 0,     0, true },
        { FC_PROCESS_TERMINATES, SIGTERM, 0, true },
        { FC_PROCESS_TERMINATES, SIGKILL, 0, true },
        { FC_PROCESS_TERMINATES, 0,     1, true },
    };

    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        setup_loop();
        dc23_unit_set_t sset;
        service_set_init(&sset);

        process_service_t p;
        make_process_service(&p, &sset, "testproc", "test-command");
        service_record_set_failure_conditions(&p.base.base, cases[i].fc);
        service_record_set_auto_restart(&p.base.base, ARM_NEVER);

        service_record_t *tp = add_internal(&sset, "test-service", &p);
        service_record_set_auto_restart(tp, ARM_ON_FAILURE);

        service_set_start_service(&sset, tp);
        pq(&sset);
        exec_succeeded(&p);
        STATE(&p.base.base, SS_STARTED);
        STATE(tp, SS_STARTED);

        if (cases[i].signo != 0) {
            handle_signal_exit(&p, cases[i].signo);
        }
        else {
            handle_exit(&p, cases[i].code);
        }

        if (cases[i].fails) {
            /* A failure restarts the on-failure dependent, which brings the process back up. */
            REASON(&p.base.base, SRD_TERMINATED_FAILED);
            STATE(&p.base.base, SS_STARTING);
            STATE(tp, SS_STARTING);
        }
        else {
            REASON(&p.base.base, SRD_TERMINATED);
            STATE(&p.base.base, SS_STOPPED);
            STATE(tp, SS_STOPPED);
        }

        teardown_loop();
    }
}

static void case_failure_cond(void)
{
    current_case = "failure_cond";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");
    service_record_set_failure_conditions(&p.base.base, FC_PROCESS_ERR);
    service_record_set_auto_restart(&p.base.base, ARM_NEVER);

    service_record_t *tp = add_internal(&sset, "test-service", &p);
    service_record_set_auto_restart(tp, ARM_ON_FAILURE);

    service_set_start_service(&sset, tp);
    pq(&sset);
    STATE(&p.base.base, SS_STARTING);
    STATE(tp, SS_STARTING);

    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    STATE(tp, SS_STARTED);

    /* Terminates with an error: a failure, so tp restarts due to the dependency failure. */
    handle_exit(&p, 1);
    STATE(&p.base.base, SS_STARTING);
    STATE(tp, SS_STARTING);

    test_loop_advance(0, 200000000);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    STATE(tp, SS_STARTED);

    /* Clean exit: no failure, no restart. */
    handle_exit(&p, 0);
    STATE(&p.base.base, SS_STOPPED);
    STATE(tp, SS_STOPPED);

    /* Manual restart. */
    service_set_start_service(&sset, tp);
    pq(&sset);
    exec_succeeded(&p);
    STATE(&p.base.base, SS_STARTED);
    STATE(tp, SS_STARTED);

    /* Failure conditions NONE should inhibit the ON_FAILURE restart. */
    service_record_set_failure_conditions(&p.base.base, FC_NONE);

    handle_exit(&p, 1);
    STATE(&p.base.base, SS_STOPPED);
    STATE(tp, SS_STOPPED);

    teardown_loop();
}

static void case_scripted_auto_restart(void)
{
    current_case = "scripted_auto_restart";
    setup_loop();

    for (int i = 0; i < 2; i++) {
        dc23_unit_set_t sset;
        service_set_init(&sset);

        process_service_t p1;
        make_process_service(&p1, &sset, "testproc", "test-command");
        service_record_set_auto_restart(&p1.base.base, ARM_NEVER);

        scripted_service_t s1;
        make_scripted_service(&s1, &sset, "testscripted", "test-command");
        service_record_add_dep(&s1.base.base, &p1.base.base, DT_REGULAR);
        init_service_defaults_bp(&s1.base);
        service_record_set_auto_restart(&s1.base.base, ARM_ALWAYS);
        set_stop_command((process_service_t *)&s1, "stop-command");

        /* Start the scripted service, which starts its dependency. */
        start(&sset, (process_service_t *)&s1);
        STATE(&s1.base.base, SS_STARTING);
        STATE(&p1.base.base, SS_STARTING);

        exec_succeeded(&p1);
        STATE(&p1.base.base, SS_STARTED);

        exec_succeeded_bp(&s1.base);
        STATE(&s1.base.base, SS_STARTING);
        handle_exit_bp(&s1.base, 0);
        STATE(&s1.base.base, SS_STARTED);

        pid_t started_pid_count = last_forked_pid;

        /* The dependency terminates unexpectedly. */
        handle_exit(&p1, 1);
        STATE(&p1.base.base, SS_STARTING);
        STATE(&s1.base.base, SS_STOPPING);

        /* p1 has a pending restart timer; s1 has issued its stop command. */
        CHECK(last_forked_pid == started_pid_count + 1);

        test_loop_advance(0, 200000000);
        CHECK(last_forked_pid == started_pid_count + 2);
        STATE(&p1.base.base, SS_STARTING);
        STATE(&s1.base.base, SS_STOPPING);

        /* p1 starts before s1 stops. */
        exec_succeeded(&p1);
        STATE(&p1.base.base, SS_STARTED);
        STATE(&s1.base.base, SS_STOPPING);

        exec_succeeded_bp(&s1.base);   /* stop command */
        STATE(&p1.base.base, SS_STARTED);
        STATE(&s1.base.base, SS_STOPPING);

        handle_exit_bp(&s1.base, 0);   /* stop command finished */
        STATE(&p1.base.base, SS_STARTED);
        STATE(&s1.base.base, SS_STARTING);

        exec_succeeded_bp(&s1.base);   /* start command */
        STATE(&p1.base.base, SS_STARTED);
        STATE(&s1.base.base, SS_STARTING);

        handle_exit_bp(&s1.base, 0);   /* start command finished */
        STATE(&p1.base.base, SS_STARTED);
        STATE(&s1.base.base, SS_STARTED);

        /* Stop services and clean up. */
        stop(&sset, (process_service_t *)&s1);
        exec_succeeded_bp(&s1.base);   /* stop command */
        handle_exit_bp(&s1.base, 0);
        STATE(&s1.base.base, SS_STOPPED);

        handle_exit(&p1, 1);
        STATE(&p1.base.base, SS_STOPPED);

        CHECK(test_loop_active_timers() == 0);
    }

    teardown_loop();
}



/* An argument vector that could not be built (separate_args out of memory) must not be
 * mistaken for "run with no arguments": the start has to be refused before any fork. */
static void case_null_exec_args(void)
{
    current_case = "null_exec_args";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command --an-option");

    /* Simulate separate_args() having failed. The contract is that the caller must not call the
     * setter at all; a stray call with a null array must still leave the argv the record already
     * has, because storing NULL there destroyed a live command. The setter reports a null array
     * through an assert (a caller bug) and returns without committing, so the record is checked
     * rather than a return value. */
    ha_string_t cmd = make_command("test-command --an-option");
    base_process_service_set_command(&p.base, &cmd, nullptr);
    CHECK(base_process_service_get_exec_arg_parts(&p.base) != nullptr);
    ha_string_free(&cmd);

    /* What the loader does with that failure: mark the record, and refuse the start before
     * any fork rather than exec'ing an argument vector that does not exist. */
    p.base.setup_incomplete = true;
    pid_t pre_start_pid = last_forked_pid;
    start(&sset, &p);
    CHECK(last_forked_pid == pre_start_pid);       /* refused before forking */
    STATE(&p.base.base, SS_STOPPED);
    CHECK(p.base.base.dc23_stop_reason == SRD_FAILED);

    teardown_loop();
}

/* --------------------------------------------------------------------------
 * Allocation-failure run over the process start/stop sequence
 *
 * Everything above tests the process state machine with a working allocator. The
 * sequences that matter when one cannot be had -- start failing half way, stop before the
 * child is reaped, restart decisions taken on a partially built state -- are only ever
 * *read* in that mode. With libfailalloc.so preloaded (the same shim oom-tests uses) this
 * mode fails the Nth allocation from an arm point and requires that the sequence still
 * ends somewhere coherent instead of crashing or leaving an impossible state.
 * -------------------------------------------------------------------------- */

typedef void (*oom_arm_fn)(long);
typedef void (*oom_disarm_fn)(void);
typedef long (*oom_count_fn)(void);

typedef void (*oom_trace_fn)(int);

static oom_arm_fn oom_arm;
static oom_trace_fn oom_trace;
static long oom_single_arm = -1;
static oom_disarm_fn oom_disarm;
static oom_count_fn oom_count;

/* One pass of "start it, let it run, stop it". Returns how many steps completed, so a
 * child that stopped early is not mistaken for a child that crashed. */
static long oom_arm_at;

static int oom_sequence(void)
{
    int steps = 0;
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command");

    /* Arm only now: the point of the run is the start/stop machinery, not the scaffolding
     * that builds the record (which allocates too, and whose own failures would say
     * nothing about the daemon). */
    if (oom_arm != NULL) oom_arm(oom_arm_at);

    start(&sset, &p);
    steps++;
    STATE(&p.base.base, SS_STARTING);

    exec_succeeded(&p);
    steps++;

    /* The service may have gone straight back to STOPPED if a failed allocation made the
     * start collapse; what must never happen is a state outside the enum or a record with
     * no name. */
    CHECK(p.base.base.dc23_unit_state >= SS_STOPPED
            && p.base.base.dc23_unit_state <= SS_STOPPING);
    CHECK(service_record_get_name(&p.base.base) != NULL);

    if (p.base.base.dc23_unit_state == SS_STARTED) {
        stop(&sset, &p);
        steps++;
        handle_exit(&p, 0);
        steps++;
        STATE(&p.base.base, SS_STOPPED);

        /* Run it again and fail the start this time: the exec-failure bookkeeping and the
         * restart decision are the other half of the state machine. */
        service_record_start(&p.base.base);
        pq(&sset);
        steps++;
        if (p.base.base.dc23_unit_state == SS_STARTING) {
            exec_failed(&p, 0);
            pq(&sset);
            steps++;
        }
    }

    teardown_loop();
    return steps;
}


/* The argument vector of a command lives on the real start path: separate_args()
 * allocates it, and that allocation is the one place the process service can run out of
 * memory while starting. The window below covers it plus the start/stop that follows, so
 * an arm point that lands inside separate_args exercises the refused-start path. */
static int oom_argv_sequence(void)
{
    int steps = 0;
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    /* Built before arming: the shim should hit the daemon, not the scaffolding. */
    ha_string_t dc23_command = make_command("test-command --an-option --other");
    setting_part_position_t *dc23_offsets = make_offsets(strlen("test-command --an-option --other"));

    process_service_t p;
    make_process_service(&p, &sset, "testproc", "test-command --an-option --other");

    if (oom_arm != NULL) oom_arm(oom_arm_at);

    const char **parts = dc23_disjoin_args(&dc23_command, dc23_offsets);
    steps++;

    if (parts == NULL) {
        /* The array could not be allocated: the caller skips the setter, so the record keeps
         * the argument vector it already had (make_process_service built one) and the service
         * is still startable instead of being left with a null argv. */
        CHECK(base_process_service_get_exec_arg_parts(&p.base) != NULL);
        ha_string_free(&dc23_command);
    }
    else {
        base_process_service_set_command(&p.base, &dc23_command, parts);
    }

    start(&sset, &p);
    steps++;

    CHECK(p.base.base.dc23_unit_state >= SS_STOPPED
            && p.base.base.dc23_unit_state <= SS_STOPPING);
    CHECK(service_record_get_name(&p.base.base) != NULL);

    if (p.base.base.dc23_unit_state == SS_STARTING) {
        exec_succeeded(&p);
        steps++;
    }
    if (p.base.base.dc23_unit_state == SS_STARTED) {
        stop(&sset, &p);
        steps++;
        handle_exit(&p, 0);
        steps++;
        STATE(&p.base.base, SS_STOPPED);
    }

    if (oom_disarm != NULL) oom_disarm();
    teardown_loop();
    return steps;
}

static int (*oom_active_sequence)(void);

static int oom_run_one(long arm_at)
{
    checks_run = 0;
    checks_failed = 0;

    oom_arm_at = arm_at;
    int steps = oom_active_sequence();
    if (oom_disarm != NULL) oom_disarm();

    if (arm_at == 0 && oom_count != NULL) {
        printf("oom-proc baseline: %d steps, %ld allocations\n", steps, oom_count());
    }
    if (arm_at == 0 && steps < 2) {
        printf("FAIL [oom-baseline] sequence stopped early (%d steps)\n", steps);
        checks_failed++;
    }
    return checks_failed == 0 ? 0 : 1;
}

/* Sweep every arm point of one sequence, each in its own child so that a crash is
 * attributable to a single point. */
static int oom_sweep(const char *label, int (*seq)(void))
{
    oom_active_sequence = seq;

    if (oom_run_one(0) != 0) return 1;
    long total = oom_count != NULL ? oom_count() : 0;
    if (total < 0 || total > 4000) {
        printf("FATAL [%s]: implausible allocation count (%ld)\n", label, total);
        return 2;
    }

    int crashed = 0;
    int inconsistent = 0;
    for (long k = 1; k <= total; k++) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(oom_run_one(k));
        }
        if (pid < 0) {
            printf("FATAL [%s]: fork: %s\n", label, strerror(errno));
            return 2;
        }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            printf("FATAL [%s]: waitpid: %s\n", label, strerror(errno));
            return 2;
        }
        if (WIFSIGNALED(status)) {
            printf("FAIL [%s]: arm=%ld died from signal %d\n", label, k, WTERMSIG(status));
            crashed++;
        }
        else if (WEXITSTATUS(status) != 0) {
            printf("known-inconsistent [%s]: arm=%ld\n", label, k);
            inconsistent++;
        }
    }

    if (crashed != 0) {
        printf("oom-proc [%s]: %d of %ld arm points crashed\n", label, crashed, total);
        return 1;
    }
    /* No known-inconsistent budget: every point must survive its sequence. */
    if (inconsistent != 0) {
        printf("oom-proc [%s]: %d of %ld arm points left an inconsistent state\n", label,
                inconsistent, total);
        return 1;
    }
    printf("oom-proc [%s]: %ld arm points OK\n", label, total);
    return 0;
}

static int oom_main(void)
{
    /* Give stdout a static buffer before any arming: the first write to a stdio stream
     * allocates its buffer, and an arm point landing there would make the *test* crash
     * while printing, which says nothing about the daemon. */
    static char oom_stdout_buffer[8192];
    setvbuf(stdout, oom_stdout_buffer, _IOFBF, sizeof oom_stdout_buffer);

    fn_symbol_resolve(&oom_arm, sizeof oom_arm, RTLD_DEFAULT, "failalloc_arm");
    fn_symbol_resolve(&oom_disarm, sizeof oom_disarm, RTLD_DEFAULT, "failalloc_disarm");
    fn_symbol_resolve(&oom_count, sizeof oom_count, RTLD_DEFAULT, "failalloc_count");
    fn_symbol_resolve(&oom_trace, sizeof oom_trace, RTLD_DEFAULT, "failalloc_trace");
    if (oom_arm == NULL) {
        /* meson sets FAILALLOC_EXPECTED when it puts the shim on LD_PRELOAD. If the harness
         * says it preloaded the shim and the symbols are not there, the run is broken (the
         * library was not built, or the path is wrong) -- not "this test does not apply here".
         * A fresh clone that runs `meson test` right after `meson setup` used to skip all three
         * OOM suites silently, because the preload failed and only a "SKIP" line said so. */
        if (getenv("FAILALLOC_EXPECTED") != NULL) {
            printf("FAIL: FAILALLOC_EXPECTED is set but libfailalloc.so is not preloaded\n");
            return 1;
        }
        printf("SKIP: libfailalloc.so is not preloaded (LD_PRELOAD)\n");
        return 77;
    }

    if (oom_trace != NULL && getenv("OOM_TRACE") != NULL) oom_trace(1);

    if (oom_single_arm >= 0) {
        oom_active_sequence = oom_sequence;
        return oom_run_one(oom_single_arm);
    }

    int rc = oom_sweep("start-stop", oom_sequence);
    if (rc != 0) return rc;
    return oom_sweep("argv", oom_argv_sequence);
}

/* case_baseproc_wrappers: every inline syscall wrapper must forward all its arguments.
 *
 * bp_fcntl() and bp_open() used to be single varargs wrappers that silently dropped the
 * third argument (the TODO in baseproc-sys.h). Consequence: F_SETFD never set FD_CLOEXEC,
 * so the control socket and the notification pipe were inherited by every service the
 * daemon started, and an O_CREAT open() would have been given a garbage mode. These
 * checks fail against that version. */
static void case_baseproc_wrappers(void)
{
    current_case = "baseproc_wrappers";

    {
        int p[2] = { -1, -1 };
        CHECK(pipe2(p, O_CLOEXEC) == 0);
        int flags = bp_fcntl(p[0], F_GETFD);
        CHECK(flags >= 0);
        /* clear it through the two-argument form, then check both directions */
        CHECK(bp_fcntl_arg(p[0], F_SETFD, flags & ~FD_CLOEXEC) == 0);
        CHECK((bp_fcntl(p[0], F_GETFD) & FD_CLOEXEC) == 0);
        CHECK(bp_fcntl_arg(p[0], F_SETFD, flags | FD_CLOEXEC) == 0);
        CHECK((bp_fcntl(p[0], F_GETFD) & FD_CLOEXEC) != 0);
        bp_close(p[0]);
        bp_close(p[1]);
    }

    {
        char path[128];
        snprintf(path, sizeof path, "/tmp/dinit-wrappers-%d", (int) getpid());
        (void) unlink(path);

        int fd = bp_open_mode(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                S_IRUSR | S_IWUSR);
        CHECK(fd >= 0);
        /* Zeroed so that a failed fstat cannot leave a garbage mode to be compared. */
        struct stat st = { 0 };
        CHECK(fd >= 0 && fstat(fd, &st) == 0);
        CHECK((st.st_mode & (S_IRWXU | S_IRWXG | S_IRWXO)) == (S_IRUSR | S_IWUSR));
        CHECK((bp_fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
        if (fd >= 0) bp_close(fd);

        /* the same through openat, with a different mode to catch a hard-coded one */
        int dfd = bp_open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(dfd >= 0);
        char base[64];
        snprintf(base, sizeof base, "dinit-wrappers-at-%d", (int) getpid());
        (void) unlinkat(dfd, base, 0);
        int fd2 = bp_openat_mode(dfd, base, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                S_IRUSR | S_IWUSR | S_IRGRP);
        CHECK(fd2 >= 0);
        struct stat st2 = { 0 };
        CHECK(fd2 >= 0 && fstat(fd2, &st2) == 0);
        CHECK((st2.st_mode & (S_IRWXU | S_IRWXG | S_IRWXO))
            == (S_IRUSR | S_IWUSR | S_IRGRP));
        if (fd2 >= 0) bp_close(fd2);
        (void) unlinkat(dfd, base, 0);
        if (dfd >= 0) bp_close(dfd);

        /* the plain two-argument form still opens what the mode form created */
        fd = bp_open(path, O_RDONLY | O_CLOEXEC);
        CHECK(fd >= 0);
        if (fd >= 0) bp_close(fd);
        (void) unlink(path);
    }

    {
        /* BP_WANTS_MODE: the predicate behind the two-argument forms' assertion. Checked
         * directly so the O_TMPFILE arm stays covered even though no production call site
         * uses it (and provoking the assertion would abort the test). */
        CHECK(!BP_WANTS_MODE(O_RDONLY | O_CLOEXEC));
        CHECK(BP_WANTS_MODE(O_RDONLY | O_CREAT));
#ifdef O_TMPFILE
        CHECK(BP_WANTS_MODE(O_TMPFILE));
#endif
    }
}

/* case_move_fd_same: moving a descriptor onto its own number must still clear FD_CLOEXEC.
 * dup2(fd, fd) succeeds without doing anything, so before the fix a source descriptor that
 * already sat at its target number (stdin 0, activation socket 3) stayed close-on-exec and exec
 * closed it - the service started with the descriptor dinit had just handed it silently gone. */
static void case_move_fd_same(void)
{
    current_case = "move_fd_same";

    int p[2] = { -1, -1 };
    CHECK(pipe2(p, O_CLOEXEC) == 0);

    /* Same number: only the flag changes, the descriptor itself stays open. */
    CHECK(bp_move_fd(p[0], p[0]) == 0);
    CHECK((fcntl(p[0], F_GETFD) & FD_CLOEXEC) == 0);

    /* Different number: dup2() clears the flag on the copy and the source is closed. */
    CHECK(bp_move_fd(p[0], p[1]) == 0);
    CHECK((fcntl(p[1], F_GETFD) & FD_CLOEXEC) == 0);
    CHECK(fcntl(p[0], F_GETFD) == -1 && errno == EBADF);
    close(p[1]);

    /* -1 is "no descriptor configured" and must not be an error to relocate. */
    CHECK(bp_move_fd(-1, 0) == -1);
}

/* case_cloexec_fail_start: if the daemon cannot mark its own end of the control socket /
 * notification pipe close-on-exec, the start must fail. Starting anyway is exactly the
 * inheritance bug FD_CLOEXEC exists to prevent, just with a different trigger. */
static void case_cloexec_fail_start(void)
{
    current_case = "cloexec_fail_start";

    /* notification pipe */
    {
        setup_loop();
        dc23_unit_set_t sset;
        service_set_init(&sset);
        process_service_t p;
        make_process_service(&p, &sset, "testproc", "test-command");
        base_process_service_set_notification_fd(&p.base, 3);

        real_fcntl_fn = dc23_bp_sys.fcntl;
        dc23_bp_sys.fcntl = test_fcntl_fail_setfd;
        pid_t pre_pid = next_fake_pid;
        start(&sset, &p);
        dc23_bp_sys.fcntl = real_fcntl_fn;

        STATE(&p.base.base, SS_STOPPED);
        CHECK(next_fake_pid == pre_pid);   /* no child was forked */
        teardown_loop();
    }

    /* control socket (options = pass-cs-fd) */
    {
        setup_loop();
        dc23_unit_set_t sset;
        service_set_init(&sset);
        process_service_t p;
        make_process_service(&p, &sset, "testproc", "test-command");
        p.base.base.dc23_onstart_flags.dc23_pass_cs_fd = true;

        real_fcntl_fn = dc23_bp_sys.fcntl;
        dc23_bp_sys.fcntl = test_fcntl_fail_setfd;
        pid_t pre_pid = next_fake_pid;
        start(&sset, &p);
        dc23_bp_sys.fcntl = real_fcntl_fn;

        STATE(&p.base.base, SS_STOPPED);
        CHECK(next_fake_pid == pre_pid);
        teardown_loop();
    }
}

/* The restart rate limit's interval boundary. Upstream's check is `int_diff < restart_interval`,
 * so an elapsed time exactly equal to the interval starts a *new* interval and resets the counter;
 * the port had `<=`, which counted the boundary as still inside the old interval and inhibited one
 * restart upstream allows. The loop clock is faked here, so the exact boundary is reachable. */
static void case_restart_interval_boundary(void)
{
    current_case = "restart_interval_boundary";
    setup_loop();

    dc23_unit_set_t sset;
    service_set_init(&sset);

    process_service_t p;
    make_process_service(&p, &sset, "bounded", "bounded-command");
    struct timespec interval = { .tv_sec = 10, .tv_nsec = 0 };
    base_process_service_set_restart_interval(&p.base, &interval, 1);
    service_record_set_auto_restart(&p.base.base, ARM_ALWAYS);

    /* The limit has already been used once in this interval. */
    dinit_event_loop_get_time(dinit_event_loop, &p.base.dc23_reboot_period_time);
    p.base.dc23_reboot_period_cnt = 1;

    /* One nanosecond inside the interval: still rate-limited. */
    test_loop_advance(9, 999999999);
    CHECK(!process_service_check_restart(&p));
    CHECK(p.base.dc23_reboot_period_cnt == 1);

    /* Exactly at the interval: not rate-limited, and a fresh interval starts now. */
    test_loop_advance(0, 1);
    p.base.base.dc23_want_state = SS_STARTED;   /* the refused check above asked it to stop */
    dinit_timeval_t before;
    dinit_event_loop_get_time(dinit_event_loop, &before);
    CHECK(process_service_check_restart(&p));
    CHECK(p.base.dc23_reboot_period_cnt == 0);
    CHECK(p.base.dc23_reboot_period_time.sec == before.sec
            && p.base.dc23_reboot_period_time.nsec == before.nsec);

    /* Past the interval: same answer, and the interval restarts from now. */
    p.base.dc23_reboot_period_cnt = 1;
    test_loop_advance(11, 0);
    CHECK(process_service_check_restart(&p));
    CHECK(p.base.dc23_reboot_period_cnt == 0);

    teardown_loop();
}

int main(int argc, char **argv)
{
    case_baseproc_wrappers();
    case_move_fd_same();
    case_cloexec_fail_start();

    if (argc > 1 && strcmp(argv[1], "--oom") == 0) {
        if (argc > 3 && strcmp(argv[2], "--arm") == 0) oom_single_arm = (long)strtol(argv[3], NULL, 10);
        return oom_main();
    }

    case_restart_interval_boundary();
    case_cycle_search_gen_wrap();
    case_cycle_search_gen_wrap_two_sets();
    case_bgproc_pid_file_destroy();
    case_bgproc_stop_pidfile_unreadable();
    case_proc_service_start();
    case_null_exec_args();
    case_proc_notify_start();
    case_proc_unexpected_term();
    case_proc_term_start();
    case_proc_term_restart();
    case_proc_term_restart2();
    case_proc_term_restart3();
    case_proc_term_restart4();
    case_proc_term_restart5();
    case_proc_term_restart6();
    case_proc_term_restart7();
    case_proc_term_restart_fail();
    case_proc_restart_limit();
    case_proc_restart_limit_while_stopping();
    case_proc_restart_fail_2();
    case_secondary_proc_fail();
    case_proc_term_via_stop1();
    case_proc_term_via_stop2();
    case_proc_term_via_stop3();
    case_proc_start_timeout();
    case_proc_start_timeout2();
    case_proc_start_execfail();
    case_proc_notify_fail();
    case_proc_stop_timeout();
    case_proc_stop_timeout_2();
    case_proc_stop_timeout_3();
    case_proc_stop_timeout_4();
    case_proc_stop_timeout_5();
    case_proc_smooth_recovery1();
    case_proc_smooth_recovery2();
    case_proc_smooth_recovery3();
    case_proc_smooth_recovery4();
    case_proc_smooth_recovery5();
    case_proc_smooth_recovery6();
    case_proc_smooth_recovery6a();
    case_bgproc_start();
    case_bgproc_start_fail();
    case_bgproc_start_fail_pid();
    case_bgproc_restart_x2();
    case_bgproc_unexpected_term();
    case_bgproc_smooth_recover();
    case_bgproc_smooth_recove2();
    case_bgproc_smooth_recove3();
    case_bgproc_smooth_recove4();
    case_bgproc_term_restart();
    case_bgproc_stop();
    case_bgproc_stop2();
    case_bgproc_pid_file_decimal();
    case_bgproc_pid_file_trailing();
    case_bgproc_stop3();
    case_bgproc_stop4();
    case_bgproc_stop5();
    case_bgproc_stop_timeout();
    case_bgproc_stop_timeout_2();
    case_bgproc_stop_timeout_3();
    case_scripted_stop_timeout();
    case_scripted_start_fail();
    case_scripted_start_race();
    case_scripted_start_timer_window();
    case_scripted_stop_fail();
    case_scripted_start_skip();
    case_scripted_start_skip2();
    case_scripted_auto_restart();
    case_waitsfor_restart();
    case_prepared_by_restart();
    case_prepared_by_restart_limit();
    case_prepared_by_start_fail();
    case_prepared_by_two();
    case_prepared_by_cancel_restart();
    case_failure_cond_matrix();
    case_failure_cond();

    printf("%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
