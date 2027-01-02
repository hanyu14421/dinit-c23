/* Shared cgroup state between the daemon main loop and the child-process code.
 *
 * The daemon spans translation units that are also reused by dinit-check, so the definitions
 * live in their own unit and the child side refers to them via extern declarations.
 *
 * The path helpers here are pure: the child side needs an answer after fork, when nothing may
 * allocate, and the cleanup path has to reach the same conclusion as the entry path. Keeping one
 * implementation of "what does this run-in-cgroup value mean" in a single place is what makes the
 * two agree; tests/unit/cgroup-path-tests.c drives it directly.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "service/cgroups-state.h"

/* Long enough for any configured path plus the 99-character per-service component; the only
 * strings built here are "<rel>/dinit-<name>", so nothing else has to fit. */
#define CGROUP_SUB_MAX 4096

/* Tolerated-by-design errno set, spelled once so the four sites below cannot drift apart. */
#define IN_SET_ERRNO(e, a, b, c) ((e) == (a) || (e) == (b) || (e) == (c))

char *cgroups_state_path = NULL;
bool cgroups_state_have_path = false;

const char *cgroup_base(void)
{
    if (!cgroups_state_have_path) return NULL;
    /* A known base with no path means the cgroup root (PID 1, or an explicit --cgroup-path of
     * ""), which is the empty relative path rather than "unknown". */
    return cgroups_state_path != NULL ? cgroups_state_path : "";
}

bool cgroup_path_valid(const char *p)
{
    if (p == NULL || p[0] == '\0') return false;

    while (*p != '\0') {
        while (*p == '/') p++;
        const char *start = p;
        while (*p != '\0' && *p != '/') p++;
        if (p - start == 2 && start[0] == '.' && start[1] == '.') return false;
    }
    return true;
}

/* Append the components of src to out (which already holds *len characters and is
 * NUL-terminated). Empty components and "." are dropped, and ".." drops the component before it,
 * so the result is the canonical form of the path. Returns false if it does not fit or if ".."
 * would climb above the root.
 *
 * ".." is resolved here rather than refused: the entry path used to hand the value to openat() --
 * which is what upstream still does, so `run-in-cgroup = a/../b` starts a service there -- and
 * the cleanup path needs the same directory the entry used. Lexical resolution and the kernel's
 * own differ only through symlinks, and cgroupfs has none. */
static bool path_append(const char *src, char *out, size_t out_size, size_t *len, bool *have)
{
    while (*src != '\0') {
        while (*src == '/') src++;
        const char *start = src;
        while (*src != '\0' && *src != '/') src++;
        size_t comp_len = (size_t)(src - start);
        if (comp_len == 0) continue;
        if (comp_len == 2 && start[0] == '.' && start[1] == '.') {
            if (!*have) return false;
            while (*len > 0 && out[*len - 1] != '/') (*len)--;
            if (*len > 0) (*len)--;
            out[*len] = '\0';
            *have = *len > 0;
            continue;
        }
        if (comp_len == 1 && start[0] == '.') continue;

        size_t need = (*have ? 1 : 0) + comp_len;
        if (*len + need + 1 > out_size) return false;
        if (*have) out[(*len)++] = '/';
        memcpy(out + *len, start, comp_len);
        *len += comp_len;
        out[*len] = '\0';
        *have = true;
    }
    return true;
}

bool cgroup_rel_path_resolve(const char *configured, const char *base, char *out, size_t out_size)
{
    if (out == NULL || out_size < 2) return false;
    out[0] = '\0';
    if (configured == NULL || configured[0] == '\0') return false;

    size_t len = 0;
    bool have = false;

    if (configured[0] != '/') {
        /* A relative value is resolved against the daemon's own cgroup; without a known base
         * there is nothing to resolve it against, which is a failure rather than a guess. */
        if (base == NULL) return false;
        if (!path_append(base, out, out_size, &len, &have)) {
            out[0] = '\0';
            return false;
        }
    }
    if (!path_append(configured, out, out_size, &len, &have)) {
        out[0] = '\0';
        return false;
    }
    if (!have) {
        /* The value names the cgroup root itself. Aiming a one-byte cgroup.kill at the whole
         * tree is not something a service description should be able to ask for. */
        out[0] = '\0';
        return false;
    }
    return true;
}

/* FNV-1a 64-bit over the raw service name. Pure arithmetic with no allocation, so it is safe
 * on the fork-child side; it makes distinct names that sanitise identically unambiguous. */
static uint64_t cgroup_name_hash(const char *s)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        h ^= (uint64_t)*p;
        h *= UINT64_C(1099511628211);
    }
    return h;
}

bool cgroup_service_subpath(const char *rel, const char *service_name, char *out, size_t out_size)
{
    if (rel == NULL || rel[0] == '\0' || service_name == NULL || out == NULL) return false;

    /* Pure function with no allocation: the child (after fork) and the cleanup path must derive
     * the exact same string from the same service name.
     * Names made only of portable characters and fitting in 76 characters keep the plain
     * "dinit-<name>" form. Any name whose characters had to be replaced with '_' or that is
     * longer than 76 gets "+<16-hex-digit hash>" of the ORIGINAL name appended: without the
     * hash "inst/1" and "inst_1" (or two long names sharing a prefix) mapped to the same
     * cgroup, and cgroup.kill for one service could kill the other's processes.
     *
     * The '+' is a namespace marker, not decoration. A hashed name and a plain name can never
     * be equal, because the plain form is built only from portable characters
     * [A-Za-z0-9._-] and cannot contain '+': the '-' separator used to leave the two
     * namespaces overlapping, so the literal service name "inst_1-<hash of inst/1>" (a legal
     * portable name) produced exactly the cgroup component of "inst/1" (issue #169). With the
     * marker, a literal name containing '+' is itself non-portable, so it takes the hashed
     * branch and cannot reproduce the hashed spelling of a different name.
     * The total name never exceeds 99 characters (6 + 76 + 1 + 16). */
    char stem[77];
    size_t n = 0;
    bool disambiguate = false;
    for (const char *p = service_name; *p != '\0'; p++) {
        char c = *p;
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                || c == '.' || c == '-' || c == '_';
        if (n < sizeof(stem) - 1) {
            stem[n++] = plain ? c : '_';
            if (!plain) disambiguate = true;
        }
        else {
            disambiguate = true;
        }
    }
    if (n == 0) return false;
    stem[n] = '\0';

    int r;
    if (!disambiguate) {
        r = snprintf(out, out_size, "%s/dinit-%s", rel, stem);
    }
    else {
        r = snprintf(out, out_size, "%s/dinit-%s+%016" PRIx64, rel, stem,
                cgroup_name_hash(service_name));
    }
    if (r < 0 || (size_t)r >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool cgroup_service_group_enter(const char *root, const char *rel, const char *service_name,
        char *out, size_t out_size, bool *ret_preexisting)
{
    if (ret_preexisting != NULL) *ret_preexisting = false;
    if (root == NULL || rel == NULL || rel[0] == '\0' || service_name == NULL) return false;
    if (out == NULL || out_size < 2) return false;
    out[0] = '\0';

    char sub[CGROUP_SUB_MAX];
    if (!cgroup_service_subpath(rel, service_name, sub, sizeof sub)) {
        /* A path this long cannot be placed in a cgroup anyway; attaching to the configured
         * group keeps the service startable and keeps the kill path away from it. */
        if (strlen(rel) + 1 > out_size) return false;
        memcpy(out, rel, strlen(rel) + 1);
        return false;
    }

    /* The configured group itself has to exist, and a relative `rel` is resolved against the
     * daemon's own cgroup, so the walk below starts at the root. */
    int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_PATH | O_CLOEXEC);
    if (root_fd == -1) {
        if (strlen(rel) + 1 > out_size) return false;
        memcpy(out, rel, strlen(rel) + 1);
        return false;
    }

    bool owned = false;
    bool preexisting = false;
    if (mkdirat(root_fd, sub, 0755) == 0) {
        owned = true;
    }
    else if (errno == EEXIST) {
        /* Already there: either a leftover from an earlier run of this very service, or another
         * manager's group with the same derived name. Told apart only by what the caller does with
         * the answer - the name is the service's either way, so the group is usable. */
        owned = true;
        preexisting = true;
    }
    close(root_fd);
    if (ret_preexisting != NULL) *ret_preexisting = preexisting;

    const char *chosen = owned ? sub : rel;
    size_t len = strlen(chosen);
    if (len + 1 > out_size) {
        out[0] = '\0';
        return false;
    }
    memcpy(out, chosen, len + 1);
    return owned;
}

/* Depth-first removal of one directory and everything below it, done through directory
 * descriptors so that nothing here depends on the process-wide working directory, and so that a
 * name that disappears under us is harmless.
 *
 * The child names are collected before anything is removed: readdir() while unlinking entries of
 * the same directory may skip entries, and a skipped subgroup makes the parent unremovable.
 * Entries this function cannot delete - a file the service left behind, a directory it may not
 * modify - are simply left in place; the caller's rmdir then fails with ENOTEMPTY, which is the
 * answer "this group is still in use".
 *
 * This mirrors systemd's cg_trim(): recurse, and let ENOENT/ENOTEMPTY/EBUSY decide whether the
 * group survives. As in cg_trim() the walk logs nothing about those three - but cg_trim() does not
 * end there either: it gathers the rmdir errno into its return value, and that is how the survival
 * reaches the caller. cgroup_service_group_leave() does the same one level up.
 */
static bool trim_dir_at(int dir_fd)
{
    /* Snapshot of the child names. Allocation is fine here: the daemon side calls this, never
     * the post-fork child. */
    char **names = NULL;
    size_t count = 0, cap = 0;
    bool removed_everything = true;

    int scan_fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan_fd == -1) return false;
    DIR *d = fdopendir(scan_fd);
    if (d == NULL) {
        close(scan_fd);
        return false;
    }

    errno = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        /* cgroup control files (cgroup.procs, cgroup.events, ...) are not directories; a service
         * may also have created plain directories inside its group for its own purposes, and those
         * are removed the same way. */
        int child_fd = openat(dir_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child_fd == -1) {
            if (errno == ENOTDIR) continue;      /* a control file: nothing to recurse into */
            removed_everything = false;          /* something we may not even look at */
            continue;
        }
        close(child_fd);

        if (count == cap) {
            size_t new_cap = cap ? cap * 2 : 8;
            char **grown = realloc(names, new_cap * sizeof *grown);
            if (grown == NULL) {
                removed_everything = false;
                break;
            }
            names = grown;
            cap = new_cap;
        }
        char *copy = strdup(de->d_name);
        if (copy == NULL) {
            removed_everything = false;
            break;
        }
        names[count++] = copy;
        errno = 0;
    }
    closedir(d);

    for (size_t i = 0; i < count; i++) {
        int child_fd = openat(dir_fd, names[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child_fd != -1) {
            if (trim_dir_at(child_fd)) {
                if (unlinkat(dir_fd, names[i], AT_REMOVEDIR) < 0
                        && !IN_SET_ERRNO(errno, ENOENT, ENOTEMPTY, EBUSY)) {
                    removed_everything = false;
                }
            }
            else {
                /* Its own subtree could not be cleared; leave this level too. */
                removed_everything = false;
            }
            close(child_fd);
        }
        else if (errno != ENOENT && errno != ENOTDIR) {
            removed_everything = false;
        }
        free(names[i]);
    }
    free(names);
    return removed_everything;
}

int cgroup_service_group_leave(const char *root, const char *rel, const char *service_name)
{
    if (root == NULL || rel == NULL || rel[0] == '\0' || service_name == NULL) return 0;

    char sub[CGROUP_SUB_MAX];
    if (!cgroup_service_subpath(rel, service_name, sub, sizeof sub)) return 0;

    int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_PATH | O_CLOEXEC);
    if (root_fd == -1) return -errno;

    int group_fd = openat(root_fd, sub, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (group_fd == -1) {
        /* Already gone (ENOENT) is the outcome we wanted; anything else is not ours to solve, but
         * it cannot be reported as a removal either. */
        int saved = errno;
        close(root_fd);
        return saved == ENOENT ? 0 : -saved;
    }

    /* Ask the kernel first. `populated` covers the whole subtree, so it answers the same question
     * the walk below would answer, without the walk. On cgroup v1 (no cgroup.events) this stays -1
     * and the walk decides, as before. A populated group is not trimmed at all: its processes are
     * still running, and this function does not move them. */
    if (cgroup_service_group_populated(root, rel, service_name) == 1) {
        close(group_fd);
        close(root_fd);
        return EBUSY;
    }

    /* The walk's own verdict is deliberately not consulted: the rmdir below is the authority on
     * whether anything survived. The walk can give up conservatively (an allocation it cannot make),
     * and an entry can appear while it runs, so "cleared" and "removable" are different questions.
     * What matters to the caller is which of the two happened, and only the errno says that. */
    (void) trim_dir_at(group_fd);
    close(group_fd);

    if (unlinkat(root_fd, sub, AT_REMOVEDIR) == 0) {
        close(root_fd);
        return 0;
    }

    int saved = errno;
    close(root_fd);
    if (saved == ENOENT) return 0;   /* somebody else removed it: the outcome we wanted */
    if (saved == ENOTEMPTY || saved == EBUSY) return saved;
    return -saved;
}

int cgroup_service_group_populated(const char *root, const char *rel, const char *service_name)
{
    if (root == NULL || rel == NULL || rel[0] == '\0' || service_name == NULL) return -1;

    char sub[CGROUP_SUB_MAX];
    if (!cgroup_service_subpath(rel, service_name, sub, sizeof sub)) return -1;

    char path[2 * CGROUP_SUB_MAX];
    int n = snprintf(path, sizeof path, "%s/%s/cgroup.events", root, sub);
    if (n < 0 || (size_t)n >= sizeof path) return -1;

    FILE *f = fopen(path, "re");
    /* No cgroup.events (cgroup v1, or the group is already gone) is not an answer. */
    if (f == NULL) return -1;

    int populated = -1;
    char key[32];
    long value;
    while (fscanf(f, "%31s %ld", key, &value) == 2) {
        if (strcmp(key, "populated") == 0) {
            populated = value != 0 ? 1 : 0;
            break;
        }
    }
    fclose(f);
    return populated;
}

/* Every pid attached to this group and to the groups below it, in walk order. Kernel threads are
 * not listed in cgroup.procs; the caller still has to skip its own pid.
 *
 * Recursion is not optional here: cgroup.kill (the atomic path) reaches the whole subtree, so the
 * fallback has to reach it too, or a service that started its own nested manager leaves processes
 * running after a force-stop. systemd does the same thing for the same reason - see
 * cg_kill_recursive() next to cg_kill() in src/basic/cgroup-util.c.
 *
 * The write bound is honoured: whatever does not fit in `max` is picked up by the caller's next
 * pass, which is why the caller repeats until a pass yields nothing.
 */
static size_t collect_pids_at(int dir_fd, pid_t *pids, size_t count, size_t max)
{
    int procs_fd = openat(dir_fd, "cgroup.procs", O_RDONLY | O_CLOEXEC);
    if (procs_fd >= 0) {
        FILE *f = fdopen(procs_fd, "re");
        if (f != NULL) {
            long pid;
            while (count < max && fscanf(f, "%ld", &pid) == 1) {
                if (pid <= 0) continue;
                pids[count++] = (pid_t)pid;
            }
            fclose(f);
        }
        else {
            close(procs_fd);
        }
    }

    if (count >= max) return count;

    /* Child groups. Names are collected before recursing so that a scan cannot be disturbed by a
     * directory appearing or disappearing under it. */
    int scan_fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan_fd == -1) return count;
    DIR *d = fdopendir(scan_fd);
    if (d == NULL) {
        close(scan_fd);
        return count;
    }

    char **names = NULL;
    size_t n_names = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        int child_fd = openat(dir_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child_fd == -1) continue;
        close(child_fd);

        if (n_names == cap) {
            size_t new_cap = cap ? cap * 2 : 8;
            char **grown = realloc(names, new_cap * sizeof *grown);
            if (grown == NULL) break;
            names = grown;
            cap = new_cap;
        }
        char *copy = strdup(de->d_name);
        if (copy == NULL) break;
        names[n_names++] = copy;
    }
    closedir(d);

    for (size_t i = 0; i < n_names && count < max; i++) {
        int child_fd = openat(dir_fd, names[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child_fd != -1) {
            count = collect_pids_at(child_fd, pids, count, max);
            close(child_fd);
        }
        free(names[i]);
    }
    free(names);
    return count;
}

int cgroup_service_group_pids(const char *root, const char *rel, const char *service_name,
        pid_t *pids, size_t max)
{
    if (root == NULL || rel == NULL || rel[0] == '\0' || service_name == NULL) return -1;
    if (pids == NULL || max == 0) return -1;

    char sub[CGROUP_SUB_MAX];
    if (!cgroup_service_subpath(rel, service_name, sub, sizeof sub)) return -1;

    int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_PATH | O_CLOEXEC);
    if (root_fd == -1) return -1;

    int group_fd = openat(root_fd, sub, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(root_fd);
    if (group_fd == -1) return -1;

    size_t count = collect_pids_at(group_fd, pids, 0, max);
    close(group_fd);
    return (int)count;
}

int cgroup_parent_dinit_groups(const char *root, const char *rel, char *first_name,
        size_t first_name_size)
{
    if (first_name != NULL && first_name_size > 0) first_name[0] = '\0';
    if (root == NULL || rel == NULL || rel[0] == '\0') return 0;

    char path[2 * CGROUP_SUB_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", root, rel);
    if (n < 0 || (size_t)n >= sizeof path) return 0;

    int dir_fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd == -1) return 0;
    DIR *d = fdopendir(dir_fd);
    if (d == NULL) {
        close(dir_fd);
        return 0;
    }

    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "dinit-", 6) != 0) continue;
        if (count == 0 && first_name != NULL && first_name_size > 6) {
            snprintf(first_name, first_name_size, "%s", de->d_name);
        }
        count++;
    }
    closedir(d);
    return count;
}
