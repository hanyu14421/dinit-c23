/* signal-map.h - Signal name/number map shared between dinit daemon and clients.
 *
 *  SPDX-License-Identifier: Apache-2.0
 *  Copyright (c) 2017-2024 The dinit authors.
 */
#ifndef SIGNAL_MAP_H
#define SIGNAL_MAP_H

#include <stddef.h>
#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct signal_name_number_pair {
    const char *name;
    int number;
} signal_name_number_pair_t;

extern const signal_name_number_pair_t signal_to_int_map[];
extern const size_t signal_to_int_map_count;

/* Convert a signal name to its number. Returns -1 if not found. */
int signal_name_to_number(const char *signame);

#ifdef __cplusplus
}
#endif

#endif
