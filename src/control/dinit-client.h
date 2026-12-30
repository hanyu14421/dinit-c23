/* dinit-client.h - control-socket helpers shared by the client tools.
 *
 * dinitctl, dinit-check and dinit-monitor locate the daemon's control socket the same way.
 * The lookup lives here once instead of in three copies that drift: the monitor's copy had
 * already lost the overflow check the other two carry.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */
#ifndef DINIT_CLIENT_H_INCLUDED
#define DINIT_CLIENT_H_INCLUDED 1

#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mconfig.h>
#include <core/c23_ext.h>

/* Locate the control socket when no path was given: $DINIT_SOCKET_PATH, then
 * $XDG_RUNTIME_DIR/dinitctl (or $HOME/.dinitctl) for a user daemon, then the system socket.
 * Returns a malloc'd string owned by the caller, or nullptr if no path can be built. */
static inline char *get_default_socket_path(bool user_dinit)
{
    const char *sockpath = getenv("DINIT_SOCKET_PATH");
    if (sockpath != nullptr) return strdup(sockpath);

    if (user_dinit) {
        const char *rundir = getenv("XDG_RUNTIME_DIR");
        const char *sockname = "dinitctl";
        if (rundir == nullptr) {
            sockname = ".dinitctl";
            rundir = getenv("HOME");
            if (rundir == nullptr) {
                struct passwd *pwuid_p = getpwuid(getuid());
                if (pwuid_p != nullptr) rundir = pwuid_p->pw_dir;
            }
        }
        if (rundir == nullptr) return nullptr;
        size_t len;
        if (ckd_add(&len, strlen(rundir), 1)
                || ckd_add(&len, len, strlen(sockname))
                || ckd_add(&len, len, 1)) return nullptr;
        char *r = (char *)malloc(len);
        if (r == nullptr) return nullptr;
        snprintf(r, len, "%s/%s", rundir, sockname);
        return r;
    }

    return strdup(SYSCONTROLSOCKET);
}

#endif  /* DINIT_CLIENT_H_INCLUDED */
