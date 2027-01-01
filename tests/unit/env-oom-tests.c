/* env-oom-tests.c - allocation-failure coverage for environment_build_from_parent().
 *
 * Issue #2: env_map_init() allocates the name index and cannot report failure, so a map can
 * exist with var_map_opaque == NULL. When the parent environment contributes no entries the
 * copy loop never calls env_map_table_insert(), so it never returns early; an environment with
 * a non-empty `undefine` or `set_vars` set then reached
 *
 *     env_map_table_lookup((env_map_table_t *)map.var_map_opaque, name)
 *
 * with a null table, and env_map_table_lookup() dereferenced t->bucket_count. That is a
 * statically visible null dereference that only shows up when the allocator is already failing
 * -- exactly when a crash is least useful.
 *
 * Issue #4: the set_vars loop used to ignore env_map_table_insert()'s result, which could leave
 * a variable in env_list that no lookup could find (a map with an entry and no index for it).
 *
 * Both are reached only under allocation failure, so this test walks every allocation point of
 * the sequence with the failalloc shim and asserts two things for each one:
 *
 *   1. the build returns (no crash), and
 *   2. the result is internally consistent: every entry in env_list can be found by name.
 *
 * Usage: LD_PRELOAD=<build>/libfailalloc.so ./env-oom-tests [-v]
 *        (without the shim the suite skips, exit 77)
 *
 * SPDX-License-Identifier: 0BSD
 */

#include "fn-symbol.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "env/dinit-env.h"

static int dc23_verbose;
static int checks;
static int failures;

#define CHECK(cond, ...) do { \
        checks++; \
        if (!(cond)) { \
            failures++; \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__); \
            printf("\n"); \
        } \
    } while (0)

static void (*shim_arm)(long);
static void (*shim_disarm)(void);
static long (*shim_count)(void);
static void (*shim_trace)(int);
static void (*shim_arm2)(long, long);

/* Name-only comparison ("PUNDEF" matches "PUNDEF=x"). */
static bool env_name_is(const char *var, const char *name)
{
    dinit_string_view_t n = env_find_var_name(var);
    size_t len = strlen(name);
    return n.len == len && memcmp(n.s, name, len) == 0;
}

/* One scenario: an environment whose parent contributes nothing, with entries in `undefine`
 * and/or `set_vars`. `parent_has_vars` adds one inherited variable so the parent copy loop does
 * run (that path already checked insertion and bailed out).
 *
 * Returns the number of entries the built map ended up with, or -1 if it is inconsistent. */
static int run_scenario(bool with_undefine, bool with_set_vars, bool parent_has_vars,
        int extra_vars, long *build_allocs)
{
    /* Every scenario starts from an empty environ so that "empty parent" is really empty and a
     * variable set by an earlier scenario cannot leak in. */
    clearenv();

    dc23_envctx_t parent;
    dc23_envctx_t env;
    environment_init(&parent);
    environment_init(&env);
    env.dc23_keep_parent_env = true;

    if (parent_has_vars) {
        /* environment_build() walks the real environ, so the parent contributes through it, not
         * through the parent object's own set_vars. */
        setenv("PINHERIT", "from-parent", 1);
    }
    /* An undefine that fails keeps the variable (that is the documented behaviour), so only
     * the ones that reported success can be expected to stay out of the result. */
    bool undef_pundef_ok = true;
    bool undef_pinherit_ok = true;
    if (with_undefine) {
        undef_pundef_ok = environment_undefine_var(&env, "PUNDEF", false);
        undef_pinherit_ok = environment_undefine_var(&env, "PINHERIT", false);
    }
    if (with_set_vars) {
        environment_set_var(&env, "PSET=from-set", false);
        environment_set_var(&env, "PSET2=second", false);
    }
    /* Enough variables to force more than one rehash of the name index: the first bucket array
     * has 16 slots and grows at 3/4 load, so 40 entries go through two rehashes (issue #21: the
     * old array must stay owned by the table until the new one exists). */
    for (int i = 0; i < extra_vars; i++) {
        char var[64];
        snprintf(var, sizeof var, "PMANY%02d=value-%d", i, i);
        environment_set_var(&env, var, false);
    }

    dc23_env_table_t map = environment_build_from_parent(&env, &parent);
    if (build_allocs != NULL) *build_allocs = shim_count != NULL ? shim_count() : 0;
    /* A build that reports failure must not hand back a partial environment: callers exec with
     * whatever is in the list. */
    if (env_map_failed(&map)) {
        CHECK(map.env_list_count == 0, "a failed build left %zu entries behind",
                map.env_list_count);
        env_map_free(&map);
        environment_free(&env);
        environment_free(&parent);
        return 0;   /* "could not build" is an acceptable outcome; a wrong build is not */
    }
    /* Stop injecting before looking at the result: env_map_lookup() allocates a name buffer, and
     * an armed shim that has not fired yet (because a disabled branch skipped its allocation)
     * would fail that allocation and make the map look inconsistent when it is not. */
    if (shim_disarm != NULL) shim_disarm();

    /* The index may be gone (that is the point of scenario #2) but never inconsistent: an entry
     * that env_list holds must be findable, otherwise a later set/remove would append a second
     * copy of the same name and lookups would disagree with the list. */
    int bad = 0;

    /* A variable the description explicitly marked "undefined" must never reach the child
     * environment, whatever allocation failed on the way. Checking the list (not the index)
     * keeps this independent of the index being available at all. */
    {
        for (size_t i = 0; i < map.env_list_count; i++) {
            if ((undef_pundef_ok && env_name_is(map.dc23_env_list[i], "PUNDEF"))
                    || (undef_pinherit_ok && env_name_is(map.dc23_env_list[i], "PINHERIT"))) {
                bad = 1;
                if (dc23_verbose) {
                    printf("  leaked: undefined variable \"%s\" is in the built environment\n",
                            map.dc23_env_list[i]);
                }
                break;
            }
        }
    }
    if (bad) {
        env_map_free(&map);
        environment_free(&env);
        environment_free(&parent);
        return -1;
    }

    for (size_t i = 0; i < map.env_list_count; i++) {
        const char *var = map.dc23_env_list[i];
        dinit_string_view_t name = env_find_var_name(var);
        const char *val = env_map_lookup(&map, &name);
        if (val == NULL) {
            bad = 1;
            if (dc23_verbose) {
                printf("  inconsistent: entry \"%s\" is listed but not indexed\n", var);
            }
            break;
        }
    }

    int count = bad ? -1 : (int)map.env_list_count;
    env_map_free(&map);
    environment_free(&env);
    environment_free(&parent);
    return count;
}

/* `environment_set_var()` / `environment_set_var_join()` now report failure. The caller has to
 * be able to tell "the variable is set" from "we could not set it": a service started with half
 * of its environment is a real failure, not a degraded success.
 *
 * Sweeping the first few injection points checks the invariant, not one code path: whenever the
 * call returns true the variable must be visible in the built map, and whenever it returns false
 * it must not be there half-set. */
static void probe_set_var(long arm)
{
    clearenv();

    dc23_envctx_t parent;
    dc23_envctx_t env;
    environment_init(&parent);
    environment_init(&env);
    env.dc23_keep_parent_env = true;

    shim_arm(arm);
    bool set_ok = environment_set_var(&env, "PNEW=value", false);
    bool join_ok = environment_set_var_join(&env, "PJOINED", "value");
    shim_disarm();

    dc23_env_table_t map = environment_build_from_parent(&env, &parent);

    dinit_string_view_t n = dsv_from_parts("PNEW", 4);
    const char *v = env_map_lookup(&map, &n);
    CHECK(set_ok == (v != NULL), "arm=%ld: set_var returned %s but the variable is %s",
            arm, set_ok ? "true" : "false", v != NULL ? "present" : "absent");
    if (v != NULL) {
        CHECK(strcmp(v, "value") == 0, "arm=%ld: set_var stored \"%s\" instead of \"value\"", arm, v);
    }

    n = dsv_from_parts("PJOINED", 7);
    v = env_map_lookup(&map, &n);
    CHECK(join_ok == (v != NULL), "arm=%ld: set_var_join returned %s but the variable is %s",
            arm, join_ok ? "true" : "false", v != NULL ? "present" : "absent");

    env_map_free(&map);
    environment_free(&env);
    environment_free(&parent);
}

/* A modification that reports failure must leave the previous state exactly as it was. This is
 * the invariant the reviewers asked for, and it is checked against the built map (what a child
 * process would actually see), not against internal sets: an overwrite that fails must leave the
 * old value usable, and an undefine that fails must leave the variable set. */
static void probe_atomic(long arm)
{
    dinit_string_view_t n = dsv_from_parts("POLD", 4);

    /* (1) Failed overwrite of an existing variable. */
    {
        clearenv();
        dc23_envctx_t parent;
        dc23_envctx_t env;
        environment_init(&parent);
        environment_init(&env);
        env.dc23_keep_parent_env = true;
        CHECK(environment_set_var(&env, "POLD=old", false), "seeding POLD must work");

        shim_arm(arm);
        bool ok = environment_set_var(&env, "POLD=new", false);
        shim_disarm();

        dc23_env_table_t map = environment_build_from_parent(&env, &parent);
        const char *v = env_map_lookup(&map, &n);
        CHECK(ok ? (v != nullptr && strcmp(v, "new") == 0)
                 : (v != nullptr && strcmp(v, "old") == 0),
                "arm=%ld: overwrite %s but the variable is \"%s\"", arm,
                ok ? "succeeded" : "failed", v != nullptr ? v : "(absent)");
        env_map_free(&map);
        environment_free(&env);
        environment_free(&parent);
    }

    /* (2) Failed undefine of an existing variable: it must still be there, not "inherited". */
    {
        clearenv();
        dc23_envctx_t parent;
        dc23_envctx_t env;
        environment_init(&parent);
        environment_init(&env);
        env.dc23_keep_parent_env = true;
        CHECK(environment_set_var(&env, "POLD=old", false), "seeding POLD must work");

        shim_arm(arm);
        bool ok = environment_undefine_var(&env, "POLD", false);
        shim_disarm();

        dc23_env_table_t map = environment_build_from_parent(&env, &parent);
        const char *v = env_map_lookup(&map, &n);
        CHECK(ok ? (v == nullptr) : (v != nullptr && strcmp(v, "old") == 0),
                "arm=%ld: undefine %s but the variable is \"%s\"", arm,
                ok ? "succeeded" : "failed", v != nullptr ? v : "(absent)");
        env_map_free(&map);
        environment_free(&env);
        environment_free(&parent);
    }

    /* (3) Failed "import from parent": the old own value must survive. */
    {
        clearenv();
        dc23_envctx_t parent;
        dc23_envctx_t env;
        environment_init(&parent);
        environment_init(&env);
        env.dc23_keep_parent_env = false;   /* makes the import mark allocate */
        CHECK(environment_set_var(&env, "POLD=old", false), "seeding POLD must work");

        shim_arm(arm);
        bool ok = environment_import_parent_var(&env, "POLD");
        shim_disarm();

        dc23_env_table_t map = environment_build_from_parent(&env, &parent);
        const char *v = env_map_lookup(&map, &n);
        /* Success means the variable now comes from the (empty) parent, so it is gone. */
        CHECK(ok ? (v == nullptr) : (v != nullptr && strcmp(v, "old") == 0),
                "arm=%ld: import %s but the variable is \"%s\"", arm,
                ok ? "succeeded" : "failed", v != nullptr ? v : "(absent)");
        env_map_free(&map);
        environment_free(&env);
        environment_free(&parent);
    }
}

/* environment_build() -- the path behind the settings environment and behind the parent map --
 * has its own copy of the inheritance rules. A variable the description explicitly undefined must
 * not be inherited there either, and no allocation failure may resurrect it. */
static void probe_build_direct(long arm)
{
    clearenv();
    setenv("PDIRECT", "from-parent", 1);

    dc23_envctx_t env;
    environment_init(&env);
    env.dc23_keep_parent_env = true;
    CHECK(environment_undefine_var(&env, "PDIRECT", false),
            "arm=%ld: recording an undefine must succeed before the build", arm);

    shim_arm(arm);
    dc23_env_table_t map = environment_build(&env);
    shim_disarm();

    if (env_map_failed(&map)) {
        CHECK(map.env_list_count == 0, "arm=%ld: a failed build left %zu entries behind", arm,
                map.env_list_count);
    }
    else {
        for (size_t i = 0; i < map.env_list_count; i++) {
            CHECK(!env_name_is(map.dc23_env_list[i], "PDIRECT"),
                    "arm=%ld: undefined variable \"%s\" reached the built environment", arm,
                    map.dc23_env_list[i]);
            dinit_string_view_t n = env_find_var_name(map.dc23_env_list[i]);
            CHECK(env_map_lookup(&map, &n) != nullptr,
                    "arm=%ld: entry \"%s\" is listed but not indexed", arm, map.dc23_env_list[i]);
        }
    }
    env_map_free(&map);
    environment_free(&env);
    unsetenv("PDIRECT");
}


/* The environment-file reader, under allocation failure.
 *
 * Round 52 added the "!clear" / "!unset" / "!import" directives, and every one of them allocates
 * (the argument copy, the rebuilt "NAME=VALUE" line). A failure in the middle of a file must
 * surface as a failed read -- the caller then refuses to start the service -- and must not leave
 * the environment claiming to have inherited things it did not. Injection covers exactly the
 * allocations one clean read makes, counted the same way as the scenarios above.
 */
/* Read the file and check what came out. The injection is disarmed *before* the environment is
 * built: the build is a separate step with its own scenarios above, and leaving it armed here
 * made a build-time failure look like a read-time one. */
static bool read_directive_file(dc23_envctx_t *env)
{
    environment_init(env);
    return dc23_read_env_file("env-oom-out.env", -1, false, env, true);
}

static void probe_env_file(long arm)
{
    static bool wrote = false;
    if (!wrote) {
        FILE *f = fopen("env-oom-out.env", "w");
        if (f == NULL) {
            CHECK(false, "cannot write env-oom-out.env");
            return;
        }
        fputs("!clear\n!import FINHERIT\n!import FINHERIT\nFDROP=drop-me\n!unset FDROP\n"
                "FSET=set-me\n", f);
        fclose(f);
        wrote = true;
    }

    setenv("FINHERIT", "from-parent", 1);

    dc23_envctx_t env;
    if (arm >= 0) shim_arm(arm);
    bool ok = read_directive_file(&env);
    shim_disarm();

    if (arm == -1) {
        /* Uninjected control: the file must be read whole. */
        CHECK(ok, "uninjected read of a directive file must succeed");
        CHECK(!env.dc23_keep_parent_env, "\"!clear\" must leave inheritance off");
    }
    else if (!ok) {
        /* A failed read is allowed to have applied part of the file; what is not allowed is
         * calling it success (the caller would then start the service with a half-applied
         * environment) or corrupting the environment object. */
        environment_free(&env);
        return;
    }

    dc23_envctx_t parent;
    environment_init(&parent);
    dc23_env_table_t map = environment_build_from_parent(&env, &parent);
    CHECK(!env_map_failed(&map), "arm=%ld: the build after the read failed", arm);
    CHECK(map.env_list_count == 2, "arm=%ld: expected 2 entries (FINHERIT, FSET), got %zu", arm,
            map.env_list_count);
    CHECK(!env.dc23_keep_parent_env, "arm=%ld: inheritance is still on after \"!clear\"", arm);
    env_map_free(&map);
    environment_free(&parent);
    environment_free(&env);
}

struct scenario {
    const char *name;
    bool dc23_undefine;
    bool dc23_set_vars;
    bool parent_vars;
    int extra_vars;
};

static const struct scenario scenarios[] = {
    { "undefine only, empty parent (issue #2 path a)", true,  false, false, 0 },
    { "set_vars only, empty parent (issue #2 path b)", false, true,  false, 0 },
    { "undefine + set_vars, empty parent",             true,  true,  false, 0 },
    { "undefine + set_vars, parent contributes",       true,  true,  true,  0 },
    { "enough variables to rehash twice (issue #21)",  false, false, false, 40 },
};

#define NUM_SCENARIOS (sizeof(scenarios) / sizeof(scenarios[0]))

int main(int argc, char **argv)
{
    long single_arm = -1;
    int want_trace = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) dc23_verbose = 1;
        else if (strcmp(argv[i], "--trace") == 0) want_trace = 1;
        else if (strcmp(argv[i], "--arm") == 0 && i + 1 < argc) single_arm = strtol(argv[++i], NULL, 10);
        else {
            printf("usage: LD_PRELOAD=<build>/libfailalloc.so %s [-v] [--trace] [--arm N]\n", argv[0]);
            return 2;
        }
    }

    fn_symbol_resolve(&shim_arm, sizeof shim_arm, RTLD_DEFAULT, "failalloc_arm");
    fn_symbol_resolve(&shim_disarm, sizeof shim_disarm, RTLD_DEFAULT, "failalloc_disarm");
    fn_symbol_resolve(&shim_count, sizeof shim_count, RTLD_DEFAULT, "failalloc_count");
    fn_symbol_resolve(&shim_trace, sizeof shim_trace, RTLD_DEFAULT, "failalloc_trace");
    fn_symbol_resolve(&shim_arm2, sizeof shim_arm2, RTLD_DEFAULT, "failalloc_arm2");
    if (shim_arm == NULL || shim_disarm == NULL || shim_count == NULL) {
        /* meson sets FAILALLOC_EXPECTED when it puts the shim on LD_PRELOAD. If the harness
         * says it preloaded the shim and the symbols are not there, the run is broken (the
         * library was not built, or the path is wrong) -- not "this test does not apply here".
         * A fresh clone that runs `meson test` right after `meson setup` used to skip all three
         * OOM suites silently, because the preload failed and only a "SKIP" line said so. */
        if (getenv("FAILALLOC_EXPECTED") != NULL) {
            printf("FAIL: FAILALLOC_EXPECTED is set but libfailalloc.so is not preloaded\n");
            return 1;
        }
        printf("SKIP: libfailalloc.so is not preloaded (LD_PRELOAD)\n");
        return 77;
    }

    /* environment_build() reads the real environ; start from nothing so that "empty parent"
     * really is empty and the injection counts stay stable. */
    clearenv();

    if (want_trace && shim_trace != NULL) shim_trace(1);

    for (long arm = 1; arm <= 8; arm++) {
        probe_set_var(arm);
        probe_atomic(arm);
        probe_build_direct(arm);
    }

    /* Count the allocations of one uninjected read, then fail each of them in turn. */
    long env_file_points = 0;
    {
        probe_env_file(-1);      /* writes the file and checks the clean result */
        dc23_envctx_t env;
        shim_arm(0x7fffffffL);
        (void)read_directive_file(&env);
        long allocations = shim_count != NULL ? shim_count() : 0;
        shim_disarm();
        environment_free(&env);
        if (dc23_verbose) printf("env file: %ld allocation points\n", allocations);
        env_file_points = allocations;
        for (long k = 1; k <= allocations; k++) {
            if (single_arm >= 0 && k != single_arm) continue;
            probe_env_file(k);
        }
    }

    long total = 0;

    for (size_t s = 0; s < NUM_SCENARIOS; s++) {
        const struct scenario *sc = &scenarios[s];

        /* Count the allocations of one uninjected run, so the arm sweep covers exactly them. */
        long allocations = 0;
        shim_arm(0x7fffffffL); /* arm without firing: just reset the allocation counter */
        int baseline = run_scenario(sc->dc23_undefine, sc->dc23_set_vars, sc->parent_vars, sc->extra_vars, &allocations);
        shim_disarm();

        CHECK(baseline >= 0, "%s: uninjected build must be consistent", sc->name);

        if (dc23_verbose) {
            printf("%s: %ld allocation points (built %d entries)\n", sc->name, allocations,
                    baseline);
        }

        for (long k = 1; k <= allocations; k++) {
            if (single_arm >= 0 && k != single_arm) continue;
            bool old = dc23_verbose;
            shim_arm(k);
            int built = run_scenario(sc->dc23_undefine, sc->dc23_set_vars, sc->parent_vars, sc->extra_vars, NULL);
            if (old && built < 0) {
                printf("  arm=%ld produced an inconsistent map\n", k);
            }
            /* -1 is the consistency failure; any non-negative count is an acceptable outcome:
             * the build either degraded (fewer entries) or completed. */
            CHECK(built >= 0, "%s: arm=%ld left an entry that no lookup can find", sc->name, k);
            total++;
        }

        /* Two failures in a row: the index allocation fails and so does the retry made right
         * after it (env_map_ensure_table()). That is the only way to reach the null-index
         * lookups in environment_build_from_parent() -- a one-shot injector always leaves the
         * retry a working allocator. */
        if (shim_arm2 != NULL) {
            for (long k = 1; k <= allocations; k++) {
                for (long gap = 1; gap <= 3 && k + gap <= allocations; gap++) {
                    shim_arm2(k, k + gap);
                    int built = run_scenario(sc->dc23_undefine, sc->dc23_set_vars, sc->parent_vars, sc->extra_vars, NULL);
                    CHECK(built >= 0,
                            "%s: arm2=(%ld,%ld) left an entry that no lookup can find",
                            sc->name, k, k + gap);
                    total++;
                }
            }
        }
    }

    printf("env-oom: %ld injection points across %zu scenarios, plus %ld in the env-file reader\n",
            total, NUM_SCENARIOS, env_file_points);

    if (failures == 0) {
        printf("PASSED (%d checks)\n", checks);
        return 0;
    }
    printf("FAILED (%d of %d checks)\n", failures, checks);
    return 1;
}
