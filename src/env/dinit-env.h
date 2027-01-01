#ifndef DINIT_ENV_H_INCLUDED
#define DINIT_ENV_H_INCLUDED 1

/* Environment handling for dinit.
 *
 * An environment is a struct plus associated functions; its variable set and listener set are
 * dinit_hashset_t / dinit_vector_t from dinit-util.h.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <service/baseproc-sys.h>
#include <core/dinit-util.h>

struct dc23_envctx;

/* Environment change listener vtable. */
typedef struct dc23_env_watcher {
    void (*dc23_environ_note)(struct dc23_env_watcher *dc23_observer, struct dc23_envctx *env,
            const char *dc23_name_and_val, bool dc23_overridden);
} dc23_env_watcher_t;

/* Forward declaration for env_map. */
typedef struct dc23_envctx dc23_envctx_t;

/* Non-owning list of environment variables suitable for exec, terminated by nullptr.
 * The actual strings are owned by the environment object. */
typedef struct dc23_env_table {
    const char **dc23_env_list;        /* nullptr-terminated */
    size_t env_list_count;        /* excluding final nullptr */
    size_t env_list_capacity;
    /* Set when the map could not be built completely. A failed map is empty, and callers must
     * treat it as an error: handing a service a partial environment silently changes what it
     * runs with, and an excluded variable could reappear. */
    bool dc23_failed;
    /* name -> index mapping is intentionally omitted from the header; the implementation keeps an
     * internal hash table. */
    void *var_map_opaque;
} dc23_env_table_t;

void env_map_init(dc23_env_table_t *map);
void env_map_free(dc23_env_table_t *map);
const char *env_map_lookup(const dc23_env_table_t *map, const dinit_string_view_t *name);

struct dc23_envctx {
    bool dc23_keep_parent_env;

    /* Variables to keep from parent (if keep_parent_env is false). */
    dinit_hashset_t dc23_import_from_parent;

    /* Names unset when inheriting the parent environment. */
    dinit_hashset_t dc23_undefine;

    /* Variables set/modified by this environment object. */
    dinit_hashset_t dc23_set_vars;

    /* Registered listeners. */
    dc23_env_watcher_t **dc23_listeners;
    size_t listener_count;
    size_t listener_capacity;
};

extern dc23_envctx_t dc23_main_env;

static inline void environment_init(dc23_envctx_t *env)
{
    env->dc23_keep_parent_env = true;
    dinit_hashset_init(&env->dc23_import_from_parent);
    dinit_hashset_init(&env->dc23_undefine);
    dinit_hashset_init(&env->dc23_set_vars);
    env->dc23_listeners = nullptr;
    env->listener_count = 0;
    env->listener_capacity = 0;
}

static inline void environment_free(dc23_envctx_t *env)
{
    dinit_hashset_free(&env->dc23_import_from_parent);
    dinit_hashset_free(&env->dc23_undefine);
    dinit_hashset_free(&env->dc23_set_vars);
    free(env->dc23_listeners);
    env->dc23_listeners = nullptr;
    env->listener_count = 0;
    env->listener_capacity = 0;
}

static inline dinit_string_view_t env_find_var_name(const char *var)
{
    const char *dc23_var_ch;
    for (dc23_var_ch = var; *dc23_var_ch != '='; ++dc23_var_ch) {
        if (*dc23_var_ch == '\0') break;
    }
    return dsv_from_parts(var, (size_t)(dc23_var_ch - var));
}

static inline void environment_notify_listeners(dc23_envctx_t *env, const char *dc23_var_and_val,
        bool dc23_overridden)
{
    for (size_t i = 0; i < env->listener_count; i++) {
        env->dc23_listeners[i]->dc23_environ_note(env->dc23_listeners[i], env, dc23_var_and_val, dc23_overridden);
    }
}

/* Return environment variable in form "NAME=VALUE".
 *
 * Ownership: returns true and sets *out to a newly allocated string the caller must free(), or
 * to NULL when the variable is not defined; returns false on allocation failure. One rule for
 * all cases -- the previous version returned a dinit_string_view_t that was a borrow for values
 * set in this environment and a fresh allocation for values inherited from the parent, so the
 * caller had no way to know whether to free it.
 *
 * Assumes the real environment is the parent (see keep_parent_env / import_from_parent).
 *
 * Production code does not call this: the two places upstream uses it (env_map::build's
 * "!import" branch and the client's $VAR resolution) look the name up in an already-built map /
 * read the real environment directly here, which is both cheaper and allocation-free. It stays
 * because it is part of the environment object's public contract (tests/unit/envtests.c pins the
 * ownership rule above) and because it is the obvious way to ask "what does this service see". */
bool environment_get(const dc23_envctx_t *env, const char *name, char **out);

/* Did the build fail (as opposed to producing a legitimately empty environment)? */
bool env_map_failed(const dc23_env_table_t *map);

dc23_env_table_t environment_build_excluding(const dc23_envctx_t *env, const dinit_hashset_t *dc23_exclude);

/* Build a mapping using a parent environment object. */
dc23_env_table_t environment_build_from_parent(const dc23_envctx_t *env, const dc23_envctx_t *dc23_parent_env);

static inline dc23_env_table_t environment_build(const dc23_envctx_t *env)
{
    dinit_hashset_t empty;
    dinit_hashset_init(&empty);
    dc23_env_table_t r = environment_build_excluding(env, &empty);
    dinit_hashset_free(&empty);
    return r;
}

/* Set a variable (name=value string). The string is copied if necessary. */
/* Set `NAME=VALUE` (or clear it if the entry has no value part). Returns false if the
 * variable could not be recorded (out of memory); the caller must treat the environment as
 * not updated rather than assume the value is in effect. */
bool environment_set_var(dc23_envctx_t *env, const char *dc23_var_and_val, bool dc23_notify);

/* Set 'name=value' where the value is of arbitrary length: the "name=value" string is
 * allocated to fit instead of being formatted into a fixed buffer. Used for values that come
 * from the user database (HOME, SHELL, ...), which have no length limit worth hard-coding. */
/* `environment_set_var()` with the value built from name and value, so that a value of any
 * length is stored whole instead of being cut at a fixed buffer size. */
bool environment_set_var_join(dc23_envctx_t *env, const char *name, const char *value);

/* Copy every variable set in 'src' into 'dst' (used to apply a service's env-file to its
 * process environment, as upstream does with its per-service environment object). */
bool environment_merge_from(dc23_envctx_t *dst, const dc23_envctx_t *src);

/* Import a parent variable. */
bool environment_import_parent_var(dc23_envctx_t *env, const char *dc23_var_name);

/* Undefine a variable. */
bool environment_undefine_var(dc23_envctx_t *env, const char *dc23_var_name, bool dc23_notify);

/* Clear all inheritance settings and set variables. */
static inline void environment_clear_no_inherit(dc23_envctx_t *env)
{
    env->dc23_keep_parent_env = false;
    dinit_hashset_clear(&env->dc23_import_from_parent);
    dinit_hashset_clear(&env->dc23_undefine);
    dinit_hashset_clear(&env->dc23_set_vars);
}

static inline bool environment_add_listener(dc23_envctx_t *env, dc23_env_watcher_t *dc23_observer)
{
    if (env->listener_count == env->listener_capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(env->listener_capacity, 4, sizeof(dc23_env_watcher_t *), &new_cap)) {
            return false;
        }
        dc23_env_watcher_t **new_list = realloc(env->dc23_listeners, new_cap * sizeof(dc23_env_watcher_t *));
        if (new_list == nullptr) return false;
        env->dc23_listeners = new_list;
        env->listener_capacity = new_cap;
    }
    env->dc23_listeners[env->listener_count++] = dc23_observer;
    return true;
}

static inline void environment_remove_listener(dc23_envctx_t *env, dc23_env_watcher_t *dc23_observer)
{
    for (size_t i = 0; i < env->listener_count; i++) {
        if (env->dc23_listeners[i] == dc23_observer) {
            env->dc23_listeners[i] = env->dc23_listeners[--env->listener_count];
            return;
        }
    }
}

/* Read environment variables from a file.
 * One non-generic function handles every value type; logging callbacks are supplied via
 * function pointers. Implemented in dinit-env.c. */
bool dc23_read_env_file(const char *file, int dc23_find_fd, bool dc23_log_warnings, dc23_envctx_t *env,
        bool dc23_throw_on_open_fault);

typedef void (*log_invalid_setting_fn)(const void *ctx, int dc23_line_num);
typedef void (*log_bad_command_fn)(const void *ctx, int dc23_line_num);

void dc23_log_bad_env(const void *ctx, int dc23_line_num);
void dc23_log_bad_env_cmd(const void *ctx, int dc23_line_num);

bool read_env_file_with_loggers(const char *dc23_env_file_path, int dc23_find_fd, bool dc23_log_warnings,
        dc23_envctx_t *env, bool dc23_throw_on_no_file, const void *log_ctx,
        log_invalid_setting_fn dc23_log_inv_opt, log_bad_command_fn dc23_log_bad_cmd);

#endif /* DINIT_ENV_H_INCLUDED */
