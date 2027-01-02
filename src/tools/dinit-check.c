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
    dependency_type_t dep_type;
} check_edge_t;

typedef struct check_svc {
    char *name;
    service_type_t service_type;
    char *chain_to;
    char *consumer_of;
    log_type_id_t log_type;

    check_edge_t *deps;       /* dependencies, including ordering links added later */
    size_t deps_count;
    size_t deps_cap;

    char **before_svcs;
    size_t before_count;
    char **after_svcs;
    size_t after_count;

    unsigned dep_depth;
    unsigned topology_index;
    size_t walk_index;        /* position in services[], for the chain-to walk */
    bool visited;
    bool cycle_free;
    bool smooth_recovery;
} check_svc_t;

static check_svc_t **services;      /* in load order */
static size_t services_count;
static size_t services_cap;

static bool errors_found;

/* Name -> service, the one lookup structure of the checker.
 *
 * Names are unique (the loader rejects duplicate definitions), and nothing is ever removed, so
 * an open-addressing table with linear probing and no tombstones is enough.
 *
 * Every lookup in the tool goes through here. A linear scan over the loaded set looked harmless
 * while each check was O(1) per service, but three places are quadratic in the number of
 * services without it: the queue (每追加一个服务都要扫一遍已加载集合和待办队列), the queue's own
 * duplicate scan, and the secondary checks, which resolve a name for every edge of every
 * service. On 20 000 services that is 15 s of scanning for a check that has no work to do. */
typedef struct {
    check_svc_t **slots;    /* nullptr = empty */
    size_t cap;             /* power of two */
    size_t count;
} name_map_t;

/* Defined further down with the rest of the checker's allocation helpers. */
static void *check_alloc(void *p);
static void name_map_grow(name_map_t *map);

static uint64_t name_hash(const char *name)
{
    uint64_t h = 1469598103934665603u;   /* FNV-1a */
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; p++) {
        h ^= *p;
        h *= 1099511628211u;
    }
    return h;
}

static void name_map_insert(name_map_t *map, check_svc_t *svc)
{
    /* Keep the load factor under 1/2, which is what makes probing terminate quickly. */
    if (map->cap == 0 || (map->count + 1) * 2 > map->cap) {
        name_map_grow(map);
    }
    size_t mask = map->cap - 1;
    size_t i = (size_t)(name_hash(svc->name) & mask);
    while (map->slots[i] != nullptr) {
        i = (i + 1) & mask;
    }
    map->slots[i] = svc;
    map->count++;
}

static void name_map_grow(name_map_t *map)
{
    check_svc_t **old_slots = map->slots;
    size_t old_cap = map->cap;
    size_t new_cap = old_cap != 0 ? old_cap * 2 : 32;
    map->slots = check_alloc(calloc(new_cap, sizeof(check_svc_t *)));
    map->cap = new_cap;
    map->count = 0;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i] != nullptr) name_map_insert(map, old_slots[i]);
    }
    free(old_slots);
}

static check_svc_t *name_map_find(const name_map_t *map, const char *name)
{
    if (map->cap == 0) return nullptr;
    size_t mask = map->cap - 1;
    size_t i = (size_t)(name_hash(name) & mask);
    while (map->slots[i] != nullptr) {
        if (strcmp(map->slots[i]->name, name) == 0) return map->slots[i];
        i = (i + 1) & mask;
    }
    return nullptr;
}

/* The loaded set, and the lookup every caller uses. */
static name_map_t svc_map;

static check_svc_t *find_svc(const char *name)
{
    return name_map_find(&svc_map, name);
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
            && !c23_array_grow(services, services_cap, 16)) {
        return nullptr;
    }
    services[services_count++] = svc;
    name_map_insert(&svc_map, svc);
    check_svc_t *result = svc;
    svc = nullptr;   /* ownership transferred */
    return result;
}

/* Recording an edge is bookkeeping the checker cannot do without: an edge it failed to
 * record is an edge it will not validate, and the report would then be about a different
 * graph than the one on disk. Like the rest of the checker's own allocation, a failure here
 * ends the run instead of quietly shrinking the graph (upstream throws). The previous
 * boolean result was ignored by all three callers. */
static void svc_add_dep(check_svc_t *svc, const char *name, dependency_type_t type)
{
    if (svc->deps_count == svc->deps_cap
            && !c23_array_grow(svc->deps, svc->deps_cap, 8)) {
        check_oom();
    }
    svc->deps[svc->deps_count].name = check_alloc(strdup(name));
    svc->deps[svc->deps_count].dep_type = type;
    svc->deps_count++;
}

/* Services still to be checked, together with the dependency depth at which they were first
 * encountered. */
typedef struct pending_svc {
    char *name;
    unsigned dep_depth;
} pending_svc_t;

static pending_svc_t *pending;
static size_t pending_count;
static size_t pending_cap;

/* Name -> index in `pending`, so queueing stays linear. Queue entries are never removed (the
 * array is drained by index), so a stored index stays valid across growth. */
typedef struct {
    const char *name;
    size_t index;
} pend_slot_t;

typedef struct {
    pend_slot_t *slots;     /* name == nullptr = empty */
    size_t cap;
    size_t count;
} pend_map_t;

static pend_map_t pend_map;

static void pend_map_grow(pend_map_t *map)
{
    pend_slot_t *old_slots = map->slots;
    size_t old_cap = map->cap;
    size_t new_cap = old_cap != 0 ? old_cap * 2 : 64;
    map->slots = check_alloc(calloc(new_cap, sizeof(pend_slot_t)));
    map->cap = new_cap;
    size_t mask = new_cap - 1;
    map->count = 0;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i].name == nullptr) continue;
        size_t j = (size_t)(name_hash(old_slots[i].name) & mask);
        while (map->slots[j].name != nullptr) j = (j + 1) & mask;
        map->slots[j] = old_slots[i];
        map->count++;
    }
    free(old_slots);
}

static void pend_map_insert(pend_map_t *map, const char *name, size_t index)
{
    if (map->cap == 0 || (map->count + 1) * 2 > map->cap) {
        pend_map_grow(map);
    }
    size_t mask = map->cap - 1;
    size_t i = (size_t)(name_hash(name) & mask);
    while (map->slots[i].name != nullptr) {
        i = (i + 1) & mask;
    }
    map->slots[i].name = name;
    map->slots[i].index = index;
    map->count++;
}

static size_t *pend_map_find(pend_map_t *map, const char *name)
{
    if (map->cap == 0) return nullptr;
    size_t mask = map->cap - 1;
    size_t i = (size_t)(name_hash(name) & mask);
    while (map->slots[i].name != nullptr) {
        if (strcmp(map->slots[i].name, name) == 0) return &map->slots[i].index;
        i = (i + 1) & mask;
    }
    return nullptr;
}

static void add_service_to_check(const char *name, unsigned dep_depth)
{
    if (dep_depth > MAX_DEP_DEPTH + 1) {
        return;
    }

    check_svc_t *svc = find_svc(name);
    if (svc != nullptr) {
        if (dep_depth > svc->dep_depth) svc->dep_depth = dep_depth;
        return;
    }
    size_t *queued = pend_map_find(&pend_map, name);
    if (queued != nullptr) {
        if (dep_depth > pending[*queued].dep_depth) pending[*queued].dep_depth = dep_depth;
        return;
    }
    if (pending_count == pending_cap
            && !c23_array_grow(pending, pending_cap, 16)) {
        /* Returning quietly here dropped the service from the queue: the checker would then
         * report on a graph it never looked at and still exit successfully. */
        check_oom();
    }
    pending[pending_count].name = check_alloc(strdup(name));
    pending[pending_count].dep_depth = dep_depth;
    pend_map_insert(&pend_map, pending[pending_count].name, pending_count);
    pending_count++;
}

/* --------------------------------------------------------------------------
 * Reporting
 * -------------------------------------------------------------------------- */

static void report_err(const char *service_name, const char *what)
{
    fprintf(stderr, "Service '%s': %s\n", service_name, what);
    errors_found = true;
}

static void report_lint(const char *service_name, const char *what)
{
    fprintf(stderr, "Service '%s': warning: %s\n", service_name, what);
    errors_found = true;
}

static void report_parser_problem(const char *service_name, const char *setting_name,
        const char *file, unsigned line, const char *msg, [[maybe_unused]] bool warning,
        bool comma_after_name, [[maybe_unused]] void *ctx)
{
    if (line != 0 && line != (unsigned)-1) {
        /* Upstream drops the setting name once a position is available (dinit-check.cc:575:
         * the position overload does not print it), so only the position form is used here. */
        fprintf(stderr, "Service '%s' (%s:%u): %s\n", service_name, file, line, msg);
    }
    else if (setting_name != nullptr) {
        /* No position: upstream prints the setting name instead (dinit-check.cc:561). */
        fprintf(stderr, "Service '%s' setting '%s': %s\n", service_name, setting_name, msg);
    }
    else if (comma_after_name) {
        /* Upstream's checker writes these load-level problems with a comma, not a colon. */
        fprintf(stderr, "Service '%s', %s\n", service_name, msg);
    }
    else {
        fprintf(stderr, "Service '%s': %s\n", service_name, msg);
    }
    errors_found = true;
}

/* --------------------------------------------------------------------------
 * Command checks
 * -------------------------------------------------------------------------- */

static void check_command_path(const char *service_name, const char *setting_name,
        const char *command)
{
    struct stat st;

    /* An empty executable is *not* skipped: it is what a command whose first argument is an
     * empty string (command = "" then command += /bin/echo) actually names, and upstream warns
     * about it as "command executable '' is not an absolute path" rather than staying quiet. */
    if (command == nullptr) {
        return;
    }
    if (command[0] != '/') {
        fprintf(stderr, "Service '%s': warning: %s executable '%s' is not an absolute path\n",
                service_name, setting_name, command);
        errors_found = true;
        return;
    }
    if (stat(command, &st) == -1) {
        fprintf(stderr, "Service '%s': warning: could not stat %s executable '%s': %s\n", service_name,
                setting_name, command, strerror(errno));
        errors_found = true;
        return;
    }
    if ((st.st_mode & S_IFMT) != S_IFREG) {
        fprintf(stderr, "Service '%s': warning: %s executable '%s' is not a regular file.\n", service_name,
                setting_name, command);
        errors_found = true;
    }
    else if ((st.st_mode & S_IXUSR) == 0) {
        fprintf(stderr, "Service '%s': warning: %s executable '%s' is not executable by owner.\n",
                service_name, setting_name, command);
        errors_found = true;
    }
}

/* Mirror of service_settings::finalise() in the reference implementation. */
static void finalise_settings(check_service_info_t *info)
{
    bool proc_type = info->service_type == ST_PROCESS || info->service_type == ST_BGPROCESS
            || info->service_type == ST_SCRIPTED;

    if (proc_type && !info->has_command) {
        report_err(info->name, "'command' setting not specified.");
    }

    if (info->service_type == ST_INTERNAL || info->service_type == ST_TRIGGERED) {
        if (info->has_command) {
            report_lint(info->name, "'command' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_stop_command) {
            report_lint(info->name, "'stop-command' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_working_dir) {
            report_lint(info->name, "'working-dir' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_run_as) {
            report_lint(info->name, "'run-as' specified, but ignored for the specified (or "
                    "default) service type.");
        }
        if (info->has_socket_listen) {
            report_lint(info->name, "'socket-listen' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->log_type_set) {
            report_lint(info->name, "option 'log_type' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        /* The rest of upstream's block: every setting below is parsed for all service types but
         * only ever applied to process-type services. A setting this build cannot parse stays
         * false, so no message appears for it - the same #if-conditional silence upstream has. */
        if (info->has_run_in_cgroup) {
            report_lint(info->name, "'run-in-cgroup' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->has_capabilities) {
            report_lint(info->name, "'capabilities' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->has_securebits) {
            report_lint(info->name, "'securebits' specified, but ignored for the specified "
                    "(or default) service type.");
        }
        if (info->has_inittab) {
            report_lint(info->name, "'inittab_line' or 'inittab_id' specified, but ignored for "
                    "the specified (or default) service type.");
        }
        if (info->has_signal_options) {
            report_lint(info->name, "signal options were specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_pass_cs_fd) {
            report_lint(info->name, "option 'pass_cs_fd' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_skippable) {
            report_lint(info->name, "option 'skippable' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_no_new_privs) {
            report_lint(info->name, "option 'no_new_privs' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_nice) {
            report_lint(info->name, "option 'nice' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_ioprio) {
            report_lint(info->name, "option 'ioprio' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
        if (info->has_oom_score_adj) {
            report_lint(info->name, "option 'oom-score-adj' was specified, but ignored for the "
                    "specified (or default) service type.");
        }
    }

    /* Upstream tests the string, not the pointer: `logfile = ` (set, but empty) is not a
     * configured log file and must not produce this warning. */
    if (info->log_type != LT_LOGFILE && info->logfile != nullptr && info->logfile[0] != '\0') {
        report_lint(info->name, "option 'logfile' was specified, but selected log type is not "
                "'file'");
    }
    if (info->log_type == LT_LOGFILE
            && (info->logfile == nullptr || info->logfile[0] == '\0')) {
        report_lint(info->name, "option 'logfile' not set, but selected log type is 'file'");
    }

    /* Kept open (O_PATH, so nothing is read through it) because the checks below resolve paths
     * the way the daemon will: relative to the service's working directory, or AT_FDCWD when
     * there is none. Absolute paths are unaffected. */
    int dirfd = AT_FDCWD;

    if (info->working_dir != nullptr && info->working_dir[0] != '\0') {
        /* Upstream opens the working directory while loading the description and treats
         * failure as an error for the whole file, so a typo'd path is caught here instead
         * of at start time. O_PATH is enough - nothing is read or written. */
        int oflags = O_DIRECTORY;
#ifdef O_PATH
        oflags |= O_PATH;
#else
        oflags |= O_RDONLY;
#endif
        dirfd = open(info->working_dir, oflags);
        if (dirfd < 0) {
            char wdmsg[420];
            snprintf(wdmsg, sizeof(wdmsg),
                    "warning: could not open service working directory: %s", strerror(errno));
            report_err(info->name, wdmsg);
            dirfd = AT_FDCWD;
        }
    }

    if (info->service_type == ST_BGPROCESS) {
        if (!info->has_pid_file || info->pid_file == nullptr || info->pid_file[0] == '\0') {
            report_err(info->name, "process ID file ('pid-file') not specified for bgprocess "
                    "service.");
        }
        if (info->has_ready_notification) {
            report_err(info->name, "readiness notification ('ready-notification') is not "
                    "supported for bgprocess services.");
        }
    }

    if (info->kill_all_on_stop && info->service_type != ST_INTERNAL
            && info->service_type != ST_SCRIPTED) {
        report_err(info->name, "kill-all-on-stop can only be set on scripted or internal "
                "services.");
    }

    /* Only a service that produces output can consume another's; upstream checks this at the end
     * of finalise(), after kill-all-on-stop. */
    if (info->service_type != ST_PROCESS && info->service_type != ST_BGPROCESS
            && info->consumer_of != nullptr && info->consumer_of[0] != '\0') {
        report_err(info->name, "only a process or bgprocess service can be a log consumer "
                "('consumer-of') another service.");
    }

    if (info->has_command) {
        check_command_path(info->name, "command", info->command);
    }
    if (info->has_stop_command) {
        check_command_path(info->name, "stop command", info->stop_command);
    }

    if (info->log_type == LT_LOGFILE && info->logfile != nullptr && info->logfile[0] != '\0') {
        /* A logfile in a directory that does not exist, or that is not a directory, is only
         * found when the service starts - and by then the failure arrives as "could not open
         * log" from a process that has already forked. Checking it with the description costs
         * one fstatat. Resolved relative to the working directory, as upstream does. */
        const char *slash = strrchr(info->logfile, '/');
        if (slash != nullptr && slash != info->logfile) {
            size_t dirlen = (size_t)(slash - info->logfile);
            char *logdir = (char *)malloc(dirlen + 1);
            if (logdir == nullptr) {
                report_err(info->name, "out of memory");
            }
            else {
                memcpy(logdir, info->logfile, dirlen);
                logdir[dirlen] = '\0';
                struct stat logdir_stat;
                if (fstatat(dirfd, logdir, &logdir_stat, 0) == -1) {
                    char msg[420];
                    snprintf(msg, sizeof(msg),
                            "warning: could not access logfile directory '%s': %s", logdir,
                            strerror(errno));
                    report_err(info->name, msg);
                }
                else if ((logdir_stat.st_mode & S_IFDIR) == 0) {
                    char msg[420];
                    snprintf(msg, sizeof(msg),
                            "warning: logfile directory '%s' exists but is not a directory.",
                            logdir);
                    report_err(info->name, msg);
                }
                free(logdir);
            }
        }
    }

    if (dirfd != AT_FDCWD) {
        close(dirfd);
    }
}

/* --------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------- */

static service_dir_pathlist_t service_dirs;

/* Environment used for variable substitution while checking. Offline this is the real
 * environment plus any env file; online it is whatever the daemon reports. */
static env_map_t check_envmap;
static bool var_subst_warning_issued;
/* The reference implementation declares its "may differ" warning flag inside the per-service
 * load, so the warning is issued once for each service that substitutes something, not once per
 * run. Reset it here for the same output. */
static bool offline_operation = true;

static const char *check_resolve_env_var([[maybe_unused]] void *ctx, const char *name)
{
    if (offline_operation && !var_subst_warning_issued) {
        fprintf(stderr, CHECK_APPNAME ": warning: variable substitution performed by "
                CHECK_APPNAME " for file paths may not match dinit daemon (environment may "
                "differ); use --online to avoid this warning\n");
        var_subst_warning_issued = true;
    }
    return resolve_env_var(&check_envmap, name);
}

/* Returns the record, or nullptr if the service could not be loaded. */
static check_svc_t *load_service(const char *name)
{
    check_svc_t *existing = find_svc(name);
    if (existing != nullptr) {
        return existing;
    }

    check_service_info_t info;
    var_subst_warning_issued = false;
    int r = load_service_for_check_res(&service_dirs, name, nullptr, nullptr,
            check_resolve_env_var, &info);
    if (r != CHECK_LOAD_OK) {
        if (r == CHECK_LOAD_REPORTED) {
            /* A specific diagnostic has already been reported via the report hook. */
        }
        else if (r == CHECK_LOAD_READ_ERROR) {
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
        errors_found = true;
        return nullptr;
    }

    finalise_settings(&info);

    check_svc_t *svc = add_svc(name);
    if (svc == nullptr) {
        check_service_info_free(&info);
        return nullptr;
    }

    svc->service_type = info.service_type;
    svc->log_type = info.log_type;
    /* 'info' is released below, so a lost copy is a lost relationship: the checker would then
     * neither load nor validate the referenced service. check_alloc() reports and exits. */
    svc->chain_to = info.chain_to != nullptr ? check_alloc(strdup(info.chain_to)) : nullptr;
    svc->consumer_of = info.consumer_of != nullptr
            ? check_alloc(strdup(info.consumer_of)) : nullptr;
    svc->smooth_recovery = info.smooth_recovery;

    for (size_t i = 0; i < info.deps_count; i++) {
        svc_add_dep(svc, info.deps[i].name, info.deps[i].dep_type);
    }

    svc->before_count = info.before_count;
    if (info.before_count > 0) {
        svc->before_svcs = check_alloc(calloc(info.before_count, sizeof(char *)));
        for (size_t i = 0; i < info.before_count; i++) {
            svc->before_svcs[i] = check_alloc(strdup(info.before_svcs[i]));
        }
    }
    svc->after_count = info.after_count;
    if (info.after_count > 0) {
        svc->after_svcs = check_alloc(calloc(info.after_count, sizeof(char *)));
        for (size_t i = 0; i < info.after_count; i++) {
            svc->after_svcs[i] = check_alloc(strdup(info.after_svcs[i]));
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
static void env_invalid_setting(const void *ctx, int line_num)
{
    fprintf(stderr, CHECK_APPNAME ": warning: invalid environment variable setting in "
            "environment file %s (line %d)\n", (const char *)ctx, line_num);
}

static void env_bad_command(const void *ctx, int line_num)
{
    fprintf(stderr, CHECK_APPNAME ": warning: bad command in environment file %s (line %d)\n",
            (const char *)ctx, line_num);
}

/* --------------------------------------------------------------------------
 * main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    _cleanup_service_dir_opt_ service_dir_opt_t service_dir_opts;
    bool user_dinit = (getuid() != 0);
    const char *env_file = nullptr;
    const char *control_socket_str = nullptr;
    int socknum = -1;
    _cleanup_cpbuffer_ cpbuffer_t rbuffer = {0};

    /* Line-buffered output keeps diagnostics in the order they were produced even when stdout
     * and stderr are captured together. */
    setvbuf(stdout, nullptr, _IOLBF, 0);

    service_dir_opt_init(&service_dir_opts);

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--services-dir") == 0 || strcmp(argv[i], "-d") == 0) {
                if (++i < argc && argv[i][0] != '\0') {
                    service_dir_opt_add_specified_service_dir(&service_dir_opts, argv[i]);
                }
                else {
                    fprintf(stderr, CHECK_APPNAME ": '--services-dir' (-d) requires an argument\n");
                    return 1;
                }
            }
            else if (strcmp(argv[i], "--system") == 0 || strcmp(argv[i], "-s") == 0) {
                user_dinit = false;
            }
            else if (strcmp(argv[i], "--user") == 0 || strcmp(argv[i], "-u") == 0) {
                user_dinit = true;
            }
            else if (strcmp(argv[i], "--socket-path") == 0 || strcmp(argv[i], "-p") == 0) {
                ++i;
                if (i == argc || argv[i][0] == '\0') {
                    fprintf(stderr, CHECK_APPNAME ": --socket-path/-p should be followed by "
                            "socket path\n");
                    return 1;
                }
                control_socket_str = argv[i];
            }
            else if (strcmp(argv[i], "--online") == 0 || strcmp(argv[i], "-n") == 0) {
                offline_operation = false;
            }
            else if (strcmp(argv[i], "--env-file") == 0 || strcmp(argv[i], "-e") == 0) {
                if (++i < argc && argv[i][0] != '\0') {
                    env_file = argv[i];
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
            add_service_to_check(argv[i], 0);
        }
    }

    if (pending_count == 0) {
        add_service_to_check("boot", 0);
    }

    environment_init(&main_env);

    if (offline_operation) {
        if (!service_dir_opt_build_paths(&service_dir_opts, !user_dinit)) {
            fprintf(stderr, CHECK_APPNAME ": out of memory\n");
            return 1;
        }
        service_dir_pathlist_t *paths = service_dir_opt_get_paths(&service_dir_opts);
        for (size_t i = 0; i < paths->count; i++) {
            if (!service_dir_pathlist_add(&service_dirs, paths->entries[i].dir, false)) {
                fprintf(stderr, CHECK_APPNAME ": out of memory\n");
                return 1;
            }
        }

        if (env_file == nullptr && !user_dinit) {
            env_file = "/etc/dinit/environment";
        }
        if (env_file != nullptr) {
            if (!read_env_file_with_loggers(env_file, AT_FDCWD, true, &main_env, false, nullptr,
                    env_invalid_setting, env_bad_command)) {
                fprintf(stderr, CHECK_APPNAME ": error reading environment file %s: %s\n",
                        env_file, strerror(errno));
                return 1;
            }
        }
    }
    else {
        /* Online mode: take the service directories and the environment from the running
         * daemon, exactly as `dinit-check --online` does upstream. */
        const char *socket_path = nullptr;
        _cleanup_free_ char *owned_socket_path = nullptr;

        if (control_socket_str != nullptr) {
            socket_path = control_socket_str;
        }
        else {
            owned_socket_path = get_default_socket_path(user_dinit);
            socket_path = owned_socket_path;
            if (socket_path == nullptr) {
                fprintf(stderr, CHECK_APPNAME ": cannot locate user home directory (set "
                        "XDG_RUNTIME_DIR, HOME, check /etc/passwd file, or specify socket path "
                        "via -p)\n");
                return 1;
            }
        }

        signal(SIGPIPE, SIG_IGN);

        socknum = dinit_client_connect(socket_path);
        if (socknum == -1) {
            fprintf(stderr, CHECK_APPNAME ": connecting to socket %s: %s\n",
                    socket_path, strerror(errno));
            return 1;
        }
        free(owned_socket_path);
        owned_socket_path = nullptr;

        if (!cpbuffer_init(&rbuffer, 4096)) {
            fprintf(stderr, CHECK_APPNAME ": out of memory\n");
            return 1;
        }

        dinit_client_result_t r = dinit_client_check_protocol_version(1, 7, &rbuffer, socknum, nullptr);
        if (r != DINIT_CLIENT_OK) {
            report_client_error("protocol version", r);
            return 1;
        }

        _cleanup_free_ char **dirs = nullptr;
        size_t dir_count = 0;
        r = dinit_client_get_service_description_dirs(socknum, &rbuffer, &dirs, &dir_count);
        if (r != DINIT_CLIENT_OK) {
            report_client_error("service description directories", r);
            return 1;
        }
        for (size_t i = 0; i < dir_count; i++) {
            /* The list takes ownership of the string only when the insertion succeeds. On
             * failure the string, and every string not yet transferred, is still ours. */
            if (!service_dir_pathlist_add(&service_dirs, dirs[i], true)) {
                for (size_t j = i; j < dir_count; j++) {
                    free(dirs[j]);
                }
                fprintf(stderr, CHECK_APPNAME ": out of memory\n");
                return 1;
            }
        }
        /* strings transferred to path list; cleanup frees the outer dirs array */

        environment_clear_no_inherit(&main_env);
        r = dinit_client_get_remote_env(socknum, &rbuffer, &main_env);
        if (r != DINIT_CLIENT_OK) {
            report_client_error("environment", r);
            return 1;
        }
    }

    /* Resolve $VAR references the same way the daemon would: against its environment. */
    check_envmap = environment_build(&main_env);
    if (env_map_failed(&check_envmap)) {
        fprintf(stderr, "dinit-check: out of memory building the environment\n");
        return 1;
    }

    load_set_report_hook(report_parser_problem, nullptr);

    size_t num_services_to_check = pending_count;

    for (size_t i = 0; i < pending_count; i++) {
        const char *name = pending[i].name;
        unsigned depth = pending[i].dep_depth;

        printf("Checking service: %s...\n", name);

        check_svc_t *svc = load_service(name);
        if (svc == nullptr) {
            continue;
        }
        if (svc->dep_depth < depth) {
            svc->dep_depth = depth;
        }

        for (size_t d = 0; d < svc->deps_count; d++) {
            add_service_to_check(svc->deps[d].name, depth + 1);
        }

        /* 'chain-to', 'before', 'after' and 'consumer-of' are not real dependencies; they are
         * queued at depth 0. */
        if (svc->chain_to != nullptr && svc->chain_to[0] != '\0') {
            add_service_to_check(svc->chain_to, 0);
        }
        for (size_t b = 0; b < svc->before_count; b++) {
            add_service_to_check(svc->before_svcs[b], 0);
        }
        for (size_t a = 0; a < svc->after_count; a++) {
            add_service_to_check(svc->after_svcs[a], 0);
        }
        if (svc->consumer_of != nullptr && svc->consumer_of[0] != '\0') {
            add_service_to_check(svc->consumer_of, 0);
        }
    }

    printf("Performing secondary checks...\n");

    /* Consumer-of checks and ordering links. */
    for (size_t i = 0; i < services_count; i++) {
        check_svc_t *svc = services[i];

        if (svc->consumer_of != nullptr && svc->consumer_of[0] != '\0') {
            check_svc_t *consumed = find_svc(svc->consumer_of);
            if (consumed != nullptr) {
                if (consumed->log_type != LT_PIPE) {
                    fprintf(stderr, "Service '%s': specified as consumer of service '%s' which has log-type "
                            "that is not 'pipe'.\n", svc->name, consumed->name);
                    errors_found = true;
                }
                else if (!(consumed->service_type == ST_PROCESS
                        || consumed->service_type == ST_BGPROCESS
                        || consumed->service_type == ST_SCRIPTED)) {
                    fprintf(stderr, "Service '%s': specified as consumer of service '%s' which is not a "
                            "process-based service.\n", svc->name, consumed->name);
                    errors_found = true;
                }
            }
            else {
                fprintf(stderr, "Warning: Service '%s' specified as consumer of service '%s' which was not "
                        "found.\n", svc->name, svc->consumer_of);
            }
        }

        /* 'prepared-by' asks for the preparation service to be re-run whenever this service is
         * restarted; 'smooth-recovery' restarts the process without ever stopping the service, so
         * the preparation step is skipped. Both settings are legal together (upstream documents
         * the interaction rather than rejecting it), but the combination silently gives up the
         * re-preparation, which is rarely what is intended. Warn, do not reject. */
        if (svc->smooth_recovery) {
            for (size_t d = 0; d < svc->deps_count; d++) {
                if (svc->deps[d].dep_type == DT_PREPARED_BY) {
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
            check_svc_t *before_svc = find_svc(svc->before_svcs[b]);
            if (before_svc != nullptr) {
                svc_add_dep(before_svc, svc->name, DT_BEFORE);
            }
        }
        for (size_t a = 0; a < svc->after_count; a++) {
            check_svc_t *after_svc = find_svc(svc->after_svcs[a]);
            if (after_svc != nullptr) {
                svc_add_dep(svc, svc->after_svcs[a], DT_AFTER);
            }
        }
    }

    /* Topological sort: count incoming edges first. */
    for (size_t i = 0; i < services_count; i++) {
        check_svc_t *svc = services[i];
        for (size_t d = 0; d < svc->deps_count; d++) {
            if (svc->deps[d].dep_type == DT_BEFORE || svc->deps[d].dep_type == DT_AFTER) {
                continue;
            }
            check_svc_t *dep = find_svc(svc->deps[d].name);
            if (dep == nullptr) continue;
            dep->topology_index++;
        }
    }

    unsigned current_depth = 0;

    _cleanup_free_ check_svc_t **current = check_alloc(calloc(services_count + 1, sizeof(check_svc_t *)));
    _cleanup_free_ check_svc_t **next = check_alloc(calloc(services_count + 1, sizeof(check_svc_t *)));
    size_t current_count = 0;

    for (size_t i = 0; i < services_count; i++) {
        check_svc_t *svc = services[i];
        if (svc->topology_index != 0) continue;
        svc->dep_depth = current_depth;
        current[current_count++] = svc;
    }

    while (current_count > 0) {
        size_t next_count = 0;
        ++current_depth;

        for (size_t ci = 0; ci < current_count; ci++) {
            check_svc_t *cur = current[ci];
            for (size_t d = 0; d < cur->deps_count; d++) {
                if (cur->deps[d].dep_type == DT_BEFORE || cur->deps[d].dep_type == DT_AFTER) {
                    continue;
                }
                check_svc_t *dep = find_svc(cur->deps[d].name);
                if (dep == nullptr) continue;
                if (dep->topology_index > 0 && --dep->topology_index == 0) {
                    dep->dep_depth = current_depth;
                    if ((int)current_depth > MAX_DEP_DEPTH) {
                        fprintf(stderr, "Service '%s' exceeds maximum allowed dependency depth (%d).\n",
                                dep->name, MAX_DEP_DEPTH);
                        errors_found = true;
                    }
                    next[next_count++] = dep;
                }
            }
        }

        c23_swap(current, next);
        current_count = next_count;
    }

    /* Cycle detection: depth-first traversal of the dependency graph. */
    _cleanup_free_ check_svc_t **chain = check_alloc(calloc(services_count + 1, sizeof(check_svc_t *)));
    _cleanup_free_ size_t *chain_index = check_alloc(calloc(services_count + 1, sizeof(size_t)));
    size_t chain_len = 0;

    for (size_t i = 0; i < num_services_to_check && i < pending_count; i++) {
        check_svc_t *root = find_svc(pending[i].name);
        if (root == nullptr || root->visited) {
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
                last->cycle_free = true;
                chain_len--;
                if (n == 0) break;
                chain_index[n - 1]++;
                continue;
            }

            check_svc_t *next_link = find_svc(last->deps[*index].name);
            if (next_link == nullptr) {
                (*index)++;
                continue;
            }
            if (next_link->visited) {
                if (next_link->cycle_free) {
                    (*index)++;
                    continue;
                }
                /* Cycle found: drop everything before the first occurrence of this service. */
                size_t first = 0;
                for (size_t k = 0; k < chain_len; k++) {
                    if (chain[k] == next_link) {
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
            next_link->visited = true;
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
            chain[chain_len] = next_link;
            chain_len++;
        }

        if (found_cycle) {
            break;
        }
    }

    if (chain_len > 0) {
        errors_found = true;
        fprintf(stderr, "Found dependency cycle:\n");
        for (size_t i = 0; i < chain_len; i++) {
            check_svc_t *svc = chain[i];
            size_t dep_index = chain_index[i];
            fprintf(stderr, "    %s ->", svc->name);
            if (dep_index < svc->deps_count) {
                dependency_type_t t = svc->deps[dep_index].dep_type;
                if (t == DT_BEFORE) {
                    fprintf(stderr, " (via 'before')");
                }
                if (t == DT_AFTER) {
                    fprintf(stderr, " (via 'after')");
                }
            }
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "    %s.\n", chain[0]->name);
    }

    /* 'chain-to' is not a dependency: dinit follows it when a service stops, so a loop of
     * chain-to links never settles - each service starts the next one, and the last one starts
     * the first again. Upstream's checker cannot see this at all (its service record is built
     * without chain_to, so the check that would have used it is dead code); the target is loaded
     * here, which makes the loop visible. */
    if (!errors_found && services_count != 0) {
        /* Every service has at most one chain-to successor, so the links form a functional
         * graph: out-degree <= 1, every cycle is a rho shape. Colouring nodes as the walk
         * proceeds - new, on the current path, done - and remembering each node's position on
         * the path finds every cycle in one pass per node: O(N) pointer steps, where the
         * restart-from-every-service version with a per-step scan of the path was O(N^3). */
        for (size_t i = 0; i < services_count; i++) {
            if (services[i] != nullptr) services[i]->walk_index = i;
        }

        enum { NODE_NEW = 0, NODE_ON_PATH = 1, NODE_DONE = 2 };
        _cleanup_free_ unsigned char *state = check_alloc(calloc(services_count, 1));
        _cleanup_free_ size_t *on_path_at = check_alloc(calloc(services_count, sizeof(size_t)));
        _cleanup_free_ size_t *path = check_alloc(calloc(services_count, sizeof(size_t)));

        for (size_t i = 0; i < services_count; i++) {
            if (state[i] != NODE_NEW) {
                continue;
            }

            size_t path_len = 0;
            size_t cur = i;
            while (true) {
                if (state[cur] == NODE_ON_PATH) {
                    /* A loop: print it from where it comes back round. */
                    size_t repeat = on_path_at[cur];
                    fprintf(stderr, "Found chain-to cycle:\n");
                    fprintf(stderr, "    %s", services[path[repeat]]->name);
                    for (size_t k = repeat + 1; k < path_len; k++) {
                        fprintf(stderr, " -> %s", services[path[k]]->name);
                    }
                    fprintf(stderr, " -> %s.\n", services[cur]->name);
                    errors_found = true;
                    break;
                }
                if (state[cur] == NODE_DONE) {
                    break;      /* the path runs into one already known to be cycle-free */
                }

                state[cur] = NODE_ON_PATH;
                on_path_at[cur] = path_len;
                path[path_len++] = cur;

                check_svc_t *svc = services[cur];
                if (svc->chain_to == nullptr || svc->chain_to[0] == '\0') {
                    break;
                }
                check_svc_t *next = find_svc(svc->chain_to);
                if (next == nullptr) {
                    break;      /* already reported by the loader if it matters */
                }
                cur = next->walk_index;
            }

            /* Everything on this path is cycle-free (a cycle would have broken out above). */
            for (size_t k = 0; k < path_len; k++) {
                state[path[k]] = NODE_DONE;
            }
            if (errors_found) {
                break;      /* report the first cycle, as before */
            }
        }
    }

    fprintf(stderr, "Secondary checks complete.\n");

    if (!errors_found) {
        printf("No problems found.\n");
    }
    else {
        printf("One or more errors/warnings issued.\n");
    }
    fflush(stdout);

    return errors_found ? EXIT_FAILURE : EXIT_SUCCESS;
}
