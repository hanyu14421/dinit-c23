#ifndef DINIT_ENV_H_INCLUDED
#define DINIT_ENV_H_INCLUDED 1

/* Environment handling for dinit.
 *
 * The C++ environment class is replaced by a struct plus associated functions. std::unordered_set
 * is replaced by dinit_hashset_t from dinit-util.h. std::vector is replaced by dinit_vector_t.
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

#ifdef __cplusplus
extern "C" {
#endif

struct environment;

/* Environment change listener vtable. */
typedef struct env_listener {
    void (*environ_event)(struct env_listener *listener, struct environment *env,
            const char *name_and_val, bool overridden);
} env_listener_t;

/* Forward declaration for env_map. */
typedef struct environment environment_t;

/* Non-owning list of environment variables suitable for exec, terminated by nullptr.
 * The actual strings are owned by the environment object. */
typedef struct env_map {
    const char **env_list;        /* nullptr-terminated */
    size_t env_list_count;        /* excluding final nullptr */
    size_t env_list_capacity;
    /* Set when the map could not be built completely. A failed map is empty, and callers must
     * treat it as an error: handing a service a partial environment silently changes what it
     * runs with, and an excluded variable could reappear. */
    bool failed;
    /* name -> index mapping is intentionally omitted from the header; the implementation keeps an
     * internal hash table. */
    void *var_map_opaque;
} env_map_t;

void env_map_init(env_map_t *map);
void env_map_free(env_map_t *map);
const char *env_map_lookup(const env_map_t *map, const dinit_string_view_t *name);

struct environment {
    bool keep_parent_env;

    /* Variables to keep from parent (if keep_parent_env is false). */
    dinit_hashset_t import_from_parent;

    /* Variables to remove (if keep_parent_env is true). */
    dinit_hashset_t undefine;

    /* Variables set/modified by this environment object. */
    dinit_hashset_t set_vars;

    /* Registered listeners. */
    env_listener_t **listeners;
    size_t listener_count;
    size_t listener_capacity;
};

extern environment_t main_env;

static inline void environment_init(environment_t *env)
{
    env->keep_parent_env = true;
    dinit_hashset_init(&env->import_from_parent);
    dinit_hashset_init(&env->undefine);
    dinit_hashset_init(&env->set_vars);
    env->listeners = nullptr;
    env->listener_count = 0;
    env->listener_capacity = 0;
}

static inline void environment_free(environment_t *env)
{
    dinit_hashset_free(&env->import_from_parent);
    dinit_hashset_free(&env->undefine);
    dinit_hashset_free(&env->set_vars);
    free(env->listeners);
    env->listeners = nullptr;
    env->listener_count = 0;
    env->listener_capacity = 0;
}

static inline dinit_string_view_t env_find_var_name(const char *var)
{
    const char *var_ch;
    for (var_ch = var; *var_ch != '='; ++var_ch) {
        if (*var_ch == '\0') break;
    }
    return dsv_from_parts(var, (size_t)(var_ch - var));
}

static inline void environment_notify_listeners(environment_t *env, const char *var_and_val,
        bool overridden)
{
    for (size_t i = 0; i < env->listener_count; i++) {
        env->listeners[i]->environ_event(env->listeners[i], env, var_and_val, overridden);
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
bool environment_get(const environment_t *env, const char *name, char **out);

/* Did the build fail (as opposed to producing a legitimately empty environment)? */
bool env_map_failed(const env_map_t *map);

env_map_t environment_build_excluding(const environment_t *env, const dinit_hashset_t *exclude);

/* Build a mapping using a parent environment object. */
env_map_t environment_build_from_parent(const environment_t *env, const environment_t *parent_env);

static inline env_map_t environment_build(const environment_t *env)
{
    dinit_hashset_t empty;
    dinit_hashset_init(&empty);
    env_map_t r = environment_build_excluding(env, &empty);
    dinit_hashset_free(&empty);
    return r;
}

/* Set a variable (name=value string). The string is copied if necessary. */
/* Set `NAME=VALUE` (or clear it if the entry has no value part). Returns false if the
 * variable could not be recorded (out of memory); the caller must treat the environment as
 * not updated rather than assume the value is in effect. */
bool environment_set_var(environment_t *env, const char *var_and_val, bool notify);

/* Set 'name=value' where the value is of arbitrary length: the "name=value" string is
 * allocated to fit instead of being formatted into a fixed buffer. Used for values that come
 * from the user database (HOME, SHELL, ...), which have no length limit worth hard-coding. */
/* `environment_set_var()` with the value built from name and value, so that a value of any
 * length is stored whole instead of being cut at a fixed buffer size. */
bool environment_set_var_join(environment_t *env, const char *name, const char *value);

/* Copy every variable set in 'src' into 'dst' (used to apply a service's env-file to its
 * process environment, as upstream does with its per-service environment object). */
bool environment_merge_from(environment_t *dst, const environment_t *src);

/* Import a parent variable. */
bool environment_import_parent_var(environment_t *env, const char *var_name);

/* Undefine a variable. */
bool environment_undefine_var(environment_t *env, const char *var_name, bool notify);

/* Clear all inheritance settings and set variables. */
static inline void environment_clear_no_inherit(environment_t *env)
{
    env->keep_parent_env = false;
    dinit_hashset_clear(&env->import_from_parent);
    dinit_hashset_clear(&env->undefine);
    dinit_hashset_clear(&env->set_vars);
}

static inline bool environment_add_listener(environment_t *env, env_listener_t *listener)
{
    if (env->listener_count == env->listener_capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(env->listener_capacity, 4, sizeof(env_listener_t *), &new_cap)) {
            return false;
        }
        env_listener_t **new_list = realloc(env->listeners, new_cap * sizeof(env_listener_t *));
        if (new_list == nullptr) return false;
        env->listeners = new_list;
        env->listener_capacity = new_cap;
    }
    env->listeners[env->listener_count++] = listener;
    return true;
}

static inline void environment_remove_listener(environment_t *env, env_listener_t *listener)
{
    for (size_t i = 0; i < env->listener_count; i++) {
        if (env->listeners[i] == listener) {
            env->listeners[i] = env->listeners[--env->listener_count];
            return;
        }
    }
}

/* Read environment variables from a file.
 * The C++ template overloads and inline parser are replaced by a single non-template function;
 * logging callbacks are supplied via function pointers.
 *
 * TODO: full implementation belongs in a .c file; the signature is retained here. */
bool read_env_file(const char *file, int resolve_fd, bool log_warnings, environment_t *env,
        bool throw_on_open_failure);

typedef void (*log_invalid_setting_fn)(const void *ctx, int line_num);
typedef void (*log_bad_command_fn)(const void *ctx, int line_num);

void log_bad_env(const void *ctx, int line_num);
void log_bad_env_cmd(const void *ctx, int line_num);

bool read_env_file_with_loggers(const char *env_file_path, int resolve_fd, bool log_warnings,
        environment_t *env, bool throw_on_no_file, const void *log_ctx,
        log_invalid_setting_fn log_inv_setting, log_bad_command_fn log_bad_cmd);

#ifdef __cplusplus
}
#endif

#endif /* DINIT_ENV_H_INCLUDED */
