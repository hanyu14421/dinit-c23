/* dinit-check: check service configuration for errors.
 *
 * Loads one or more service descriptions (following their dependency tree) and reports
 * problems found while parsing them, dependency cycles, and other configuration issues.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>

#include <mconfig.h>
#include <env/dinit-env.h>
#include <core/c23_ext.h>
#include <core/dinit-util.h>
#include <service/load-service.h>
#include <service/service-constants.h>
#include <service/service-dir.h>
#include <daemon/options-processing.h>
#include <core/cpbuffer.h>
#include <control/dinit-client.h>
#include <sys/socket.h>
#include <sys/un.h>

#define CHECK_APPNAME "dinit-check"

#define MAX_DEP_DEPTH 32

/* --------------------------------------------------------------------------
 * Service records kept by the checker
 * -------------------------------------------------------------------------- */

typedef struct check_edge {
    char *name;
    dc23_prereq_kind_t dc23_prereq_type;
} check_edge_t;

typedef struct check_svc {
    char *name;
    dc23_unit_type_t dc23_unit_type;
    char *dc23_chain_to;
    char *dc23_consumer_of;
    dc23_log_type_id_t dc23_log_type;

    check_edge_t *deps;       /* dependencies, including ordering links added later */
    size_t deps_count;
    size_t deps_cap;

    char **dc23_before_svcs;
    size_t before_count;
    char **dc23_after_svcs;
    size_t after_count;

    unsigned dc23_prereq_depth;
    unsigned dc23_topology_index;
    bool dc23_visited;
    bool dc23_cycle_free;
    bool dc23_smooth_recovery;
} check_svc_t;

static check_svc_t **dc23_services;      /* in load order */
static size_t services_count;
static size_t services_cap;

static bool dc23_faults_found;

static check_svc_t *find_svc(const char *name)
{
    for (size_t i = 0; i < services_count; i++) {
        if (strcmp(dc23_services[i]->name, name) == 0) {
            return dc23_services[i];
        }
    }
    return nullptr;
}

/* The checker's own bookkeeping is not something it can continue without: a half-built
 * report would be worse than no report, and every caller downstream of these structures
 * walks them by name. Say so and stop. */
static void check_oom(void)
{
    fprintf(stderr, CHECK_APPNAME ": out of memory\n");
    exit(EXIT_FAILURE);
}

static void *check_alloc(void *p)
{
    if (p == nullptr) check_oom();
    return p;
}

c23_always_inline void c23_check_svc_cleanup(void *p)
{
    check_svc_t **pp = (check_svc_t **)p;
    if (*pp != nullptr) {
        free((*pp)->name);
        free(*pp);
    }
}
#define _cleanup_check_svc_ c23_cleanup(c23_check_svc_cleanup) __attribute__((unused))
static check_svc_t *add_svc(const char *name)
{
    _cleanup_check_svc_ check_svc_t *svc = (check_svc_t *)calloc(1, sizeof(check_svc_t));
    if (svc == nullptr) return nullptr;
    svc->name = check_alloc(strdup(name));

    if (services_count == services_cap
            && !c23_array_grow(dc23_services, services_cap, 16)) {
        return nullptr;
    }
    dc23_services[services_count++] = svc;
    check_svc_t *result = svc;
    svc = nullptr;   /* ownership transferred */
    return result;
}

/* Recording an edge is bookkeeping the checker cannot do without: an edge it failed to
 * record is an edge it will not validate, and the report would then be about a different
 * graph than the one on disk. Like the rest of the checker's own allocation, a failure here
 * ends the run instead of quietly shrinking the graph (upstream throws). The previous
 * boolean result was ignored by all three callers. */
static void svc_add_dep(check_svc_t *svc, const char *name, dc23_prereq_kind_t type)
{
    if (svc->deps_count == svc->deps_cap
            && !c23_array_grow(svc->deps, svc->deps_cap, 8)) {
        check_oom();
    }
    svc->deps[svc->deps_count].name = check_alloc(strdup(name));
    svc->deps[svc->deps_count].dc23_prereq_type = type;
    svc->deps_count++;
}

/* Services still to be checked, together with the dependency depth at which they were first
 * encountered. */
typedef struct pending_svc {
    char *name;
    unsigned dc23_prereq_depth;
} pending_svc_t;

static pending_svc_t *pending;
static size_t pending_count;
static size_t pending_cap;

static void dc23_add_unit_to_check(const char *name, unsigned dc23_prereq_depth)
{
    if (dc23_prereq_depth > MAX_DEP_DEPTH + 1) {
        return;
    }

    check_svc_t *svc = find_svc(name);
    if (svc != nullptr) {
        if (dc23_prereq_depth > svc->dc23_prereq_depth) svc->dc23_prereq_depth = dc23_prereq_depth;
        return;
    }
    for (size_t i = 0; i < pending_count; i++) {
        if (strcmp(pending[i].name, name) == 0) {
            if (dc23_prereq_depth > pending[i].dc23_prereq_depth) pending[i].dc23_prereq_depth = dc23_prereq_depth;
            return;
        }
    }
    if (pending_count == pending_cap
            && !c23_array_grow(pending, pending_cap, 16)) {
        /* Returning quietly here dropped the service from the queue: the checker would then
         * report on a graph it never looked at and still exit successfully. */
        check_oom();
    }
    pending[pending_count].name = check_alloc(strdup(name));
    pending[pending_count].dc23_prereq_depth = dc23_prereq_depth;
    pending_count++;
}

/* --------------------------------------------------------------------------
 * Reporting
 * -------------------------------------------------------------------------- */

static void dc23_report_err(const char *dc23_unit_name, const char *what)
{
    fprintf(stderr, "Service '%s': %s\n", dc23_unit_name, what);
    dc23_faults_found = true;
}

static void dc23_report_lint(const char *dc23_unit_name, const char *what)
{
    fprintf(stderr, "Service '%s': warning: %s\n", dc23_unit_name, what);
    dc23_faults_found = true;
}

static void report_parser_problem(const char *dc23_unit_name, const char *file, unsigned line,
        const char *msg, [[maybe_unused]] bool warning, [[maybe_unused]] void *ctx)
{
    if (line != 0 && line != (unsigned)-1) {
        fprintf(stderr, "Service '%s' (%s:%u): %s\n", dc23_unit_name, file, line, msg);
    }
    else {
        fprintf(stderr, "Service '%s': %s\n", dc23_unit_name, msg);
    }
    dc23_faults_found = true;
}

/* --------------------------------------------------------------------------
 * Command checks
 * -------------------------------------------------------------------------- */

static void check_command_path(const char *dc23_unit_name, const char *dc23_opt_name,
        const char *dc23_command)
{
    struct stat st;

    if (dc23_command == nullptr || dc23_command[0] == '\0') {
        return;
    }
    if (dc23_command[0] != '/') {
        fprintf(stderr, "Service '%s': warning: %s executable '%s' is not an absolute path\n",
                dc23_unit_name, dc23_opt_name, dc23_command);
        dc23_faults_found = true;
        return;
    }
    if (stat(dc23_command, &st) == -1) {
        fprintf(stderr, "Service '%s': warning: could not stat %s executable '%s': %s\n", dc23_unit_name,
                dc23_opt_name, dc23_command, strerror(errno));
        dc23_faults_found = true;
        return;
    }
    if ((st.st_mode & S_IFMT) != S_IFREG) {
        fprintf(stderr, "Service '%s': warning: %s executable '%s' is not a regular file.\n", dc23_unit_name,
                dc23_opt_name, dc23_command);
        dc23_faults_found = true;
    }
    else if ((st.st_mode & S_IXUSR) == 0) {
        fprintf(stderr, "Service '%s': warning: %s executable '%s' is not executable by owner.\n",
                dc23_unit_name, dc23_opt_name, dc23_command);
        dc23_faults_found = true;
    }
}

/* Mirror of service_settings::finalise() in the reference implementation. */
static void finalise_settings(check_service_info_t *info)
{
    bool proc_type = info->dc23_unit_type == ST_PROCESS || info->dc23_unit_type == ST_BGPROCESS
            || info->dc23_unit_type == ST_SCRIPTED;

    if (proc_type && !info->has_command) {
        dc23_report_err(info->name, "'command' setting not specified.");
    }

    if (info->dc23_unit_type == ST_INTERNAL || info->dc23_unit_type == ST_TRIGGERED) {
        if (info->has_command) {
            dc23_report_lint(info->name, "'command' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_stop_command) {
            dc23_report_lint(info->name, "'stop-command' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_working_dir) {
            dc23_report_lint(info->name, "'working-dir' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_run_as) {
            dc23_report_lint(info->name, "'run-as' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_socket_listen) {
            dc23_report_lint(info->name, "'socket-listen' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->log_type_set) {
            dc23_report_lint(info->name, "option 'log_type' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        /* The rest of upstream's block: every setting below is parsed for all service types but
         * only ever applied to process-type services. A setting this build cannot parse stays
         * false, so no message appears for it - the same #if-conditional silence upstream has. */
        if (info->has_run_in_cgroup) {
            dc23_report_lint(info->name, "'run-in-cgroup' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->has_capabilities) {
            dc23_report_lint(info->name, "'capabilities' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->has_securebits) {
            dc23_report_lint(info->name, "'securebits' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->has_inittab) {
            dc23_report_lint(info->name, "'inittab_line' or 'inittab_id' specified, but ignored for "
                    "the specified (or default) service type.");
        }
        if (info->has_signal_options) {
            dc23_report_lint(info->name, "signal options were specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_pass_cs_fd) {
            dc23_report_lint(info->name, "option 'pass_cs_fd' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_skippable) {
            dc23_report_lint(info->name, "option 'skippable' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_no_new_privs) {
            dc23_report_lint(info->name, "option 'no_new_privs' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_nice) {
            dc23_report_lint(info->name, "option 'nice' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_ioprio) {
            dc23_report_lint(info->name, "option 'ioprio' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_oom_score_adj) {
            dc23_report_lint(info->name, "option 'oom-score-adj' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
    }

    /* Upstream tests the string, not the pointer: `logfile = ` (set, but empty) is not a
     * configured log file and must not produce this warning. */
    if (info->dc23_log_type != LT_LOGFILE && info->dc23_logfile != nullptr && info->dc23_logfile[0] != '\0') {
        dc23_report_lint(info->name, "option 'logfile' was specified, but selected log type is not "
                "'file'");
    }
    if (info->dc23_log_type == LT_LOGFILE
            && (info->dc23_logfile == nullptr || info->dc23_logfile[0] == '\0')) {
        dc23_report_lint(info->name, "option 'logfile' not set, but selected log type is 'file'");
    }

    if (info->dc23_working_dir != nullptr && info->dc23_working_dir[0] != '\0') {
        /* Upstream opens the working directory while loading the description and treats
         * failure as an error for the whole file, so a typo'd path is caught here instead
         * of at start time. O_PATH is enough - nothing is read or written. */
        int dc23_oflags = O_DIRECTORY;
#ifdef O_PATH
        dc23_oflags |= O_PATH;
#else
        dc23_oflags |= O_RDONLY;
#endif
        int dirfd = open(info->dc23_working_dir, dc23_oflags);
        if (dirfd < 0) {
            char wdmsg[420];
            snprintf(wdmsg, sizeof(wdmsg),
                    "warning: could not open service working directory: %s", strerror(errno));
            dc23_report_err(info->name, wdmsg);
        }
        else {
            close(dirfd);
        }
    }

    if (info->dc23_unit_type == ST_BGPROCESS) {
        if (!info->has_pid_file || info->dc23_pid_file == nullptr || info->dc23_pid_file[0] == '\0') {
            dc23_report_err(info->name, "process ID file ('pid-file') not specified for bgprocess "
                    "service.");
        }
        if (info->has_ready_notification) {
            dc23_report_err(info->name, "readiness notification ('ready-notification') is not "
                    "supported for bgprocess services.");
        }
    }

    if (info->dc23_kill_all_on_stop && info->dc23_unit_type != ST_INTERNAL
            && info->dc23_unit_type != ST_SCRIPTED) {
        dc23_report_err(info->name, "kill-all-on-stop can only be set on scripted or internal "
                "services.");
    }

    if (info->has_command) {
        check_command_path(info->name, "command", info->dc23_command);
    }
    if (info->has_stop_command) {
        check_command_path(info->name, "stop command", info->dc23_stop_verb);
    }
}

/* --------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------- */

static dc23_unit_dir_pathlist_t dc23_unit_dirs;

/* Environment used for variable substitution while checking. Offline this is the real
 * environment plus any env file; online it is whatever the daemon reports. */
static dc23_env_table_t check_envmap;
static bool var_subst_warning_issued;
static bool dc23_offline_operation = true;

static const char *check_resolve_env_var([[maybe_unused]] void *ctx, const char *name)
{
    if (dc23_offline_operation && !var_subst_warning_issued) {
        fprintf(stderr, CHECK_APPNAME ": warning: variable substitution performed by "
                CHECK_APPNAME " for file paths may not match dinit daemon (environment may "
                "differ); use --online to avoid this warning\n");
        var_subst_warning_issued = true;
    }
    return dc23_find_env_var(&check_envmap, name);
}

/* Returns the record, or nullptr if the service could not be loaded. */
static check_svc_t *dc23_load_unit(const char *name)
{
    check_svc_t *dc23_existing = find_svc(name);
    if (dc23_existing != nullptr) {
        return dc23_existing;
    }

    check_service_info_t info;
    int r = load_service_for_check_res(&dc23_unit_dirs, name, nullptr, nullptr,
            check_resolve_env_var, &info);
    if (r != CHECK_LOAD_OK) {
        if (r == CHECK_LOAD_READ_ERROR) {
            fprintf(stderr, "Unable to load service '%s': error reading service description\n", name);
        }
        else if (r == CHECK_LOAD_EXC) {
            /* Service-level failure (upstream service_load_exc): the reason belongs on the
             * "Unable to load" line, not in a setting diagnostic with a file/line. A failure
             * whose message could not be stored can only be an out-of-memory one. */
            _cleanup_free_ char *msg = load_service_take_exc_msg();
            fprintf(stderr, "Unable to load service '%s': %s\n", name,
                    msg != nullptr ? msg : "out of memory");
        }
        else if (r == CHECK_LOAD_OUT_OF_MEMORY) {
            fprintf(stderr, CHECK_APPNAME ": out of memory loading service '%s'\n", name);
        }
        else {
            fprintf(stderr, "Unable to load service '%s': service description not found.\n", name);
        }
        dc23_faults_found = true;
        return nullptr;
    }

    finalise_settings(&info);

    check_svc_t *svc = add_svc(name);
    if (svc == nullptr) {
        check_service_info_free(&info);
        return nullptr;
    }

    svc->dc23_unit_type = info.dc23_unit_type;
    svc->dc23_log_type = info.dc23_log_type;
    /* 'info' is released below, so a lost copy is a lost relationship: the checker would then
     * neither load nor validate the referenced service. check_alloc() reports and exits. */
    svc->dc23_chain_to = info.dc23_chain_to != nullptr ? check_alloc(strdup(info.dc23_chain_to)) : nullptr;
    svc->dc23_consumer_of = info.dc23_consumer_of != nullptr
            ? check_alloc(strdup(info.dc23_consumer_of)) : nullptr;
    svc->dc23_smooth_recovery = info.dc23_smooth_recovery;

    for (size_t i = 0; i < info.deps_count; i++) {
        svc_add_dep(svc, info.deps[i].name, info.deps[i].dc23_prereq_type);
    }

    svc->before_count = info.before_count;
    if (info.before_count > 0) {
        svc->dc23_before_svcs = check_alloc(calloc(info.before_count, sizeof(char *)));
        for (size_t i = 0; i < info.before_count; i++) {
            svc->dc23_before_svcs[i] = check_alloc(strdup(info.dc23_before_svcs[i]));
        }
    }
    svc->after_count = info.after_count;
    if (info.after_count > 0) {
        svc->dc23_after_svcs = check_alloc(calloc(info.after_count, sizeof(char *)));
        for (size_t i = 0; i < info.after_count; i++) {
            svc->dc23_after_svcs[i] = check_alloc(strdup(info.dc23_after_svcs[i]));
        }
    }

    check_service_info_free(&info);
    return svc;
}


/* --------------------------------------------------------------------------
 * Online mode: talking to a running daemon
 * -------------------------------------------------------------------------- */

/* Report a protocol-layer failure with this tool's wording and exit status. */
static void report_client_error(const char *what, dinit_client_result_t r)
{
    switch (r) {
        case DINIT_CLIENT_ERR_TOO_OLD_CLIENT:
            fprintf(stderr, CHECK_APPNAME ": too old (daemon reports newer protocol version)\n");
            break;
        case DINIT_CLIENT_ERR_TOO_OLD_SERVER:
            fprintf(stderr, CHECK_APPNAME ": daemon too old or protocol error\n");
            break;
        case DINIT_CLIENT_ERR_READ:
            fprintf(stderr, CHECK_APPNAME ": control socket read failure or protocol error\n");
            break;
        case DINIT_CLIENT_ERR_WRITE:
            fprintf(stderr, CHECK_APPNAME ": control socket write error: %s\n", strerror(errno));
            break;
        case DINIT_CLIENT_ERR_UNKNOWN_SD_CONF:
            fprintf(stderr, CHECK_APPNAME ": unable to retrieve service description directories\n");
            break;
        case DINIT_CLIENT_ERR_NOMEM:
            fprintf(stderr, CHECK_APPNAME ": %s: out of memory\n", what);
            break;
        default:
            fprintf(stderr, CHECK_APPNAME ": protocol error\n");
            break;
    }
}

/* Environment file diagnostics, matching the reference wording.  ctx is the file path. */
static void env_invalid_setting(const void *ctx, int dc23_line_num)
{
    fprintf(stderr, CHECK_APPNAME ": warning: invalid environment variable setting in "
            "environment file %s (line %d)\n", (const char *)ctx, dc23_line_num);
}

static void env_bad_command(const void *ctx, int dc23_line_num)
{
    fprintf(stderr, CHECK_APPNAME ": warning: bad command in environment file %s (line %d)\n",
            (const char *)ctx, dc23_line_num);
}

/* --------------------------------------------------------------------------
 * main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    _cleanup_service_dir_opt_ dc23_dir_opts_t dc23_unit_dir_opts;
    bool dc23_user_dinit = (getuid() != 0);
    const char *dc23_env_file = nullptr;
    const char *dc23_cmd_sock_str = nullptr;
    int dc23_socknum = -1;
    _cleanup_cpbuffer_ dc23_ringbuf_t dc23_rbuffer = {0};

    /* Line-buffered output keeps diagnostics in the order they were produced even when stdout
     * and stderr are captured together. */
    setvbuf(stdout, nullptr, _IOLBF, 0);

    service_dir_opt_init(&dc23_unit_dir_opts);

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--services-dir") == 0 || strcmp(argv[i], "-d") == 0) {
                if (++i < argc && argv[i][0] != '\0') {
                    service_dir_opt_add_specified_service_dir(&dc23_unit_dir_opts, argv[i]);
                }
                else {
                    fprintf(stderr, CHECK_APPNAME ": '--services-dir' (-d) requires an argument\n");
                    return 1;
                }
            }
            else if (strcmp(argv[i], "--system") == 0 || strcmp(argv[i], "-s") == 0) {
                dc23_user_dinit = false;
            }
            else if (strcmp(argv[i], "--user") == 0 || strcmp(argv[i], "-u") == 0) {
                dc23_user_dinit = true;
            }
            else if (strcmp(argv[i], "--socket-path") == 0 || strcmp(argv[i], "-p") == 0) {
                ++i;
                if (i == argc || argv[i][0] == '\0') {
                    fprintf(stderr, CHECK_APPNAME ": --socket-path/-p should be followed by "
                            "socket path\n");
                    return 1;
                }
                dc23_cmd_sock_str = argv[i];
            }
            else if (strcmp(argv[i], "--online") == 0 || strcmp(argv[i], "-n") == 0) {
                dc23_offline_operation = false;
            }
            else if (strcmp(argv[i], "--env-file") == 0 || strcmp(argv[i], "-e") == 0) {
                if (++i < argc && argv[i][0] != '\0') {
                    dc23_env_file = argv[i];
                }
                else {
                    fprintf(stderr, CHECK_APPNAME ": '--env-file' (-e) requires an argument\n");
                    return 1;
                }
            }
            else if (strcmp(argv[i], "--help") == 0) {
                printf(CHECK_APPNAME ": check dinit service descriptions\n"
                        " --help                       display help\n"
                        " --services-dir <dir>, -d <dir>\n"
                        "                              set base directory for service description\n"
                        "                              files, can be specified multiple times\n"
                        " --online, -n                 use service dirs and environment from running\n"
                        "                              dinit instance\n"
                        " --socket-path <path>, -p <path>\n"
                        "                              use specified socket to connect to daemon (online\n"
                        "                              mode)\n"
                        " --env-file, -e <file>        read environment from specified file\n"
                        " --system, -s                 use defaults for system manager mode\n"
                        " --user, -u                   use defaults for user mode\n"
                        " <service-name>               check service with name <service-name>\n");
                return 0;
            }
            else {
                fprintf(stderr, CHECK_APPNAME ": unrecognized option: '%s' (use '--help' for "
                        "help)\n", argv[i]);
                return 1;
            }
        }
        else {
            dc23_add_unit_to_check(argv[i], 0);
        }
    }

    if (pending_count == 0) {
        dc23_add_unit_to_check("boot", 0);
    }

    environment_init(&dc23_main_env);

    if (dc23_offline_operation) {
        if (!service_dir_opt_build_paths(&dc23_unit_dir_opts, !dc23_user_dinit)) {
            fprintf(stderr, CHECK_APPNAME ": out of memory\n");
            return 1;
        }
        dc23_unit_dir_pathlist_t *paths = service_dir_opt_get_paths(&dc23_unit_dir_opts);
        for (size_t i = 0; i < paths->count; i++) {
            if (!service_dir_pathlist_add(&dc23_unit_dirs, paths->dc23_alt_entries[i].dir, false)) {
                fprintf(stderr, CHECK_APPNAME ": out of memory\n");
                return 1;
            }
        }

        if (dc23_env_file == nullptr && !dc23_user_dinit) {
            dc23_env_file = "/etc/dinit/environment";
        }
        if (dc23_env_file != nullptr) {
            if (!read_env_file_with_loggers(dc23_env_file, AT_FDCWD, true, &dc23_main_env, false, nullptr,
                    env_invalid_setting, env_bad_command)) {
                fprintf(stderr, CHECK_APPNAME ": error reading environment file %s: %s\n",
                        dc23_env_file, strerror(errno));
                return 1;
            }
        }
    }
    else {
        /* Online mode: take the service directories and the environment from the running
         * daemon, exactly as `dinit-check --online` does upstream. */
        const char *dc23_sock_path = nullptr;
        _cleanup_free_ char *owned_socket_path = nullptr;

        if (dc23_cmd_sock_str != nullptr) {
            dc23_sock_path = dc23_cmd_sock_str;
        }
        else {
            owned_socket_path = dc23_get_default_sock_path(dc23_user_dinit);
            dc23_sock_path = owned_socket_path;
            if (dc23_sock_path == nullptr) {
                fprintf(stderr, CHECK_APPNAME ": cannot locate user home directory (set "
                        "XDG_RUNTIME_DIR, HOME, check /etc/passwd file, or specify socket path "
                        "via -p)\n");
                return 1;
            }
        }

        signal(SIGPIPE, SIG_IGN);

        dc23_socknum = dinit_client_connect(dc23_sock_path);
        if (dc23_socknum == -1) {
            fprintf(stderr, CHECK_APPNAME ": connecting to socket %s: %s\n",
                    dc23_sock_path, strerror(errno));
            return 1;
        }
        free(owned_socket_path);
        owned_socket_path = nullptr;

        if (!cpbuffer_init(&dc23_rbuffer, 4096)) {
            fprintf(stderr, CHECK_APPNAME ": out of memory\n");
            return 1;
        }

        dinit_client_result_t r = dinit_client_check_protocol_version(1, 7, &dc23_rbuffer, dc23_socknum, nullptr);
        if (r != DINIT_CLIENT_OK) {
            report_client_error("protocol version", r);
            return 1;
        }

        _cleanup_free_ char **dirs = nullptr;
        size_t dir_count = 0;
        r = dinit_client_get_service_description_dirs(dc23_socknum, &dc23_rbuffer, &dirs, &dir_count);
        if (r != DINIT_CLIENT_OK) {
            report_client_error("service description directories", r);
            return 1;
        }
        for (size_t i = 0; i < dir_count; i++) {
            /* The list takes ownership of the string only when the insertion succeeds. On
             * failure the string, and every string not yet transferred, is still ours. */
            if (!service_dir_pathlist_add(&dc23_unit_dirs, dirs[i], true)) {
                for (size_t j = i; j < dir_count; j++) {
                    free(dirs[j]);
                }
                fprintf(stderr, CHECK_APPNAME ": out of memory\n");
                return 1;
            }
        }
        /* strings transferred to path list; cleanup frees the outer dirs array */

        environment_clear_no_inherit(&dc23_main_env);
        r = dinit_client_get_remote_env(dc23_socknum, &dc23_rbuffer, &dc23_main_env);
        if (r != DINIT_CLIENT_OK) {
            report_client_error("environment", r);
            return 1;
        }
    }

    /* Resolve $VAR references the same way the daemon would: against its environment. */
    check_envmap = environment_build(&dc23_main_env);
    if (env_map_failed(&check_envmap)) {
        fprintf(stderr, "dinit-check: out of memory building the environment\n");
        return 1;
    }

    load_set_report_hook(report_parser_problem, nullptr);

    size_t dc23_num_units_to_check = pending_count;

    for (size_t i = 0; i < pending_count; i++) {
        const char *name = pending[i].name;
        unsigned depth = pending[i].dc23_prereq_depth;

        printf("Checking service: %s...\n", name);

        check_svc_t *svc = dc23_load_unit(name);
        if (svc == nullptr) {
            continue;
        }
        if (svc->dc23_prereq_depth < depth) {
            svc->dc23_prereq_depth = depth;
        }

        for (size_t d = 0; d < svc->deps_count; d++) {
            dc23_add_unit_to_check(svc->deps[d].name, depth + 1);
        }

        /* 'chain-to', 'before', 'after' and 'consumer-of' are not real dependencies; they are
         * queued at depth 0. */
        if (svc->dc23_chain_to != nullptr && svc->dc23_chain_to[0] != '\0') {
            dc23_add_unit_to_check(svc->dc23_chain_to, 0);
        }
        for (size_t b = 0; b < svc->before_count; b++) {
            dc23_add_unit_to_check(svc->dc23_before_svcs[b], 0);
        }
        for (size_t a = 0; a < svc->after_count; a++) {
            dc23_add_unit_to_check(svc->dc23_after_svcs[a], 0);
        }
        if (svc->dc23_consumer_of != nullptr && svc->dc23_consumer_of[0] != '\0') {
            dc23_add_unit_to_check(svc->dc23_consumer_of, 0);
        }
    }

    printf("Performing secondary checks...\n");

    /* Consumer-of checks and ordering links. */
    for (size_t i = 0; i < services_count; i++) {
        check_svc_t *svc = dc23_services[i];

        if (svc->dc23_consumer_of != nullptr && svc->dc23_consumer_of[0] != '\0') {
            check_svc_t *consumed = find_svc(svc->dc23_consumer_of);
            if (consumed != nullptr) {
                if (consumed->dc23_log_type != LT_PIPE) {
                    fprintf(stderr, "Service '%s': specified as consumer of service '%s' which has log-type "
                            "that is not 'pipe'.\n", svc->name, consumed->name);
                    dc23_faults_found = true;
                }
                else if (!(consumed->dc23_unit_type == ST_PROCESS
                        || consumed->dc23_unit_type == ST_BGPROCESS
                        || consumed->dc23_unit_type == ST_SCRIPTED)) {
                    fprintf(stderr, "Service '%s': specified as consumer of service '%s' which is not a "
                            "process-based service.\n", svc->name, consumed->name);
                    dc23_faults_found = true;
                }
            }
            else {
                fprintf(stderr, "Warning: Service '%s' specified as consumer of service '%s' which was not "
                        "found.\n", svc->name, svc->dc23_consumer_of);
            }
        }

        /* 'prepared-by' asks for the preparation service to be re-run whenever this service is
         * restarted; 'smooth-recovery' restarts the process without ever stopping the service, so
         * the preparation step is skipped. Both settings are legal together (upstream documents
         * the interaction rather than rejecting it), but the combination silently gives up the
         * re-preparation, which is rarely what is intended. Warn, do not reject. */
        if (svc->dc23_smooth_recovery) {
            for (size_t d = 0; d < svc->deps_count; d++) {
                if (svc->deps[d].dc23_prereq_type == DT_PREPARED_BY) {
                    fprintf(stderr, "Warning: Service '%s' has 'smooth-recovery' and is prepared by "
                            "'%s'; smooth recovery restarts the process without stopping the service, "
                            "so the preparation step will not be re-run.\n",
                            svc->name, svc->deps[d].name);
                }
            }
        }

        /* "before" links act as reverse dependencies: the named service depends on this one.
         * "after" links become a dependency of this service. Both take part in cycle
         * detection. */
        for (size_t b = 0; b < svc->before_count; b++) {
            check_svc_t *dc23_before_unit = find_svc(svc->dc23_before_svcs[b]);
            if (dc23_before_unit != nullptr) {
                svc_add_dep(dc23_before_unit, svc->name, DT_BEFORE);
            }
        }
        for (size_t a = 0; a < svc->after_count; a++) {
            check_svc_t *dc23_after_unit = find_svc(svc->dc23_after_svcs[a]);
            if (dc23_after_unit != nullptr) {
                svc_add_dep(svc, svc->dc23_after_svcs[a], DT_AFTER);
            }
        }
    }

    /* Topological sort: count incoming edges first. */
    for (size_t i = 0; i < services_count; i++) {
        check_svc_t *svc = dc23_services[i];
        for (size_t d = 0; d < svc->deps_count; d++) {
            if (svc->deps[d].dc23_prereq_type == DT_BEFORE || svc->deps[d].dc23_prereq_type == DT_AFTER) {
                continue;
            }
            check_svc_t *dep = find_svc(svc->deps[d].name);
            if (dep == nullptr) continue;
            dep->dc23_topology_index++;
        }
    }

    unsigned dc23_current_depth = 0;

    _cleanup_free_ check_svc_t **dc23_current = check_alloc(calloc(services_count + 1, sizeof(check_svc_t *)));
    _cleanup_free_ check_svc_t **next = check_alloc(calloc(services_count + 1, sizeof(check_svc_t *)));
    size_t current_count = 0;

    for (size_t i = 0; i < services_count; i++) {
        check_svc_t *svc = dc23_services[i];
        if (svc->dc23_topology_index != 0) continue;
        svc->dc23_prereq_depth = dc23_current_depth;
        dc23_current[current_count++] = svc;
    }

    while (current_count > 0) {
        size_t next_count = 0;
        ++dc23_current_depth;

        for (size_t ci = 0; ci < current_count; ci++) {
            check_svc_t *cur = dc23_current[ci];
            for (size_t d = 0; d < cur->deps_count; d++) {
                if (cur->deps[d].dc23_prereq_type == DT_BEFORE || cur->deps[d].dc23_prereq_type == DT_AFTER) {
                    continue;
                }
                check_svc_t *dep = find_svc(cur->deps[d].name);
                if (dep == nullptr) continue;
                if (dep->dc23_topology_index > 0 && --dep->dc23_topology_index == 0) {
                    dep->dc23_prereq_depth = dc23_current_depth;
                    if ((int)dc23_current_depth > MAX_DEP_DEPTH) {
                        fprintf(stderr, "Service '%s' exceeds maximum allowed dependency depth (%d).\n",
                                dep->name, MAX_DEP_DEPTH);
                        dc23_faults_found = true;
                    }
                    next[next_count++] = dep;
                }
            }
        }

        c23_swap(dc23_current, next);
        current_count = next_count;
    }

    /* Cycle detection: depth-first traversal of the dependency graph. */
    _cleanup_free_ check_svc_t **chain = check_alloc(calloc(services_count + 1, sizeof(check_svc_t *)));
    _cleanup_free_ size_t *chain_index = check_alloc(calloc(services_count + 1, sizeof(size_t)));
    size_t chain_len = 0;

    for (size_t i = 0; i < dc23_num_units_to_check && i < pending_count; i++) {
        check_svc_t *root = find_svc(pending[i].name);
        if (root == nullptr || root->dc23_visited) {
            continue;
        }

        chain_len = 0;
        chain[chain_len] = root;
        chain_index[chain_len] = 0;
        chain_len++;

        bool found_cycle = false;

        while (true) {
            size_t n = chain_len - 1;
            check_svc_t *last = chain[n];
            size_t *index = &chain_index[n];

            if (*index >= last->deps_count) {
                last->dc23_cycle_free = true;
                chain_len--;
                if (n == 0) break;
                chain_index[n - 1]++;
                continue;
            }

            check_svc_t *dc23_next_link = find_svc(last->deps[*index].name);
            if (dc23_next_link == nullptr) {
                (*index)++;
                continue;
            }
            if (dc23_next_link->dc23_visited) {
                if (dc23_next_link->dc23_cycle_free) {
                    (*index)++;
                    continue;
                }
                /* Cycle found: drop everything before the first occurrence of this service. */
                size_t first = 0;
                for (size_t k = 0; k < chain_len; k++) {
                    if (chain[k] == dc23_next_link) {
                        first = k;
                        break;
                    }
                }
                for (size_t k = 0; k + first < chain_len; k++) {
                    chain[k] = chain[k + first];
                    chain_index[k] = chain_index[k + first];
                }
                chain_len -= first;
                found_cycle = true;
                break;
            }
            dc23_next_link->dc23_visited = true;
            /* Bound, and why it is services_count + 1 rather than services_count:
             * every service except the root of this traversal is marked visited before it is
             * pushed, so each of those can appear once; the root is deliberately left unmarked
             * so that a back-edge to it is recognised as a cycle. The root can therefore be
             * pushed one extra time, which is why both arrays are allocated services_count + 1.
             * Without
             * this trap the invariant lived only in the argument above, and a later edit that
             * forgot to mark a pushed service would corrupt the heap instead of failing here. */
            if (chain_len > services_count) {
                fprintf(stderr, "internal: dependency chain longer than the service set\n");
                exit(EXIT_FAILURE);
            }
            chain_index[chain_len] = 0;
            chain[chain_len] = dc23_next_link;
            chain_len++;
        }

        if (found_cycle) {
            break;
        }
    }

    if (chain_len > 0) {
        dc23_faults_found = true;
        printf("Found dependency cycle:\n");
        for (size_t i = 0; i < chain_len; i++) {
            check_svc_t *svc = chain[i];
            size_t dc23_prereq_index = chain_index[i];
            printf("    %s ->", svc->name);
            if (dc23_prereq_index < svc->deps_count) {
                dc23_prereq_kind_t t = svc->deps[dc23_prereq_index].dc23_prereq_type;
                if (t == DT_BEFORE) {
                    printf(" (via 'before')");
                }
                if (t == DT_AFTER) {
                    printf(" (via 'after')");
                }
            }
            printf("\n");
        }
        printf("    %s.\n", chain[0]->name);
    }

    fprintf(stderr, "Secondary checks complete.\n");

    if (!dc23_faults_found) {
        printf("No problems found.\n");
    }
    else {
        printf("One or more errors/warnings issued.\n");
    }
    fflush(stdout);

    return dc23_faults_found ? EXIT_FAILURE : EXIT_SUCCESS;
}
