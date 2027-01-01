/* Stubs for daemon-only symbols needed when linking dinit-check.
 *
 * dinit-check only parses service descriptions and never starts services,
 * so these symbols are never actually called at runtime.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <stdbool.h>
#include <stddef.h>
#include <signal.h>

#include "core/event-loop.h"
#include "service/service.h"
#include "control/control.h"

void dc23_rootfs_is_rw(void)
{
}

void dc23_setup_external_log(void)
{
}

sigset_t dc23_orig_signal_mask;

/* dinit_event_loop is referenced by proc-service.c timer/fd watcher helpers
 * but never used by dinit-check. */
/* Weak: the process-service tests link a stand-in loop that defines this itself. */
__attribute__((weak)) dinit_event_loop_t *dinit_event_loop;

/* Weak: the control-protocol tests link the real src/control.c. */
__attribute__((weak))
dc23_cmd_link_t *control_conn_create([[maybe_unused]] dinit_event_loop_t *loop,
        [[maybe_unused]] dc23_unit_set_t *dc23_units_p, [[maybe_unused]] int fd)
{
    return nullptr;
}

__attribute__((weak))
void control_conn_free([[maybe_unused]] dc23_cmd_link_t *conn)
{
}
