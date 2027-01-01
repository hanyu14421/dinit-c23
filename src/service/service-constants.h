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
typedef enum dc23_unit_state {
    SS_STOPPED,    /* service is not running. */
    SS_STARTING,   /* startup in progress; whether it ends in started or failed is not decided yet */
    SS_STARTED,    /* service is running, */
    SS_STOPPING    /* stopping: teardown is under way and completion is pending */
} dc23_unit_state_t;

/* Service types */
typedef enum dc23_unit_type {
    ST_PLACEHOLDER,  /* stand-in record kept for ordering or reference purposes */
    ST_PROCESS,      /* Service runs as a process, and can be stopped by
                        sending the process a signal (usually SIGTERM) */
    ST_BGPROCESS,    /* process detaches and keeps running in the background */
    ST_SCRIPTED,     /* Service requires an external command to start,
                        and a second command to stop */
    ST_INTERNAL,     /* managed entirely inside the daemon, no child process */
    ST_TRIGGERED     /* Externally triggered service */
} dc23_unit_type_t;

/* Service events */
typedef enum dc23_unit_note {
    SEVT_STARTED,        /* transition into the running state completed */
    SEVT_STOPPED,        /* transition into the inactive state completed */
    SEVT_FAILEDSTART,    /* never reached running state; a dependency may be the cause */
    SEVT_STARTCANCELLED, /* start requested, then cancelled by a stop before it settled */
    SEVT_STOPCANCELLED   /* stop requested, then reversed by a start before it settled */
} dc23_unit_note_t;

/* Shutdown types */
typedef enum dc23_halt_type {
    SDT_NONE,       /* No explicit shutdown */
    SDT_REMAIN,     /* Continue running with no services */
    SDT_HALT,       /* Halt system without powering down */
    SDT_POWEROFF,   /* Power off system */
    SDT_REBOOT,     /* Reboot system */
    SDT_SOFTREBOOT, /* Reboot dinit */
    SDT_KEXEC       /* hand the reboot to kexec, skipping firmware init */
} dc23_halt_type_t;

/* Reasons for why service stopped */
typedef enum stopped_reason {
    SRD_NORMAL,
    SRD_DEPRESTART, /* A hard dependency was restarted */

    /* Failures (including start failures) */
    SRD_DEPFAILED,  /* A dependency failed */
    SRD_FAILED,     /* start failed, or a running process later failed */
    SRD_EXECFAILED, /* launch failed, so neither the first start nor a restart happened */
    SRD_TIMEDOUT,   /* timed out when (re)starting */

    /* Non-failure unscheduled stop: */
    SRD_TERMINATED,       /* process terminated */
    SRD_TERMINATED_FAILED /* process terminated, considered failure */
} dc23_halted_reason_t;

static inline bool dc23_did_finish(dc23_halted_reason_t reason)
{
    return reason == SRD_TERMINATED;
}

/* Execution stage */
typedef enum dc23_exec_stage {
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
    ES_OPEN_LOGFILE, /* log goes to a file, so stdio is wired differently from the console case */
    ES_SET_CAPS,
    ES_SET_PRIO,

    /* values for future expansion: */
    ES_SPARE4, ES_SPARE5, ES_SPARE6, ES_SPARE7, ES_SPARE8,
    /* must be last: */
    ES_DO_EXEC
} exec_stage_t;

/* Strings describing the execution stages (failure points).
 * Index must match exec_stage_t value. */
static const char * const dc23_exec_stage_descriptions[] = {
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

_Static_assert(sizeof(dc23_exec_stage_descriptions) / sizeof(dc23_exec_stage_descriptions[0]) == ES_DO_EXEC + 1,
        "exec_stage_descriptions missing a stage description");

typedef enum dc23_prereq_kind {
    DT_REGULAR,
    DT_SOFT,        /* runs alongside the dependency; its failure or stop is not propagated */
    DT_WAITS_FOR,   /* like a soft dependency, but the dependent holds until the outcome is known */
    DT_MILESTONE,   /* must succeed once; after that the link behaves softly */
    DT_BEFORE,      /* ordering only: this service runs before the named one */
    DT_AFTER,       /* ordering only: this service runs after the named one */
    DT_PREPARED_BY  /* hard dependency, and it is restarted whenever the dependent restarts */
} dependency_type_t;

typedef enum dc23_log_type_id {
    LT_NONE,    /* discard all output */
    LT_LOGFILE, /* log to a file */
    LT_BUFFER,  /* keep output in an in-memory buffer */
    LT_PIPE     /* pipe to another process (service) */
} log_type_id_t;

/* Why a start is happening. This replaces the former in_auto_restart /
 * in_user_restart boolean pair: the three cases are mutually exclusive, and
 * carrying them as one value makes that explicit. The kind is meaningful for
 * the STOPPING -> STARTING transition, where it records that the start is a
 * restart rather than a fresh request. */
typedef enum service_start_kind {
    SVC_START_NORMAL = 0,     /* fresh start, requested by a user or a dependency */
    SVC_START_AUTO_RESTART,   /* the service exited by itself and is being restarted */
    SVC_START_USER_RESTART,   /* a restart was requested explicitly */
} service_start_kind_t;

typedef enum dc23_auto_reboot_mode {
    ARM_NEVER,      /* Never automatically restart */
    ARM_ALWAYS,     /* Always restart */
    ARM_ON_FAILURE  /* restart on failure only, as classified by failure-conditions */
} auto_restart_mode_t;

typedef uint8_t dc23_fault_conditions_t;
enum dc23_fault_conditions {
    FC_NONE = 0,               /* no failure condition enabled (dependencies still count) */
    FC_PROCESS_ERR = 1,        /* process exited badly, or the restart itself failed */
    FC_PROCESS_TERMINATES = 2  /* Process terminates (at all) */
};

static inline dc23_fault_conditions_t fc_or(dc23_fault_conditions_t a, dc23_fault_conditions_t b)
{
    return (dc23_fault_conditions_t)(a | b);
}

static inline dc23_fault_conditions_t fc_or_assign(dc23_fault_conditions_t *a, dc23_fault_conditions_t b)
{
    *a = (dc23_fault_conditions_t)(*a | b);
    return *a;
}

static inline dc23_fault_conditions_t fc_and(dc23_fault_conditions_t a, dc23_fault_conditions_t b)
{
    return (dc23_fault_conditions_t)(a & b);
}

/* Service set type identifiers */
enum {
    SSET_TYPE_NONE = 0,
    SSET_TYPE_DIRLOAD = 1
};

#endif
