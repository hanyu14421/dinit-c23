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
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "service/cgroups-state.h"

/* Long enough for any configured path plus the 99-character per-service component; the only
 * strings built here are "<rel>/dinit-<name>", so nothing else has to fit. */
#define CGROUP_SUB_MAX 4096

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
 * NUL-terminated). Empty components and "." are dropped and ".." is refused, so the result is the
 * canonical form of the path. Returns false if it does not fit or contains "..". */
static bool path_append(const char *src, char *out, size_t out_size, size_t *len, bool *have)
{
    while (*src != '\0') {
        while (*src == '/') src++;
        const char *start = src;
        while (*src != '\0' && *src != '/') src++;
        size_t comp_len = (size_t)(src - start);
        if (comp_len == 0) continue;
        if (comp_len == 2 && start[0] == '.' && start[1] == '.') return false;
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
        char *out, size_t out_size)
{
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
    if (mkdirat(root_fd, sub, 0755) == 0 || errno == EEXIST) {
        owned = true;
    }
    close(root_fd);

    const char *chosen = owned ? sub : rel;
    size_t len = strlen(chosen);
    if (len + 1 > out_size) {
        out[0] = '\0';
        return false;
    }
    memcpy(out, chosen, len + 1);
    return owned;
}

void cgroup_service_group_leave(const char *root, const char *rel, const char *service_name)
{
    if (root == NULL || rel == NULL || rel[0] == '\0' || service_name == NULL) return;

    char sub[CGROUP_SUB_MAX];
    if (!cgroup_service_subpath(rel, service_name, sub, sizeof sub)) return;

    int root_fd = open(root, O_RDONLY | O_DIRECTORY | O_PATH | O_CLOEXEC);
    if (root_fd == -1) return;
    /* EBUSY (something still attached) and ENOTEMPTY (a nested group survived) both mean the
     * group is still in use; ENOTDIR means it was already removed. None of them is an error. */
    (void) unlinkat(root_fd, sub, AT_REMOVEDIR);
    close(root_fd);
}
