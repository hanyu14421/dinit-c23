/* signal-map.h - Signal name/number map shared between dinit daemon and clients.
 *
 *  SPDX-License-Identifier: 0BSD
 *  Copyright (c) 2026 hanyu14421.
 */
#ifndef SIGNAL_MAP_H
#define SIGNAL_MAP_H

#include <stddef.h>
#include <signal.h>

typedef struct dc23_sig_pair {
    const char *name;
    int number;
} signal_name_number_pair_t;

extern const signal_name_number_pair_t dc23_signal_to_int_map[];
extern const size_t signal_to_int_map_count;

/* Convert a signal name to its number. Returns -1 if not found. */
int dc23_signal_name_to_num(const char *dc23_signame);

#endif
