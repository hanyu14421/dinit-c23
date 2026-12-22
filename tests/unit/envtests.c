/* envtests.c - unit tests for the environment object.
 *
 * These exercise the three-state model of an environment: variables inherited from
 * the real environment, variables explicitly imported, and variables set/undefined by
 * the environment object itself; plus the layering done when an environment is built
 * "on top of" another environment object.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "env/dinit-env.h"

static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Fetch a variable and report its value ("NAME=VAL"), or NULL. The returned string is owned by
 * this helper (freed on the next call): environment_get() now hands out a copy the caller owns,
 * so there is nothing to leak and nothing borrowed from the environment. */
static const char *get_value(environment_t *env, const char *name)
{
    static char *held = NULL;
    free(held);
    held = NULL;
    if (!environment_get(env, name, &held)) return NULL;
    return held;
}

static void check_value(environment_t *env, const char *name, const char *expected)
{
    const char *actual = get_value(env, name);
    checks_run++;
    if (expected == NULL) {
        if (actual != NULL) {
            checks_failed++;
            printf("FAIL %s: expected undefined, got \"%s\"\n", name, actual);
        }
        return;
    }
    if (actual == NULL) {
        checks_failed++;
        printf("FAIL %s: expected \"%s\", got undefined\n", name, expected);
        return;
    }
    if (strcmp(actual, expected) != 0) {
        checks_failed++;
        printf("FAIL %s: expected \"%s\", got \"%s\"\n", name, expected, actual);
    }
}

/* Ported from envtests.cc test_env_1. */
static void case_env_1(void)
{
    printf("test_env_1...                ");

    clearenv();

    environment_t env;
    environment_init(&env);

    check_value(&env, "ABC", NULL);

    environment_set_var(&env, "ABC=DEF", false);
    check_value(&env, "ABC", "ABC=DEF");

    /* A variable set in the object shadows the real environment. */
    setenv("ABC", "GHIJK", 1);
    check_value(&env, "ABC", "ABC=DEF");

    /* Importing it replaces the value with the parent's. */
    environment_import_parent_var(&env, "ABC");
    check_value(&env, "ABC", "ABC=GHIJK");

    /* Clearing inheritance drops everything, including imported variables. */
    environment_clear_no_inherit(&env);
    check_value(&env, "ABC", NULL);

    environment_import_parent_var(&env, "ABC");
    check_value(&env, "ABC", "ABC=GHIJK");

    environment_free(&env);
    clearenv();

    printf("PASSED\n");
}

/* Ported from envtests.cc test_env_2: build an environment on top of another environment object
 * and check the resulting process environment (the values a child would see). */
static void case_env_2(void)
{
    printf("test_env_2...                ");

    clearenv();

    environment_t env1; /* parent */
    environment_t env2;
    environment_init(&env1);
    environment_init(&env2);

    setenv("VAR1", "VAR1-env", 1); /* inherited straight through */
    setenv("VAR2", "VAR2-env", 1); /* overridden in env1 */
    setenv("VAR3", "VAR3-env", 1); /* undefined in env1 */
    setenv("VAR4", "VAR4-env", 1); /* undefined in env1, overridden in env2 */
    setenv("VAR5", "VAR5-env", 1); /* overridden in env2 */
    setenv("VAR6", "VAR6-env", 1); /* overridden in both */
    setenv("VAR7", "VAR7-env", 1); /* overridden in env1, undefined in env2 */
    setenv("VAR8", "VAR8-env", 1); /* undefined in env2 */

    environment_set_var(&env1, "VAR2=VAR2-env1", false);
    environment_undefine_var(&env1, "VAR3", false);
    environment_undefine_var(&env1, "VAR4", false);
    environment_set_var(&env1, "VAR6=VAR6-env1", false);
    environment_set_var(&env1, "VAR7=VAR7-env1", false);

    environment_set_var(&env2, "VAR4=VAR4-env2", false);
    environment_set_var(&env2, "VAR5=VAR5-env2", false);
    environment_set_var(&env2, "VAR6=VAR6-env2", false);
    environment_undefine_var(&env2, "VAR7", false);
    environment_undefine_var(&env2, "VAR8", false);

    env_map_t mapping = environment_build_from_parent(&env2, &env1);

    /* size() == 6: five variables plus the null terminator. */
    CHECK(mapping.env_list != NULL);
    size_t listed = 0;
    while (mapping.env_list[listed] != NULL) listed++;
    CHECK(listed == 5);
    CHECK(mapping.env_list_count == 5);

    struct expected {
        const char *name;
        const char *value;
    };
    const struct expected expectations[] = {
        { "VAR1", "VAR1-env" },
        { "VAR2", "VAR2-env1" },
        { "VAR3", NULL },
        { "VAR4", "VAR4-env2" },
        { "VAR5", "VAR5-env2" },
        { "VAR6", "VAR6-env2" },
        { "VAR7", NULL },
        { "VAR8", NULL },
    };

    for (size_t i = 0; i < sizeof(expectations) / sizeof(expectations[0]); i++) {
        const char *want = expectations[i].value;
        size_t name_len = strlen(expectations[i].name);
        const char *found = NULL;
        for (size_t j = 0; j < mapping.env_list_count; j++) {
            const char *vv = mapping.env_list[j];
            if (strncmp(vv, expectations[i].name, name_len) == 0 && vv[name_len] == '=') {
                found = vv + name_len + 1;
                break;
            }
        }
        checks_run++;
        if (want == NULL) {
            if (found != NULL) {
                checks_failed++;
                printf("FAIL %s: expected undefined, got \"%s\"\n", expectations[i].name, found);
            }
        }
        else if (found == NULL) {
            checks_failed++;
            printf("FAIL %s: expected \"%s\", variable not found\n", expectations[i].name, want);
        }
        else if (strcmp(found, want) != 0) {
            checks_failed++;
            printf("FAIL %s: expected \"%s\", got \"%s\"\n", expectations[i].name, want, found);
        }
    }

    env_map_free(&mapping);
    environment_free(&env1);
    environment_free(&env2);
    clearenv();

    printf("PASSED\n");
}

/* environment_set_var_join() exists so that values taken from the user database (HOME, SHELL,
 * pw_name) are not formatted into a fixed buffer: a long home directory must come out whole,
 * not silently truncated to fit. */
static void case_set_var_join(void)
{
    printf("case_set_var_join...         ");

    environment_t env;
    environment_init(&env);

    /* 4000 characters: far past any fixed buffer the old implementation could have used. */
    size_t value_len = 4000;
    char *value = malloc(value_len + 1);
    for (size_t i = 0; i < value_len; ++i) value[i] = 'h';
    value[value_len] = '\0';

    environment_set_var_join(&env, "HOME", value);

    char *v = NULL;
    CHECK(environment_get(&env, "HOME", &v));
    checks_run++;
    if (v == NULL) {
        checks_failed++;
        printf("FAIL HOME: expected a value, got undefined\n");
    }
    else if (strlen(v) != 5 + value_len || memcmp(v, "HOME=", 5) != 0
            || memcmp(v + 5, value, value_len) != 0) {
        checks_failed++;
        printf("FAIL HOME: value was truncated or altered (%zu bytes, expected %zu)\n",
                strlen(v), 5 + value_len);
    }
    free(v);

    /* The value is copied: reusing the caller's buffer must not change what the environment
     * holds, and the returned string must not alias anything the environment owns. */
    memset(value, 'x', value_len);
    CHECK(environment_get(&env, "HOME", &v));
    checks_run++;
    if (v == NULL || strlen(v) != 5 + value_len || memcmp(v + 5, value, value_len) == 0) {
        checks_failed++;
        printf("FAIL HOME: environment still shares the caller's buffer\n");
    }
    free(v);

    free(value);
    environment_free(&env);

    printf("PASSED\n");
}

int main(void)
{
    case_env_1();
    case_env_2();
    case_set_var_join();

    printf("\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}