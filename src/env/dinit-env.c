/* Environment handling implementation for dinit.
 *
 * Uses the GCC/Clang common-extension toolbox in <core/c23_ext.h>:
 *   - __attribute__((cleanup)) RAII removes manual free on every OOM path and
 *     the cleanup ladder in read_env_file_with_loggers() (no goto at all).
 *   - ckd_add/ckd_mul replace hand-rolled overflow checks.
 *
 * The public API (<env/dinit-env.h>) and observable behaviour are unchanged;
 * tests/unit/envtests.c links against this file unmodified.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <core/c23_ext.h>
#include <env/dinit-env.h>
#include <core/dinit-log.h>
#include <core/dinit-util.h>

environment_t main_env;

/* --------------------------------------------------------------------------
 * Internal variable-name map (name -> index in env_list).
 * Open-addressed table; `name` ownership moves to the table on insert.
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

c23_always_inline size_t env_map_hash_name(const char *name)
{
    return dinit_hash_env_name(name);
}

/* Find the slot for `name`: either the existing entry, or the first empty slot. */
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
    /* Still owned by the table: the replacement is published only once it exists, so a failure
     * here leaves t->buckets pointing at a live array. Handing it to a cleanup attribute while
     * t->buckets still referred to it made every caller's env_map_free()/env_map_fail() touch
     * freed memory. */
    env_map_entry_t *old_buckets = t->buckets;
    size_t new_count;
    if (c23_unlikely(!dinit_grow_capacity(old_count, 16, sizeof(env_map_entry_t), &new_count))) {
        return false;
    }
    env_map_entry_t *new_buckets = calloc(new_count, sizeof(env_map_entry_t));
    if (c23_unlikely(new_buckets == nullptr)) return false;
    t->buckets = new_buckets;
    t->bucket_count = new_count;
    t->size = 0;
    for (size_t i = 0; i < old_count; i++) {
        if (old_buckets[i].occupied) {
            size_t slot = env_map_find_slot(t, old_buckets[i].name);
            t->buckets[slot] = (env_map_entry_t){
                .name = old_buckets[i].name,
                .index = old_buckets[i].index,
                .occupied = true,
            };
            t->size++;
        }
    }
    /* Only the old bucket array: the strings it pointed to now belong to the new one. */
    free(old_buckets);
    return true;
}

/* Takes ownership of `name` on success; on failure the caller still owns it.
 * (With _cleanup_free_ at the call site, "caller still owns it" means it is
 *  freed automatically and no manual free() is needed on any path.) */
static bool env_map_table_insert(env_map_table_t *t, char *name, size_t index)
{
    if (c23_unlikely(t == nullptr)) return false;   /* see env_map_ensure_table */
    if (t->bucket_count == 0 || t->size * 4 >= t->bucket_count * 3) {
        if (c23_unlikely(!env_map_table_rehash(t))) return false;
    }
    size_t slot = env_map_find_slot(t, name);
    if (t->buckets[slot].occupied) {
        t->buckets[slot].index = index;
        free(name);
        return true;
    }
    t->buckets[slot] = (env_map_entry_t){ .name = name, .index = index, .occupied = true };
    t->size++;
    return true;
}

c23_always_inline ssize_t env_map_table_lookup(const env_map_table_t *t, const char *name)
{
    if (t == nullptr || t->bucket_count == 0) return -1;
    size_t slot = env_map_find_slot(t, name);
    if (!t->buckets[slot].occupied) return -1;
    return (ssize_t)t->buckets[slot].index;
}

static bool env_map_table_alloc(env_map_t *map)
{
    if (map->var_map_opaque != nullptr) return true;
    env_map_table_t *t = malloc(sizeof(env_map_table_t));
    if (c23_unlikely(t == nullptr)) return false;
    *t = (env_map_table_t){ nullptr, 0, 0 };
    map->var_map_opaque = t;
    return true;
}

void env_map_init(env_map_t *map)
{
    *map = (env_map_t){
        .env_list = nullptr,
        .env_list_count = 0,
        .env_list_capacity = 0,
        .failed = false,
        .var_map_opaque = nullptr,
    };
    (void)env_map_table_alloc(map);
}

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

c23_always_inline bool env_map_ensure_table(env_map_t *map)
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
        env_map_table_t *t = (env_map_table_t *)map->var_map_opaque;
        if (t->buckets != nullptr) {
            for (size_t i = 0; i < t->bucket_count; i++) {
                if (t->buckets[i].occupied) free(t->buckets[i].name);
            }
            free(t->buckets);
        }
        free(t);
        map->var_map_opaque = nullptr;
    }
}

const char *env_map_lookup(const env_map_t *map, const dinit_string_view_t *name)
{
    if (map->var_map_opaque == nullptr) return nullptr;
    _cleanup_free_ char *name_z = malloc(name->len + 1);
    if (c23_unlikely(name_z == nullptr)) return nullptr;
    memcpy(name_z, name->s, name->len);
    name_z[name->len] = '\0';
    ssize_t idx = env_map_table_lookup((env_map_table_t *)map->var_map_opaque, name_z);
    if (idx < 0 || (size_t)idx >= map->env_list_count) return nullptr;
    const char *var = map->env_list[idx];
    const char *eq = strchr(var, '=');
    return eq != nullptr ? eq + 1 : var;
}

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

c23_always_inline const char *find_var_name_end(const char *var)
{
    const char *eq = strchr(var, '=');
    return eq != nullptr ? eq : var + strlen(var);
}

static bool env_map_append(env_map_t *map, const char *var);

/* Append `var` to the map's list and index it under `name` (a NUL-terminated
 * heap copy). Always consumes `name`: on success the table owns it, on failure
 * cleanup frees it. Callers never touch `name` again after passing it here. */
static bool env_map_put(env_map_t *map, const char *var, char *name)
{
    _cleanup_free_ char *owned = name;
    if (c23_unlikely(!env_map_append(map, var))) return false;
    if (c23_unlikely(!env_map_ensure_table(map))) return false;
    if (c23_unlikely(!env_map_table_insert((env_map_table_t *)map->var_map_opaque,
                                            owned, map->env_list_count - 1))) {
        return false;
    }
    owned = nullptr;   /* ownership transferred to the index table */
    return true;
}

/* Copy a string_view into a NUL-terminated heap string. */
c23_always_inline char *sv_to_cstr(const dinit_string_view_t *sv)
{
    char *s = malloc(sv->len + 1);
    if (c23_unlikely(s == nullptr)) return nullptr;
    memcpy(s, sv->s, sv->len);
    s[sv->len] = '\0';
    return s;
}

/* --------------------------------------------------------------------------
 * Environment API
 * -------------------------------------------------------------------------- */

/* Ownership: returns true with *out == NULL (undefined), true with *out a
 * "NAME=VALUE" copy the caller must free(), or false on OOM (*out == NULL). */
bool environment_get(const environment_t *env, const char *name, char **out)
{
    *out = nullptr;
    size_t name_len = strlen(name);

    /* Build "NAME=VALUE" for a parent-environment value. */
    #define ENV_GET_FROM_PARENT(val) do { \
            const char *v_ = (val); \
            size_t total; \
            if (ckd_add(&total, name_len, 1 + strlen(v_) + 1)) return false; \
            char *buf = malloc(total); \
            if (c23_unlikely(buf == nullptr)) return false; \
            memcpy(buf, name, name_len); \
            buf[name_len] = '='; \
            strcpy(buf + name_len + 1, v_); \
            *out = buf; \
            return true; \
        } while (0)

    /* Look up `name` in set_vars and return a copy of its "NAME=VALUE" key. */
    #define ENV_GET_FROM_SET() do { \
            const dinit_hashset_t *set = &env->set_vars; \
            size_t h = dinit_hash_env_name(name) % set->bucket_count; \
            while (set->buckets[h].occupied) { \
                const char *entry = set->buckets[h].key; \
                if (dinit_env_name_equal(entry, name)) { \
                    char *copy = strdup(entry); \
                    if (c23_unlikely(copy == nullptr)) return false; \
                    *out = copy; \
                    return true; \
                } \
                h = (h + 1) % set->bucket_count; \
            } \
            return true; \
        } while (0)

    if (env->keep_parent_env) {
        if (dinit_hashset_contains(&env->undefine, name)) return true;
        if (dinit_hashset_contains(&env->set_vars, name)) ENV_GET_FROM_SET();
        const char *parent_val = bp_getenv(name);
        if (parent_val != nullptr) ENV_GET_FROM_PARENT(parent_val);
        return true;
    }

    if (dinit_hashset_contains(&env->import_from_parent, name)) {
        const char *parent_val = bp_getenv(name);
        if (parent_val != nullptr) ENV_GET_FROM_PARENT(parent_val);
    }
    if (dinit_hashset_contains(&env->set_vars, name)) ENV_GET_FROM_SET();
    return true;
    #undef ENV_GET_FROM_PARENT
    #undef ENV_GET_FROM_SET
}

/* Append `var` to the list, growing capacity with checked arithmetic. */
static bool env_map_append(env_map_t *map, const char *var)
{
    /* NULL-terminated list: writing entry [count] and terminator [count + 1]
     * requires capacity >= count + 2. */
    size_t needed;
    if (ckd_add(&needed, map->env_list_count, 2)) return false;
    if (needed > map->env_list_capacity) {
        size_t new_cap = map->env_list_capacity;
        if (c23_unlikely(!dinit_grow_capacity_to(new_cap, 16, sizeof(const char *), needed, &new_cap))) {
            return false;
        }
        const char **new_list = realloc(map->env_list, new_cap * sizeof(const char *));
        if (c23_unlikely(new_list == nullptr)) return false;
        map->env_list = new_list;
        map->env_list_capacity = new_cap;
    }
    map->env_list[map->env_list_count] = var;
    map->env_list[map->env_list_count + 1] = nullptr;
    map->env_list_count++;
    return true;
}

/* Apply set_vars on top of a built map (overriding an existing name or appending). */
static bool env_map_apply_set_vars(env_map_t *map, const environment_t *env)
{
    const dinit_hashset_t *set = &env->set_vars;
    for (size_t i = 0; i < set->bucket_count; i++) {
        if (!set->buckets[i].occupied) continue;
        const char *var = set->buckets[i].key;
        dinit_string_view_t name = env_find_var_name(var);
        char *name_z = sv_to_cstr(&name);
        if (c23_unlikely(name_z == nullptr)) return false;
        if (c23_unlikely(!env_map_ensure_table(map))) { free(name_z); return false; }
        ssize_t idx = env_map_table_lookup((env_map_table_t *)map->var_map_opaque, name_z);
        if (idx >= 0) {
            assert((size_t)idx < map->env_list_count);
            map->env_list[idx] = var;
            free(name_z);
        }
        else if (!env_map_put(map, var, name_z)) {
            return false;   /* env_map_put consumed name_z */
        }
    }
    return true;
}

env_map_t environment_build_excluding(const environment_t *env, const dinit_hashset_t *exclude)
{
    env_map_t map;
    env_map_init(&map);

    char ***envpp = bp_environ_ptr();
    if (envpp == nullptr || *envpp == nullptr) return map;

    for (char **ep = *envpp; *ep != nullptr; ep++) {
        const char *var = *ep;
        dinit_string_view_t name = env_find_var_name(var);
        if (dinit_hashset_contains_sv(exclude, &name)) continue;
        if (env->keep_parent_env) {
            if (dinit_hashset_contains_sv(&env->undefine, &name)) continue;
        }
        else if (!dinit_hashset_contains_sv(&env->import_from_parent, &name)) {
            continue;
        }
        char *name_z = sv_to_cstr(&name);
        if (c23_unlikely(name_z == nullptr) || !env_map_put(&map, var, name_z)) {
            env_map_fail(&map);
            return map;
        }
    }

    if (c23_unlikely(!env_map_apply_set_vars(&map, env))) env_map_fail(&map);
    return map;
}

env_map_t environment_build_from_parent(const environment_t *env, const environment_t *parent_env)
{
    env_map_t map;
    env_map_init(&map);

    env_map_t parent_map = environment_build(parent_env);
    if (env_map_failed(&parent_map)) {
        env_map_free(&parent_map);
        env_map_fail(&map);
        return map;
    }

    bool ok = true;
    if (env->keep_parent_env) {
        for (size_t i = 0; i < parent_map.env_list_count; i++) {
            const char *var = parent_map.env_list[i];
            dinit_string_view_t name = env_find_var_name(var);
            if (dinit_hashset_contains_sv(&env->undefine, &name)) continue;
            char *name_z = sv_to_cstr(&name);
            if (c23_unlikely(name_z == nullptr) || !env_map_put(&map, var, name_z)) {
                ok = false;
                break;
            }
        }
    }
    else {
        const dinit_hashset_t *imports = &env->import_from_parent;
        for (size_t i = 0; i < imports->bucket_count; i++) {
            if (!imports->buckets[i].occupied) continue;
            const char *import_name = imports->buckets[i].key;
            ssize_t idx = env_map_table_lookup((env_map_table_t *)parent_map.var_map_opaque,
                                                import_name);
            if (idx < 0 || (size_t)idx >= parent_map.env_list_count) continue;
            const char *var = parent_map.env_list[idx];
            dinit_string_view_t name = env_find_var_name(var);
            if (dinit_hashset_contains_sv(&env->undefine, &name)) continue;
            char *name_z = sv_to_cstr(&name);
            if (c23_unlikely(name_z == nullptr) || !env_map_put(&map, var, name_z)) {
                ok = false;
                break;
            }
        }
    }
    env_map_free(&parent_map);

    if (c23_unlikely(!ok || !env_map_apply_set_vars(&map, env))) env_map_fail(&map);
    return map;
}

bool environment_set_var_join(environment_t *env, const char *name, const char *value)
{
    size_t name_len = strlen(name);
    size_t value_len = strlen(value);
    size_t total;
    if (ckd_add(&total, name_len, 1 + value_len + 1)) return false;
    _cleanup_free_ char *var_and_val = malloc(total);
    if (c23_unlikely(var_and_val == nullptr)) return false;
    memcpy(var_and_val, name, name_len);
    var_and_val[name_len] = '=';
    memcpy(var_and_val + name_len + 1, value, value_len + 1);
    return environment_set_var(env, var_and_val, false);
}

bool environment_set_var(environment_t *env, const char *var_and_val, bool notify)
{
    const char *name_end = find_var_name_end(var_and_val);
    if (name_end == var_and_val) return false;
    size_t name_len = (size_t)(name_end - var_and_val);

    /* All allocations happen before any mutation (strong exception guarantee). */
    if (!dinit_hashset_reserve(&env->set_vars, env->set_vars.size + 1)) return false;
    _cleanup_free_ char *name = sv_to_cstr(&(dinit_string_view_t){ var_and_val, name_len });
    if (c23_unlikely(name == nullptr)) return false;
    _cleanup_free_ char *copy = strdup(var_and_val);
    if (c23_unlikely(copy == nullptr)) return false;

    dinit_hashset_erase(&env->import_from_parent, name);
    bool was_undefined = dinit_hashset_erase(&env->undefine, name);
    bool in_sysenv = notify && !was_undefined && getenv(name) != nullptr;

    bool existed = dinit_hashset_erase(&env->set_vars, name);
    if (c23_unlikely(!dinit_hashset_insert(&env->set_vars, copy))) return false;
    copy = nullptr;   /* owned by set_vars now */

    if (notify) environment_notify_listeners(env, var_and_val, in_sysenv || existed);
    return true;
}

bool environment_merge_from(environment_t *dst, const environment_t *src)
{
    bool ok = true;
    for (size_t i = 0; i < src->set_vars.bucket_count; i++) {
        if (src->set_vars.buckets[i].occupied
                && !environment_set_var(dst, src->set_vars.buckets[i].key, false)) {
            ok = false;
        }
    }
    return ok;
}

bool environment_import_parent_var(environment_t *env, const char *var_name)
{
    _cleanup_free_ char *copy = nullptr;
    if (!env->keep_parent_env) {
        if (!dinit_hashset_reserve(&env->import_from_parent,
                                   env->import_from_parent.size + 1)) return false;
        copy = strdup(var_name);
        if (c23_unlikely(copy == nullptr)) return false;
    }
    dinit_hashset_erase(&env->undefine, var_name);
    dinit_hashset_erase(&env->set_vars, var_name);
    /* Importing the same variable twice is a no-op, as upstream's set insert is: a duplicate
     * makes dinit_hashset_insert() report false, and reporting that as "out of memory" failed
     * the whole env-file read for a harmless repeated directive. */
    if (copy != nullptr && !dinit_hashset_contains(&env->import_from_parent, var_name)) {
        if (!dinit_hashset_insert(&env->import_from_parent, copy)) return false;
        copy = nullptr;   /* owned by import_from_parent now */
    }
    return true;
}

bool environment_undefine_var(environment_t *env, const char *var_name, bool notify)
{
    _cleanup_free_ char *copy = nullptr;
    if (env->keep_parent_env) {
        if (!dinit_hashset_reserve(&env->undefine, env->undefine.size + 1)) return false;
        copy = strdup(var_name);
        if (c23_unlikely(copy == nullptr)) return false;
    }
    dinit_hashset_erase(&env->undefine, var_name);
    dinit_hashset_erase(&env->import_from_parent, var_name);
    bool was_set = dinit_hashset_erase(&env->set_vars, var_name);
    if (notify && !was_set) was_set = getenv(var_name) != nullptr;
    if (copy != nullptr && !dinit_hashset_insert(&env->undefine, copy)) return false;
    copy = nullptr;
    if (notify) environment_notify_listeners(env, var_name, was_set);
    return true;
}

/* --------------------------------------------------------------------------
 * Default loggers
 * -------------------------------------------------------------------------- */

void log_bad_env([[maybe_unused]] const void *ctx, int line_num)
{
    log_fmt_unknown(DLOG_WARN, "Bad environment variable setting on line %i", line_num);
}

void log_bad_env_cmd([[maybe_unused]] const void *ctx, int line_num)
{
    log_fmt_unknown(DLOG_WARN, "Bad command on line %i of environment file", line_num);
}

/* --------------------------------------------------------------------------
 * Read environment files
 * -------------------------------------------------------------------------- */

static bool append_char(char **buf, size_t *len, size_t *cap, char c)
{
    size_t needed;
    if (ckd_add(&needed, *len, 1)) return false;
    if (needed >= *cap) {
        size_t new_cap = *cap;
        if (c23_unlikely(!dinit_grow_capacity_to(new_cap, 256, 1, needed, &new_cap))) return false;
        char *new_buf = realloc(*buf, new_cap);
        if (c23_unlikely(new_buf == nullptr)) return false;
        *buf = new_buf;
        *cap = new_cap;
    }
    /* Defensive invariant: callers start with (buf=nullptr, cap=0), and every
     * grow supplies a non-null buffer, so this branch is unreachable in valid
     * states. Checking it turns a contract violation into a clean OOM-style
     * false instead of a NULL dereference (and keeps gcc -fanalyzer honest). */
    if (c23_unlikely(*buf == nullptr)) return false;
    (*buf)[(*len)++] = c;
    return true;
}

typedef enum {
    ENV_LINE_SKIP = 0,
    ENV_LINE_SET,
    ENV_LINE_BAD_SETTING,
    ENV_LINE_BAD_COMMAND,
    ENV_LINE_OOM
} env_line_kind_t;

/* Upstream's blank set over an ASCII line: " \t\n\v\f\r" (CRLF leaves a '\r'). */
c23_always_inline bool env_isspace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

static env_line_kind_t parse_env_line(const char *line, environment_t *env, char **out_var)
{
    *out_var = nullptr;
    const char *p = line;
    while (env_isspace(*p)) p++;
    if (*p == '\0' || *p == '#') return ENV_LINE_SKIP;
    if (*p == '=') return ENV_LINE_BAD_SETTING;

    if (*p == '!') {
        const char *cmd_begin = ++p;
        while (*p != '\0' && !env_isspace(*p)) p++;
        size_t cmd_len = (size_t)(p - cmd_begin);
        bool is_clear  = cmd_len == 5 && memcmp(cmd_begin, "clear", 5) == 0;
        bool is_unset  = cmd_len == 5 && memcmp(cmd_begin, "unset", 5) == 0;
        bool is_import = cmd_len == 6 && memcmp(cmd_begin, "import", 6) == 0;
        if (!is_clear && !is_unset && !is_import) return ENV_LINE_BAD_COMMAND;

        for (;;) {
            while (env_isspace(*p)) p++;
            if (*p == '\0') break;
            const char *arg_begin = p;
            while (*p != '\0' && !env_isspace(*p)) p++;
            _cleanup_free_ char *arg = sv_to_cstr(&(dinit_string_view_t){
                    arg_begin, (size_t)(p - arg_begin) });
            if (c23_unlikely(arg == nullptr)) return ENV_LINE_OOM;
            bool ok = true;
            if (is_unset) ok = environment_undefine_var(env, arg, true);
            else if (is_import) ok = environment_import_parent_var(env, arg);
            if (c23_unlikely(!ok)) return ENV_LINE_OOM;
        }
        if (is_clear) environment_clear_no_inherit(env);
        return ENV_LINE_SKIP;
    }

    const char *name_begin = p;
    while (*p != '\0' && *p != '=' && !env_isspace(*p)) p++;
    const char *name_end = p;
    while (env_isspace(*p)) p++;
    if (*p != '=' || name_end == name_begin) return ENV_LINE_BAD_SETTING;
    p++;

    size_t name_len = (size_t)(name_end - name_begin);
    size_t value_len = strlen(p);
    size_t total;
    if (ckd_add(&total, name_len, value_len) || ckd_add(&total, total, 2)) {
        return ENV_LINE_OOM;
    }
    char *var = malloc(total);
    if (c23_unlikely(var == nullptr)) return ENV_LINE_OOM;
    memcpy(var, name_begin, name_len);
    var[name_len] = '=';
    memcpy(var + name_len + 1, p, value_len + 1);
    *out_var = var;
    return ENV_LINE_SET;
}

static bool apply_env_line(const char *line, environment_t *env, bool log_warnings,
        const void *log_ctx, log_invalid_setting_fn log_inv_setting, log_bad_command_fn log_bad_cmd,
        int line_num, bool *success)
{
    _cleanup_free_ char *var = nullptr;
    switch (parse_env_line(line, env, &var)) {
        case ENV_LINE_SKIP:
            return true;
        case ENV_LINE_SET:
            if (c23_unlikely(!environment_set_var(env, var, true))) {
                *success = false;
                return false;
            }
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
    _cleanup_fd_ int fd = -1;
    if (resolve_fd >= 0 && env_file_path[0] != '/') {
        fd = bp_openat(resolve_fd, env_file_path, O_RDONLY | O_CLOEXEC);
    }
    else {
        fd = bp_open(env_file_path, O_RDONLY | O_CLOEXEC);
    }
    if (fd == -1) {
        int saved_errno = errno;
        if (!throw_on_no_file && saved_errno == ENOENT) return true;
        errno = saved_errno;
        return false;
    }

    _cleanup_free_ char *buf = nullptr;
    size_t buf_len = 0;
    size_t buf_cap = 0;
    char read_buf[4096];
    int line_num = 0;
    bool success = true;
    int read_errno = 0;

    for (;;) {
        ssize_t r = bp_read(fd, read_buf, sizeof(read_buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            read_errno = errno;
            success = false;
            break;
        }
        if (r == 0) break;

        for (ssize_t i = 0; i < r; i++) {
            char c = read_buf[i];
            if (c == '\n') {
                line_num++;
                if (!append_char(&buf, &buf_len, &buf_cap, '\0')
                        || !apply_env_line(buf, env, log_warnings, log_ctx, log_inv_setting,
                                log_bad_cmd, line_num, &success)) {
                    success = false;
                    break;
                }
                buf_len = 0;
                if (buf != nullptr) buf[0] = '\0';
            }
            else if (!append_char(&buf, &buf_len, &buf_cap, c)) {
                success = false;
                break;
            }
        }
        if (!success) break;
    }

    if (success && buf_len > 0) {
        line_num++;
        if (append_char(&buf, &buf_len, &buf_cap, '\0')) {
            (void)apply_env_line(buf, env, log_warnings, log_ctx, log_inv_setting, log_bad_cmd,
                    line_num, &success);
        }
        else {
            success = false;
        }
    }

    /* buf and fd are released automatically by cleanup; fd's destructor
     * preserves errno so read_errno can be restored for the caller. */
    if (read_errno != 0) errno = read_errno;
    return success;
}

bool read_env_file(const char *file, int resolve_fd, bool log_warnings, environment_t *env,
        bool throw_on_open_failure)
{
    return read_env_file_with_loggers(file, resolve_fd, log_warnings, env, throw_on_open_failure,
            nullptr, log_bad_env, log_bad_env_cmd);
}
