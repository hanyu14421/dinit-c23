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

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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
    /* ".." is resolved, not refused: upstream hands the value to openat(), so `run-in-cgroup =
     * a/../b` really does start a service there, and the cleanup path has to reach the same
     * directory the entry used. What is still refused is climbing above the root. */
    resolve_and_equal("a/../b", "", "b");
    resolve_and_equal("../x", "parent/dinit", "parent/x");
    resolve_and_equal("a/..", "parent", "parent");
    resolve_and_equal("..", "parent/dinit", "parent");
    resolve_and_equal("a/b/../../c", "", "c");
    resolve_and_equal("..", "", NULL);
    resolve_and_equal("../x", "", NULL);
    resolve_and_equal("a/../..", "", NULL);
    /* A name that merely contains dots is not a ".." component. */
    resolve_and_equal("a..b", "", "a..b");
    resolve_and_equal("..a", "", "..a");
    resolve_and_equal("a.b/c..d", "p", "p/a.b/c..d");
    /* "." is dropped, so entry and kill build the same path from either spelling. */
    resolve_and_equal("./a/./b", "", "a/b");
    resolve_and_equal("a/b", "", "a/b");

    /* cgroup_path_valid() now only ever sees an already-resolved target path, so the ".." cases
     * there are a defensive check rather than a load-time verdict; the loader accepts them. */
    CHECK(!cgroup_path_valid(".."), "a resolved target never contains \"..\"; refuse it if it does");
    CHECK(!cgroup_path_valid("a/../b"), "a resolved target never contains \"..\"; refuse it if it does");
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
    /* Portable names of any length up to 76 keep their exact spelling. */
    char name76[77];
    memset(name76, 'a', 76);
    name76[76] = '\0';
    CHECK(cgroup_service_subpath("g", name76, sub, sizeof sub)
            && strcmp(sub, "g/dinit-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") == 0,
            "a 76-character plain name is not suffixed: %s", sub);

    /* A service name may contain a slash (parameterised instances); it must not become
     * another level of cgroup nesting, and must be distinguished from literal '_' names. */
    char slash_path[256], under_path[256], space_path[256], colon_path[256];
    CHECK(cgroup_service_subpath("g", "inst/1", slash_path, sizeof slash_path)
            && strncmp(slash_path, "g/dinit-inst_1+", 15) == 0
            && strlen(slash_path) == strlen("g/dinit-inst_1+") + 16,
            "sub path for 'inst/1' has sanitised stem and hash: %s", slash_path);
    CHECK(cgroup_service_subpath("g", "inst_1", under_path, sizeof under_path)
            && strcmp(slash_path, under_path) != 0,
            "'inst/1' and 'inst_1' must not share a cgroup (%s vs %s)", slash_path, under_path);
    CHECK(cgroup_service_subpath("g", "a b", space_path, sizeof space_path)
            && cgroup_service_subpath("g", "a:b", colon_path, sizeof colon_path)
            && strcmp(space_path, colon_path) != 0,
            "'a b' and 'a:b' must not share a cgroup (%s vs %s)", space_path, colon_path);

    /* issue #169: the hash suffix has to live in a namespace that a plain name cannot spell.
     * Take the hashed component of "inst/1" and write its old-style spelling as a literal
     * (portable) service name, "inst_1-<hash>": with the '-' separator this name produced
     * exactly the same cgroup component as "inst/1", so both services shared one cgroup and
     * cgroup.kill for either could hit the other's processes. The '+' marker makes the two
     * namespaces disjoint, because a name containing '+' is not portable and therefore takes
     * the hashed branch itself. */
    const char *hash_hex = slash_path + strlen("g/dinit-inst_1+");
    char literal[128];
    char literal_path[256];
    int lit_len = snprintf(literal, sizeof literal, "inst_1-%s", hash_hex);
    CHECK(lit_len > 0 && (size_t)lit_len < sizeof literal,
            "the literal collision name fits: %d", lit_len);
    CHECK(cgroup_service_subpath("g", literal, literal_path, sizeof literal_path)
            && strcmp(literal_path, slash_path) != 0,
            "literal name '%s' collides with the hashed cgroup of 'inst/1' (%s vs %s)",
            literal, literal_path, slash_path);
    /* The marker also has to be unreachable from the plain branch, otherwise the same
     * collision returns through a different door. */
    CHECK(strchr(under_path, '+') == NULL,
            "a plain cgroup name must not contain the namespace marker: %s", under_path);
    CHECK(strchr(slash_path, '+') != NULL,
            "a hashed cgroup name must contain the namespace marker: %s", slash_path);

    /* Long names are bounded and disambiguated by the hash of the full original name, not
     * just by their common prefix. */
    char name[200];
    memset(name, 'n', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    char sub2[256];
    CHECK(cgroup_service_subpath("g", name, sub2, sizeof sub2),
            "a long service name still yields a path");
    CHECK(strlen(sub2) <= strlen("g/dinit-") + 99,
            "cgroup name must never exceed 99 characters, got %zu", strlen(sub2) - strlen("g/dinit-"));

    char long2[200];
    memcpy(long2, name, sizeof(long2));
    long2[150] = 'X';   /* differs only past the stem prefix */
    char sub3[256];
    CHECK(cgroup_service_subpath("g", long2, sub3, sizeof sub3)
            && strcmp(sub2, sub3) != 0,
            "long names differing after character 76 must get different cgroups");

    /* The same inputs give the same string every time (nothing depends on state). */
    CHECK(cgroup_service_subpath("g", name, buf, sizeof buf)
            && strcmp(buf, sub2) == 0, "the sub path must be a pure function of its inputs");
    CHECK(!cgroup_service_subpath("", "svc", sub, sizeof sub), "no parent path, no sub path");
    CHECK(!cgroup_service_subpath("g", "", sub, sizeof sub), "an empty name yields nothing");
    CHECK(!cgroup_service_subpath("g", "svc", sub, 8), "an undersized buffer is refused");
}


/* The lifecycle of the per-service group, driven over an ordinary directory in place of
 * /sys/fs/cgroup: mkdirat/unlinkat behave the same, and a directory that still has an entry in
 * it refuses AT_REMOVEDIR exactly as a cgroup with processes in it does (EBUSY / ENOTEMPTY).
 *
 * This is the half of "cgroup.kill only touches this service" that cannot be observed from a
 * container without a writable hierarchy: whether the group exists, whether it is the group the
 * service was told to attach to, and whether it is removed when empty instead of accumulating
 * one empty directory per service for the lifetime of the daemon. */
static void test_group_lifecycle()
{
    char tmpl[] = "/tmp/dinit-cgroup-lifecycle-XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL, "mkdtemp failed: %s", strerror(errno));
    if (root == NULL) return;

    char parent[512];
    snprintf(parent, sizeof parent, "%s/parent", root);
    CHECK(mkdir(parent, 0755) == 0, "mkdir parent: %s", strerror(errno));

    char expect[512];
    snprintf(expect, sizeof expect, "parent/dinit-svc");

    char target[512];
    target[0] = '\0';
    CHECK(cgroup_service_group_enter(root, "parent", "svc", target, sizeof target, NULL),
            "creating the group below an existing parent succeeds");
    CHECK(strcmp(target, expect) == 0, "target is the per-service group (%s)", target);

    char path[1024];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", root, expect);
    CHECK(stat(path, &st) == 0 && S_ISDIR(st.st_mode), "the group directory exists on disk");

    /* A second start (restart) finds the group already there: still ours, no change. */
    char again[512];
    CHECK(cgroup_service_group_enter(root, "parent", "svc", again, sizeof again, NULL),
            "an existing group of the same service is reused, still owned");
    CHECK(strcmp(again, expect) == 0, "and resolves to the same path (%s)", again);

    /* A different service gets a different group. */
    char other[512];
    CHECK(cgroup_service_group_enter(root, "parent", "svc2", other, sizeof other, NULL), "second service");
    CHECK(strcmp(other, "parent/dinit-svc2") == 0, "distinct groups (%s)", other);
    cgroup_service_group_leave(root, "parent", "svc2");

    /* Removal while something is still inside must not remove it: this is the "a stop command
     * or a detached child is still there" case, and deleting the group then would leave those
     * processes in an unlinked cgroup. */
    snprintf(path, sizeof path, "%s/%s/leftover", root, expect);
    CHECK(mkdir(path, 0755) == 0, "nested group: %s", strerror(errno));
    /* A subgroup alone does not mean "in use": an empty one is trimmed away with its parent (see
     * test_group_trim). Something that cannot be deleted is what keeps the group alive. */
    char busy[1024];
    snprintf(busy, sizeof busy, "%s/%s/leftover/busy", root, expect);
    FILE *busyf = fopen(busy, "w");
    CHECK(busyf != NULL, "create an undeletable entry: %s", strerror(errno));
    if (busyf != NULL) fclose(busyf);
    int left = cgroup_service_group_leave(root, "parent", "svc");
    snprintf(path, sizeof path, "%s/%s", root, expect);
    CHECK(stat(path, &st) == 0, "a group that is still in use survives the removal");
    CHECK(left == ENOTEMPTY || left == EBUSY,
            "and the caller is told which errno kept it (%d)", left);

    unlink(busy);
    snprintf(path, sizeof path, "%s/%s/leftover", root, expect);
    rmdir(path);
    CHECK(cgroup_service_group_leave(root, "parent", "svc") == 0,
            "a removal that does finish reports 0, not ENOTEMPTY");
    snprintf(path, sizeof path, "%s/%s", root, expect);
    CHECK(stat(path, &st) != 0, "an empty group is removed once the service is done with it");
    CHECK(errno == ENOENT, "removed, not merely unreadable (%s)", strerror(errno));

    /* A parent that refuses directory creation (the read-only / unprivileged case): the service
     * still has somewhere to run, and that place is explicitly NOT ours to kill or remove. */
    char ro_root[512];
    snprintf(ro_root, sizeof ro_root, "%s/ro", root);
    CHECK(mkdir(ro_root, 0555) == 0, "mkdir read-only root: %s", strerror(errno));
    char ro_target[512];
    CHECK(!cgroup_service_group_enter(ro_root, "", "svc", ro_target, sizeof ro_target, NULL),
            "an empty relative path is refused");
    CHECK(!cgroup_service_group_enter(ro_root, "parent", "svc", ro_target, sizeof ro_target, NULL),
            "creation refused by the parent is reported as not owned");
    CHECK(strcmp(ro_target, "parent") == 0,
            "and the fallback is the configured group, never a per-service path (%s)", ro_target);
    chmod(ro_root, 0755);

    /* No hierarchy at all: still falls back rather than pretending to own a group. */
    char missing_root[512];
    snprintf(missing_root, sizeof missing_root, "%s/absent", root);
    char miss_target[512];
    CHECK(!cgroup_service_group_enter(missing_root, "parent", "svc", miss_target, sizeof miss_target, NULL),
            "a missing cgroup root is not owned");
    CHECK(strcmp(miss_target, "parent") == 0, "fallback path (%s)", miss_target);

    snprintf(path, sizeof path, "%s/parent", root);
    rmdir(path);
    rmdir(ro_root);
    rmdir(root);
}


/* Removal of the group has to reach the subgroups a service created inside it (a nested
 * container runtime, another service manager): a top-level rmdir alone leaves them behind and
 * then the group is unremovable for the rest of the daemon's life. This is the shape systemd's
 * cg_trim() has - recurse, tolerate ENOENT/ENOTEMPTY/EBUSY, never report them. */
static void test_group_trim()
{
    char tmpl[] = "/tmp/dinit-cgroup-trim-XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL, "mkdtemp failed: %s", strerror(errno));
    if (root == NULL) return;

    char parent[512], path[1024], deeper[1024];
    snprintf(parent, sizeof parent, "%s/parent", root);
    CHECK(mkdir(parent, 0755) == 0, "mkdir parent: %s", strerror(errno));

    char group[512];
    CHECK(cgroup_service_group_enter(root, "parent", "svc", group, sizeof group, NULL), "create group");

    /* Two subgroups below the service's own group, one of them two levels down. */
    snprintf(path, sizeof path, "%s/%s/sub", root, group);
    CHECK(mkdir(path, 0755) == 0, "nested subgroup: %s", strerror(errno));
    snprintf(deeper, sizeof deeper, "%s/%s/sub/deeper", root, group);
    CHECK(mkdir(deeper, 0755) == 0, "deeper subgroup: %s", strerror(errno));

    cgroup_service_group_leave(root, "parent", "svc");
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", root, group);
    CHECK(stat(path, &st) != 0, "the group and its empty subgroups are all removed");
    CHECK(errno == ENOENT, "gone, not unreadable (%s)", strerror(errno));

    /* A subgroup that still holds something has to keep the whole chain: a rmdir that "succeeds"
     * by making a live cgroup unreachable is worse than one that leaves it in place. */
    CHECK(cgroup_service_group_enter(root, "parent", "svc2", group, sizeof group, NULL), "create svc2 group");
    snprintf(path, sizeof path, "%s/%s/sub", root, group);
    CHECK(mkdir(path, 0755) == 0, "svc2 subgroup: %s", strerror(errno));
    char marker[1024];
    snprintf(marker, sizeof marker, "%s/%s/sub/keep", root, group);
    FILE *f = fopen(marker, "w");
    CHECK(f != NULL, "create a file inside the subgroup: %s", strerror(errno));
    if (f != NULL) fclose(f);

    int kept = cgroup_service_group_leave(root, "parent", "svc2");
    snprintf(path, sizeof path, "%s/%s/sub/keep", root, group);
    CHECK(stat(path, &st) == 0, "an entry that cannot be deleted keeps its subgroup");
    snprintf(path, sizeof path, "%s/%s/sub", root, group);
    CHECK(stat(path, &st) == 0, "and the subgroup keeps the group");
    snprintf(path, sizeof path, "%s/%s", root, group);
    CHECK(stat(path, &st) == 0, "which therefore survives too");
    CHECK(kept > 0, "and that survives as an answer, not as silence (%d)", kept);

    /* Once the entry is gone the same call finishes the job: this is the "stop command has finally
     * exited" case, where the first attempt found the group still in use. */
    unlink(marker);
    cgroup_service_group_leave(root, "parent", "svc2");
    snprintf(path, sizeof path, "%s/%s", root, group);
    CHECK(stat(path, &st) != 0, "a later attempt removes it once nothing is inside");

    snprintf(path, sizeof path, "%s/parent", root);
    rmdir(path);
    rmdir(root);
}

/* The SIGKILL fallback for kernels without cgroup.kill reads this list. Parsing is the part that
 * can be tested without a hierarchy: mangle the file and see what the reader makes of it. */
static void test_group_pids()
{
    char tmpl[] = "/tmp/dinit-cgroup-pids-XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL, "mkdtemp failed: %s", strerror(errno));
    if (root == NULL) return;

    char path[1024];
    snprintf(path, sizeof path, "%s/parent", root);
    CHECK(mkdir(path, 0755) == 0, "mkdir parent: %s", strerror(errno));

    pid_t pids[8];

    /* No group yet: unreadable, which the caller treats as "nothing left to kill". */
    CHECK(cgroup_service_group_pids(root, "parent", "svc", pids, 8) == -1,
            "a missing group yields -1");

    char group[512];
    CHECK(cgroup_service_group_enter(root, "parent", "svc", group, sizeof group, NULL), "create group");
    snprintf(path, sizeof path, "%s/%s/cgroup.procs", root, group);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL, "write cgroup.procs: %s", strerror(errno));
    if (f != NULL) {
        fputs("1234\n5678\n", f);
        fclose(f);
    }
    int n = cgroup_service_group_pids(root, "parent", "svc", pids, 8);
    CHECK(n == 2, "two pids read (%d)", n);
    if (n == 2) {
        CHECK(pids[0] == 1234 && pids[1] == 5678, "pids in file order (%d, %d)",
                (int)pids[0], (int)pids[1]);
    }

    /* The buffer bound is honoured rather than overflowed: a group with more processes than the
     * array can hold simply yields the first `max`, and the caller loops. */
    f = fopen(path, "w");
    if (f != NULL) {
        fputs("1\n2\n3\n4\n", f);
        fclose(f);
    }
    CHECK(cgroup_service_group_pids(root, "parent", "svc", pids, 2) == 2,
            "at most `max` pids are written");

    /* Subgroups are walked: cgroup.kill (the atomic path) reaches the whole subtree, so the pid
     * fallback has to reach it too, or a service that started its own nested manager leaves
     * processes alive after a force-stop. */
    char subdir[1024];
    snprintf(subdir, sizeof subdir, "%s/%s/nested", root, group);
    CHECK(mkdir(subdir, 0755) == 0, "nested group for pids: %s", strerror(errno));
    snprintf(subdir, sizeof subdir, "%s/%s/nested/cgroup.procs", root, group);
    f = fopen(subdir, "w");
    if (f != NULL) {
        fputs("91011\n", f);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/%s/cgroup.procs", root, group);
    f = fopen(path, "w");
    if (f != NULL) {
        fputs("1234\n", f);
        fclose(f);
    }
    n = cgroup_service_group_pids(root, "parent", "svc", pids, 8);
    CHECK(n == 2, "the group's own pids and its subgroup's are both read (%d)", n);
    if (n == 2) {
        CHECK(pids[0] == 1234 && pids[1] == 91011, "parent first, then the subgroup (%d, %d)",
                (int)pids[0], (int)pids[1]);
    }
    /* Remove the nested group again (its cgroup.procs file first, then the directory), so the
     * removal at the end of this case sees an ordinary empty group. */
    unlink(subdir);
    char nested[1024];
    snprintf(nested, sizeof nested, "%s/%s/nested", root, group);
    rmdir(nested);

    /* Garbage and non-positive entries are skipped, not turned into signals aimed at 0 or -1. */
    f = fopen(path, "w");
    if (f != NULL) {
        fputs("0\n-5\n4242\n", f);
        fclose(f);
    }
    n = cgroup_service_group_pids(root, "parent", "svc", pids, 8);
    CHECK(n == 1 && pids[0] == 4242, "only positive pids survive parsing (%d)", n);

    unlink(path);
    cgroup_service_group_leave(root, "parent", "svc");
    snprintf(path, sizeof path, "%s/parent", root);
    rmdir(path);
    rmdir(root);
}


/* cgroup v2 exposes "populated" in cgroup.events: the kernel's own answer to "is there anything
 * left in this group and everything below it". systemd's cg_is_empty() reads exactly this rather
 * than inferring emptiness from a failed rmdir, and so does the removal here now: a group the
 * kernel reports as populated is not worth walking, and on cgroup v1 (no cgroup.events) the walk
 * stays the decider. */
static void test_group_populated()
{
    char tmpl[] = "/tmp/dinit-cgroup-populated-XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL, "mkdtemp failed: %s", strerror(errno));
    if (root == NULL) return;

    char path[1024];
    snprintf(path, sizeof path, "%s/parent", root);
    CHECK(mkdir(path, 0755) == 0, "mkdir parent: %s", strerror(errno));

    char group[512];
    CHECK(cgroup_service_group_enter(root, "parent", "svc", group, sizeof group, NULL), "create group");

    /* No cgroup.events file: no answer, the caller decides on its own. */
    CHECK(cgroup_service_group_populated(root, "parent", "svc") == -1,
            "a group without cgroup.events yields -1");

    char events[1024];
    snprintf(events, sizeof events, "%s/%s/cgroup.events", root, group);

    FILE *f = fopen(events, "w");
    if (f != NULL) {
        fputs("populated 0\nfrozen 0\n", f);
        fclose(f);
    }
    CHECK(cgroup_service_group_populated(root, "parent", "svc") == 0, "populated 0 reads as empty");

    f = fopen(events, "w");
    if (f != NULL) {
        fputs("populated 1\nfrozen 0\n", f);
        fclose(f);
    }
    CHECK(cgroup_service_group_populated(root, "parent", "svc") == 1, "populated 1 reads as in use");

    /* Garbage must not be read as "empty": a key that is not there leaves the answer unknown, and
     * the walk then decides. Guessing "empty" here would delete a live cgroup. */
    f = fopen(events, "w");
    if (f != NULL) {
        fputs("garbage\n", f);
        fclose(f);
    }
    CHECK(cgroup_service_group_populated(root, "parent", "svc") == -1,
            "unparseable cgroup.events yields -1, not 'empty'");

    /* A populated group is left alone even though its directory looks empty: the kernel counts
     * processes, not directory entries, and a deleted cgroup with a live process in it is exactly
     * the state this must not create. */
    f = fopen(events, "w");
    if (f != NULL) {
        fputs("populated 1\n", f);
        fclose(f);
    }
    int populated_left = cgroup_service_group_leave(root, "parent", "svc");
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", root, group);
    CHECK(stat(path, &st) == 0, "a group the kernel reports as populated survives removal");
    CHECK(populated_left == EBUSY,
            "and the answer is EBUSY from the populated field, not a silent success (%d)",
            populated_left);

    /* Once the kernel says it is empty, the same call finishes the job. */
    f = fopen(events, "w");
    if (f != NULL) {
        fputs("populated 0\n", f);
        fclose(f);
    }
    unlink(events);
    cgroup_service_group_leave(root, "parent", "svc");
    snprintf(path, sizeof path, "%s/%s", root, group);
    CHECK(stat(path, &st) != 0, "an empty group is removed");

    snprintf(path, sizeof path, "%s/parent", root);
    rmdir(path);
    rmdir(root);
}


/* Two questions the daemon asks before it puts anything in a parent group it has not used yet:
 * "was this parent used by a dinit before?" (a leftover from a killed daemon, or a second daemon
 * sharing the parent - the configuration mistake systemd cannot make) and "did this service's own
 * group already exist, and is something running in it?". Nothing inside a cgroup directory can
 * record an owner - the kernel provides the files and nothing else - so these two counts are as far
 * as the check can honestly go, and the tests pin exactly that much. */
static void test_parent_scan()
{
    char tmpl[] = "/tmp/dinit-cgroup-parent-XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL, "mkdtemp failed: %s", strerror(errno));
    if (root == NULL) return;

    char path[1024];
    snprintf(path, sizeof path, "%s/parent", root);
    CHECK(mkdir(path, 0755) == 0, "mkdir parent: %s", strerror(errno));

    char first[128];
    CHECK(cgroup_parent_dinit_groups(root, "parent", first, sizeof first) == 0,
            "an untouched parent holds no dinit groups");
    CHECK(first[0] == '\0', "and no name is reported");

    bool preexisting = true;
    char group[512];
    CHECK(cgroup_service_group_enter(root, "parent", "svc", group, sizeof group, &preexisting),
            "create group");
    CHECK(!preexisting, "a group this call created is not pre-existing");

    int count = cgroup_parent_dinit_groups(root, "parent", first, sizeof first);
    CHECK(count == 1, "the group just created is found by the scan (%d)", count);
    CHECK(strncmp(first, "dinit-", 6) == 0, "and reported by name (%s)", first);

    preexisting = false;
    CHECK(cgroup_service_group_enter(root, "parent", "svc", group, sizeof group, &preexisting),
            "second start finds its own group");
    CHECK(preexisting, "and this one is reported as pre-existing");

    /* A parent that does not exist reads as zero rather than as an error: the start will fail on
     * its own terms, and a warning about ownership would only add noise. */
    CHECK(cgroup_parent_dinit_groups(root, "absent", first, sizeof first) == 0,
            "an unreadable parent yields 0");

    cgroup_service_group_leave(root, "parent", "svc");
    CHECK(cgroup_parent_dinit_groups(root, "parent", first, sizeof first) == 0,
            "after removal the parent is clean again (%s)", first);

    snprintf(path, sizeof path, "%s/parent", root);
    rmdir(path);
    rmdir(root);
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
    test_group_lifecycle();
    test_group_trim();
    test_group_pids();
    test_group_populated();
    test_parent_scan();

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
