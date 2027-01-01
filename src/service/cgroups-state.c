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
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "service/cgroups-state.h"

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

bool cgroup_service_subpath(const char *rel, const char *dc23_unit_name, char *out, size_t out_size)
{
    if (rel == NULL || rel[0] == '\0' || dc23_unit_name == NULL || out == NULL) return false;

    /* Fixed-size buffer: this also runs on the child side, and the two sides only agree if they
     * truncate identically. 100 characters is far more than a cgroup name needs. */
    char name[100];
    size_t n = 0;
    for (const char *p = dc23_unit_name; *p != '\0' && n + 1 < sizeof name; p++) {
        char c = *p;
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                || c == '.' || c == '-' || c == '_';
        name[n++] = plain ? c : '_';
    }
    if (n == 0) return false;
    name[n] = '\0';

    int r = snprintf(out, out_size, "%s/dinit-%s", rel, name);
    if (r < 0 || (size_t)r >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}
