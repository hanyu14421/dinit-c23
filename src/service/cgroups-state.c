/* Shared cgroup state between the daemon main loop and the child-process code.
 *
 * The daemon spans translation units that are also reused by dinit-check, so the definitions
 * live in their own unit and the child side refers to them via extern declarations.
 */
#include <stdbool.h>
#include <stddef.h>

#include "service/cgroups-state.h"

char *cgroups_state_path = NULL;
bool cgroups_state_have_path = false;
