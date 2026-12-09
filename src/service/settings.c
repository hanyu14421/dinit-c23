/* settings.c - Service setting name/attribute table.
 *
 *  SPDX-License-Identifier: Apache-2.0
 *  Copyright (c) 2017-2024 The dinit authors.
 *  Converted to C23 for the dinit-c23 project.
 */

#include <stddef.h>
#include "service/dinit-settings.h"

setting_details_t all_settings[] = {
    { DINIT_SETTING_TYPE,                 SETTING_TYPE,                 false, true,  false },
    { DINIT_SETTING_COMMAND,              SETTING_COMMAND,              false, true,  true  },
    { DINIT_SETTING_WORKING_DIR,          SETTING_WORKING_DIR,          false, true,  false },
    { DINIT_SETTING_ENV_FILE,             SETTING_ENV_FILE,             false, true,  false },
    { DINIT_SETTING_SOCKET_LISTEN,        SETTING_SOCKET_LISTEN,        false, true,  false },
    { DINIT_SETTING_SOCKET_PERMISSIONS,   SETTING_SOCKET_PERMISSIONS,   false, true,  false },
    { DINIT_SETTING_SOCKET_UID,           SETTING_SOCKET_UID,           false, true,  false },
    { DINIT_SETTING_SOCKET_GID,           SETTING_SOCKET_GID,           false, true,  false },
    { DINIT_SETTING_STOP_COMMAND,         SETTING_STOP_COMMAND,         false, true,  true  },
    { DINIT_SETTING_PID_FILE,             SETTING_PID_FILE,             false, true,  false },
    { DINIT_SETTING_DEPENDS_ON,           SETTING_DEPENDS_ON,           true,  false, false },
    { DINIT_SETTING_DEPENDS_MS,           SETTING_DEPENDS_MS,           true,  false, false },
    { DINIT_SETTING_WAITS_FOR,            SETTING_WAITS_FOR,            true,  false, false },
    { DINIT_SETTING_WAITS_FOR_D,          SETTING_WAITS_FOR_D,          true,  false, false },
    { DINIT_SETTING_DEPENDS_ON_D,         SETTING_DEPENDS_ON_D,         true,  false, false },
    { DINIT_SETTING_DEPENDS_MS_D,         SETTING_DEPENDS_MS_D,         true,  false, false },
    { DINIT_SETTING_AFTER,                SETTING_AFTER,                true,  false, false },
    { DINIT_SETTING_BEFORE,               SETTING_BEFORE,               true,  false, false },
    { DINIT_SETTING_PREPARED_BY,          SETTING_PREPARED_BY,          true,  false, false },
    { DINIT_SETTING_LOGFILE,              SETTING_LOGFILE,              false, true,  false },
    { DINIT_SETTING_LOGFILE_PERMISSIONS,  SETTING_LOGFILE_PERMISSIONS,  false, true,  false },
    { DINIT_SETTING_LOGFILE_UID,          SETTING_LOGFILE_UID,          false, true,  false },
    { DINIT_SETTING_LOGFILE_GID,          SETTING_LOGFILE_GID,          false, true,  false },
    { DINIT_SETTING_LOG_TYPE,             SETTING_LOG_TYPE,             false, true,  false },
    { DINIT_SETTING_LOG_BUFFER_SIZE,      SETTING_LOG_BUFFER_SIZE,      false, true,  false },
    { DINIT_SETTING_CONSUMER_OF,          SETTING_CONSUMER_OF,          false, true,  false },
    { DINIT_SETTING_RESTART,              SETTING_RESTART,              false, true,  false },
    { DINIT_SETTING_FAILURE_CONDITIONS,   SETTING_FAILURE_CONDITIONS,   false, true,  false },
    { DINIT_SETTING_SMOOTH_RECOVERY,      SETTING_SMOOTH_RECOVERY,      false, true,  false },
    { DINIT_SETTING_OPTIONS,              SETTING_OPTIONS,              true,  true,  false },
    { DINIT_SETTING_LOAD_OPTIONS,         SETTING_LOAD_OPTIONS,         true,  true,  false },
    { DINIT_SETTING_TERM_SIGNAL,          SETTING_TERM_SIGNAL,          false, true,  false },
    { DINIT_SETTING_TERMSIGNAL,           SETTING_TERMSIGNAL,           false, true,  false },
    { DINIT_SETTING_RESTART_LIMIT_INTERVAL, SETTING_RESTART_LIMIT_INTERVAL, false, true, false },
    { DINIT_SETTING_RESTART_DELAY,        SETTING_RESTART_DELAY,        false, true,  false },
    { DINIT_SETTING_RESTART_LIMIT_COUNT,  SETTING_RESTART_LIMIT_COUNT,  false, true,  false },
    { DINIT_SETTING_STOP_TIMEOUT,         SETTING_STOP_TIMEOUT,         false, true,  false },
    { DINIT_SETTING_START_TIMEOUT,        SETTING_START_TIMEOUT,        false, true,  false },
    { DINIT_SETTING_RUN_AS,               SETTING_RUN_AS,               false, true,  false },
    { DINIT_SETTING_CHAIN_TO,             SETTING_CHAIN_TO,             false, true,  false },
    { DINIT_SETTING_READY_NOTIFICATION,   SETTING_READY_NOTIFICATION,   false, true,  false },
    { DINIT_SETTING_INITTAB_ID,           SETTING_INITTAB_ID,           false, true,  false },
    { DINIT_SETTING_INITTAB_LINE,         SETTING_INITTAB_LINE,         false, true,  false },
    { DINIT_SETTING_NICE,                 SETTING_NICE,                 false, true,  false },
    { DINIT_SETTING_RLIMIT_NOFILE,        SETTING_RLIMIT_NOFILE,        false, true,  false },
    { DINIT_SETTING_RLIMIT_CORE,          SETTING_RLIMIT_CORE,          false, true,  false },
    { DINIT_SETTING_RLIMIT_DATA,          SETTING_RLIMIT_DATA,          false, true,  false },
    { DINIT_SETTING_RLIMIT_ADDRSPACE,     SETTING_RLIMIT_ADDRSPACE,     false, true,  false },
#if SUPPORT_CGROUPS
    { DINIT_SETTING_RUN_IN_CGROUP,        SETTING_RUN_IN_CGROUP,        false, true,  false },
#endif
#if SUPPORT_CAPABILITIES
    { DINIT_SETTING_CAPABILITIES,         SETTING_CAPABILITIES,         false, true,  true  },
    { DINIT_SETTING_SECUREBITS,           SETTING_SECUREBITS,           false, true,  true  },
#endif
#if SUPPORT_IOPRIO
    { DINIT_SETTING_IOPRIO,               SETTING_IOPRIO,               false, true,  false },
#endif
#if SUPPORT_OOM_ADJ
    { DINIT_SETTING_OOM_SCORE_ADJ,        SETTING_OOM_SCORE_ADJ,        false, true,  false },
#endif
    { nullptr,                            SETTING_LAST,                 false, false, false }
};

_Static_assert((sizeof(all_settings) / sizeof(all_settings[0])) == (size_t)SETTING_LAST + 1,
        "SETTING_LAST doesn't match the size of all_settings[]");
