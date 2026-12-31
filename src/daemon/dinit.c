/*
 * Dinit main program: the init/service manager daemon.
 *
 * Linux-only, single-threaded, event-loop driven; malloc/free for dynamic storage.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <signal.h>
#include <errno.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <dirent.h>
#include <limits.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <pwd.h>
#include <termios.h>
#include <sys/prctl.h>
#include <sys/klog.h>
#include <sys/reboot.h>

#include <daemon/dinit.h>
#include <service/service.h>
#include <service/proc-service.h>
#include <control/control.h>
#include <core/dinit-log.h>
#include <core/dinit-socket.h>
#include <core/c23_ext.h>
#include <daemon/dinit-utmp.h>
#include <env/dinit-env.h>
#include <daemon/options-processing.h>
#include <core/dinit-util.h>
#include <service/cgroups-state.h>

#include <mconfig.h>


/* Global event loop pointer, declared extern in dinit.h. */
dinit_event_loop_t *dinit_event_loop = nullptr;

static void sigint_reboot_cb(int signo, void *user);
static void sigquit_cb(int signo, void *user);
static void sigterm_cb(int signo, void *user);
static void sigusr1_cb(int signo, void *user);
static bool open_control_socket(bool report_ro_failure);
static void close_control_socket(void);
/* Asynchronous console output: log lines are buffered and written from this watcher, so that
 * other processes can interleave their own output the way they do with upstream dinit. */
static dinit_fd_watcher_t log_console_watcher = DINIT_WATCHER_INVALID;
static int log_console_dupfd = -1;

static dinit_rearm_t log_console_watch_cb([[maybe_unused]] int fd,
        [[maybe_unused]] unsigned revents, [[maybe_unused]] void *user)
{
    if (log_console_drain()) {
        dinit_event_loop_remove_fd(dinit_event_loop, log_console_watcher);
        log_console_watcher = DINIT_WATCHER_INVALID;
        close(log_console_dupfd);
        log_console_dupfd = -1;
        log_console_mark_disarmed();
        return DINIT_REARM_NONE;
    }
    return DINIT_REARM_REARM;
}

static void log_console_watch(int fd)
{
    if (dinit_event_loop == nullptr) return;

    /* Watch a duplicate: this watcher owns the descriptor it registers, and the console fd
     * itself must stay open. */
    if (log_console_dupfd < 0) {
        log_console_dupfd = dup(fd);
        if (log_console_dupfd < 0) {
            log_console_drain();
            log_console_mark_disarmed();
            return;
        }
    }

    log_console_watcher = dinit_event_loop_add_fd(dinit_event_loop, log_console_dupfd,
            DINIT_EV_WRITE, log_console_watch_cb, nullptr);
    if (log_console_watcher == DINIT_WATCHER_INVALID) {
        close(log_console_dupfd);
        log_console_dupfd = -1;
        log_console_drain();
        log_console_mark_disarmed();
    }
}

static void log_console_unwatch(void)
{
    if (log_console_watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dinit_event_loop, log_console_watcher);
        log_console_watcher = DINIT_WATCHER_INVALID;
        close(log_console_dupfd);
        log_console_dupfd = -1;
    }
}

/* Main (log file) stream: same asynchronous treatment as the console. The log-file
 * descriptor is registered with the event loop for write readiness, so a blocking write
 * would be wrong -- an unwritable log device (full disk, slow mount) would stall the
 * daemon instead of leaving the line buffered until the descriptor becomes writable. */
static dinit_fd_watcher_t log_main_watcher = DINIT_WATCHER_INVALID;
static int log_main_dupfd = -1;

static dinit_rearm_t log_main_watch_cb([[maybe_unused]] int fd,
        [[maybe_unused]] unsigned revents, [[maybe_unused]] void *user)
{
    if (log_main_drain()) {
        dinit_event_loop_remove_fd(dinit_event_loop, log_main_watcher);
        log_main_watcher = DINIT_WATCHER_INVALID;
        close(log_main_dupfd);
        log_main_dupfd = -1;
        log_main_mark_disarmed();
        return DINIT_REARM_NONE;
    }
    return DINIT_REARM_REARM;
}

static void log_main_watch(int fd)
{
    if (dinit_event_loop == nullptr) return;

    if (log_main_dupfd < 0) {
        log_main_dupfd = dup(fd);
        if (log_main_dupfd < 0) {
            log_main_drain();
            log_main_mark_disarmed();
            return;
        }
    }

    log_main_watcher = dinit_event_loop_add_fd(dinit_event_loop, log_main_dupfd,
            DINIT_EV_WRITE, log_main_watch_cb, nullptr);
    if (log_main_watcher == DINIT_WATCHER_INVALID) {
        close(log_main_dupfd);
        log_main_dupfd = -1;
        log_main_drain();
        log_main_mark_disarmed();
    }
}

static void log_main_unwatch(void)
{
    if (log_main_watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dinit_event_loop, log_main_watcher);
        log_main_watcher = DINIT_WATCHER_INVALID;
        close(log_main_dupfd);
        log_main_dupfd = -1;
    }
}

static void control_socket_ready(void);
static void confirm_restart_boot(void);
static void flush_log(void);
static void do_soft_reboot(char **argv);

static dinit_rearm_t control_socket_cb(int fd, unsigned revents, void *user);
static dinit_rearm_t console_input_cb(int fd, unsigned revents, void *user);
static void log_flush_timer_cb(void *user);

#if SUPPORT_CGROUPS
#define CGROUP_V1_SUPER_MAGIC 0x27e0eb

/* Some containers (Droidspaces on Android kernels) expose v1 controller lines
 * in /proc/self/cgroup even though no v1 hierarchy is mounted in that
 * namespace. Those lines are stale, and treating them as "multiple cgroups"
 * makes dinit refuse to resolve a cgroup path for no good reason.
 *
 * Decided with statfs rather than by parsing /proc/self/mountinfo: a v1 entry
 * only counts if the matching mount under /sys/fs/cgroup really is a "cgroup"
 * filesystem. A handful of statfs calls, no text parsing. */
static bool cgroup_v1_is_usable(void)
{
    DIR *d = opendir("/sys/fs/cgroup");
    if (d == nullptr) {
        return false;
    }

    bool found = false;
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "/sys/fs/cgroup/%s", e->d_name);
        if (n < 0 || (size_t)n >= sizeof path) continue;
        struct statfs sf;
        if (statfs(path, &sf) == 0
                && (unsigned long)sf.f_type == (unsigned long)CGROUP_V1_SUPER_MAGIC) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static void find_cgroup_path(void);
#endif

static void print_version(void);

/* --------------------------------------------------------------------------
 * Variables
 * -------------------------------------------------------------------------- */

static dirload_service_set_t *services;

static bool am_system_mgr = false;     /* true if we are PID 1 */
static bool am_system_init = false;    
static bool auto_recovery = false;     /* automatically run recovery service on boot failure */

static bool did_log_boot = false;
static bool control_socket_open = false;
int active_control_conns = 0;
int socket_ready_fd = -1;

sigset_t orig_signal_mask; /* signal mask when started */

/* Control socket path. We maintain a string (control_socket_str) in case we need
 * to allocate storage, but control_socket_path is the authoritative value. */
static const char *control_socket_path = SYSCONTROLSOCKET;
static ha_string_t control_socket_str;

static const char *env_file_path = "/etc/dinit/environment";

static const char *log_path = "/dev/log";
static bool log_is_syslog = true; /* if false, log is a file */

static bool console_input_ready = false;

#if SUPPORT_CGROUPS
/* Path of the root cgroup according to dinit. This will be dinit's own cgroup path.
 * Kept in cgroups-state.c so the child-process code can read it after fork. */
static ha_string_t cgroups_path_str;

#define cgroups_path (cgroups_path_str)
#define have_cgroups_path (cgroups_state_have_path)
#endif

/* Event-loop watcher handles. */
static dinit_fd_watcher_t control_socket_watcher = DINIT_WATCHER_INVALID;
static int control_socket_fd = -1;
static dinit_fd_watcher_t console_input_watcher = DINIT_WATCHER_INVALID;
static dinit_timer_watcher_t log_flush_timer_watcher = DINIT_WATCHER_INVALID;
static volatile bool log_flush_timer_expired = false;

/* Pre-built path strings for shutdown and dinit executables. */
static char shutdown_exec[sizeof(SBINDIR) + 1 + sizeof(SHUTDOWN_PREFIX) + sizeof("shutdown")];
static char dinit_exec[sizeof(BINDIR) + 1 + sizeof("dinit")];

/* --------------------------------------------------------------------------
 * Simple dynamic string list.
 * -------------------------------------------------------------------------- */

typedef struct str_list {
    const char **items;
    size_t count;
    size_t capacity;
} str_list_t;

static void str_list_init(str_list_t *list)
{
    list->items = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static bool str_list_push(str_list_t *list, const char *item)
{
    if (list->count == list->capacity
            && !c23_array_grow(list->items, list->capacity, 4)) {
        return false;
    }
    list->items[list->count++] = item;
    return true;
}

static void str_list_free(str_list_t *list)
{
    free(list->items);
    list->items = nullptr;
    list->count = 0;
    list->capacity = 0;
}

/* --------------------------------------------------------------------------
 * Options handled in dinit_main
 * -------------------------------------------------------------------------- */

struct options {
    const char *env_file;
    bool control_socket_path_set;
    bool env_file_set;
    bool log_specified;

    bool process_sys_args;

    service_dir_opt_t service_dir_opts;

    /* list of services to start */
    str_list_t services_to_start;
};

static void event_loop_ptr_cleanup(dinit_event_loop_t **lp)
{
    dinit_event_loop_t *old = *lp;
    if (old != nullptr) {
        dinit_event_loop_free(old);
        *lp = nullptr;
        if (dinit_event_loop == old) dinit_event_loop = nullptr;
    }
}
#define _cleanup_event_loop_ c23_cleanup(event_loop_ptr_cleanup) __attribute__((unused))

static void dirload_set_ptr_cleanup(dirload_service_set_t **pp)
{
    dirload_service_set_t *old = *pp;
    if (old != nullptr) {
        dirload_service_set_destroy(old);
        free(old);
        *pp = nullptr;
        if (services == old) services = nullptr;
    }
}
#define _cleanup_dirload_set_ c23_cleanup(dirload_set_ptr_cleanup) __attribute__((unused))

static void options_cleanup(struct options *opts)
{
    service_dir_opt_free(&opts->service_dir_opts);
    str_list_free(&opts->services_to_start);
}
#define _cleanup_options_ c23_cleanup(options_cleanup) __attribute__((unused))

/* Build a heap-allocated sockaddr_un for a Unix socket path. */
static struct sockaddr_un *make_unix_addr(const char *path, socklen_t *addr_len)
{
    size_t len = strlen(path);
    size_t size;
    if (ckd_add(&size, offsetof(struct sockaddr_un, sun_path), len)
            || ckd_add(&size, size, 1)) {
        return nullptr;
    }
    struct sockaddr_un *name = (struct sockaddr_un *)malloc(size);
    if (name == nullptr) return nullptr;
    name->sun_family = AF_UNIX;
    memcpy(name->sun_path, path, len + 1);
    *addr_len = (socklen_t)size;
    return name;
}

static int arg_to_loglevel(char **argv, int argc, int *i, const char *option_name,
        loglevel_t *wanted_level)
{
    if (++(*i) < argc && argv[*i][0] != '\0') {
        if (strcmp(argv[*i], "none") == 0) {
            *wanted_level = DLOG_ZERO;
        }
        else if (strcmp(argv[*i], "error") == 0) {
            *wanted_level = DLOG_ERROR;
        }
        else if (strcmp(argv[*i], "warn") == 0) {
            *wanted_level = DLOG_WARN;
        }
        else if (strcmp(argv[*i], "info") == 0) {
            *wanted_level = DLOG_NOTICE;
        }
        else if (strcmp(argv[*i], "debug") == 0) {
            *wanted_level = DLOG_DEBUG;
        }
        else {
            fprintf(stderr, "dinit: '%s' accepts only arguments: 'none', 'error', "
                    "'warn', 'info', 'debug'\n", option_name);
            return 0;
        }
        return 1;
    }
    else {
        fprintf(stderr, "dinit: '%s' requires an argument\n", option_name);
        return 0;
    }
}

/* Process a command line argument (and possibly its follow-up value)
 * Returns -1 for clean exit required, 0 for success, 1 for error exit required */
static int process_commandline_arg(char **argv, int argc, int *i, struct options *opts)
{
    const char **env_file = &opts->env_file;
    bool *control_socket_path_set = &opts->control_socket_path_set;
    bool *env_file_set = &opts->env_file_set;
    bool *log_specified = &opts->log_specified;
    service_dir_opt_t *service_dir_opts = &opts->service_dir_opts;
    str_list_t *services_to_start = &opts->services_to_start;

    if (argv[*i][0] == '-') {
        /* An option... */
        if (strcmp(argv[*i], "--env-file") == 0 || strcmp(argv[*i], "-e") == 0) {
            if (++(*i) < argc && argv[*i][0] != '\0') {
                *env_file_set = true;
                *env_file = argv[*i];
            }
            else {
                fprintf(stderr, "dinit: '--env-file' (-e) requires an argument\n");
                return 1;
            }
        }
        else if (strcmp(argv[*i], "--services-dir") == 0 || strcmp(argv[*i], "-d") == 0) {
            if (++(*i) < argc && argv[*i][0] != '\0') {
                if (!service_dir_opt_add_specified_service_dir(service_dir_opts, argv[*i])) {
                    fprintf(stderr, "dinit: out of memory\n");
                    return 1;
                }
            }
            else {
                fprintf(stderr, "dinit: '--services-dir' (-d) requires an argument\n");
                return 1;
            }
        }
        else if (strcmp(argv[*i], "--system") == 0 || strcmp(argv[*i], "-s") == 0) {
            am_system_init = true;
        }
        else if (strcmp(argv[*i], "--system-mgr") == 0 || strcmp(argv[*i], "-m") == 0) {
            am_system_mgr = true;
            opts->process_sys_args = false;
        }
        else if (strcmp(argv[*i], "--user") == 0 || strcmp(argv[*i], "-u") == 0) {
            am_system_init = false;
        }
        else if (strcmp(argv[*i], "--container") == 0 || strcmp(argv[*i], "-o") == 0) {
            am_system_mgr = false;
            opts->process_sys_args = false;
        }
        else if (strcmp(argv[*i], "--auto-recovery") == 0 || strcmp(argv[*i], "-r") == 0) {
            auto_recovery = true;
        }
        else if (strcmp(argv[*i], "--socket-path") == 0 || strcmp(argv[*i], "-p") == 0) {
            if (++(*i) < argc && argv[*i][0] != '\0') {
                control_socket_path = argv[*i];
                *control_socket_path_set = true;
            }
            else {
                fprintf(stderr, "dinit: '--socket-path' (-p) requires an argument\n");
                return 1;
            }
        }
        else if (strcmp(argv[*i], "--ready-fd") == 0 || strcmp(argv[*i], "-F") == 0) {
            if (++(*i) < argc) {
                char *endp = nullptr;
                unsigned long fdn = strtoul(argv[*i], &endp, 10);
                if (endp == argv[*i] || *endp) {
                    fprintf(stderr, "dinit: '--ready-fd' (-F) requires a numerical argument\n");
                    return 1;
                }
                socket_ready_fd = (int)fdn;
                int fl = fcntl(socket_ready_fd, F_GETFD);
                if (socket_ready_fd == 0 || fl < 0) {
                    fprintf(stderr, "dinit: '--ready-fd' (-F) requires an open file descriptor\n");
                    return 1;
                }
                /* Leave standard file descriptors alone, but make sure
                 * anything else is not leaked to child processes */
                if (socket_ready_fd > 2) {
                    fcntl(socket_ready_fd, F_SETFD, FD_CLOEXEC | fl);
                }
            }
            else {
                fprintf(stderr, "dinit: '--ready-fd' (-F) requires an argument\n");
                return 1;
            }
        }
        else if (strcmp(argv[*i], "--log-file") == 0 || strcmp(argv[*i], "-l") == 0) {
            if (++(*i) < argc && argv[*i][0] != '\0') {
                log_path = argv[*i];
                log_is_syslog = false;
                *log_specified = true;
            }
            else {
                fprintf(stderr, "dinit: '--log-file' (-l) requires an argument\n");
                return 1;
            }
        }
        else if (strcmp(argv[*i], "--quiet") == 0 || strcmp(argv[*i], "-q") == 0) {
            console_service_status = false;
            log_level[DLOG_CONS] = DLOG_ZERO;
        }
        else if (strcmp(argv[*i], "--console-level") == 0) {
            loglevel_t wanted_level;
            if (!arg_to_loglevel(argv, argc, i, "--console-level", &wanted_level)) return 1;
            log_level[DLOG_CONS] = wanted_level;
        }
        else if (strcmp(argv[*i], "--log-level") == 0) {
            loglevel_t wanted_level;
            if (!arg_to_loglevel(argv, argc, i, "--log-level", &wanted_level)) return 1;
            log_level[DLOG_MAIN] = wanted_level;
        }
#if SUPPORT_CGROUPS
        else if (strcmp(argv[*i], "--cgroup-path") == 0 || strcmp(argv[*i], "-b") == 0) {
            if (++(*i) < argc && argv[*i][0] != '\0') {
                if (!ha_string_assign_cstr(&cgroups_path, argv[*i])) {
                    fprintf(stderr, "dinit: out of memory\n");
                    return 1;
                }
                have_cgroups_path = true;
            }
            else {
                fprintf(stderr, "dinit: '--cgroup-path' (-b) requires an argument\n");
                return 1;
            }
        }
#endif
        else if (strcmp(argv[*i], "--service") == 0 || strcmp(argv[*i], "-t") == 0) {
            if (++(*i) < argc && argv[*i][0] != '\0') {
                if (!str_list_push(services_to_start, argv[*i])) return 1;
            }
            else {
                fprintf(stderr, "dinit: '--service' (-t) requires an argument\n");
                return 1;
            }
        }
        else if (strcmp(argv[*i], "--version") == 0) {
            print_version();
            return -1;
        }
        else if (strcmp(argv[*i], "--help") == 0) {
            printf("dinit: init/service manager daemon\n"
                   " --help                       display (this) help\n"
                   " --version                    display version\n"
                   " --env-file <file>, -e <file>\n"
                   "                              environment variable initialisation file\n"
                   " --services-dir <dir>, -d <dir>\n"
                   "                              set base directory for service description\n"
                   "                              files, can be specified multiple times\n"
                   " --system, -s                 run as the system service manager\n"
                   " --system-mgr, -m             run as system manager (perform shutdown etc)\n"
                   " --user, -u                   run as a user service manager\n"
                   " --container, -o              run in container mode (do not manage system)\n"
                   " --auto-recovery, -r          auto-run recovery service on system manager boot failure\n"
                   " --socket-path <path>, -p <path>\n"
                   "                              path to control socket\n"
                   " --ready-fd <fd>, -F <fd>\n"
                   "                              file descriptor to report readiness\n"
#if SUPPORT_CGROUPS
                   " --cgroup-path <path>, -b <path>\n"
                   "                              cgroup base path (for resolving relative paths)\n"
#endif
                   " --log-file <file>, -l <file> log to the specified file\n"
                   " --quiet, -q                  disable output to standard output\n"
                   " <service-name>, --service <service-name>, -t <service-name>\n"
                   "                              start service with name <service-name>\n");
            return -1;
        }
        else {
            /* unrecognized */
            if (!opts->process_sys_args) {
                fprintf(stderr, "dinit: unrecognized option: %s\n", argv[*i]);
                return 1;
            }
        }
    }
    else {
        if (argv[*i][0] == '\0') {
            fprintf(stderr, "dinit: error: empty command-line argument\n");
            return 1;
        }
        /* Linux-only: if we are running as init (PID=1), the Linux kernel gives us all command
         * line arguments it was given but didn't recognize, and, uh, *some* that it did recognize.
         * We can look for special names that we know aren't kernel parameters, such as "single".
         *
         * So, long story short: if we think we're PID 1 and we haven't seen -m or -c options yet,
         * only recognise "single" as a service name and ignore everything else. */
        if (!opts->process_sys_args || strcmp(argv[*i], "single") == 0) {
            dinit_string_view_t name_sv = dsv_from_cstr(argv[*i]);
            if (!validate_service_name(&name_sv)) {
                fprintf(stderr, "dinit: error: invalid service name '%s'.\n", argv[*i]);
                return 1;
            }
            else {
                if (!str_list_push(services_to_start, argv[*i])) return 1;
            }
        }
    }

    return 0;
}

/* --------------------------------------------------------------------------
 * Main entry point
 * -------------------------------------------------------------------------- */

/* --------------------------------------------------------------------------
 * Shutdown stall reporting
 *
 * Upstream gives no feedback while a shutdown waits: a stop script that hangs
 * leaves the console silent and the operator with no idea what is holding
 * things up. Watch the wait from the outside and name the services that have
 * not stopped yet.
 * -------------------------------------------------------------------------- */

static dinit_timer_watcher_t shutdown_watch_watcher = DINIT_WATCHER_INVALID;
static unsigned shutdown_watch_reports = 0;

static void shutdown_watch_cb([[maybe_unused]] void *user)
{
    shutdown_watch_watcher = DINIT_WATCHER_INVALID;

    shutdown_type_t st = service_set_get_shutdown_type(&services->base);
    if (st != SDT_NONE) {
        _cleanup_free_ service_record_t **recs = nullptr;
        size_t count = 0;
        if (!service_set_list_services(&services->base, &recs, &count)) {
            /* Report the failure instead of implying that nothing is still running. */
            log_msg_begin(DLOG_WARN, "Cannot list services for the shutdown report: ");
            log_msg_end("out of memory");
            flush_log();
        }
        size_t pending = 0;
        for (size_t i = 0; i < count; i++) {
            if (service_record_get_state(recs[i]) != SS_STOPPED) pending++;
        }
        if (pending != 0) {
            log_msg_begin(DLOG_WARN, "Shutdown waiting on: ");
            bool first = true;
            for (size_t i = 0; i < count; i++) {
                if (service_record_get_state(recs[i]) == SS_STOPPED) continue;
                if (!first) log_msg_end(", ");
                const char *nm = service_record_get_name(recs[i]);
                log_msg_end(nm != nullptr ? nm : "(unnamed)");
                first = false;
            }
            log_msg_end("");
            flush_log();
            shutdown_watch_reports++;
        }
    }

    dinit_timeval_t deadline;
    dinit_timeval_now(&deadline);
    deadline.sec += (shutdown_watch_reports == 0) ? 10 : 30;
    shutdown_watch_watcher = dinit_event_loop_add_timer(dinit_event_loop, &deadline,
            shutdown_watch_cb, nullptr);
    if (shutdown_watch_watcher == DINIT_WATCHER_INVALID) {
        /* Stop here rather than retrying: the handle stays invalid, so nothing calls in
         * again. A shutdown that hangs is still worse than a missing report, but it must
         * not fail the shutdown itself. */
        log_msg_begin(DLOG_WARN, "Cannot re-arm the shutdown stall timer: ");
        log_msg_end("a hanging shutdown will not be reported again.");
        flush_log();
    }
}

int dinit_main(int argc, char **argv)
{
    snprintf(shutdown_exec, sizeof(shutdown_exec), "%s/%sshutdown", SBINDIR, SHUTDOWN_PREFIX);
    snprintf(dinit_exec, sizeof(dinit_exec), "%s/dinit", BINDIR);

    am_system_mgr = (getpid() == 1);
    am_system_init = (getuid() == 0);

    /* The daemon environment inherits the parent environment by default (upstream semantics). */
    environment_init(&main_env);

    _cleanup_options_ struct options opts = {
        .process_sys_args = am_system_mgr && am_system_init,
    };
    service_dir_opt_init(&opts.service_dir_opts);
    str_list_init(&opts.services_to_start);

    for (int i = 1; i < argc; i++) {
        int r = process_commandline_arg(argv, argc, &i, &opts);
        if (r != 0) {
            /* -1: clean exit; 1: error exit */
            return r == -1 ? EXIT_SUCCESS : EXIT_FAILURE;
        }
    }

    if (am_system_mgr) {
        int onefd = open("/dev/console", O_RDONLY, 0);
        if (onefd != -1) {
            dup2(onefd, 0);
        }
        int twofd = open("/dev/console", O_RDWR, 0);
        if (twofd != -1) {
            dup2(twofd, 1);
            dup2(twofd, 2);
        }

        if (onefd > 2) close(onefd);
        if (twofd > 2) close(twofd);

        if (!opts.env_file_set) {
            opts.env_file = env_file_path;
        }

#if SUPPORT_CGROUPS
        have_cgroups_path = true;
#endif
    }

    /* Set up signal handlers etc */
    sigset_t sigwait_set;
    if (am_system_mgr) {
        /* Block all signals in system manager mode - don't want to chance provoking a signal that
         * will suspend or terminate the process */
        sigfillset(&sigwait_set);
    }
    else {
        sigemptyset(&sigwait_set);
        sigaddset(&sigwait_set, SIGCHLD);
        sigaddset(&sigwait_set, SIGINT);
        sigaddset(&sigwait_set, SIGTERM);
        sigaddset(&sigwait_set, SIGUSR1);
    }
    sigprocmask(SIG_BLOCK, &sigwait_set, &orig_signal_mask);

    /* Terminal access control signals - we ignore these so that dinit can't be
     * suspended if it writes to the terminal after some other process has claimed
     * ownership of it. */
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);

    signal(SIGPIPE, SIG_IGN);

    _cleanup_event_loop_ dinit_event_loop_t *loop = dinit_event_loop_new();
    dinit_event_loop = loop;
    if (loop == nullptr) {
        fprintf(stderr, "dinit: failed to create event loop\n");
        return EXIT_FAILURE;
    }
    log_set_write_hooks(log_console_watch, log_console_unwatch);
    log_set_main_write_hooks(log_main_watch, log_main_unwatch);

    if (!am_system_init && !opts.control_socket_path_set) {
        const char *rundir = getenv("XDG_RUNTIME_DIR");
        const char *sockname = "dinitctl";
        if (rundir == nullptr) {
            rundir = service_dir_opt_get_user_home();
            sockname = ".dinitctl";
        }
        if (rundir != nullptr) {
            /* A truncated socket path would be advertised to every dinitctl client. */
            if (!ha_string_assign_cstr(&control_socket_str, rundir)
                    || !ha_string_append_char(&control_socket_str, '/')
                    || !ha_string_append_cstr(&control_socket_str, sockname)) {
                fprintf(stderr, "dinit: out of memory\n");
                return EXIT_FAILURE;
            }
            control_socket_path = ha_string_cstr(&control_socket_str);
        }
    }

    if (opts.services_to_start.count == 0) {
        if (!str_list_push(&opts.services_to_start, "boot")) {
            fprintf(stderr, "dinit: out of memory\n");
            return EXIT_FAILURE;
        }
    }

    /* Set up signal handlers. These signals are blocked, so a handler that could not be
     * registered is never delivered at all -- reporting it is the only way anyone finds out
     * that shutdown/reboot requests have stopped working. Recording the failure instead of
     * dropping it also means the caller can refuse to start a boot that cannot be controlled. */
    bool signals_ok = true;
    if (dinit_event_loop_add_signal(dinit_event_loop, SIGTERM, sigterm_cb, nullptr)
            == DINIT_WATCHER_INVALID) {
        signals_ok = false;
    }
    if (am_system_mgr) {
        if (dinit_event_loop_add_signal(dinit_event_loop, SIGINT, sigint_reboot_cb, nullptr)
                == DINIT_WATCHER_INVALID) {
            signals_ok = false;
        }
        if (dinit_event_loop_add_signal(dinit_event_loop, SIGQUIT, sigquit_cb, nullptr)
                == DINIT_WATCHER_INVALID) {
            signals_ok = false;
        }
    }
    else {
        if (dinit_event_loop_add_signal(dinit_event_loop, SIGINT, sigterm_cb, nullptr)
                == DINIT_WATCHER_INVALID) {
            signals_ok = false;
        }
    }
    if (dinit_event_loop_add_signal(dinit_event_loop, SIGUSR1, sigusr1_cb, nullptr)
            == DINIT_WATCHER_INVALID) {
        signals_ok = false;
    }

    if (am_system_mgr) {
        /* PID 1: we may ask for console input */
        console_input_watcher = dinit_event_loop_add_fd(dinit_event_loop, STDIN_FILENO,
                DINIT_EV_READ, console_input_cb, nullptr);
        if (console_input_watcher == DINIT_WATCHER_INVALID) {
            /* The recovery prompt below would wait for input that can never arrive. */
            dinit_log(DLOG_ERROR, "Could not watch the console for input; the recovery "
                    "prompt will be skipped.");
            flush_log();
        }
    }

    init_log(log_is_syslog);

    if (!signals_ok) {
        /* Deliberately not fatal: as PID 1, exiting panics the kernel, and a dinit that can
         * still be driven over the control socket can still shut the system down. Say so
         * loudly instead of dropping the failure on the floor. */
        dinit_log(DLOG_ERROR, "Could not register a signal handler; stop/restart requests "
                "sent as signals may be ignored.");
        flush_log();
    }

#if SUPPORT_CGROUPS
    if (!have_cgroups_path) {
        find_cgroup_path();
        /* We will press on if the cgroup root path could not be identified, since services might
         * not require cgroups anyway and/or might only specify absolute cgroups paths. */
    }
#endif

    if (!open_control_socket(!am_system_init)) {
        flush_log();
        return EXIT_FAILURE;
    }

    /* Disable non-critical kernel output to console */
    if (am_system_mgr) {
        klogctl(6 /* SYSLOG_ACTION_CONSOLE_OFF */, nullptr, 0);
        reboot(RB_DISABLE_CAD);
    }

    /* Mark ourselves as a subreaper. This means that if a process we start double-forks, the
     * orphaned child will re-parent to us rather than to PID 1 (although that could be us too). */
    prctl(PR_SET_CHILD_SUBREAPER, 1);

    if (!service_dir_opt_build_paths(&opts.service_dir_opts, am_system_init)) {
        dinit_log(DLOG_ERROR, "Out of memory building the service directory list.");
        flush_log();
        return EXIT_FAILURE;
    }

    /* Start requested services */
    _cleanup_dirload_set_ dirload_service_set_t *svc_set =
            (dirload_service_set_t *)malloc(sizeof(*svc_set));
    if (svc_set == nullptr) {
        dinit_log(DLOG_ERROR, "Out of memory creating service set.");
        flush_log();
        return EXIT_FAILURE;
    }
    services = svc_set;
    dirload_service_set_init_with_paths(services, service_dir_opt_get_paths(&opts.service_dir_opts));

    if (am_system_mgr) {
        dinit_log(DLOG_NOTICE, "Starting system");
    }

    if (opts.log_specified) {
        setup_external_log();
        if (!am_system_mgr && !external_log_open) {
            flush_log();
            return EXIT_FAILURE;
        }
    }

    if (opts.env_file != nullptr) {
        if (!read_env_file(opts.env_file, AT_FDCWD, true, &main_env, opts.env_file_set)) {
            log_parts(DLOG_ERROR, "Cannot read environment file '", opts.env_file, "': ",
                    strerror(errno), nullptr);
            if (!am_system_mgr) {
                flush_log();
                return EXIT_FAILURE;
            }
        }
    }

    for (size_t sidx = 0; sidx < opts.services_to_start.count; sidx++) {
        const char *svc = opts.services_to_start.items[sidx];
        unsigned errs_before = load_service_description_errors();
        service_record_t *record = dirload_service_set_load_service(services, svc, nullptr, 0);
        if (record == nullptr) {
            /* A service-level failure (an '@include' that could not be opened, say) carries
             * its own message and is reported as "<svc>: error loading: <msg>". The
             * setting-level diagnostics, if any, have already been logged by the loader. */
            _cleanup_free_ char *exc = load_service_take_exc_msg();
            if (exc != nullptr) {
                log_parts(DLOG_ERROR, svc, ": error loading: ", exc, nullptr);
            }
            else if (load_service_exc_was_seen()) {
                /* Service-level failure whose message could not be stored (copying it ran
                 * out of memory). Report a fixed message rather than nothing. */
                log_parts(DLOG_ERROR, svc, ": error loading: out of memory", nullptr);
            }
            else if (load_service_description_errors() == errs_before) {
                /* If the description was found but failed to load, the loader has already
                 * reported why; only complain about a missing description otherwise. */
                log_parts(DLOG_ERROR, svc, ": could not find service description.", nullptr);
            }
        }
        else {
            service_set_start_service(&services->base, record);
        }
        /* Note in general if we fail to start a service we don't need any special error handling,
         * since we either leave other services running or, if it was the only service, then no
         * services will be running and we will process normally (reboot if system process,
         * exit if user process). */
    }

    /* Notify readiness just before the event loop starts (and after services
     * are scheduled to start). If the socket is not ready yet (may be in case
     * of read-only file system), we will report it when it is. */
    control_socket_ready();

    /* First stall check ten seconds in; the callback re-arms itself. A timer that cannot be
     * created costs the stall report, not the daemon: say so once and carry on. */
    {
        dinit_timeval_t deadline;
        dinit_timeval_now(&deadline);
        deadline.sec += 10;
        shutdown_watch_watcher = dinit_event_loop_add_timer(dinit_event_loop, &deadline,
                shutdown_watch_cb, nullptr);
        if (shutdown_watch_watcher == DINIT_WATCHER_INVALID) {
            log_msg_begin(DLOG_WARN, "Cannot arm the shutdown stall timer: ");
            log_msg_end("a hanging shutdown will not be reported.");
            flush_log();
        }
    }

    /* Boot/restart state machine: `continue` replaces the three former
     * `run_event_loop` label jumps (REMAIN, recovery started, boot restarted). */
    for (;;) {
        /* Process events until all services have terminated. dinit_event_loop_run() handles
         * one batch and returns, so this loop is what decides when the daemon stops. */
        while (service_set_count_active_services(&services->base) != 0) {
            if (dinit_event_loop_run(dinit_event_loop) < 0) {
                /* Nothing -- no timer, no child, no fd event -- will be delivered again, so
                 * the condition above can never change and this would spin forever. */
                dinit_log(DLOG_ERROR, "Event loop failed; no further events can be processed.");
                flush_log();
                if (am_system_mgr) {
                    /* PID 1 must not exit: park instead of panicking the kernel. */
                    for (;;) pause();
                }
                return EXIT_FAILURE;
            }
        }

        shutdown_type_t shutdown_type = service_set_get_shutdown_type(&services->base);
        if (shutdown_type == SDT_REMAIN) {
            continue;
        }

        /* Every service has stopped, so there is nothing left to report on; leaving the stall
         * timer armed would keep a watcher alive past the end of the event loop (and this is the
         * only place its handle is needed at all). */
        if (shutdown_watch_watcher != DINIT_WATCHER_INVALID) {
            dinit_event_loop_remove_timer(dinit_event_loop, shutdown_watch_watcher);
            shutdown_watch_watcher = DINIT_WATCHER_INVALID;
        }

        if (am_system_mgr) {
            log_msg_begin(DLOG_NOTICE, "No more active services.");

            if (shutdown_type == SDT_REBOOT) {
                log_msg_end(" Will reboot.");
            }
            if (shutdown_type == SDT_SOFTREBOOT) {
                log_msg_end(" Will soft-reboot.");
            }
            else if (shutdown_type == SDT_HALT) {
                log_msg_end(" Will halt.");
            }
            else if (shutdown_type == SDT_POWEROFF) {
                log_msg_end(" Will power down.");
            }
            else if (shutdown_type == SDT_KEXEC) {
                log_msg_end(" Will kexec.");
            }
            else if (shutdown_type == SDT_NONE) {
                log_msg_end(" Will handle boot failure.");
            }
        }

        flush_log();
        bool need_log_flush = false;
        close_control_socket();

        if (am_system_mgr) {
            if (shutdown_type == SDT_SOFTREBOOT) {
                do_soft_reboot(argv);

                dinit_log(DLOG_ERROR, "Could not soft-reboot. Will attempt reboot.");
                shutdown_type = SDT_REBOOT;
                need_log_flush = true;
            }

            if (shutdown_type == SDT_NONE) {
                /* Services all stopped but there was no shutdown issued. Inform user, wait for ack, and
                 * re-start boot sequence. */
                sync(); 
                if (auto_recovery) {
                    /* A failed recovery load is not recoverable: report it as an unexpected
                     * error during initialisation and exit with status 1, rather than
                     * inventing a graceful fallback. */
                    load_service_set_quiet(true);
                    service_record_t *recovery_rec = dirload_service_set_load_service(services,
                            "recovery", nullptr, 0);
                    load_service_set_quiet(false);
                    if (recovery_rec == nullptr) {
                        printf("dinit: unexpected error during initialisation\n");
                        fflush(stdout);
                        return EXIT_FAILURE;
                    }
                    service_set_start_service(&services->base, recovery_rec);
                }
                confirm_restart_boot();
                if (service_set_count_active_services(&services->base) != 0) {
                    /* Recovery service started */
                    continue;
                }
                shutdown_type = service_set_get_shutdown_type(&services->base);
                if (shutdown_type == SDT_NONE) {
                    load_service_set_quiet(true);
                    service_record_t *boot_rec = dirload_service_set_load_service(services,
                            "boot", nullptr, 0);
                    load_service_set_quiet(false);
                    if (boot_rec != nullptr) {
                        service_set_start_service(&services->base, boot_rec);
                        continue;
                    }
                    dinit_log(DLOG_ERROR, "Could not start 'boot' service. Will attempt reboot.");
                    need_log_flush = true;
                    shutdown_type = SDT_REBOOT;
                }
            }

            if (need_log_flush) {
                flush_log();
            }

            const char *cmd_arg;
            if (shutdown_type == SDT_HALT) {
                cmd_arg = "-h";
            }
            else if (shutdown_type == SDT_REBOOT) {
                cmd_arg = "-r";
            }
            else if (shutdown_type == SDT_KEXEC) {
                cmd_arg = "-k";
            }
            else {
                /* power off. */
                cmd_arg = "-p";
            }

            /* Execute the shutdown binary, which performs the actual shutdown/reboot. */
            log_flush_all();
            control_conn_close_all();
            execl(shutdown_exec, shutdown_exec, "--system", cmd_arg, nullptr);

            /* Failed to exec shutdown. This is the last line of defence for PID 1, so do what
             * can still be done without it: push dirty pages to disk, and on Linux hand the
             * ctrl+alt+del key combination back to the kernel (dinit had taken it over, so
             * otherwise the one remaining way out of a dead box is a hard reset).
             * Mirrors upstream ece7ff6. */
            log_parts(DLOG_ERROR, "Error executing ", shutdown_exec, ": ", strerror(errno), nullptr);
            flush_log();
            sync();
#ifdef __linux__
            /* reboot(2)'s wrapper declares the magic value as int; RB_ENABLE_CAD is defined unsigned. */
            reboot((int)RB_ENABLE_CAD);
#endif

            /* PID 1 must not exit: keeping the event loop alive avoids a kernel panic. */
            while (true) {
                if (dinit_event_loop_run(dinit_event_loop) < 0) {
                    /* Keep PID 1 resident without spinning on a descriptor that cannot
                     * report events. */
                    for (;;) pause();
                }
            }
        }
        else if (shutdown_type == SDT_REBOOT) {
            sigset_t sigwait_set_int;
            sigemptyset(&sigwait_set_int);
            sigaddset(&sigwait_set_int, SIGINT);
            raise(SIGINT);
            sigprocmask(SIG_UNBLOCK, &sigwait_set_int, nullptr);
        }

        /* Non-system manager falls out here; system manager never leaves the
         * block above except via `continue` back to the top of the loop. */
        break;
    }

    return EXIT_SUCCESS;
}

/* --------------------------------------------------------------------------
 * Get user confirmation before proceeding with restarting boot sequence.
 * Returns after confirmation, possibly with shutdown type altered.
 * -------------------------------------------------------------------------- */

static void confirm_restart_boot(void)
{
    printf("All services have stopped with no shutdown issued; boot failure?\n");
    /* stdout is a file or a pipe when this runs unattended, i.e. fully buffered: without the
     * flush the message would be lost as soon as we exec the shutdown helper. */
    fflush(stdout);

    struct termios term_attr;
    if (tcgetattr(STDIN_FILENO, &term_attr) != 0) {
        /* Not a terminal? */
        printf("Halting.\n");
        fflush(stdout);
        service_set_stop_all_services(&services->base, SDT_HALT);
        return;
    }
    term_attr.c_lflag &= (tcflag_t)~(tcflag_t)ICANON;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &term_attr);

    /* Set non-blocking mode */
    int orig_flags = fcntl(STDIN_FILENO, F_GETFL);
    fcntl(STDIN_FILENO, F_SETFL, orig_flags | O_NONBLOCK);

    for (;;) {
        printf("Choose: (r)eboot, r(e)covery, re(s)tart boot sequence, (p)ower off? ");
        fflush(stdout);

        console_input_ready = false;
        if (console_input_watcher == DINIT_WATCHER_INVALID) {
            /* No watcher: waiting for input here would never end. Fall through with no
             * answer, which the caller treats like an empty reply. */
            dinit_log(DLOG_ERROR, "No console input watcher; skipping the recovery prompt.");
            flush_log();
            break;
        }
        dinit_event_loop_enable_fd(dinit_event_loop, console_input_watcher, DINIT_EV_READ);
        do {
            if (dinit_event_loop_run(dinit_event_loop) < 0) {
                /* Nothing can arrive on the console any more, so waiting would never end.
                 * Fall through with no answer, which the caller treats as an empty reply. */
                dinit_log(DLOG_ERROR, "Event loop failed while waiting for console input.");
                flush_log();
                break;
            }
        } while (!console_input_ready && service_set_get_shutdown_type(&services->base) == SDT_NONE);
        dinit_event_loop_disable_fd(dinit_event_loop, console_input_watcher);

        bool retry_prompt = false;
        if (console_input_ready) {
            console_input_ready = false;
            char buf[1];
            ssize_t r = read(STDIN_FILENO, buf, 1);
            if (r == 1) {
                printf("\n"); /* force new line after input */
                if (buf[0] == 'r' || buf[0] == 'R') {
                    service_set_stop_all_services(&services->base, SDT_REBOOT);
                }
                else if (buf[0] == 'e' || buf[0] == 'E') {
                    /* The loader's own diagnostics must not leak here: upstream catches every
                     * exception from start_service() and prints exactly one line. */
                    load_service_set_quiet(true);
                    service_record_t *recovery_rec = dirload_service_set_load_service(services,
                            "recovery", nullptr, 0);
                    load_service_set_quiet(false);
                    if (recovery_rec == nullptr) {
                        printf("Unable to start recovery service.\n");
                        retry_prompt = true;
                    }
                    else {
                        service_set_start_service(&services->base, recovery_rec);
                    }
                }
                else if (buf[0] == 's' || buf[0] == 'S') {
                    /* nothing - leave no shutdown type */
                }
                else if (buf[0] == 'p' || buf[0] == 'P') {
                    service_set_stop_all_services(&services->base, SDT_POWEROFF);
                }
                else {
                    retry_prompt = true;
                }
            }
            /* Upstream's jump back to the prompt on retry skips this flush so any
             * remaining queued input is offered to the next prompt immediately. */
            if (!retry_prompt) {
                tcflush(STDIN_FILENO, TCIFLUSH); /* discard the rest of input */
            }
        }

        if (!retry_prompt) break;
    }

    term_attr.c_lflag |= ICANON;
    tcsetattr(STDIN_FILENO, TCSANOW, &term_attr);
    fcntl(STDIN_FILENO, F_SETFL, orig_flags);
}

/* --------------------------------------------------------------------------
 * Soft reboot: run shutdown hooks and re-exec dinit.
 * -------------------------------------------------------------------------- */

static void do_soft_reboot(char **argv)
{
    sync(); 

    int child_pid = fork();
    if (child_pid == 0) {
        /* child */
        log_flush_all();
        control_conn_close_all();
        execl(shutdown_exec, shutdown_exec, "--system", "-s", nullptr);
        _exit(EXIT_FAILURE);
    }
    else if (child_pid < 0) {
        log_parts(DLOG_ERROR, "Error executing ", shutdown_exec, ": ", strerror(errno), nullptr);
        flush_log();
    }
    else {
        int wstatus;
        waitpid(child_pid, &wstatus, 0);
        if (wstatus != 0) {
            dinit_log(DLOG_ERROR, "Execution of shutdown returned non-zero status");
            flush_log();
        }
    }

    /* Re-exec the dinit process. The regular mask (everything blocked) has to be in place
     * for the new image, but if the exec fails the old image keeps running and must not be
     * left with a mask it did not have: ctrl+alt+del would then kill dinit and take the
     * kernel down with it. Mirrors upstream ece7ff6. */
    sigset_t saved_mask;
    sigprocmask(SIG_SETMASK, &orig_signal_mask, &saved_mask);
    execv(dinit_exec, argv);

    /* Exec failed; restore the mask from before the attempt, log, and return. */
    sigprocmask(SIG_SETMASK, &saved_mask, nullptr);
    log_parts(DLOG_ERROR, "Error executing ", dinit_exec, ": ", strerror(errno), nullptr);
}

/* --------------------------------------------------------------------------
 * Callback for control socket
 * -------------------------------------------------------------------------- */

static dinit_rearm_t control_socket_cb(int fd, [[maybe_unused]] unsigned revents,
        [[maybe_unused]] void *user)
{
    /* Considered keeping a limit the number of active connections, however, there doesn't
     * seem much to be gained from that. Only root can create connections and not being
     * able to establish a control connection is as much a denial-of-service as is not being
     * able to start a service due to lack of fd's. */

    /* Drain the accept queue. The listener is registered edge-triggered, so
     * accepting a single connection per wakeup leaves the rest queued until some
     * later connection happens to arrive. With several clients connecting at
     * once (a shell loop of dinitctl calls, a test harness), that stalls every
     * pending command and the control channel looks wedged while the daemon
     * sits idle in epoll_wait. Loop until EAGAIN instead. */
    for (;;) {
        int newfd = dinit_accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (newfd == -1) {
            if (errno == EINTR) {
                /* Not the end of the queue: a signal arrived while accept4() was about to
                 * return a connection. With edge-triggered readiness there is no new edge for
                 * a connection that is already queued, so giving up here would leave clients
                 * waiting until some later connection happens to arrive. */
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                /* A real accept failure. The listener stays open and the next connection that
                 * produces an edge retries, but a repeated failure should not be silent. */
                log_parts(DLOG_ERROR, "Error accepting control connection: ",
                        strerror(errno), nullptr);
            }
            break;
        }

        control_conn_t *conn = control_conn_create(dinit_event_loop, &services->base, newfd);
        if (conn == nullptr) {
            dinit_log(DLOG_ERROR, "Error accepting control connection: out of memory");
            /* There is no connection object to reply through, but the socket exists: report
             * the failure directly instead of closing it silently. */
            char oom_pkt[] = { (char)CP_RPLY_OOM };
            ssize_t wrote = write(newfd, oom_pkt, 1);
            if (wrote != 1) {
                /* The peer is already gone (or the write was interrupted). There is
                 * nothing left to report through, and nothing recoverable here: the
                 * socket is closed either way. */
            }
            close(newfd);
        }
    }
    return DINIT_REARM_REARM;
}

static void control_socket_ready(void)
{
    if (!control_socket_open || socket_ready_fd < 0) {
        return;
    }
    ssize_t wrc = write(socket_ready_fd, control_socket_path, strlen(control_socket_path) + 1);
    (void)wrc;
    if (socket_ready_fd > 2) {
        close(socket_ready_fd);
    }
    socket_ready_fd = -1;
}


void rootfs_is_rw(void)
{
    open_control_socket(true);
    control_socket_ready();
    if (!log_is_syslog && !external_log_open) {
        setup_external_log();
    }
    if (!did_log_boot) {
        did_log_boot = log_boot();
    }
}

/* --------------------------------------------------------------------------
 * Open/create the control socket
 * -------------------------------------------------------------------------- */

static bool open_control_socket(bool report_ro_failure)
{
    if (control_socket_open) {
        struct stat stat_buf;
        if (stat(control_socket_path, &stat_buf) != 0 && errno == ENOENT) {
            /* Looks like our control socket has disappeared from the filesystem. Close our control
             * socket and re-create it. */
            dinit_event_loop_remove_fd(dinit_event_loop, control_socket_watcher);
            close(control_socket_fd);
            control_socket_watcher = DINIT_WATCHER_INVALID;
            control_socket_fd = -1;
            control_socket_open = false; /* now re-open below */
        }
    }

    if (!control_socket_open) {
        const char *saddrname = control_socket_path;
        socklen_t sockaddr_size;
        _cleanup_free_ struct sockaddr_un *name = make_unix_addr(saddrname, &sockaddr_size);
        if (name == nullptr) {
            dinit_log(DLOG_ERROR, "Opening control socket: out of memory");
            return false;
        }

        int sockfd = dinit_socket(AF_UNIX, SOCK_STREAM, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (sockfd == -1) {
            log_parts(DLOG_ERROR, "Error creating control socket: ", strerror(errno), nullptr);
            return false;   /* `name` is released by its cleanup handler */
        }

        /* Check if there is already an active control socket (from another instance).
         * Unfortunately, there's no way to check atomically if a socket file is stale. Still, we
         * will try to check, since the consequences of running a system dinit instance twice are
         * potentially severe. */
        int connr = connect(sockfd, (struct sockaddr *)name, sockaddr_size);
        if (connr != -1 || errno == EAGAIN) {
            dinit_log(DLOG_ERROR, "Control socket is already active"
                    " (another instance already running?)");

            close(connr);
            close(sockfd);
            return false;
        }

        /* Unlink any stale control socket file.
         *
         * In the worst case, this potentially removes a socket which was not active at the time
         * we checked (just above) but has since become active; there's just no good API to avoid
         * this (we'd have to use a file lock, on yet another file). Since that's unlikely to
         * occur in practice, and because a stale socket will prevent communication with dinit (or
         * prevent it starting), then we'll take the chance on unlinking here. */
        unlink(saddrname);

        if (bind(sockfd, (struct sockaddr *)name, sockaddr_size) == -1) {
            bool have_error = (errno != EROFS || report_ro_failure);
            if (have_error) {
                log_parts(DLOG_ERROR, "Error binding control socket: ", strerror(errno), nullptr);
            }
            close(sockfd);
            return !have_error;
        }

        /* No connections can be made until we listen, so it is fine to change the permissions now
         * (and anyway there is no way to atomically create the socket and set permissions): */
        if (chmod(saddrname, S_IRUSR | S_IWUSR) == -1) {
            log_parts(DLOG_ERROR, "Error setting control socket permissions: ",
                    strerror(errno), nullptr);
            close(sockfd);
            return false;
        }

        if (listen(sockfd, 10) == -1) {
            log_parts(DLOG_ERROR, "Error listening on control socket: ", strerror(errno), nullptr);
            close(sockfd);
            return false;
        }

        control_socket_watcher = dinit_event_loop_add_fd(dinit_event_loop, sockfd,
                DINIT_EV_READ, control_socket_cb, nullptr);
        if (control_socket_watcher == DINIT_WATCHER_INVALID) {
            dinit_log(DLOG_ERROR, "Could not setup I/O on control socket");
            close(sockfd);
            return false;
        }
        control_socket_fd = sockfd;
        control_socket_open = true;
    }

    return control_socket_open;
}

static void close_control_socket(void)
{
    if (control_socket_open) {
        dinit_event_loop_remove_fd(dinit_event_loop, control_socket_watcher);
        close(control_socket_fd);

        /* Unlink the socket: */
        unlink(control_socket_path);

        control_socket_watcher = DINIT_WATCHER_INVALID;
        control_socket_fd = -1;
        control_socket_open = false;
    }
}

/* --------------------------------------------------------------------------
 * External log setup
 * -------------------------------------------------------------------------- */

void setup_external_log(void)
{
    if (!external_log_open) {
        if (log_is_syslog) {
            const char *saddrname = log_path;
            socklen_t sockaddr_size;
            _cleanup_free_ struct sockaddr_un *name = make_unix_addr(saddrname, &sockaddr_size);
            if (name == nullptr) {
                dinit_log(DLOG_ERROR, "Connecting to log socket: out of memory");
                return;
            }

            int sockfd = dinit_socket(AF_UNIX, SOCK_DGRAM, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (sockfd == -1) {
                log_parts(DLOG_ERROR, "Error creating log socket: ", strerror(errno), nullptr);
                return;
            }

            if (connect(sockfd, (struct sockaddr *)name, sockaddr_size) == 0
                    || errno == EINPROGRESS) {
                /* For EINPROGRESS, connection is still being established; however, we can select on
                 * the file descriptor so we will be notified when it's ready. In other words we can
                 * basically use it anyway. */
                setup_main_log(sockfd);
                external_log_open = true;
            }
            else {
                /* Note if connect fails, we haven't warned at all, because the syslog server might not
                 * have started yet. */
                close(sockfd);
            }
        }
        else {
            /* log to file: */
            int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK | O_CLOEXEC,
                             S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
            if (log_fd >= 0) {
                setup_main_log(log_fd);
                external_log_open = true;
            }
            else {
                log_parts(DLOG_ERROR, "Opening log file failed: ", strerror(errno), nullptr);
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * Log flushing
 * -------------------------------------------------------------------------- */

static dinit_rearm_t console_input_cb([[maybe_unused]] int fd,
        [[maybe_unused]] unsigned revents, [[maybe_unused]] void *user)
{
    console_input_ready = true;
    /* Keep the watcher registered; the caller will disable it when done. */
    return DINIT_REARM_REARM;
}

static void log_flush_timer_cb([[maybe_unused]] void *user)
{
    log_flush_timer_expired = true;
}

static void flush_log(void)
{
    log_flush_timer_expired = false;
    dinit_timeval_t deadline;
    dinit_timeval_now(&deadline);
    deadline.sec += 5; /* 5 seconds */
    log_flush_timer_watcher = dinit_event_loop_add_timer(dinit_event_loop, &deadline,
            log_flush_timer_cb, nullptr);
    if (log_flush_timer_watcher == DINIT_WATCHER_INVALID) {
        log_flush_timer_expired = true;
    }
    while (!is_log_flushed() && !log_flush_timer_expired) {
        if (dinit_event_loop_run(dinit_event_loop) < 0) {
            /* The flush timer can no longer fire; stop waiting instead of spinning. */
            break;
        }
    }
    if (log_flush_timer_watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_timer(dinit_event_loop, log_flush_timer_watcher);
        log_flush_timer_watcher = DINIT_WATCHER_INVALID;
    }
}

#if SUPPORT_CGROUPS

/* --------------------------------------------------------------------------
 * Cgroup path detection
 * -------------------------------------------------------------------------- */

static void find_cgroup_path(void)
{
    if (have_cgroups_path) {
        return;
    }

    _cleanup_fd_ int pfd = open("/proc/self/cgroup", O_RDONLY);
    if (pfd == -1) {
        return;
    }

    size_t cgroup_line_sz = 64;
    size_t cur_read = 0;
    size_t line_end_pos = (size_t)-1;
    size_t colon_count = 0; /* how many colons have we seen? */
    size_t second_colon_pos = 0;
    bool stale_v1_lines = !cgroup_v1_is_usable();
    _cleanup_free_ char *cgroup_line = (char *)malloc(cgroup_line_sz);
    if (cgroup_line == nullptr) {
        dinit_log(DLOG_WARN, "Out-of-memory reading cgroup root path");
        return;
    }

    while (true) {
        ssize_t r = read(pfd, cgroup_line + cur_read, cgroup_line_sz - cur_read);
        if (r == 0) {
            if (line_end_pos == (size_t)-1) {
                line_end_pos = cur_read + 1;
            }
            break;
        }
        if (r == -1) {
            return;
        }

        size_t rr = (size_t)r;
        bool first_line_only = false;
        for (size_t i = 0; i < rr; ++i) {
            if (cgroup_line[cur_read + i] == '\n') {
                line_end_pos = cur_read + i;
            }
            else if (line_end_pos != (size_t)-1) {
                /* Only ignore the extra lines if the first one really is the
                 * v2 line; otherwise stay conservative and warn as before. */
                if (stale_v1_lines && cgroup_line[0] == '0') {
                    /* v1 entries are not mounted here; the first line is the
                     * v2 one and is all we need. Break the inner scan loop; line_end_pos
                     * is already set so the outer read loop breaks right below. */
                    first_line_only = true;
                    break;
                }
                dinit_log(DLOG_WARN, "In multiple cgroups, cannot determine cgroup root path");
                return;
            }
            else if (cgroup_line[cur_read + i] == ':') {
                if (++colon_count == 2) {
                    second_colon_pos = cur_read + i;
                }
            }
        }

        cur_read += rr;
        if (first_line_only || line_end_pos != (size_t)-1) {
            break;
        }

        if (cur_read == cgroup_line_sz) {
            size_t new_sz;
            if (!dinit_grow_capacity(cgroup_line_sz, cgroup_line_sz, 1, &new_sz)) {
                return;
            }
            char *new_line = (char *)realloc(cgroup_line, new_sz);
            if (new_line == nullptr) {
                dinit_log(DLOG_WARN, "Out-of-memory reading cgroup root path");
                return;
            }
            cgroup_line = new_line;
            cgroup_line_sz = new_sz;
        }
    }


    /* Now extract the path
     * The group line should look something like:
     *
     *    0::/some/path
     *
     * We want "some/path", i.e. we'll skip the leading slash. */
    if (colon_count < 2 || (line_end_pos - second_colon_pos) == 1
            || cgroup_line[second_colon_pos + 1] != '/') {
        /* path is from 2nd colon to end */
        dinit_log(DLOG_WARN, "Could not determine cgroup root path");
        return;
    }

    /* A root cgroup shows up as "0::/", i.e. an empty relative path. */
    if (line_end_pos < second_colon_pos + 2) {
        dinit_log(DLOG_WARN, "Could not determine cgroup root path");
        return;
    }

    ha_string_clear(&cgroups_path);
    size_t first_char_pos = second_colon_pos + 2;
    size_t root_path_len = line_end_pos - first_char_pos;
    if (!ha_string_append_parts(&cgroups_path_str, cgroup_line + first_char_pos, root_path_len)) {
        dinit_log(DLOG_WARN, "Out-of-memory reading cgroup root path");
        return;
    }
    /* Copy first: freeing the old path before a strdup that can fail would leave the daemon
     * with neither the old path nor a new one. */
    _cleanup_free_ char *new_state_path = strdup(ha_string_cstr(&cgroups_path_str));
    if (new_state_path == nullptr) {
        dinit_log(DLOG_WARN, "Out-of-memory reading cgroup root path");
        return;
    }
    have_cgroups_path = true;
    free(cgroups_state_path);
    cgroups_state_path = new_state_path;
    new_state_path = nullptr;   /* ownership transferred */
}

#endif /* SUPPORT_CGROUPS */

/* --------------------------------------------------------------------------
 * Version output
 * -------------------------------------------------------------------------- */

static void print_version(void)
{
    printf("Dinit version %s.\n", DINIT_VERSION);
    const unsigned feature_count = 0
#if SUPPORT_CGROUPS
            + 1
#endif
#if USE_UTMPX
            + 1
#endif
#if USE_INITGROUPS
            + 1
#endif
#if SUPPORT_CAPABILITIES
            + 1
#endif
#if SUPPORT_IOPRIO
            + 1
#endif
#if SUPPORT_OOM_ADJ
            + 1
#endif
            ;
    if (feature_count != 0) {
        printf("Supported features:"
#if SUPPORT_CGROUPS
                " cgroups"
#endif
#if USE_UTMPX
                " utmp"
#endif
#if USE_INITGROUPS
                " supplemental-groups"
#endif
#if SUPPORT_CAPABILITIES
                " capabilities"
#endif
#if SUPPORT_IOPRIO
                " io-priority"
#endif
#if SUPPORT_OOM_ADJ
                " oom-score-adjust"
#endif
                "\n");
    }
}

/* --------------------------------------------------------------------------
 * Signal callbacks
 * -------------------------------------------------------------------------- */

/* Kill everything still running so that a shutdown which cannot finish the
 * normal way still finishes. Reached when the operator interrupts a shutdown
 * that is already in progress; upstream has no such escape and leaves the
 * machine waiting out the full stop-timeout of every stuck service. */
static void emergency_kill_all(void)
{
    /* Read the set's array directly instead of taking a snapshot: the snapshot has to be
     * allocated, and this is the path used when memory may already be exhausted. Treating a
     * failed allocation as "no services" would report an emergency kill that never happened.
     * Nothing here modifies the set, so iterating it in place is safe. */
    service_record_t **recs = services->base.records;
    size_t count = services->base.records_count;

    unsigned killed = 0;
    for (size_t i = 0; i < count; i++) {
        service_record_t *rec = recs[i];
        if (service_record_get_state(rec) == SS_STOPPED) continue;
        switch (rec->record_type) {
        case ST_PROCESS:
        case ST_BGPROCESS:
        case ST_SCRIPTED:
            /* Use the process-service kill policy: it honours signal_process_only and takes
             * the cgroup down with SIGKILL, which the plain kill(-pid) does not. */
            base_process_service_kill_pg((base_process_service_t *)rec, SIGKILL);
            break;
        default: {
            pid_t pid = service_record_get_pid(rec);
            if (pid <= 0) continue;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
        }
        }
        killed++;
    }

    if (killed != 0) {
        char numbuf[24];
        snprintf(numbuf, sizeof numbuf, "%u", killed);
        log_parts(DLOG_WARN, "Forcing shutdown: SIGKILL sent to ", numbuf,
                " service(s)", nullptr);
        flush_log();
    }
}

static void sigint_reboot_cb([[maybe_unused]] int signo, [[maybe_unused]] void *user)
{
    shutdown_type_t st = service_set_get_shutdown_type(&services->base);
    if (st != SDT_NONE && st != SDT_REMAIN
            && service_set_count_active_services(&services->base) != 0) {
        /* Already shutting down and something will not go away: stop waiting. */
        emergency_kill_all();
        return;
    }
    service_set_stop_all_services(&services->base, SDT_REBOOT);
}

/* handle SIGQUIT (if we are system init) */
static void sigquit_cb([[maybe_unused]] int signo, [[maybe_unused]] void *user)
{
    close_control_socket();
    execl(shutdown_exec, shutdown_exec, "--system", (char *)0);
    log_parts(DLOG_ERROR, "Error executing ", shutdown_exec, ": ", strerror(errno), nullptr);
    sync();
#ifdef __linux__
    /* Ctrl+alt+del is still ours; give it back so the kernel can reboot. */
    reboot((int)RB_ENABLE_CAD);
#endif
}

static void sigterm_cb([[maybe_unused]] int signo, [[maybe_unused]] void *user)
{
    shutdown_type_t st = service_set_get_shutdown_type(&services->base);
    if (st != SDT_NONE && st != SDT_REMAIN
            && service_set_count_active_services(&services->base) != 0) {
        emergency_kill_all();
        return;
    }
    service_set_stop_all_services(&services->base, SDT_HALT);
}

static void sigusr1_cb([[maybe_unused]] int signo, [[maybe_unused]] void *user)
{
    open_control_socket(true);
}
