/* signal-map.c - Signal name/number map shared between dinit daemon and clients.
 *
 *  SPDX-License-Identifier: 0BSD
 *  Copyright (c) 2026 hanyu14421.
 */

#include "core/signal-map.h"
#include <string.h>

const signal_name_number_pair_t dc23_signal_to_int_map[] = {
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
    sizeof(dc23_signal_to_int_map) / sizeof(dc23_signal_to_int_map[0]);

int dc23_signal_name_to_num(const char *dc23_signame)
{
    for (size_t i = 0; i < signal_to_int_map_count; i++) {
        if (strcmp(dc23_signal_to_int_map[i].name, dc23_signame) == 0) {
            return dc23_signal_to_int_map[i].number;
        }
    }
    return -1;
}
