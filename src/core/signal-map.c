/* signal-map.c - Signal name/number map shared between dinit daemon and clients.
 *
 *  SPDX-License-Identifier: Apache-2.0
 *  Copyright (c) 2017-2024 The dinit authors.
 */

#include "core/signal-map.h"
#include <string.h>

const signal_name_number_pair_t signal_to_int_map[] = {
    { "none", 0 },
    { "NONE", 0 },
    { "HUP",  SIGHUP },
    { "INT",  SIGINT },
    { "QUIT", SIGQUIT },
    { "KILL", SIGKILL },
    { "USR1", SIGUSR1 },
    { "USR2", SIGUSR2 },
    { "TERM", SIGTERM },
    { "CONT", SIGCONT },
    { "STOP", SIGSTOP },
#ifdef SIGINFO
    { "INFO", SIGINFO },
#endif
};

const size_t signal_to_int_map_count =
    sizeof(signal_to_int_map) / sizeof(signal_to_int_map[0]);

int signal_name_to_number(const char *signame)
{
    for (size_t i = 0; i < signal_to_int_map_count; i++) {
        if (strcmp(signal_to_int_map[i].name, signame) == 0) {
            return signal_to_int_map[i].number;
        }
    }
    return -1;
}
