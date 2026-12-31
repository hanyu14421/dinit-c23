/* cgroup-path-tests.c - one resolution rule shared by cgroup entry and cgroup-wide kill.
 *
 * The child-side entry and the SIGKILL escalation both have to answer "which cgroup does this
 * run-in-cgroup value name". They used to answer differently: the entry openat()'ed the
 * configured string (relative values against the daemon's own cgroup, absolute ones from the
 * cgroup root), while the kill path only ever built "<daemon cgroup>/<value>", skipped
 * everything when no daemon cgroup was recorded (PID 1, or an explicit --cgroup-path), and
 * silently gave up on any ".." component the entry had happily accepted.
 *
 * These cases pin the single answer both sides now use. They are pure string work: no cgroup
 * hierarchy, no privileges.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <string.h>

#include "service/cgroups-state.h"

static int checks = 0;
static int failures = 0;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static char buf[512];

/* resolve_and_equal: resolve `configured` against `base` and compare with `expect`.
 * `expect` NULL means the value must be refused. */
static void resolve_and_equal(const char *configured, const char *base, const char *expect)
{
    bool ok = cgroup_rel_path_resolve(configured, base, buf, sizeof buf);
    if (expect == NULL) {
        CHECK(!ok && buf[0] == '\0',
                "'%s' against base '%s' should be refused, got ok=%d '%s'",
                configured, base == NULL ? "(null)" : base, (int)ok, buf);
    }
    else {
        CHECK(ok && strcmp(buf, expect) == 0,
                "'%s' against base '%s' should resolve to '%s', got ok=%d '%s'",
                configured, base == NULL ? "(null)" : base, expect, (int)ok, buf);
    }
}

static void test_relative()
{
    /* A relative value is appended to the daemon's own cgroup: that is what the entry did, and
     * what the kill path never did. */
    resolve_and_equal("work", "parent/dinit", "parent/dinit/work");
    resolve_and_equal("work", "", "work");
    /* A known base of "" is the cgroup root, not "unknown". */
    resolve_and_equal("work/", "", "work");
    resolve_and_equal("/work", "", "work");
    resolve_and_equal("/work", "parent/dinit", "work");
    /* No base at all: a relative value cannot be resolved, an absolute one still can. */
    resolve_and_equal("work", NULL, NULL);
    resolve_and_equal("/work", NULL, "work");
    /* Absolute values ignore the base, which is what the entry did after stripping the slash. */
    resolve_and_equal("/a/b", "parent", "a/b");
    resolve_and_equal("//a//b//", "parent", "a/b");
}

static void test_dotdot()
{
    /* The value the entry used to accept and the cleanup used to refuse. Both refuse it now. */
    resolve_and_equal("..", "", NULL);
    resolve_and_equal("../x", "", NULL);
    resolve_and_equal("a/../b", "", NULL);
    resolve_and_equal("../x", "parent/dinit", NULL);
    resolve_and_equal("a/..", "parent", NULL);
    /* A name that merely contains dots is not a ".." component. */
    resolve_and_equal("a..b", "", "a..b");
    resolve_and_equal("..a", "", "..a");
    resolve_and_equal("a.b/c..d", "p", "p/a.b/c..d");
    /* "." is dropped, so entry and kill build the same path from either spelling. */
    resolve_and_equal("./a/./b", "", "a/b");
    resolve_and_equal("a/b", "", "a/b");

    CHECK(!cgroup_path_valid(".."), "\"..\" must be refused at load time too");
    CHECK(!cgroup_path_valid("a/../b"), "\"a/../b\" must be refused at load time too");
    CHECK(cgroup_path_valid("a..b"), "\"a..b\" is an ordinary name");
    CHECK(cgroup_path_valid("work"), "'work' is valid");
    CHECK(!cgroup_path_valid(""), "an empty value is not a path");
    CHECK(!cgroup_path_valid(NULL), "a missing value is not a path");
}

static void test_refusals()
{
    /* The cgroup root itself: a one-byte cgroup.kill of the whole tree is not a service setting. */
    resolve_and_equal("/", "", NULL);
    resolve_and_equal("//", NULL, NULL);
    resolve_and_equal("", "", NULL);
    resolve_and_equal(NULL, "", NULL);
    /* Too long for the buffer. */
    char big[600];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    char small[32];
    CHECK(!cgroup_rel_path_resolve(big, "", small, sizeof small),
            "a path longer than the buffer must be refused");
    CHECK(small[0] == '\0', "a refused path must leave the buffer empty");
    CHECK(!cgroup_rel_path_resolve("x", "", small, 1), "a one-byte buffer cannot hold a path");
}

static void test_service_subpath()
{
    char sub[256];
    CHECK(cgroup_service_subpath("parent/dinit", "svc", sub, sizeof sub)
            && strcmp(sub, "parent/dinit/dinit-svc") == 0, "sub path for 'svc': %s", sub);
    /* A service name may contain a slash (parameterised instances); it must not become
     * another level of cgroup nesting, because the kill path derives the name the same way. */
    CHECK(cgroup_service_subpath("g", "inst/1", sub, sizeof sub)
            && strcmp(sub, "g/dinit-inst_1") == 0, "sub path for 'inst/1': %s", sub);
    CHECK(cgroup_service_subpath("g", "a b", sub, sizeof sub)
            && strcmp(sub, "g/dinit-a_b") == 0, "sub path for 'a b': %s", sub);
    /* Deterministic truncation: the entry side and the kill side must agree on long names. */
    char name[200];
    memset(name, 'n', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    char sub2[256];
    CHECK(cgroup_service_subpath("g", name, sub2, sizeof sub2),
            "a long service name still yields a path");
    CHECK(strlen(sub2) == strlen("g/dinit-") + 99,
            "the name is truncated to 99 characters, got %zu", strlen(sub2) - strlen("g/dinit-"));
    /* The same inputs give the same string every time (nothing depends on state). */
    CHECK(cgroup_service_subpath("g", name, buf, sizeof buf)
            && strcmp(buf, sub2) == 0, "the sub path must be a pure function of its inputs");
    CHECK(!cgroup_service_subpath("", "svc", sub, sizeof sub), "no parent path, no sub path");
    CHECK(!cgroup_service_subpath("g", "", sub, sizeof sub), "an empty name yields nothing");
    CHECK(!cgroup_service_subpath("g", "svc", sub, 8), "an undersized buffer is refused");
}

static void test_base_state()
{
    /* cgroup_base() decides whether a relative value can be resolved at all. */
    cgroups_state_have_path = false;
    cgroups_state_path = NULL;
    CHECK(cgroup_base() == NULL, "no recorded base and no explicit path");
    cgroups_state_have_path = true;
    CHECK(cgroup_base() != NULL && cgroup_base()[0] == '\0',
            "PID 1 (or --cgroup-path \"\") means the cgroup root");
    char path[] = "parent/dinit";
    cgroups_state_path = path;
    CHECK(cgroup_base() != NULL && strcmp(cgroup_base(), path) == 0,
            "the recorded path is the base");
    cgroups_state_path = NULL;
    cgroups_state_have_path = false;
}

int main()
{
    test_relative();
    test_dotdot();
    test_refusals();
    test_service_subpath();
    test_base_state();

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
