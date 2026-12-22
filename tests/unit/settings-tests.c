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

int main(void)
{
    test_sentinel();
    test_ids_dense_and_unique();
    test_names();
    test_lookup();
    test_plus_assign_whitelist();
    test_colon_assign_are_descriptive_only();
    test_port_only_settings();

    printf("----\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
