#ifndef SERVICE_CONSTANTS_H
#define SERVICE_CONSTANTS_H

#include <stdint.h>
#include <stdbool.h>

#include "control/control-datatypes.h"

/* Build-time feature toggles. For a Linux-only C23 build, enable cgroups and
 * capabilities by default; ioprio is optional. */
#ifndef SUPPORT_CGROUPS
#define SUPPORT_CGROUPS 1
#endif
#ifndef SUPPORT_CAPABILITIES
#define SUPPORT_CAPABILITIES 1
#endif
#ifndef SUPPORT_IOPRIO
#define SUPPORT_IOPRIO 1
#endif

/* Service states */
typedef enum service_state {
    SS_STOPPED,    /* service is not running. */
    SS_STARTING,   /* service is starting, and will start (or fail to start) in time. */
    SS_STARTED,    /* service is running, */
    SS_STOPPING    /* service script is stopping and will stop. */
} service_state_t;

/* Service types */
typedef enum service_type {
    ST_PLACEHOLDER,  /* Placeholder service, used for various reasons */
    ST_PROCESS,      /* Service runs as a process, and can be stopped by
                        sending the process a signal (usually SIGTERM) */
    ST_BGPROCESS,    /* Service runs as a process which "daemonizes" to run in the
                        "background". */
    ST_SCRIPTED,     /* Service requires an external command to start,
                        and a second command to stop */
    ST_INTERNAL,     /* Internal service, runs no external process */
    ST_TRIGGERED     /* Externally triggered service */
} service_type_t;

/* Service events */
typedef enum service_event {
    SEVT_STARTED,        /* Service was started (reached STARTED state) */
    SEVT_STOPPED,        /* Service was stopped (reached STOPPED state) */
    SEVT_FAILEDSTART,    /* Service failed to start (possibly due to dependency failing) */
    SEVT_STARTCANCELLED, /* Service was set to be started but a stop was requested */
    SEVT_STOPCANCELLED   /* Service was set to be stopped but a start was requested */
} service_event_t;

/* Shutdown types */
typedef enum shutdown_type {
    SDT_NONE,       /* No explicit shutdown */
    SDT_REMAIN,     /* Continue running with no services */
    SDT_HALT,       /* Halt system without powering down */
    SDT_POWEROFF,   /* Power off system */
    SDT_REBOOT,     /* Reboot system */
    SDT_SOFTREBOOT, /* Reboot dinit */
    SDT_KEXEC       /* Reboot with kexec (without firmware reinitialisation) */
} shutdown_type_t;

/* Reasons for why service stopped */
typedef enum stopped_reason {
    SRD_NORMAL,
    SRD_DEPRESTART, /* A hard dependency was restarted */

    /* Failures (including start failures) */
    SRD_DEPFAILED,  /* A dependency failed */
    SRD_FAILED,     /* Failed to start or after starting */
    SRD_EXECFAILED, /* failed to (re)start (couldn't launch process) */
    SRD_TIMEDOUT,   /* timed out when (re)starting */

    /* Non-failure unscheduled stop: */
    SRD_TERMINATED,       /* process terminated */
    SRD_TERMINATED_FAILED /* process terminated, considered failure */
} stopped_reason_t;

static inline bool did_finish(stopped_reason_t reason)
{
    return reason == SRD_TERMINATED;
}

/* Execution stage */
typedef enum exec_stage {
    ES_ARRANGE_FDS,
    ES_READ_ENV_FILE,
    ES_SET_NOTIFYFD_VAR,
    ES_SETUP_ACTIVATION_SOCKET,
    ES_SETUP_CONTROL_SOCKET,
    ES_CHDIR,
    ES_SETUP_STDINOUTERR,
    ES_ENTER_CGROUP,
    ES_SET_RLIMITS,
    ES_SET_UIDGID,
    ES_OPEN_LOGFILE, /* this is used instead of SETUP_STDINOUTERR if output is to logfile */
    ES_SET_CAPS,
    ES_SET_PRIO,

    /* values for future expansion: */
    ES_SPARE4, ES_SPARE5, ES_SPARE6, ES_SPARE7, ES_SPARE8,
    /* must be last: */
    ES_DO_EXEC
} exec_stage_t;

/* Strings describing the execution stages (failure points).
 * Index must match exec_stage_t value. */
static const char * const exec_stage_descriptions[] = {
    "arranging file descriptors",                    /* ARRANGE_FDS */
    "reading environment file",                      /* READ_ENV_FILE */
    "setting environment variable",                  /* SET_NOTIFYFD_VAR */
    "setting up activation socket",                  /* SETUP_ACTIVATION_SOCKET */
    "setting up control socket",                     /* SETUP_CONTROL_SOCKET */
    "changing directory",                            /* CHDIR */
    "setting up standard input/output descriptors",  /* SETUP_STDINOUTERR */
#if SUPPORT_CGROUPS
    "entering cgroup",                               /* ENTER_CGROUP */
#else
    "",                                              /* ENTER_CGROUP (placeholder) */
#endif
    "setting resource limits",                       /* SET_RLIMITS */
    "setting user/group ID",                         /* SET_UIDGID */
    "opening log file",                              /* OPEN_LOGFILE */
#if SUPPORT_CAPABILITIES
    "setting capabilities",                          /* SET_CAPS */
#else
    "",                                              /* SET_CAPS (placeholder) */
#endif
#if SUPPORT_IOPRIO
    "setting I/O priority",                          /* SET_PRIO */
#else
    "",                                              /* SET_PRIO (placeholder) */
#endif
    nullptr,                                         /* SPARE4 */
    nullptr,                                         /* SPARE5 */
    nullptr,                                         /* SPARE6 */
    nullptr,                                         /* SPARE7 */
    nullptr,                                         /* SPARE8 */
    "executing command"                              /* DO_EXEC */
};

_Static_assert(sizeof(exec_stage_descriptions) / sizeof(exec_stage_descriptions[0]) == ES_DO_EXEC + 1,
        "exec_stage_descriptions missing a stage description");

typedef enum dependency_type {
    DT_REGULAR,
    DT_SOFT,        /* dependency starts in parallel, failure/stop does not affect dependent */
    DT_WAITS_FOR,   /* as for SOFT, but dependent waits until dependency starts/fails before starting */
    DT_MILESTONE,   /* dependency must start successfully, but once started the dependency becomes soft */
    DT_BEFORE,      /* "before" ordering constraint (specified via the "to" service) */
    DT_AFTER,       /* "after" ordering constraint (specified via the "from" service) */
    DT_PREPARED_BY  /* as for REGULAR, but dependency must restart if dependent does */
} dependency_type_t;

typedef enum log_type_id {
    LT_NONE,    /* discard all output */
    LT_LOGFILE, /* log to a file */
    LT_BUFFER,  /* log to a buffer in memory */
    LT_PIPE     /* pipe to another process (service) */
} log_type_id_t;

typedef enum auto_restart_mode {
    ARM_NEVER,      /* Never automatically restart */
    ARM_ALWAYS,     /* Always restart */
    ARM_ON_FAILURE  /* Only restart when service fails (according to failure conditions for service) */
} auto_restart_mode_t;

typedef uint8_t failure_conditions_t;
enum failure_conditions {
    FC_NONE = 0,               /* Nothing is considered failure (except dependency failure) */
    FC_PROCESS_ERR = 1,        /* Process terminates with an error condition or fails to restart */
    FC_PROCESS_TERMINATES = 2  /* Process terminates (at all) */
};

static inline failure_conditions_t fc_or(failure_conditions_t a, failure_conditions_t b)
{
    return (failure_conditions_t)(a | b);
}

static inline failure_conditions_t fc_or_assign(failure_conditions_t *a, failure_conditions_t b)
{
    *a = (failure_conditions_t)(*a | b);
    return *a;
}

static inline failure_conditions_t fc_and(failure_conditions_t a, failure_conditions_t b)
{
    return (failure_conditions_t)(a & b);
}

/* Service set type identifiers */
enum {
    SSET_TYPE_NONE = 0,
    SSET_TYPE_DIRLOAD = 1
};

#endif
