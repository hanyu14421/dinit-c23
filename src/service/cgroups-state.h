#ifndef DINIT_CGROUPS_STATE_H
#define DINIT_CGROUPS_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* cgroups root path (dinit's own cgroup), used to resolve relative paths.
 * The string is owned by the daemon main code. */
extern char *cgroups_state_path;
extern bool cgroups_state_have_path;

/* The base a relative run-in-cgroup value is resolved against, or NULL when no base is known.
 * A known base may legitimately be the empty string: as PID 1 the daemon sits at the cgroup
 * root, and an explicit --cgroup-path decides the answer without /proc/self/cgroup being read. */
const char *cgroup_base(void);

/* True when p can be used as a run-in-cgroup path: non-empty, and no component of it is "..".
 * Such a component names a cgroup outside the tree the rest of the code assumes, and the entry
 * and cleanup paths must agree on what the value means, so both refuse it. ("a..b" is an
 * ordinary name and is accepted.) */
bool cgroup_path_valid(const char *p);

/* Resolve a run-in-cgroup value into a path relative to the cgroup root (/sys/fs/cgroup), with
 * no leading slash and no "." or ".." components: the form both the child-side entry and the
 * cgroup-wide kill use. An absolute value is taken relative to the root, a relative one is
 * appended to `base` (which may be empty but not NULL). Returns false and leaves `out` empty
 * when the value is unusable: empty, resolving to the root itself, containing "..", relative
 * with no base to resolve against, or too long for `out`. */
bool cgroup_rel_path_resolve(const char *configured, const char *base, char *out, size_t out_size);

/* "<rel>/dinit-<service name>": the per-service cgroup created below the configured one. The
 * name is sanitised so that the entry side and the kill side derive the same string from the
 * same service name; portable short names keep their exact spelling, while names containing
 * non-portable characters (replaced by '_') or longer than 76 characters carry a 64-bit hash suffix of
 * the original name so distinct services do not collide on one cgroup. */
bool cgroup_service_subpath(const char *rel, const char *service_name, char *out, size_t out_size);

/* Where the cgroup hierarchy is mounted. Callers pass this through rather than having the helper
 * spell it out, so tests can drive the lifecycle below against an ordinary directory. */
#define CGROUP_FS_ROOT "/sys/fs/cgroup"

/* Give the service a cgroup of its own below `rel` and report where its children must attach.
 * `out` receives "<rel>/dinit-<name>" when the group is available (created now, or already there
 * from an earlier run of the same service, which is still that service's group by name), and
 * `rel` itself when the parent refuses to create a directory (permissions, read-only hierarchy).
 * Returns true exactly when `out` names a group this daemon may kill and remove as a whole.
 * Called from the daemon side, before the fork, so the answer is recorded before anything runs:
 * a group made in the child could not be told apart from a leftover somebody else owns. */
bool cgroup_service_group_enter(const char *root, const char *rel, const char *service_name,
        char *out, size_t out_size, bool *ret_preexisting);

/* How many "dinit-*" groups already sit in the configured parent group, with one of the names in
 * `first_name` for the caller to log. Nothing in a cgroup tells one manager's groups from
 * another's: a cgroup directory holds only kernel-provided files, so there is nowhere to write an
 * owner marker. What the count can say is "this parent was used by a dinit before" - which is
 * either a stale leftover from a daemon that was killed outright, or a second daemon sharing the
 * parent. The first case is harmless (the group is adopted), the second is the configuration
 * mistake systemd avoids by owning the whole hierarchy; the caller warns once and lets the user
 * decide. Returns 0 when the parent cannot be read. */
int cgroup_parent_dinit_groups(const char *root, const char *rel, char *first_name,
        size_t first_name_size);

/* Remove the per-service group again once the service's own processes are gone, including any
 * subgroups the service itself created inside it (a nested container runtime, another service
 * manager - a cgroup is a hierarchy, and leaving those behind makes the parent unremovable for
 * the rest of the daemon's life). Removal is depth first and each level tolerates ENOENT,
 * ENOTEMPTY and EBUSY, the same set systemd's cg_trim() tolerates: a directory that still has a
 * process in it, or an entry this function may not delete, stays.
 *
 * Staying is not an error, but it is not silent either. systemd's cg_trim() reports exactly that
 * case - it skips the debug log for ENOTEMPTY/EBUSY and then gathers the errno into its return
 * value (src/shared/cgroup-setup.c), and src/test/test-cgroup-setup.c asserts EBUSY from it.
 * Without that, nothing above this function can tell "removed" from "still in use", and a group
 * that outlives its service is never noticed. So: 0 when the group is gone or was removed, a
 * positive errno when it is still in use (ENOTEMPTY/EBUSY), a negative errno when removal could
 * not even be attempted. */
int cgroup_service_group_leave(const char *root, const char *rel, const char *service_name);

/* 1 when the group still has processes in it (including subgroups), 0 when it is empty, -1 when
 * the kernel does not say. This is cgroup v2's `cgroup.events` `populated` field - the kernel's own
 * answer, which systemd uses in cg_is_empty() rather than inferring emptiness from a failed rmdir.
 * cgroup v1 has no such file, and the -1 answer keeps the caller on the older path. */
int cgroup_service_group_populated(const char *root, const char *rel, const char *service_name);

/* The pids attached to the per-service group's `cgroup.procs`, written into `pids` (at most `max`).
 * Returns the number written, or -1 when the group cannot be read. Used as the SIGKILL fallback on
 * kernels without cgroup.kill (before 5.14): cgroup.kill is one atomic write, but a plain pid list
 * has to be re-read until it stops changing, because a process may fork while the list is walked.
 * Kernel threads are never listed there; the caller still has to skip its own pid. */
int cgroup_service_group_pids(const char *root, const char *rel, const char *service_name,
        pid_t *pids, size_t max);

#endif
