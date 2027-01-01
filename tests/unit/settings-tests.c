/* settings-tests.c - consistency tests for all_settings[].
 *
 * The parser dispatches on setting_id_t with `switch`, and -Wswitch makes a table
 * entry without a `case` a compile-time complaint. That guard covers one direction
 * only: it says every id has a branch, not that every id is in the table once.
 *
 * A duplicated id, a name registered twice, or an id that no entry carries all pass
 * the compiler silently -- the array size is still right, so the _Static_assert in
 * settings.c is happy too. Those are the failures this file exists for: they make a
 * setting silently resolve to the wrong handler, or become unreachable, with the
 * build green throughout.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "service/dinit-settings.h"
#include "service/load-service.h"

static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_MSG(cond, fmt, ...) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL %s:%d: %s: " fmt "\n", __FILE__, __LINE__, #cond, __VA_ARGS__); \
    } \
} while (0)

/* Number of real entries (everything before the terminating sentinel). */
static size_t entry_count(void)
{
    size_t n = 0;
    while (all_settings[n].setting_str != NULL) n++;
    return n;
}

static void test_sentinel(void)
{
    size_t n = entry_count();

    /* The sentinel is the last element and is the only one with a null name. The
     * lookup loop and the _Static_assert both depend on that. */
    CHECK(n + 1 == (size_t)SETTING_LAST + 1);
    CHECK(all_settings[n].setting_str == NULL);
    CHECK(all_settings[n].setting_id == SETTING_LAST);
}

static void test_ids_dense_and_unique(void)
{
    size_t n = entry_count();

    /* id == index for every entry. This is what makes SETTING_LAST usable as the
     * sentinel and as the array bound at the same time. */
    for (size_t i = 0; i < n; i++) {
        CHECK_MSG((size_t)all_settings[i].setting_id == i,
                "entry %zu ('%s') has id %d, expected %zu",
                i, all_settings[i].setting_str, (int)all_settings[i].setting_id, i);
    }

    /* Belt and braces: even if the check above were loosened later, no id may be
     * carried by two entries and none may be missing. */
    bool seen[(size_t)SETTING_LAST + 1];
    memset(seen, 0, sizeof(seen));
    for (size_t i = 0; i < n; i++) {
        int id = (int)all_settings[i].setting_id;
        CHECK_MSG(id >= 0 && id < (int)SETTING_LAST, "entry %zu id %d out of range", i, id);
        if (id >= 0 && id < (int)SETTING_LAST) {
            CHECK_MSG(!seen[id], "id %d used twice (second at entry %zu '%s')",
                    id, i, all_settings[i].setting_str);
            seen[id] = true;
        }
    }
    for (int id = 0; id < (int)SETTING_LAST; id++) {
        CHECK_MSG(seen[id], "id %d has no entry in all_settings[]", id);
    }
}

static void test_names(void)
{
    size_t n = entry_count();

    for (size_t i = 0; i < n; i++) {
        CHECK_MSG(all_settings[i].setting_str[0] != '\0', "entry %zu has an empty name", i);
        for (size_t j = i + 1; j < n; j++) {
            CHECK_MSG(strcmp(all_settings[i].setting_str, all_settings[j].setting_str) != 0,
                    "'%s' registered at %zu and %zu", all_settings[i].setting_str, i, j);
        }
    }
}

static void test_lookup(void)
{
    size_t n = entry_count();

    for (size_t i = 0; i < n; i++) {
        const setting_details_t *d = lookup_setting(all_settings[i].setting_str);
        CHECK_MSG(d == &all_settings[i], "lookup('%s') returned %p, expected %p",
                all_settings[i].setting_str, (const void *)d, (const void *)&all_settings[i]);
    }

    CHECK(lookup_setting(NULL) == NULL);
    CHECK(lookup_setting("") == NULL);
    CHECK(lookup_setting("no-such-setting") == NULL);
    /* Case matters: settings are case sensitive, and a stray uppercase spelling must
     * not resolve to anything. */
    CHECK(lookup_setting("TYPE") == NULL);
    CHECK(lookup_setting("Type") == NULL);
    /* A prefix is not a setting (this is what the old strncmp("rlimit-") branch got
     * wrong: 'rlimit-bogus' was applied as rlimit-nofile). */
    CHECK(lookup_setting("rlimit-bogus") == NULL);
    CHECK(lookup_setting("command ") == NULL);
}

static void test_plus_assign_whitelist(void)
{
    size_t n = entry_count();
    int plus_assign_count = 0;

    for (size_t i = 0; i < n; i++) {
        if (!all_settings[i].supp_plus_assign) continue;
        plus_assign_count++;

        /* 'a += b' appends to the value a previous assignment produced, so a setting
         * that cannot be assigned at all cannot be appended to either. */
        CHECK_MSG(all_settings[i].supp_assign,
                "'%s' allows '+=' but not '='", all_settings[i].setting_str);
    }

    /* Upstream allows '+=' on exactly these four. If this number moves, the
     * differential tests and the documented behaviour move with it -- deliberately,
     * not by accident. Two of the four only exist when libcap is available, so the
     * table itself is build-dependent and the expected count goes with it. */
#if SUPPORT_CAPABILITIES
    const int expected_plus_assign = 4;
#else
    const int expected_plus_assign = 2;
#endif
    CHECK_MSG(plus_assign_count == expected_plus_assign,
            "expected %d settings to support '+=', found %d",
            expected_plus_assign, plus_assign_count);
    CHECK(lookup_setting("command")->supp_plus_assign);
    CHECK(lookup_setting("stop-command")->supp_plus_assign);
#if SUPPORT_CAPABILITIES
    CHECK(lookup_setting("capabilities")->supp_plus_assign);
    CHECK(lookup_setting("securebits")->supp_plus_assign);
#endif
    CHECK(!lookup_setting("depends-on")->supp_plus_assign);
    CHECK(!lookup_setting("waits-for")->supp_plus_assign);
    CHECK(!lookup_setting("after")->supp_plus_assign);
    CHECK(!lookup_setting("before")->supp_plus_assign);
}

/* supp_colon / supp_assign are recorded but not enforced, and that is deliberate:
 * upstream declares both columns and never reads them either (only supp_plus_assign
 * is checked, in process_service_line). Enforcing supp_assign here would start
 * rejecting `depends-on = x`, which upstream accepts as a synonym for ':'. This test
 * pins the shape of the table so the next person does not "fix" the missing check
 * and quietly change what service files are accepted. */
static void test_colon_assign_are_descriptive_only(void)
{
    const setting_details_t *dep = lookup_setting("depends-on");
    CHECK(dep->supp_colon);
    CHECK(!dep->supp_assign);

    const setting_details_t *cmd = lookup_setting("command");
    CHECK(!cmd->supp_colon);
    CHECK(cmd->supp_assign);

    /* Every dependency/ordering setting: ':' yes, '=' no. */
    static const char *const dep_like[] = {
        "depends-on", "depends-ms", "waits-for", "waits-for.d",
        "depends-on.d", "depends-ms.d", "after", "before", "prepared-by", NULL
    };
    for (int i = 0; dep_like[i] != NULL; i++) {
        const setting_details_t *d = lookup_setting(dep_like[i]);
        CHECK_MSG(d != NULL, "%s missing from the table", dep_like[i]);
        if (d != NULL) {
            CHECK_MSG(d->supp_colon && !d->supp_assign,
                    "'%s' should be colon-only, is colon=%d assign=%d",
                    dep_like[i], (int)d->supp_colon, (int)d->supp_assign);
        }
    }
}

/* The six settings this port has and upstream does not. They must be in the table,
 * otherwise they are reported as unknown, and they must be reachable through the
 * same lookup as everything else. */
static void test_port_only_settings(void)
{
    static const char *const port_only[] = {
        "run-once", "restart-interval", "max-restarts", "run-as-group",
        "ready-notification-fd", "ready-notification-var", NULL
    };
    for (int i = 0; port_only[i] != NULL; i++) {
        const setting_details_t *d = lookup_setting(port_only[i]);
        CHECK_MSG(d != NULL, "port-only setting '%s' is not in all_settings[]", port_only[i]);
        if (d != NULL) {
            CHECK(d->setting_id != SETTING_LAST);
            CHECK(d->supp_assign);
        }
    }
}

/* The class of name each setting holds is part of the table, and the parser trusts it
 * instead of testing each case body. A setting that takes a service name and is left at
 * SV_NONE therefore stops being validated at all, and one marked as a name that is not
 * silently rejects valid input. Pin both directions. */
static void test_name_kinds(void)
{
    struct { const char *name; setting_name_kind_t kind; } expected[] = {
        { "after",        SV_SERVICE_NAME },
        { "before",       SV_SERVICE_NAME },
        { "consumer-of",  SV_SERVICE_NAME },
        { "chain-to",     SV_CHAIN_TO_NAME },
        { "depends-on",   SV_DEP_NAME },
        { "depends-ms",   SV_DEP_NAME },
        { "waits-for",    SV_DEP_NAME },
        { "prepared-by",  SV_DEP_NAME },
        { NULL, SV_NONE }
    };

    for (int i = 0; expected[i].name != NULL; i++) {
        const setting_details_t *d = lookup_setting(expected[i].name);
        CHECK_MSG(d != NULL, "'%s' missing from all_settings[]", expected[i].name);
        if (d != NULL) {
            CHECK_MSG(d->name_kind == (unsigned)expected[i].kind,
                    "'%s' has name_kind %u, expected %u", expected[i].name,
                    d->name_kind, (unsigned)expected[i].kind);
        }
    }

    /* Everything else must be SV_NONE: a stray kind would validate a value that is not a
     * name ("command = /bin/true" reported as an invalid service name). */
    size_t n = 0;
    while (all_settings[n].setting_str != NULL) {
        const setting_details_t *d = &all_settings[n];
        int matched = 0;
        for (int i = 0; expected[i].name != NULL; i++) {
            if (strcmp(d->setting_str, expected[i].name) == 0) {
                matched = 1;
                break;
            }
        }
        if (!matched) {
            CHECK_MSG(d->name_kind == SV_NONE, "'%s' has unexpected name_kind %u",
                    d->setting_str, d->name_kind);
        }
        n++;
    }

    /* The directory settings describe a path, never a name. */
    static const char *const dirs[] = { "depends-on.d", "depends-ms.d", "waits-for.d", NULL };
    for (int i = 0; dirs[i] != NULL; i++) {
        const setting_details_t *d = lookup_setting(dirs[i]);
        CHECK_MSG(d != NULL, "'%s' missing", dirs[i]);
        if (d != NULL) CHECK(d->name_kind == SV_NONE);
    }
}

/* The env-only pre-pass runs over descriptions whose raw bytes contain one of the scanner's
 * needles, and then handles the settings whose table entry says env_pre_pass. If those two
 * facts drift apart, the failure is silent in both directions: a needle without a table entry
 * costs a second parse forever, and a table entry without a needle means the pre-pass never
 * runs, so the description substitutes against the daemon environment instead of the one it
 * asked for -- a command line or dependency name that differs from upstream with no
 * diagnostic anywhere. Both directions are checked here. */
static void test_env_prepass_needles(void)
{
    for (size_t i = 0; all_settings[i].setting_str != nullptr; i++) {
        if (!all_settings[i].env_pre_pass) continue;
        bool found = false;
        for (size_t k = 0; k < load_env_prepass_needle_count; k++) {
            if (strcmp(all_settings[i].setting_str, load_env_prepass_needles[k]) == 0) {
                found = true;
                break;
            }
        }
        CHECK_MSG(found,
                "'%s' is handled by the env pre-pass but not in the scanner's needle list",
                all_settings[i].setting_str);
    }

    /* Every needle is either a setting that the pre-pass handles, or '@include' (a directive,
     * not a setting, which matters because an included fragment can carry either). */
    for (size_t k = 0; k < load_env_prepass_needle_count; k++) {
        const char *n = load_env_prepass_needles[k];
        if (strcmp(n, "@include") == 0) continue;
        const setting_details_t *d = lookup_setting(n);
        CHECK_MSG(d != nullptr && d->env_pre_pass,
                "scanner needle '%s' has no settings entry with env_pre_pass", n);
    }

    /* Counted explicitly rather than derived, so that dropping the bit from a table entry is a
     * failure here and not a quiet reduction of coverage. */
    size_t flagged = 0;
    for (size_t i = 0; all_settings[i].setting_str != nullptr; i++) {
        if (all_settings[i].env_pre_pass) flagged++;
    }
    CHECK_MSG(flagged == 2, "expected exactly 2 env-pre-pass settings, counted %zu", flagged);

    /* 'env-file' is also substituted before the pre-pass (its path may not depend on the file
     * it names); 'load-options' carries only literal option words and is not. */
    const setting_details_t *env_file = lookup_setting(DINIT_SETTING_ENV_FILE);
    const setting_details_t *load_opts = lookup_setting(DINIT_SETTING_LOAD_OPTIONS);
    CHECK(env_file != nullptr && env_file->pre_load_subst);
    CHECK(load_opts != nullptr && !load_opts->pre_load_subst);
}

int main(void)
{
    test_sentinel();
    test_ids_dense_and_unique();
    test_names();
    test_lookup();
    test_plus_assign_whitelist();
    test_colon_assign_are_descriptive_only();
    test_port_only_settings();
    test_name_kinds();
    test_env_prepass_needles();

    printf("----\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
