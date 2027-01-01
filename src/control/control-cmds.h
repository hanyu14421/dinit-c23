/*
 * Dinit control command packet types.
 */
#ifndef DINIT_CONTROL_CMDS_H_INCLUDED
#define DINIT_CONTROL_CMDS_H_INCLUDED 1

#include "control/control-datatypes.h"

/* Control protocol versions:
 * 1 - dinit 0.16 and prior
 * 2 - dinit 0.17 (adds SETTRIGGER, CATLOG, SIGNAL)
 * 3 - dinit 0.17.1 (adds QUERYSERVICEDSCDIR)
 * 4 - dinit 0.18.0 (adds CLOSEHANDLE, GETALLENV)
 * 5 - dinit 0.19.1
 * 6 - dinit 0.21.0
 * 7 - dinit 0.23.0
 */
#define DINIT_CP_VERSION 7

/* Requests */
typedef enum dc23_cp_cmd {
    CP_CMD_QUERYVERSION = 0,
    CP_CMD_FINDSERVICE = 1,
    CP_CMD_LOADSERVICE = 2,
    CP_CMD_STARTSERVICE = 3,
    CP_CMD_STOPSERVICE = 4,
    CP_CMD_WAKESERVICE = 5,
    CP_CMD_RELEASESERVICE = 6,
    CP_CMD_UNPINSERVICE = 7,
    CP_CMD_LISTSERVICES = 8,
    CP_CMD_UNLOADSERVICE = 9,
    CP_CMD_SHUTDOWN = 10,
    CP_CMD_ADD_DEP = 11,
    CP_CMD_REM_DEP = 12,
    CP_CMD_QUERY_LOAD_MECH = 13,
    CP_CMD_ENABLESERVICE = 14,
    CP_CMD_QUERYSERVICENAME = 15,
    CP_CMD_RELOADSERVICE = 16,
    CP_CMD_SETENV = 17,
    CP_CMD_SERVICESTATUS = 18,
    CP_CMD_SETTRIGGER = 19,
    CP_CMD_CATLOG = 20,
    CP_CMD_SIGNAL = 21,
    CP_CMD_QUERYSERVICEDSCDIR = 22,
    CP_CMD_CLOSEHANDLE = 23,
    CP_CMD_GETALLENV = 24,
    CP_CMD_LISTSERVICES5 = 25,
    CP_CMD_SERVICESTATUS5 = 26,
    CP_CMD_LISTENENV = 27,
    CP_CMD_SERVICESTATUS6 = 28,
    CP_CMD_ENABLE_SERVICE_V7 = 29,
    CP_CMD_REM_DEP_V7 = 30
} dc23_cp_cmd_t;

/* Replies */
typedef enum dc23_cp_rply {
    CP_RPLY_ACK = 50,
    CP_RPLY_NAK = 51,
    CP_RPLY_BADREQ = 52,
    CP_RPLY_OOM = 53,
    CP_RPLY_SERVICELOADERR = 54,
    CP_RPLY_SERVICEOOM = 55,
    CP_RPLY_CPVERSION = 58,
    CP_RPLY_SERVICERECORD = 59,
    CP_RPLY_NOSERVICE = 60,
    CP_RPLY_ALREADYSS = 61,
    CP_RPLY_SVCINFO = 62,
    CP_RPLY_LISTDONE = 63,
    CP_RPLY_LOADER_MECH = 64,
    CP_RPLY_DEPENDENTS = 65,
    CP_RPLY_SERVICENAME = 66,
    CP_RPLY_PINNEDSTOPPED = 67,
    CP_RPLY_PINNEDSTARTED = 68,
    CP_RPLY_SHUTTINGDOWN = 69,
    CP_RPLY_SERVICESTATUS = 70,
    CP_RPLY_SERVICE_DESC_ERR = 71,
    CP_RPLY_SERVICE_LOAD_ERR = 72,
    CP_RPLY_SERVICE_LOG = 73,
    CP_RPLY_SIGNAL_NOPID = 74,
    CP_RPLY_SIGNAL_BADSIG = 75,
    CP_RPLY_SIGNAL_KILLERR = 76,
    CP_RPLY_SVCDSCDIR = 77,
    CP_RPLY_ALLENV = 78,
    CP_RPLY_PREACK = 79
} dc23_cp_rply_t;

/* Information (out-of-band) */
typedef enum dc23_cp_info {
    CP_INFO_SERVICEEVENT = 100,
    CP_INFO_SERVICEEVENT5 = 101,
    CP_INFO_ENVEVENT = 102
} dc23_cp_info_t;

static inline bool cp_cmd_is_info(unsigned char cmd)
{
    /* Note: the packet type arrives as a plain (possibly negative) char in upstream, so a byte
     * such as 0xff is not an info packet there - it falls through to "invalid command". */
    return cmd >= CP_INFO_SERVICEEVENT && cmd <= CP_INFO_ENVEVENT;
}

#endif
