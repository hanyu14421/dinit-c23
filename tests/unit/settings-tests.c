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
    while (dc23_all_opts[n].dc23_opt_str != NULL) n++;
    return n;
}

static void test_sentinel(void)
{
    size_t n = entry_count();

    /* The sentinel is the last element and is the only one with a null name. The
     * lookup loop and the _Static_assert both depend on that. */
    CHECK(n + 1 == (size_t)SETTING_LAST + 1);
    CHECK(dc23_all_opts[n].dc23_opt_str == NULL);
    CHECK(dc23_all_opts[n].dc23_opt_id == SETTING_LAST);
}

static void test_ids_dense_and_unique(void)
{
    size_t n = entry_count();

    /* id == index for every entry. This is what makes SETTING_LAST usable as the
     * sentinel and as the array bound at the same time. */
    for (size_t i = 0; i < n; i++) {
        CHECK_MSG((size_t)dc23_all_opts[i].dc23_opt_id == i,
                "entry %zu ('%s') has id %d, expected %zu",
                i, dc23_all_opts[i].dc23_opt_str, (int)dc23_all_opts[i].dc23_opt_id, i);
    }

    /* Belt and braces: even if the check above were loosened later, no id may be
     * carried by two entries and none may be missing. */
    bool seen[(size_t)SETTING_LAST + 1];
    memset(seen, 0, sizeof(seen));
    for (size_t i = 0; i < n; i++) {
        int id = (int)dc23_all_opts[i].dc23_opt_id;
        CHECK_MSG(id >= 0 && id < (int)SETTING_LAST, "entry %zu id %d out of range", i, id);
        if (id >= 0 && id < (int)SETTING_LAST) {
            CHECK_MSG(!seen[id], "id %d used twice (second at entry %zu '%s')",
                    id, i, dc23_all_opts[i].dc23_opt_str);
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
        CHECK_MSG(dc23_all_opts[i].dc23_opt_str[0] != '\0', "entry %zu has an empty name", i);
        for (size_t j = i + 1; j < n; j++) {
            CHECK_MSG(strcmp(dc23_all_opts[i].dc23_opt_str, dc23_all_opts[j].dc23_opt_str) != 0,
                    "'%s' registered at %zu and %zu", dc23_all_opts[i].dc23_opt_str, i, j);
        }
    }
}

static void test_lookup(void)
{
    size_t n = entry_count();

    for (size_t i = 0; i < n; i++) {
        const setting_details_t *d = lookup_setting(dc23_all_opts[i].dc23_opt_str);
        CHECK_MSG(d == &dc23_all_opts[i], "lookup('%s') returned %p, expected %p",
                dc23_all_opts[i].dc23_opt_str, (const void *)d, (const void *)&dc23_all_opts[i]);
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
        if (!dc23_all_opts[i].dc23_supp_plus_assign) continue;
        plus_assign_count++;

        /* 'a += b' appends to the value a previous assignment produced, so a setting
         * that cannot be assigned at all cannot be appended to either. */
        CHECK_MSG(dc23_all_opts[i].dc23_supp_assign,
                "'%s' allows '+=' but not '='", dc23_all_opts[i].dc23_opt_str);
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
    CHECK(lookup_setting("command")->dc23_supp_plus_assign);
    CHECK(lookup_setting("stop-command")->dc23_supp_plus_assign);
#if SUPPORT_CAPABILITIES
    CHECK(lookup_setting("capabilities")->dc23_supp_plus_assign);
    CHECK(lookup_setting("securebits")->dc23_supp_plus_assign);
#endif
    CHECK(!lookup_setting("depends-on")->dc23_supp_plus_assign);
    CHECK(!lookup_setting("waits-for")->dc23_supp_plus_assign);
    CHECK(!lookup_setting("after")->dc23_supp_plus_assign);
    CHECK(!lookup_setting("before")->dc23_supp_plus_assign);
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
    CHECK(dep->dc23_supp_colon);
    CHECK(!dep->dc23_supp_assign);

    const setting_details_t *cmd = lookup_setting("command");
    CHECK(!cmd->dc23_supp_colon);
    CHECK(cmd->dc23_supp_assign);

    /* Every dependency/ordering setting: ':' yes, '=' no. */
    static const char *const dep_like[] = {
        "depends-on", "depends-ms", "waits-for", "waits-for.d",
        "depends-on.d", "depends-ms.d", "after", "before", "prepared-by", NULL
    };
    for (int i = 0; dep_like[i] != NULL; i++) {
        const setting_details_t *d = lookup_setting(dep_like[i]);
        CHECK_MSG(d != NULL, "%s missing from the table", dep_like[i]);
        if (d != NULL) {
            CHECK_MSG(d->dc23_supp_colon && !d->dc23_supp_assign,
                    "'%s' should be colon-only, is colon=%d assign=%d",
                    dep_like[i], (int)d->dc23_supp_colon, (int)d->dc23_supp_assign);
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
            CHECK(d->dc23_opt_id != SETTING_LAST);
            CHECK(d->dc23_supp_assign);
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
    while (dc23_all_opts[n].dc23_opt_str != NULL) {
        const setting_details_t *d = &dc23_all_opts[n];
        int matched = 0;
        for (int i = 0; expected[i].name != NULL; i++) {
            if (strcmp(d->dc23_opt_str, expected[i].name) == 0) {
                matched = 1;
                break;
            }
        }
        if (!matched) {
            CHECK_MSG(d->name_kind == SV_NONE, "'%s' has unexpected name_kind %u",
                    d->dc23_opt_str, d->name_kind);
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

    printf("----\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
