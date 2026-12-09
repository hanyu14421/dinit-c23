/* Shared cgroup state between the daemon main loop and the child-process code.
 *
 * In the C++ original these are file-scope globals in dinit.cc; the child side
 * (run-child-proc.cc) refers to them via extern declarations.  Because the C port
 * splits the daemon across translation units that are also reused by dinit-check,
 * the definitions live in their own unit.
 */
#include <stdbool.h>
#include <stddef.h>

#include "service/cgroups-state.h"

char *cgroups_state_path = NULL;
bool cgroups_state_have_path = false;
