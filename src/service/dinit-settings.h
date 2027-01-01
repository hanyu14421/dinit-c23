/*
 * Service settings definitions/declarations.
 */
#ifndef DINIT_SETTINGS_H
#define DINIT_SETTINGS_H 1

#include <stdbool.h>

#include "mconfig.h"

/* Authoritative setting name strings. Use these constants instead of literals. */
#define DINIT_SETTING_TYPE                "type"
#define DINIT_SETTING_COMMAND             "command"
#define DINIT_SETTING_WORKING_DIR         "working-dir"
#define DINIT_SETTING_ENV_FILE            "env-file"
#define DINIT_SETTING_SOCKET_LISTEN       "socket-listen"
#define DINIT_SETTING_SOCKET_PERMISSIONS  "socket-permissions"
#define DINIT_SETTING_SOCKET_UID          "socket-uid"
#define DINIT_SETTING_SOCKET_GID          "socket-gid"
#define DINIT_SETTING_STOP_COMMAND        "stop-command"
#define DINIT_SETTING_PID_FILE            "pid-file"
#define DINIT_SETTING_DEPENDS_ON          "depends-on"
#define DINIT_SETTING_DEPENDS_MS          "depends-ms"
#define DINIT_SETTING_WAITS_FOR           "waits-for"
#define DINIT_SETTING_WAITS_FOR_D         "waits-for.d"
#define DINIT_SETTING_DEPENDS_ON_D        "depends-on.d"
#define DINIT_SETTING_DEPENDS_MS_D        "depends-ms.d"
#define DINIT_SETTING_AFTER               "after"
#define DINIT_SETTING_BEFORE              "before"
#define DINIT_SETTING_PREPARED_BY         "prepared-by"
#define DINIT_SETTING_LOGFILE             "logfile"
#define DINIT_SETTING_LOGFILE_PERMISSIONS "logfile-permissions"
#define DINIT_SETTING_LOGFILE_UID         "logfile-uid"
#define DINIT_SETTING_LOGFILE_GID         "logfile-gid"
#define DINIT_SETTING_LOG_TYPE            "log-type"
#define DINIT_SETTING_LOG_BUFFER_SIZE     "log-buffer-size"
#define DINIT_SETTING_CONSUMER_OF         "consumer-of"
#define DINIT_SETTING_RESTART             "restart"
#define DINIT_SETTING_FAILURE_CONDITIONS  "failure-conditions"
#define DINIT_SETTING_SMOOTH_RECOVERY     "smooth-recovery"
#define DINIT_SETTING_OPTIONS             "options"
#define DINIT_SETTING_LOAD_OPTIONS        "load-options"
#define DINIT_SETTING_TERM_SIGNAL         "term-signal"
#define DINIT_SETTING_TERMSIGNAL          "termsignal" /* deprecated */
#define DINIT_SETTING_RESTART_LIMIT_INTERVAL "restart-limit-interval"
#define DINIT_SETTING_RESTART_DELAY          "restart-delay"
#define DINIT_SETTING_RESTART_LIMIT_COUNT    "restart-limit-count"

/* Spellings the port has always accepted; not in upstream's table. Keeping them in
 * all_settings[] is what makes them visible to the parser, to the '+=' check and to
 * dinit-check, instead of being handled by a comparison buried in the dispatch code. */
#define DINIT_SETTING_STOP_TIMEOUT           "stop-timeout"
#define DINIT_SETTING_START_TIMEOUT          "start-timeout"
#define DINIT_SETTING_RUN_AS                 "run-as"
#define DINIT_SETTING_CHAIN_TO               "chain-to"
#define DINIT_SETTING_READY_NOTIFICATION     "ready-notification"
#define DINIT_SETTING_INITTAB_ID             "inittab-id"
#define DINIT_SETTING_INITTAB_LINE           "inittab-line"
#define DINIT_SETTING_RLIMIT_NOFILE          "rlimit-nofile"
#define DINIT_SETTING_RLIMIT_CORE            "rlimit-core"
#define DINIT_SETTING_RLIMIT_DATA            "rlimit-data"
#define DINIT_SETTING_RLIMIT_ADDRSPACE       "rlimit-addrspace"
#define DINIT_SETTING_NICE                   "nice"

#if SUPPORT_CGROUPS
#define DINIT_SETTING_RUN_IN_CGROUP          "run-in-cgroup"
#endif

#if SUPPORT_CAPABILITIES
#define DINIT_SETTING_CAPABILITIES           "capabilities"
#define DINIT_SETTING_SECUREBITS             "securebits"
#endif

#if SUPPORT_IOPRIO
#define DINIT_SETTING_IOPRIO                 "ioprio"
#endif

#if SUPPORT_OOM_ADJ
#define DINIT_SETTING_OOM_SCORE_ADJ          "oom-score-adj"
#endif

typedef enum setting_id {
    SETTING_TYPE, SETTING_COMMAND, SETTING_WORKING_DIR, SETTING_ENV_FILE, SETTING_SOCKET_LISTEN,
    SETTING_SOCKET_PERMISSIONS, SETTING_SOCKET_UID, SETTING_SOCKET_GID, SETTING_STOP_COMMAND,
    SETTING_PID_FILE, SETTING_DEPENDS_ON, SETTING_DEPENDS_MS, SETTING_WAITS_FOR, SETTING_WAITS_FOR_D,
    SETTING_DEPENDS_ON_D, SETTING_DEPENDS_MS_D, SETTING_AFTER, SETTING_BEFORE, SETTING_PREPARED_BY,
    SETTING_LOGFILE, SETTING_LOGFILE_PERMISSIONS, SETTING_LOGFILE_UID, SETTING_LOGFILE_GID,
    SETTING_LOG_TYPE, SETTING_LOG_BUFFER_SIZE, SETTING_CONSUMER_OF, SETTING_RESTART,
    SETTING_FAILURE_CONDITIONS, SETTING_SMOOTH_RECOVERY, SETTING_OPTIONS, SETTING_LOAD_OPTIONS,
    SETTING_TERM_SIGNAL, SETTING_TERMSIGNAL /* deprecated */,
    SETTING_RESTART_LIMIT_INTERVAL, SETTING_RESTART_DELAY, SETTING_RESTART_LIMIT_COUNT,
    SETTING_STOP_TIMEOUT, SETTING_START_TIMEOUT, SETTING_RUN_AS, SETTING_CHAIN_TO,
    SETTING_READY_NOTIFICATION, SETTING_INITTAB_ID, SETTING_INITTAB_LINE, SETTING_NICE,
    SETTING_RLIMIT_NOFILE, SETTING_RLIMIT_CORE, SETTING_RLIMIT_DATA, SETTING_RLIMIT_ADDRSPACE,
#if SUPPORT_CGROUPS
    SETTING_RUN_IN_CGROUP,
#endif
#if SUPPORT_CAPABILITIES
    SETTING_CAPABILITIES, SETTING_SECUREBITS,
#endif
#if SUPPORT_IOPRIO
    SETTING_IOPRIO,
#endif
#if SUPPORT_OOM_ADJ
    SETTING_OOM_SCORE_ADJ,
#endif
    SETTING_LAST
} setting_id_t;

/* What kind of service name a setting carries, if any. The parser validates the
 * value against this before the setting is applied, so that "this is a name that
 * will be resolved to another service" is a property of the table entry rather
 * than a check someone has to remember to write in the case body. That is how
 * `depends-on` came to be validated while `after`, `before`, `consumer-of` and
 * `chain-to` were not: four identical checks, written four times, three of them
 * forgotten.
 *
 * The three non-dep kinds differ only in the wording of the diagnostic, which
 * upstream also treats as three separate messages. */
typedef enum setting_name_kind {
    SV_NONE = 0,        /* value is not a service name */
    SV_SERVICE_NAME,    /* after / before / consumer-of: "invalid service name" */
    SV_CHAIN_TO_NAME,   /* chain-to: "invalid chain-to service name" */
    SV_DEP_NAME         /* depends-on / depends-ms / waits-for / prepared-by */
} setting_name_kind_t;

typedef struct setting_details {
    const char *setting_str; /* NULL marks a blank/unused table slot */
    setting_id_t setting_id;
    bool supp_colon : 1;
    bool supp_assign : 1;
    bool supp_plus_assign : 1;
    unsigned name_kind : 2; /* setting_name_kind_t */
    /* Two properties of the environment handling, kept here rather than in the switch bodies
     * so that "a setting that can change the substitution environment" is one fact in one
     * place. Missing one of them is otherwise silent: the loader simply substitutes with an
     * environment the description asked for and did not get.
     *
     *   env_pre_pass:   the env-only pre-pass must handle this setting (it is one of the ways
     *                   a description selects its own substitution environment). A settings
     *                   table entry with this bit must also be spelled out in the pre-pass
     *                   scanner's needle list -- tests/unit/load-env-prepass-tests.c checks
     *                   that, so a new entry cannot silently miss it.
     *   pre_load_subst: the value is substituted from the daemon environment while the
     *                   description is read, before any env-file is consulted. Upstream does
     *                   this for dependency names, '@include' paths and the env-file path. */
    bool env_pre_pass : 1;
    bool pre_load_subst : 1;
    /*   value_subst:    the value is run through $VAR substitution at all. Upstream resolves
     *                   variables in exactly six settings -- the five paths it opens or chdir's
     *                   to (socket-listen, logfile, working-dir, pid-file) plus the two commands
     *                   (command, stop-command) -- and nowhere else. A '$' in any other value is
     *                   an ordinary character: `term-signal = $` must be diagnosed as an unknown
     *                   signal, not as a substitution error, and a description that stores a
     *                   shell fragment in such a setting must survive being loaded. */
    bool value_subst : 1;
} setting_details_t;

extern setting_details_t all_settings[];

/* Resolve a setting name to its entry, or NULL when the name is not a setting at
 * all. Every consumer (the parser, the '+=' check, dinit-check) goes through this,
 * so "known name" and "handled name" cannot drift apart. */
const setting_details_t *lookup_setting(const char *name);

#endif
