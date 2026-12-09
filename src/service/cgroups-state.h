#ifndef DINIT_CGROUPS_STATE_H
#define DINIT_CGROUPS_STATE_H

#include <stdbool.h>

/* cgroups root path (dinit's own cgroup), used to resolve relative paths.
 * The string is owned by the daemon main code. */
extern char *cgroups_state_path;
extern bool cgroups_state_have_path;

#endif
