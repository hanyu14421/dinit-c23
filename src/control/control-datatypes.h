#ifndef DINIT_CONTROL_DATATYPES_H_INCLUDED
#define DINIT_CONTROL_DATATYPES_H_INCLUDED 1

/* C23 replacement for control-datatypes.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted to C23 for the dinit-c23 project.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t dinit_handle_t;
typedef uint8_t dinit_trigger_val_t;
typedef uint8_t dinit_cp_cmd_t;
typedef uint8_t dinit_cp_rply_t;
typedef uint8_t dinit_cp_info_t;
typedef uint16_t dinit_srvname_len_t;
typedef uint16_t dinit_envvar_len_t;
typedef int dinit_sig_num_t;
typedef uint8_t dinit_srvstate_t;

#ifdef __cplusplus
}
#endif

#endif
