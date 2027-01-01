/* settings.c - Service setting name/attribute table.
 *
 *  SPDX-License-Identifier: 0BSD
 *  Copyright (c) 2026 hanyu14421.
 */

#include <stddef.h>
#include <string.h>
#include "service/dinit-settings.h"

setting_details_t all_settings[] = {
    { DINIT_SETTING_TYPE,                 SETTING_TYPE,                 false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_COMMAND,              SETTING_COMMAND,              false, true,  true, SV_NONE, false, false },
    { DINIT_SETTING_WORKING_DIR,          SETTING_WORKING_DIR,          false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_ENV_FILE,             SETTING_ENV_FILE,             false, true,  false, SV_NONE,
      .pre_load_subst = true, .env_pre_pass = true },
    { DINIT_SETTING_SOCKET_LISTEN,        SETTING_SOCKET_LISTEN,        false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_SOCKET_PERMISSIONS,   SETTING_SOCKET_PERMISSIONS,   false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_SOCKET_UID,           SETTING_SOCKET_UID,           false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_SOCKET_GID,           SETTING_SOCKET_GID,           false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_STOP_COMMAND,         SETTING_STOP_COMMAND,         false, true,  true, SV_NONE, false, false },
    { DINIT_SETTING_PID_FILE,             SETTING_PID_FILE,             false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_DEPENDS_ON,           SETTING_DEPENDS_ON,           true,  false, false, SV_DEP_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_DEPENDS_MS,           SETTING_DEPENDS_MS,           true,  false, false, SV_DEP_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_WAITS_FOR,            SETTING_WAITS_FOR,            true,  false, false, SV_DEP_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_WAITS_FOR_D,          SETTING_WAITS_FOR_D,          true,  false, false, SV_NONE,
      .pre_load_subst = true },
    { DINIT_SETTING_DEPENDS_ON_D,         SETTING_DEPENDS_ON_D,         true,  false, false, SV_NONE,
      .pre_load_subst = true },
    { DINIT_SETTING_DEPENDS_MS_D,         SETTING_DEPENDS_MS_D,         true,  false, false, SV_NONE,
      .pre_load_subst = true },
    { DINIT_SETTING_AFTER,                SETTING_AFTER,                true,  false, false, SV_SERVICE_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_BEFORE,               SETTING_BEFORE,               true,  false, false, SV_SERVICE_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_PREPARED_BY,          SETTING_PREPARED_BY,          true,  false, false, SV_DEP_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_LOGFILE,              SETTING_LOGFILE,              false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_LOGFILE_PERMISSIONS,  SETTING_LOGFILE_PERMISSIONS,  false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_LOGFILE_UID,          SETTING_LOGFILE_UID,          false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_LOGFILE_GID,          SETTING_LOGFILE_GID,          false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_LOG_TYPE,             SETTING_LOG_TYPE,             false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_LOG_BUFFER_SIZE,      SETTING_LOG_BUFFER_SIZE,      false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_CONSUMER_OF,          SETTING_CONSUMER_OF,          false, true,  false, SV_SERVICE_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_RESTART,              SETTING_RESTART,              false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_FAILURE_CONDITIONS,   SETTING_FAILURE_CONDITIONS,   false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_SMOOTH_RECOVERY,      SETTING_SMOOTH_RECOVERY,      false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_OPTIONS,              SETTING_OPTIONS,              true,  true,  false, SV_NONE, false, false },
    { DINIT_SETTING_LOAD_OPTIONS,         SETTING_LOAD_OPTIONS,         true,  true,  false, SV_NONE,
      .env_pre_pass = true },
    { DINIT_SETTING_TERM_SIGNAL,          SETTING_TERM_SIGNAL,          false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_TERMSIGNAL,           SETTING_TERMSIGNAL,           false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RESTART_LIMIT_INTERVAL, SETTING_RESTART_LIMIT_INTERVAL, false, true, false, SV_NONE, false, false },
    { DINIT_SETTING_RESTART_DELAY,        SETTING_RESTART_DELAY,        false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RESTART_LIMIT_COUNT,  SETTING_RESTART_LIMIT_COUNT,  false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_STOP_TIMEOUT,         SETTING_STOP_TIMEOUT,         false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_START_TIMEOUT,        SETTING_START_TIMEOUT,        false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RUN_AS,               SETTING_RUN_AS,               false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_CHAIN_TO,             SETTING_CHAIN_TO,             false, true,  false, SV_CHAIN_TO_NAME,
      .pre_load_subst = true },
    { DINIT_SETTING_READY_NOTIFICATION,   SETTING_READY_NOTIFICATION,   false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_INITTAB_ID,           SETTING_INITTAB_ID,           false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_INITTAB_LINE,         SETTING_INITTAB_LINE,         false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_NICE,                 SETTING_NICE,                 false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RLIMIT_NOFILE,        SETTING_RLIMIT_NOFILE,        false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RLIMIT_CORE,          SETTING_RLIMIT_CORE,          false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RLIMIT_DATA,          SETTING_RLIMIT_DATA,          false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RLIMIT_ADDRSPACE,     SETTING_RLIMIT_ADDRSPACE,     false, true,  false, SV_NONE, false, false },
#if SUPPORT_CGROUPS
    { DINIT_SETTING_RUN_IN_CGROUP,        SETTING_RUN_IN_CGROUP,        false, true,  false, SV_NONE, false, false },
#endif
#if SUPPORT_CAPABILITIES
    { DINIT_SETTING_CAPABILITIES,         SETTING_CAPABILITIES,         false, true,  true, SV_NONE, false, false },
    { DINIT_SETTING_SECUREBITS,           SETTING_SECUREBITS,           false, true,  true, SV_NONE, false, false },
#endif
#if SUPPORT_IOPRIO
    { DINIT_SETTING_IOPRIO,               SETTING_IOPRIO,               false, true,  false, SV_NONE, false, false },
#endif
#if SUPPORT_OOM_ADJ
    { DINIT_SETTING_OOM_SCORE_ADJ,        SETTING_OOM_SCORE_ADJ,        false, true,  false, SV_NONE, false, false },
#endif
    /* This port's own setting, with no upstream equivalent. It is in the table rather
     * than only in the dispatch code, so '+=' is rejected for it the same way it is for
     * every other non-accumulating setting (upstream reports "unknown setting: 'run-once'"
     * here, because upstream has no such setting at all). */
    { DINIT_SETTING_RUN_ONCE,             SETTING_RUN_ONCE,             false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RESTART_INTERVAL,     SETTING_RESTART_INTERVAL,     false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_MAX_RESTARTS,         SETTING_MAX_RESTARTS,         false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_RUN_AS_GROUP,         SETTING_RUN_AS_GROUP,         false, true,  false, SV_NONE, false, false },
    { DINIT_SETTING_READY_NOTIFICATION_FD, SETTING_READY_NOTIFICATION_FD, false, true, false, SV_NONE, false, false },
    { DINIT_SETTING_READY_NOTIFICATION_VAR, SETTING_READY_NOTIFICATION_VAR, false, true, false, SV_NONE, false, false },
    { nullptr,                           SETTING_LAST,                 false, false, false, SV_NONE, false, false }
};

_Static_assert((sizeof(all_settings) / sizeof(all_settings[0])) == (size_t)SETTING_LAST + 1,
        "SETTING_LAST doesn't match the size of all_settings[]");

/* Linear scan: the table is ~60 entries and a service description is parsed once at
 * load time, so this is not worth a hash. It is the only place a setting name is
 * turned into an id. */
const setting_details_t *lookup_setting(const char *name)
{
    if (name == nullptr) return nullptr;
    for (size_t i = 0; all_settings[i].setting_str != nullptr; i++) {
        if (strcmp(name, all_settings[i].setting_str) == 0) return &all_settings[i];
    }
    return nullptr;
}
