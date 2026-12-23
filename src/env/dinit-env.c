/* Environment handling implementation for dinit.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <env/dinit-env.h>
#include <core/dinit-log.h>
#include <core/dinit-util.h>

environment_t main_env;

/* --------------------------------------------------------------------------
 * Internal variable-name map (name -> index in env_list)
 * -------------------------------------------------------------------------- */

typedef struct env_map_entry {
    char *name;
    size_t index;
    bool occupied;
} env_map_entry_t;

typedef struct env_map_table {
    env_map_entry_t *buckets;
    size_t bucket_count;
    size_t size;
} env_map_table_t;

static size_t env_map_hash_name(const char *name)
{
    return dinit_hash_env_name(name);
}

static size_t env_map_find_slot(const env_map_table_t *t, const char *name)
{
    if (t->bucket_count == 0) return (size_t)-1;
    size_t h = env_map_hash_name(name) % t->bucket_count;
    while (t->buckets[h].occupied) {
        if (strcmp(t->buckets[h].name, name) == 0) return h;
        h = (h + 1) % t->bucket_count;
    }
    return h;
}

static bool env_map_table_rehash(env_map_table_t *t)
{
    size_t old_count = t->bucket_count;
    env_map_entry_t *old_buckets = t->buckets;
    size_t new_count;
    /* The doubling here has the same wrap risk as the event loop's arrays (issue #5): a wrapped
     * capacity would hand calloc() a tiny request and then index it out of bounds. */
    if (!dinit_grow_capacity(old_count, 16, sizeof(env_map_entry_t), &new_count)) return false;
    env_map_entry_t *new_buckets = calloc(new_count, sizeof(env_map_entry_t));
    if (new_buckets == nullptr) return false;
    t->buckets = new_buckets;
    t->bucket_count = new_count;
    t->size = 0;
    for (size_t i = 0; i < old_count; i++) {
        if (old_buckets[i].occupied) {
            size_t slot = env_map_find_slot(t, old_buckets[i].name);
            t->buckets[slot].name = old_buckets[i].name;
            t->buckets[slot].index = old_buckets[i].index;
            t->buckets[slot].occupied = true;
            t->size++;
        }
    }
    free(old_buckets);
    return true;
}

/* Insert an index entry for name. Takes ownership of `name` when it returns true; on false the
 * caller still owns it and must free() it.
 *
 * It used to strdup() the name it was given, while every caller had already built a heap copy
 * (name_z / nz) and dropped it on the floor after the call. That was one leaked name per
 * variable per map build -- visible as a leak report for every environment_build*() call. The
 * table is the only owner of the name, so it just keeps the string it is handed. */
static bool env_map_table_insert(env_map_table_t *t, char *name, size_t index)
{
    /* A map whose table could not be allocated has var_map_opaque == NULL; callers may keep
     * using it (the environment is then simply empty), so this must not dereference it. */
    if (t == nullptr) return false;
    if (t->bucket_count == 0 || t->size * 4 >= t->bucket_count * 3) {
        if (!env_map_table_rehash(t)) return false;
    }
    size_t slot = env_map_find_slot(t, name);
    if (t->buckets[slot].occupied) {
        t->buckets[slot].index = index;
        free(name);
        return true;
    }
    t->buckets[slot].name = name;
    t->buckets[slot].index = index;
    t->buckets[slot].occupied = true;
    t->size++;
    return true;
}

/* Returns -1 when the name is not indexed -- including when there is no index at all.
 *
 * The index object is allocated by env_map_init(), which cannot report failure; a map can
 * therefore exist with var_map_opaque == NULL. Callers reach this with a null table whenever the
 * parent environment contributed no entries (so the copy loop never called insert()) and the
 * environment also has undefine/set_vars entries: dereferencing t->bucket_count there was a
 * statically visible null dereference under allocation failure. A missing index means "nothing
 * is indexed", which is exactly what -1 says. */
static ssize_t env_map_table_lookup(const env_map_table_t *t, const char *name)
{
    if (t == nullptr || t->bucket_count == 0) return -1;
    size_t slot = env_map_find_slot(t, name);
    if (!t->buckets[slot].occupied) return -1;
    return (ssize_t)t->buckets[slot].index;
}

static void env_map_table_free(env_map_table_t *t)
{
    if (t->buckets == nullptr) return;
    for (size_t i = 0; i < t->bucket_count; i++) {
        if (t->buckets[i].occupied) {
            free(t->buckets[i].name);
        }
    }
    free(t->buckets);
    t->buckets = nullptr;
    t->bucket_count = 0;
    t->size = 0;
}

/* Allocate the index table without touching anything else in the map.
 *
 * Splitting this out of env_map_init() is not cosmetic: env_map_ensure_table() runs on maps that
 * already hold variables, and env_map_init() rewrites env_list / env_list_count / env_list_capacity.
 * Calling init() from there dropped a filled list on the floor -- the variables survived nowhere --
 * which is both a leak and a silently different environment. Only this function may be used to
 * fill in a missing table. */
static bool env_map_table_alloc(env_map_t *map)
{
    if (map->var_map_opaque != nullptr) return true;
    env_map_table_t *t = malloc(sizeof(env_map_table_t));
    if (t == nullptr) return false;
    t->buckets = nullptr;
    t->bucket_count = 0;
    t->size = 0;
    map->var_map_opaque = t;
    return true;
}

/* Only for a map that owns nothing yet. A map that may already hold variables goes through
 * env_map_ensure_table() instead. */
void env_map_init(env_map_t *map)
{
    map->env_list = nullptr;
    map->env_list_count = 0;
    map->env_list_capacity = 0;
    map->failed = false;
    map->var_map_opaque = nullptr;
    (void) env_map_table_alloc(map);
}

/* Mark the map as failed and leave it empty. Every caller treats a failed map as an error, so
 * "could not build" can never be mistaken for "environment happens to be empty". */
static void env_map_fail(env_map_t *map)
{
    env_map_free(map);
    env_map_init(map);
    map->failed = true;
}

bool env_map_failed(const env_map_t *map)
{
    return map->failed;
}

/* env_map_init() allocates the lookup table and cannot report failure: when that allocation
 * fails the map is left with a null table, which env_map_free() and env_map_lookup() already
 * tolerate but env_map_table_insert() does not. Retry once before using the map, so that a
 * transient failure does not turn every subsequent insert into a null dereference.
 *
 * The table is an index, not the variable storage, but the index decides which entry a name
 * resolves to. With no table a repeated name can appear twice in the list and lookups return
 * nothing, which is a different environment from the one that was described -- so a build that
 * cannot index itself fails instead of degrading (the earlier "degrade quietly" choice is
 * revoked: it is exactly what let an explicitly undefined variable reappear). */
static bool env_map_ensure_table(env_map_t *map)
{
    return env_map_table_alloc(map);
}

void env_map_free(env_map_t *map)
{
    free(map->env_list);
    map->env_list = nullptr;
    map->env_list_count = 0;
    map->env_list_capacity = 0;
    if (map->var_map_opaque != nullptr) {
        env_map_table_free((env_map_table_t *)map->var_map_opaque);
        free(map->var_map_opaque);
        map->var_map_opaque = nullptr;
    }
}

const char *env_map_lookup(const env_map_t *map, const dinit_string_view_t *name)
{
    if (map->var_map_opaque == nullptr) return nullptr;
    char *name_z = malloc(name->len + 1);
    if (name_z == nullptr) return nullptr;
    memcpy(name_z, name->s, name->len);
    name_z[name->len] = '\0';
    ssize_t idx = env_map_table_lookup((env_map_table_t *)map->var_map_opaque, name_z);
    free(name_z);
    if (idx < 0 || (size_t)idx >= map->env_list_count) return nullptr;
    /* Entries are stored in "NAME=value" form; callers want the value alone. */
    const char *var = map->env_list[idx];
    const char *eq = strchr(var, '=');
    return eq != nullptr ? eq + 1 : var;
}

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Note: there used to be is_env_name_1st_char()/is_env_name_char() here, used by the old line
 * parser to reject names like "1FOO" or "FOO-BAR". Upstream's reader does not validate the name
 * at all -- it splits at '=' -- so keeping the check would have made this port report "Bad
 * environment variable setting" for lines upstream accepts, which is the opposite of the rule we
 * follow elsewhere (be bug-compatible only where upstream is wrong, never where it is merely
 * permissive). The helpers are gone rather than kept unused. */

static const char *find_var_name_end(const char *var)
{
    const char *p = var;
    while (*p != '\0' && *p != '=') p++;
    return p;
}

__attribute__((unused)) static char *extract_env_name(const char *var)
{
    const char *end = find_var_name_end(var);
    size_t len = (size_t)(end - var);
    char *name = malloc(len + 1);
    if (name == nullptr) return nullptr;
    memcpy(name, var, len);
    name[len] = '\0';
    return name;
}

__attribute__((unused)) static bool environment_has_parent_var(const char *name)
{
    return bp_getenv(name) != nullptr;
}

__attribute__((unused)) static bool env_set_contains(dinit_hashset_t *set, const char *name)
{
    return dinit_hashset_contains(set, name);
}

/* --------------------------------------------------------------------------
 * Environment API
 * -------------------------------------------------------------------------- */

/* Look up a variable and return it as "NAME=VALUE" in a newly allocated string.
 *
 * Ownership: this used to return a dinit_string_view_t that was a borrow when the value came
 * from set_vars and a fresh malloc (documented, in a comment, as "leaked") when it came from the
 * parent environment. A caller could not tell the two apart, so every caller had to choose
 * between a leak and a free() of memory it did not own. Upstream returns an std::string by value
 * -- the caller owns it -- so the C version does the same and says so in the signature:
 *
 *   returns true,  *out == NULL   : the variable is not defined
 *   returns true,  *out != NULL   : *out is "NAME=VALUE", caller must free()
 *   returns false                 : out of memory (*out is set to NULL)
 *
 * The copy is what makes the answer independent of what happens to the environment (or the
 * parent process environment) after the call, which is how upstream behaves too. */
bool environment_get(const environment_t *env, const char *name, char **out)
{
    *out = NULL;
    size_t name_len = strlen(name);

    /* Build "NAME=VALUE" for a parent-environment value; shared by both branches below. */
    #define ENV_GET_FROM_PARENT(val) do { \
            const char *v_ = (val); \
            size_t total = name_len + 1 + strlen(v_) + 1; \
            char *buf = malloc(total); \
            if (buf == NULL) return false; \
            memcpy(buf, name, name_len); \
            buf[name_len] = '='; \
            strcpy(buf + name_len + 1, v_); \
            *out = buf; \
            return true; \
        } while (0)

    if (env->keep_parent_env) {
        if (dinit_hashset_contains(&env->undefine, name)) {
            return true;
        }
        if (dinit_hashset_contains(&env->set_vars, name)) {
            const dinit_hashset_t *set = &env->set_vars;
            size_t h = dinit_hash_env_name(name) % set->bucket_count;
            while (set->buckets[h].occupied) {
                const char *entry = set->buckets[h].key;
                if (dinit_env_name_equal(entry, name)) {
                    char *copy = strdup(entry);
                    if (copy == NULL) return false;
                    *out = copy;
                    return true;
                }
                h = (h + 1) % set->bucket_count;
            }
            return true;
        }
        const char *parent_val = bp_getenv(name);
        if (parent_val != NULL) ENV_GET_FROM_PARENT(parent_val);
        return true;
    }

    /* keep_parent_env == false: import only variables listed in import_from_parent. */
    if (dinit_hashset_contains(&env->import_from_parent, name)) {
        const char *parent_val = bp_getenv(name);
        if (parent_val != NULL) ENV_GET_FROM_PARENT(parent_val);
    }
    if (dinit_hashset_contains(&env->set_vars, name)) {
        const dinit_hashset_t *set = &env->set_vars;
        size_t h = dinit_hash_env_name(name) % set->bucket_count;
        while (set->buckets[h].occupied) {
            const char *entry = set->buckets[h].key;
            if (dinit_env_name_equal(entry, name)) {
                char *copy = strdup(entry);
                if (copy == NULL) return false;
                *out = copy;
                return true;
            }
            h = (h + 1) % set->bucket_count;
        }
    }
    return true;
    #undef ENV_GET_FROM_PARENT
}

static bool env_map_append(env_map_t *map, const char *var)
{
    /* The "+1" is the NULL terminator slot: count + 1 must not wrap before it is compared with
     * the capacity, and the new capacity must not wrap before it is multiplied out. */
    size_t needed;
    if (!dinit_checked_add(map->env_list_count, 1, &needed)) return false;
    if (needed >= map->env_list_capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(map->env_list_capacity, 16, sizeof(const char *), &new_cap)) {
            return false;
        }
        while (new_cap <= needed) {
            if (!dinit_grow_capacity(new_cap, 16, sizeof(const char *), &new_cap)) return false;
        }
        const char **new_list = realloc(map->env_list, new_cap * sizeof(const char *));
        if (new_list == nullptr) return false;
        map->env_list = new_list;
        map->env_list_capacity = new_cap;
    }
    map->env_list[map->env_list_count] = var;
    map->env_list[map->env_list_count + 1] = nullptr;
    map->env_list_count++;
    return true;
}

env_map_t environment_build_excluding(const environment_t *env, const dinit_hashset_t *exclude)
{
    env_map_t map;
    env_map_init(&map);

    char ***envpp = bp_environ_ptr();
    if (envpp == nullptr || *envpp == nullptr) {
        return map;
    }

    for (char **ep = *envpp; *ep != nullptr; ep++) {
        const char *var = *ep;
        dinit_string_view_t name = env_find_var_name(var);
        if (dinit_hashset_contains_sv(exclude, &name)) continue;

        /* Respect the environment object's inheritance rules, exactly as upstream does:
         * with keep_parent_env, everything except explicitly undefined names is inherited;
         * otherwise only the names explicitly imported from the parent are. */
        if (env->keep_parent_env) {
            if (dinit_hashset_contains_sv(&env->undefine, &name)) continue;
        }
        else if (!dinit_hashset_contains_sv(&env->import_from_parent, &name)) {
            continue;
        }

        if (!env_map_append(&map, var)) {
            env_map_fail(&map);
            return map;
        }

        char *name_z = malloc(name.len + 1);
        if (name_z == nullptr) {
            env_map_fail(&map);
            return map;
        }
        memcpy(name_z, name.s, name.len);
        name_z[name.len] = '\0';
        if (!env_map_ensure_table(&map)
                || !env_map_table_insert((env_map_table_t *)map.var_map_opaque, name_z,
                        map.env_list_count - 1)) {
            free(name_z);
            env_map_fail(&map);
            return map;
        }
    }

    /* Add set_vars, possibly overriding parent entries. */
    const dinit_hashset_t *set = &env->set_vars;
    for (size_t i = 0; i < set->bucket_count; i++) {
        if (!set->buckets[i].occupied) continue;
        const char *var = set->buckets[i].key;
        dinit_string_view_t name = env_find_var_name(var);
        char *name_z = malloc(name.len + 1);
        if (name_z == nullptr) {
            env_map_fail(&map);
            return map;
        }
        memcpy(name_z, name.s, name.len);
        name_z[name.len] = '\0';
        if (!env_map_ensure_table(&map)) {
            free(name_z);
            env_map_fail(&map);
            return map;
        }
        ssize_t idx = env_map_table_lookup((env_map_table_t *)map.var_map_opaque, name_z);
        if (idx >= 0) {
            /* The table and the list are appended in step, so a hit always names a slot. */
            assert((size_t)idx < map.env_list_count);
            map.env_list[idx] = var;
            free(name_z);
        }
        else {
            if (!env_map_append(&map, var)) {
                free(name_z);
                env_map_fail(&map);
                return map;
            }
            if (!env_map_ensure_table(&map)
                    || !env_map_table_insert((env_map_table_t *)map.var_map_opaque, name_z,
                            map.env_list_count - 1)) {
                free(name_z);
                env_map_fail(&map);
                return map;
            }
        }
    }

    return map;
}

env_map_t environment_build_from_parent(const environment_t *env, const environment_t *parent_env)
{
    env_map_t map;
    env_map_init(&map);

    env_map_t parent_map = environment_build(parent_env);
    if (env_map_failed(&parent_map)) {
        /* Without the parent's entries this is not "the parent environment plus overrides", it
         * is a different environment. */
        env_map_free(&parent_map);
        env_map_fail(&map);
        return map;
    }

    if (env->keep_parent_env) {
        /* Start with parent map entries, skipping the names this environment explicitly
         * undefined. The skip is a name lookup in a set (no allocation) done while copying, not a
         * removal afterwards: a removal needs the index, and a missing index used to make every
         * excluded variable look "not present", so a variable the description explicitly removed
         * from the child environment came back. A variable marked "do not pass" must never appear
         * in the result, whatever allocation failed. */
        for (size_t i = 0; i < parent_map.env_list_count; i++) {
            const char *var = parent_map.env_list[i];
            dinit_string_view_t name = env_find_var_name(var);
            if (dinit_hashset_contains_sv(&env->undefine, &name)) continue;

            if (!env_map_append(&map, var)) {
                env_map_free(&parent_map);
                env_map_fail(&map);
                return map;
            }
            char *name_z = malloc(name.len + 1);
            if (name_z == nullptr) {
                env_map_free(&parent_map);
                env_map_fail(&map);
                return map;
            }
            memcpy(name_z, name.s, name.len);
            name_z[name.len] = '\0';
            if (!env_map_ensure_table(&map)
                    || !env_map_table_insert((env_map_table_t *)map.var_map_opaque, name_z,
                            map.env_list_count - 1)) {
                free(name_z);
                env_map_free(&parent_map);
                env_map_fail(&map);
                return map;
            }
        }
    }
    else {
        /* keep_parent_env == false, i.e. the file said "!clear": the result starts with *nothing*
         * inherited and gains only the names named by "!import", one parent lookup each -- this is
         * upstream's env_map::build(parent_env) shape, where the non-inheriting branch walks
         * import_from_parent and calls parent_env.get(name), skipping names the parent does not
         * have. Copying the whole parent map here instead (what this function used to do, honouring
         * only !unset) handed such a service the entire parent environment -- the exact opposite of
         * what the file asked for -- and left !unset dead on this path, because nothing was being
         * inherited in the first place. */
        const dinit_hashset_t *imports = &env->import_from_parent;
        for (size_t i = 0; i < imports->bucket_count; i++) {
            if (!imports->buckets[i].occupied) continue;
            const char *import_name = imports->buckets[i].key;
            ssize_t idx = env_map_table_lookup((env_map_table_t *)parent_map.var_map_opaque,
                    import_name);
            if (idx < 0 || (size_t)idx >= parent_map.env_list_count) {
                /* Not set in the parent: upstream's get() finds nothing and the import is skipped,
                 * which is not an error. */
                continue;
            }

            const char *var = parent_map.env_list[idx];
            dinit_string_view_t name = env_find_var_name(var);
            /* A name both imported and undefined stays undefined: upstream applies undefine_var
             * before imports only by hash ordering, but an undefined variable must never be passed
             * (same rule as the inheriting branch above). */
            if (dinit_hashset_contains_sv(&env->undefine, &name)) continue;

            if (!env_map_append(&map, var)) {
                env_map_free(&parent_map);
                env_map_fail(&map);
                return map;
            }
            char *name_z = malloc(name.len + 1);
            if (name_z == nullptr) {
                env_map_free(&parent_map);
                env_map_fail(&map);
                return map;
            }
            memcpy(name_z, name.s, name.len);
            name_z[name.len] = '\0';
            if (!env_map_ensure_table(&map)
                    || !env_map_table_insert((env_map_table_t *)map.var_map_opaque, name_z,
                            map.env_list_count - 1)) {
                free(name_z);
                env_map_free(&parent_map);
                env_map_fail(&map);
                return map;
            }
        }
    }
    env_map_free(&parent_map);

    /* Apply set_vars overrides. */
    const dinit_hashset_t *set = &env->set_vars;
    for (size_t i = 0; i < set->bucket_count; i++) {
        if (!set->buckets[i].occupied) continue;
        const char *var = set->buckets[i].key;
        dinit_string_view_t name = env_find_var_name(var);
        char *name_z = malloc(name.len + 1);
        if (name_z == nullptr) {
            env_map_fail(&map);
            return map;
        }
        memcpy(name_z, name.s, name.len);
        name_z[name.len] = '\0';
        if (!env_map_ensure_table(&map)) {
            free(name_z);
            env_map_fail(&map);
            return map;
        }
        ssize_t idx = env_map_table_lookup((env_map_table_t *)map.var_map_opaque, name_z);
        if (idx >= 0) {
            /* The table and the list are appended in step, so a hit always names a slot. */
            assert((size_t)idx < map.env_list_count);
            map.env_list[idx] = var;
            free(name_z);
        }
        else {
            if (!env_map_append(&map, var)) {
                free(name_z);
                env_map_fail(&map);
                return map;
            }
            if (!env_map_table_insert((env_map_table_t *)map.var_map_opaque, name_z,
                    map.env_list_count - 1)) {
                free(name_z);
                env_map_fail(&map);
                return map;
            }
        }
    }

    return map;
}

bool environment_set_var_join(environment_t *env, const char *name, const char *value)
{
    size_t name_len = strlen(name);
    size_t value_len = strlen(value);
    size_t total;
    if (!dinit_checked_add(name_len, 1, &total) || !dinit_checked_add(total, value_len, &total)
            || !dinit_checked_add(total, 1, &total)) {
        return false;
    }
    char *var_and_val = malloc(total);
    if (var_and_val == nullptr) return false;
    memcpy(var_and_val, name, name_len);
    var_and_val[name_len] = '=';
    memcpy(var_and_val + name_len + 1, value, value_len + 1);
    bool ok = environment_set_var(env, var_and_val, false);
    free(var_and_val);
    return ok;
}

bool environment_set_var(environment_t *env, const char *var_and_val, bool notify)
{
    const char *name_end = find_var_name_end(var_and_val);
    if (name_end == var_and_val) return false;

    size_t name_len = (size_t)(name_end - var_and_val);

    /* Every step that can fail happens before anything is modified. A caller that reports
     * "could not set PATH" must not have removed the old PATH: the control protocol keeps
     * serving other clients, and a service being loaded keeps the environment it started with. */
    if (!dinit_hashset_reserve(&env->set_vars, env->set_vars.size + 1)) return false;

    char *name = malloc(name_len + 1);
    if (name == nullptr) return false;
    memcpy(name, var_and_val, name_len);
    name[name_len] = '\0';

    char *copy = strdup(var_and_val);
    if (copy == nullptr) {
        free(name);
        return false;
    }

    /* Commit. Nothing below allocates: the set was reserved for one more key and the insert
     * cannot rehash (nor find a duplicate, since the old entry is erased first). */
    dinit_hashset_erase(&env->import_from_parent, name);
    bool was_undefined = dinit_hashset_erase(&env->undefine, name);

    /* "overridden" means: the variable existed before this call, either in the real (parent)
     * environment or as a previous value of our own. Setting a variable that was explicitly
     * undefined beforehand does not count, since the client knows it was undefined. */
    bool in_sysenv = false;
    if (notify && !was_undefined) {
        in_sysenv = getenv(name) != nullptr;
    }

    /* The set is keyed on the variable name: the old definition has to go before the new one
     * can be inserted. */
    bool existed = dinit_hashset_erase(&env->set_vars, name);
    if (!dinit_hashset_insert(&env->set_vars, copy)) {
        /* Unreachable: reserved for one more key, and the old entry is gone. */
        free(copy);
        free(name);
        return false;
    }

    if (notify) {
        environment_notify_listeners(env, var_and_val, in_sysenv || existed);
    }
    free(name);
    return true;
}

bool environment_merge_from(environment_t *dst, const environment_t *src)
{
    bool ok = true;
    for (size_t i = 0; i < src->set_vars.bucket_count; i++) {
        if (src->set_vars.buckets[i].occupied) {
            /* Keep going after a failure: the caller fails the whole operation anyway, but a
             * half-copied environment is worse than a complete one when the caller decides to
             * inspect it (and it keeps the failure a single decision, not a per-entry one). */
            if (!environment_set_var(dst, src->set_vars.buckets[i].key, false)) {
                ok = false;
            }
        }
    }
    return ok;
}

bool environment_import_parent_var(environment_t *env, const char *var_name)
{
    /* Importing from the parent overrides whatever this object had set for the variable
     * (upstream erases from 'undefine' and from 'set_vars' unconditionally). Both erases and
     * the marker insert happen only after the allocation succeeds, so a failure leaves the
     * previous definition in place. */
    char *copy = nullptr;
    if (!env->keep_parent_env) {
        if (!dinit_hashset_reserve(&env->import_from_parent, env->import_from_parent.size + 1)) {
            return false;
        }
        copy = strdup(var_name);
        if (copy == nullptr) return false;
    }

    dinit_hashset_erase(&env->undefine, var_name);
    dinit_hashset_erase(&env->set_vars, var_name);
    if (copy != nullptr && !dinit_hashset_insert(&env->import_from_parent, copy)) {
        /* Unreachable: reserved above. */
        free(copy);
        return false;
    }
    return true;
}

bool environment_undefine_var(environment_t *env, const char *var_name, bool notify)
{
    /* The undefine marker is what keeps the variable out of the child environment, so failing
     * to record it is a real failure, not a cosmetic one. Allocate it first: a failure must
     * leave the variable set (or imported) exactly as it was, not turn it into "inherited". */
    char *copy = nullptr;
    if (env->keep_parent_env) {
        if (!dinit_hashset_reserve(&env->undefine, env->undefine.size + 1)) return false;
        copy = strdup(var_name);
        if (copy == nullptr) return false;
    }

    /* Commit. */
    dinit_hashset_erase(&env->undefine, var_name);
    dinit_hashset_erase(&env->import_from_parent, var_name);

    /* "was_set" (reported as "overridden") means the variable existed until now, either as one
     * of our own values or in the real environment. */
    bool was_set = dinit_hashset_erase(&env->set_vars, var_name);
    if (notify && !was_set) {
        was_set = getenv(var_name) != nullptr;
    }

    if (copy != nullptr && !dinit_hashset_insert(&env->undefine, copy)) {
        /* Unreachable: reserved above. */
        free(copy);
        return false;
    }

    if (notify) {
        environment_notify_listeners(env, var_name, was_set);
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Default loggers
 * -------------------------------------------------------------------------- */

void log_bad_env(const void *ctx, int line_num)
{
    (void)ctx;
    log_fmt_unknown(DLOG_WARN, "Bad environment variable setting on line %i", line_num);
}

void log_bad_env_cmd(const void *ctx, int line_num)
{
    (void)ctx;
    log_fmt_unknown(DLOG_WARN, "Bad command on line %i of environment file", line_num);
}

/* --------------------------------------------------------------------------
 * Read environment files
 * -------------------------------------------------------------------------- */

static bool append_char(char **buf, size_t *len, size_t *cap, char c)
{
    size_t needed;
    if (!dinit_checked_add(*len, 1, &needed)) return false;
    if (needed >= *cap) {
        size_t new_cap;
        if (!dinit_grow_capacity(*cap, 256, 1, &new_cap)) return false;
        while (new_cap <= needed) {
            if (!dinit_grow_capacity(new_cap, 256, 1, &new_cap)) return false;
        }
        char *new_buf = realloc(*buf, new_cap);
        if (new_buf == nullptr) return false;
        *buf = new_buf;
        *cap = new_cap;
    }
    (*buf)[(*len)++] = c;
    return true;
}

/* What a line of an environment file turned out to be.
 *
 * Upstream's reader accepts three shapes (includes/dinit-env.h, read_env_file_input):
 *   NAME=VALUE, and NAME = VALUE with whitespace around the name;
 *   !command  -- "clear", "unset NAME...", "import NAME...";
 *   comments and blank lines.
 * Anything else is reported through one of the two loggers: a bad *setting* (looks like a
 * name/value but has no '=') versus a bad *command* (an unknown !command). Keeping them apart
 * matters because the messages differ and because "!bogus" used to be dropped without a word. */
typedef enum {
    ENV_LINE_SKIP = 0,      /* blank, comment, or a command that has been applied */
    ENV_LINE_SET,           /* *out_var is a "NAME=VALUE" copy the caller must free */
    ENV_LINE_BAD_SETTING,
    ENV_LINE_BAD_COMMAND,
    ENV_LINE_OOM
} env_line_kind_t;

/* The blank set upstream uses: std::isspace(std::locale()) over an ASCII line is
 * " \t\n\v\f\r". '\n' cannot occur (lines are split on it), but '\r' can -- a CRLF file leaves
 * a carriage return at the end of every line -- and it matters: upstream treats a trailing '\r' as
 * a separator when splitting "!command" arguments (so "!import FOO\r" imports FOO, not "FOO\r"),
 * while in the NAME=VALUE branch the value runs to the end of the line and keeps the CR. Being
 * narrower than isspace() here would import a name with a CR in it, i.e. import nothing. */
static bool env_isspace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

static env_line_kind_t parse_env_line(const char *line, environment_t *env, char **out_var)
{
    *out_var = nullptr;

    const char *p = line;
    while (env_isspace(*p)) p++;
    if (*p == '\0' || *p == '#') return ENV_LINE_SKIP;
    /* "=" with no name: upstream reports this as an invalid setting, not as a bad command. */
    if (*p == '=') return ENV_LINE_BAD_SETTING;

    if (*p == '!') {
        /* "!COMMAND ARG..." -- the command ends at the first blank, the arguments are the
         * remaining blank-separated words (no quoting: upstream does not parse quotes either). */
        const char *cmd_begin = ++p;
        while (*p != '\0' && !env_isspace(*p)) p++;
        size_t cmd_len = (size_t)(p - cmd_begin);

        bool is_clear = (cmd_len == 5 && memcmp(cmd_begin, "clear", 5) == 0);
        bool is_unset = (cmd_len == 5 && memcmp(cmd_begin, "unset", 5) == 0);
        bool is_import = (cmd_len == 6 && memcmp(cmd_begin, "import", 6) == 0);
        if (!is_clear && !is_unset && !is_import) return ENV_LINE_BAD_COMMAND;

        for (;;) {
            while (env_isspace(*p)) p++;
            if (*p == '\0') break;
            const char *arg_begin = p;
            while (*p != '\0' && !env_isspace(*p)) p++;

            /* The argument must be passed as a C string; copy just this word rather than
             * modifying the caller's line buffer (which is reused for the next line). */
            size_t arg_len = (size_t)(p - arg_begin);
            char *arg = malloc(arg_len + 1);
            if (arg == nullptr) return ENV_LINE_OOM;
            memcpy(arg, arg_begin, arg_len);
            arg[arg_len] = '\0';

            bool ok = true;
            if (is_unset) {
                ok = environment_undefine_var(env, arg, true);
            }
            else if (is_import) {
                ok = environment_import_parent_var(env, arg);
            }
            /* "clear" takes no arguments; upstream ignores any that are given. */
            free(arg);
            if (!ok) return ENV_LINE_OOM;
        }

        if (is_clear) environment_clear_no_inherit(env);
        return ENV_LINE_SKIP;
    }

    /* "NAME=VALUE". The name runs to '=' or to whitespace; whitespace between the name and the
     * '=' is skipped (upstream accepts "FOO = bar"), and the value is everything after the '='
     * verbatim -- leading blanks included, because that is what upstream does. */
    const char *name_begin = p;
    while (*p != '\0' && *p != '=' && !env_isspace(*p)) p++;
    const char *name_end = p;
    while (env_isspace(*p)) p++;
    if (*p != '=') return ENV_LINE_BAD_SETTING;
    p++;    /* first character of the value */
    if (name_end == name_begin) return ENV_LINE_BAD_SETTING;

    /* Rebuild as "NAME=VALUE" with the whitespace around the name removed. */
    size_t name_len = (size_t)(name_end - name_begin);
    size_t value_len = strlen(p);
    size_t total;
    if (!dinit_checked_add(name_len, value_len, &total)
            || !dinit_checked_add(total, 2, &total)) {
        return ENV_LINE_OOM;
    }
    char *var = malloc(total);
    if (var == nullptr) return ENV_LINE_OOM;
    memcpy(var, name_begin, name_len);
    var[name_len] = '=';
    memcpy(var + name_len + 1, p, value_len + 1);
    *out_var = var;
    return ENV_LINE_SET;
}


/* Apply one parsed line. Returns false when the caller must stop reading (allocation failure). */
static bool apply_env_line(const char *line, environment_t *env, bool log_warnings,
        const void *log_ctx, log_invalid_setting_fn log_inv_setting, log_bad_command_fn log_bad_cmd,
        int line_num, bool *success)
{
    char *var = nullptr;
    switch (parse_env_line(line, env, &var)) {
        case ENV_LINE_SKIP:
            return true;
        case ENV_LINE_SET:
            /* A variable the file sets but we cannot record would leave the child environment
             * different from the file: fail the read instead of reporting success. */
            if (!environment_set_var(env, var, true)) {
                free(var);
                *success = false;
                return false;
            }
            free(var);
            return true;
        case ENV_LINE_BAD_SETTING:
            if (log_warnings && log_inv_setting != nullptr) log_inv_setting(log_ctx, line_num);
            return true;
        case ENV_LINE_BAD_COMMAND:
            if (log_warnings && log_bad_cmd != nullptr) log_bad_cmd(log_ctx, line_num);
            return true;
        case ENV_LINE_OOM:
        default:
            *success = false;
            return false;
    }
}

bool read_env_file_with_loggers(const char *env_file_path, int resolve_fd, bool log_warnings,
        environment_t *env, bool throw_on_no_file, const void *log_ctx,
        log_invalid_setting_fn log_inv_setting, log_bad_command_fn log_bad_cmd)
{

    int fd = -1;
    if (resolve_fd >= 0 && env_file_path[0] != '/') {
        fd = bp_openat(resolve_fd, env_file_path, O_RDONLY | O_CLOEXEC);
    }
    else {
        fd = bp_open(env_file_path, O_RDONLY | O_CLOEXEC);
    }

    if (fd == -1) {
        int saved_errno = errno;
        /* Upstream (read_env_file_inline) treats a missing *default* environment file as
         * "no file" rather than an error: it only throws when the caller asked for a
         * specific file (throw_on_no_file) or when the error is not ENOENT. Reporting it
         * here as well as at the call site would print the same failure twice, so the
         * message is left entirely to the caller. */
        if (!throw_on_no_file && saved_errno == ENOENT) {
            return true;
        }
        errno = saved_errno;
        (void)log_warnings;
        return false;
    }

    char *buf = nullptr;
    size_t buf_len = 0;
    size_t buf_cap = 0;

    char read_buf[4096];
    ssize_t r;
    int line_num = 0;
    bool success = true;
    int read_errno = 0;

    for (;;) {
        r = bp_read(fd, read_buf, sizeof(read_buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            /* A failed read is not an end of file. Reporting success here would leave the
             * environment half-applied with nobody the wiser: the caller would treat the file
             * as fully read. (Upstream fa3f407: the C++ original let the exception escape and
             * terminate; the fix logs it. Either way it is a failure, not EOF.) */
            read_errno = errno;
            success = false;
            break;
        }
        if (r == 0) break;

        for (ssize_t i = 0; i < r; i++) {
            char c = read_buf[i];
            if (c == '\n') {
                line_num++;
                if (!append_char(&buf, &buf_len, &buf_cap, '\0')) {
                    success = false;
                    goto done;
                }
                if (!apply_env_line(buf, env, log_warnings, log_ctx, log_inv_setting,
                        log_bad_cmd, line_num, &success)) {
                    goto done;
                }
                buf_len = 0;
                if (buf != nullptr) buf[0] = '\0';
            }
            else {
                if (!append_char(&buf, &buf_len, &buf_cap, c)) {
                    success = false;
                    goto done;
                }
            }
        }
    }

    if (buf_len > 0) {
        line_num++;
        if (!append_char(&buf, &buf_len, &buf_cap, '\0')) {
            success = false;
            goto done;
        }
        (void)apply_env_line(buf, env, log_warnings, log_ctx, log_inv_setting, log_bad_cmd,
                line_num, &success);
    }

done:
    free(buf);
    bp_close(fd);
    if (read_errno != 0) {
        /* close() may have changed errno; the caller reports strerror(errno). */
        errno = read_errno;
    }
    return success;
}

bool read_env_file(const char *file, int resolve_fd, bool log_warnings, environment_t *env,
        bool throw_on_open_failure)
{
    return read_env_file_with_loggers(file, resolve_fd, log_warnings, env, throw_on_open_failure,
            nullptr, log_bad_env, log_bad_env_cmd);
}
