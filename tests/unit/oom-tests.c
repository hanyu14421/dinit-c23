/* oom-tests.c - allocation-failure (OOM) injection tests for the loader and the
 * service graph.
 *
 * The daemon has no allocator hook, so failures are injected from outside with a
 * small LD_PRELOAD shim (tests/unit/failalloc.c): the test arms "the Nth allocation
 * from here fails, once", then runs a whole load/reload/unload/dependency sequence.
 * Because exactly one allocation fails and the allocator works again afterwards,
 * both halves are covered at once:
 *
 *   - the operation must fail or degrade without crashing, and
 *   - the graph it was mutating must still be consistent and usable.
 *
 * That second half is the point. Every rollback path in this tree ("capacity first,
 * then mutate", "remove the half-built record, leave the old one") exists so that a
 * failed allocation cannot leave a record with a dangling dependency or a service set
 * holding a half-registered record. Without injection those paths are only ever read,
 * never run.
 *
 * Each N runs in its own process, so a crash is reported instead of taking the suite
 * down with it. The run without any failure (N=0) is the baseline: it must complete
 * every step, which keeps the invariant checks honest.
 *
 *   usage: LD_PRELOAD=<build>/libfailalloc.so ./oom-tests [-v] [--trace] [--arm N]
 *          (without the shim the suite skips, exit 77)
 *
 * SPDX-License-Identifier: 0BSD
 */

#include "fn-symbol.h"
#include <dlfcn.h>
#include "../backtrace-compat.h"
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "service/service.h"
#include "service/proc-service.h"
#include "service/load-service.h"
#include "service/service-dir.h"
#include "env/dinit-env.h"
#include "daemon/options-processing.h"
#include "core/dinit-util.h"

/* The shim's entry points, resolved at run time so that this binary also builds and
 * runs without it (then the whole suite reports SKIP). */
static void (*shim_arm)(long);
static void (*shim_disarm)(void);
static long (*shim_count)(void);
static void (*shim_trace)(int);

/* One injection point per process. The baseline run reports how many allocations the
 * whole sequence makes, and every one of them is then failed in turn; this cap only stops
 * a pathological growth from turning the suite into a minute-long job. */
#define MAX_ARM 4000

/* Number of injection points that may still leave an inconsistent graph. It is zero: every
 * one of them was traced back to a description setting being silently dropped when an
 * allocation failed (see CONVERSION-REPORT.md, section 4, entries 136-139), and a dropped
 * setting is now a failed load. The constant must only ever go down, so any new
 * inconsistency fails the suite immediately instead of joining a list of known ones. */
#define KNOWN_INCONSISTENT_MAX 0

static int verbose;
static int problems;

/* A crash under injection is a finding, not a reason to lose the stack that shows where it
 * happened: print a backtrace and die from the same signal. */
static void crash_handler(int sig)
{
    void *bt[40];
    int n = dinit_backtrace(bt, 40);
    fprintf(stderr, "  crash: signal %d\n", sig);
    dinit_backtrace_print(bt, n, 2);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_crash_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = crash_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

/* Step marker, so that a crash under injection says which step it was. */
static void trace(const char *what)
{
    if (verbose) fprintf(stderr, "  step: %s\n", what);
}

DINIT_PRINTF_FMT(1, 2)
static void problem(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    problems++;
    printf("FAIL: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* --------------------------------------------------------------------------
 * Temporary service directory
 * -------------------------------------------------------------------------- */

static char svc_dir[512];

DINIT_PRINTF_FMT(2, 3)
static void write_service(const char *name, const char *fmt, ...)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", svc_dir, name);

    FILE *f = fopen(path, "w");
    if (f == NULL) {
        printf("FATAL: cannot write %s: %s\n", path, strerror(errno));
        exit(2);
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

/* Replace a description in the middle of the injected sequence. stdio allocates a buffer, and
 * that allocation would be subject to the injection; plain write() does not allocate, so the arm
 * keeps counting from the same point. */
static bool rewrite_service_raw(const char *name, const char *body)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", svc_dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t len = strlen(body);
    ssize_t n = write(fd, body, len);
    close(fd);
    return n == (ssize_t)len;
}

/* --------------------------------------------------------------------------
 * Loader setup
 * -------------------------------------------------------------------------- */

static service_dir_opt_t dir_opts;
static dirload_service_set_t *sset;

static bool loader_init(void)
{
    /* The whole environment is copied into every loaded service, which is thousands of
     * allocations that have nothing to do with the loader's own bookkeeping. Keep it minimal
     * so that an injection point lands in the code under test rather than in the copy. */
    clearenv();
    setenv("PATH", "/usr/bin:/bin", 1);

    environment_init(&main_env);

    char tmpl[] = "/tmp/oomtestsXXXXXX";
    char *d = mkdtemp(tmpl);
    if (d == NULL) return false;
    snprintf(svc_dir, sizeof(svc_dir), "%s", d);

    /* 'a' is consumed, 'b' consumes it, 'chain' depends on both. Reloading 'b' and
     * unloading 'a' are the two operations with the most interesting rollback paths. */
    /* 'a' and 'b' carry settings that are stored with a plain copy (working-dir,
     * ready-notification var, ...): those copies are injection points too, and the
     * failure of one must fail the load rather than quietly change how the service
     * would run. */
    /* 'env-file' is read through the loader and its name is stored with a plain copy, so an
     * allocation failure there used to leave the service without its environment. */
    char env_path[600];
    snprintf(env_path, sizeof(env_path), "%s/oom-env", svc_dir);
    FILE *ef = fopen(env_path, "w");
    if (ef == NULL) return false;
    fputs("OOM_TEST_VAR=1\n", ef);
    fclose(ef);

    char a_desc[1200];
    snprintf(a_desc, sizeof(a_desc), "type = process\ncommand = /bin/true\nlog-type = pipe\n"
            "working-dir = /\nready-notification = pipevar:READY\nenv-file = %s\n"
            /* Four limits in four different resources: each one needs its own vector entry,
             * so each one is a separate allocation that the sweep can fail (issue #147). */
            "rlimit-nofile = 100:200\nrlimit-core = 0:\nrlimit-data = 1024:2048\n"
            "rlimit-addrspace = 4096:8192\n", env_path);
    write_service("a", "%s", a_desc);
    write_service("b", "type = process\ncommand = /bin/cat\nconsumer-of = a\nlog-type = pipe\n"
            "working-dir = /\n");
    write_service("chain", "type = internal\ndepends-on = a\nwaits-for = b\n"
            "depends-on.d = chain-deps\n");
    write_service("d", "type = internal\n");
    /* A depth-3 chain: the reload of 'b' below adds e3 as its dependency, so b's depth and the
     * depth of everything depending on it have to change together (issue #24). */
    write_service("e0", "type = internal\n");
    write_service("e1", "type = internal\ndepends-on = e0\n");
    write_service("e2", "type = internal\ndepends-on = e1\n");
    write_service("e3", "type = internal\ndepends-on = e2\n");
    write_service("lf2", "type = internal\ndepends-on = chain\n");

    /* A named dependency directory. Every allocation the scanner makes for an entry is an
     * injection point: failing one must fail the load, never drop the dependency silently
     * (issue #15). Nothing here reads the entry's contents, so a plain file is enough. */
    char dep_dir_path[700];
    snprintf(dep_dir_path, sizeof(dep_dir_path), "%s/chain-deps", svc_dir);
    if (mkdir(dep_dir_path, 0700) != 0) return false;
    char dep_entry_path[800];
    snprintf(dep_entry_path, sizeof(dep_entry_path), "%s/d", dep_dir_path);
    FILE *df = fopen(dep_entry_path, "w");
    if (df == NULL) return false;
    fclose(df);

    service_dir_opt_init(&dir_opts);
    service_dir_opt_add_specified_service_dir(&dir_opts, svc_dir);
    service_dir_opt_build_paths(&dir_opts, false);

    sset = (dirload_service_set_t *)malloc(sizeof(dirload_service_set_t));
    if (sset == NULL) return false;
    if (!dirload_service_set_init_with_paths(sset, service_dir_opt_get_paths(&dir_opts))) {
        return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Invariants
 * -------------------------------------------------------------------------- */

/* The graph must be walkable after any failed allocation: no NULL records, no record
 * without a name, and every dependency's back pointer must agree with whoever holds
 * it. A half-applied add/remove shows up here as a mismatch rather than as a crash
 * during a later start. */
static void check_dangling_consumers(const char *where);

static void check_graph(const char *where)
{
    service_set_t *set = &sset->base;
    for (size_t i = 0; i < set->records_count; i++) {
        service_record_t *r = set->records[i];
        if (r == NULL) {
            problem("%s: records[%zu] is NULL", where, i);
            continue;
        }
        const char *name = service_record_get_name(r);
        if (name == NULL) {
            problem("%s: records[%zu] has no name", where, i);
            continue;
        }
        if (r->service_state < SS_STOPPED || r->service_state > SS_STOPPING) {
            problem("%s: %s has state %d", where, name, (int)r->service_state);
        }
        /* The consumer link is bidirectional, and a mismatch here is the defect this
         * suite was built for: 'b' consumes 'a' means b->consumer_for == a AND
         * a->log_consumer == b. A reload that fails half way used to write only the
         * second half, and the damage surfaced much later as a dangling pointer. */
        if (r->record_type == ST_PROCESS || r->record_type == ST_BGPROCESS
                || r->record_type == ST_SCRIPTED) {
            process_service_t *ps = (process_service_t *)r;
            service_record_t *producer = ps->consumer_for;
            if (producer != NULL
                    && service_record_get_log_consumer(producer) != ps) {
                const char *pname = service_record_get_name(producer);
                problem("%s: %s consumes %s, but %s does not name it as its consumer", where,
                        name, pname != NULL ? pname : "(noname)",
                        pname != NULL ? pname : "(noname)");
            }
        }
        {
            process_service_t *ps = service_record_get_log_consumer(r);
            if (ps != NULL && ps->consumer_for != r) {
                const char *cname = service_record_get_name(&ps->base.base);
                problem("%s: %s is consumed by %s, which points elsewhere", where, name,
                        cname != NULL ? cname : "(noname)");
            }
        }
        for (size_t j = 0; j < r->depends_on_count; j++) {
            service_dep_t *dep = r->depends_on[j];
            if (dep == NULL) {
                problem("%s: %s depends_on[%zu] is NULL", where, name, j);
                continue;
            }
            if (dep->from != r) {
                problem("%s: %s depends_on[%zu] belongs to another service", where, name, j);
            }
            if (dep->to == NULL) {
                problem("%s: %s depends_on[%zu] points at nothing", where, name, j);
            }
        }
        for (size_t j = 0; j < r->dependents_count; j++) {
            service_dep_t *dep = r->dependents[j];
            if (dep == NULL) {
                problem("%s: %s dependents[%zu] is NULL", where, name, j);
                continue;
            }
            if (dep->to != r) {
                problem("%s: %s dependents[%zu] belongs to another service", where, name, j);
            }
            if (dep->from == NULL) {
                problem("%s: %s dependents[%zu] comes from nothing", where, name, j);
            }
        }
    }

    /* The bidirectional check above dereferences the other end, so it can only see a
     * mismatch while both records are alive. This one compares pointers only and catches
     * a record that names a consumer which has already been destroyed. */
    check_dangling_consumers(where);
}

/* Number of links of one type between two records, in both directions (a mismatch
 * between depends_on and dependents is exactly what the invariants look for). */
static size_t count_matching_deps(service_record_t *from, service_record_t *to,
        dependency_type_t type)
{
    size_t n = 0;
    for (size_t i = 0; i < from->depends_on_count; i++) {
        if (from->depends_on[i]->to == to && from->depends_on[i]->dep_type == type) n++;
    }
    size_t m = 0;
    for (size_t i = 0; i < to->dependents_count; i++) {
        if (to->dependents[i]->from == from && to->dependents[i]->dep_type == type) m++;
    }
    if (n != m) {
        problem("dependency count mismatch: %s has %zu links, %s has %zu",
                service_record_get_name(from), n, service_record_get_name(to), m);
    }
    return n;
}

/* --------------------------------------------------------------------------
 * The sequence under injection
 * -------------------------------------------------------------------------- */

/* Returns the number of steps that completed. A failed step is expected under
 * injection: the following steps are skipped when their input is missing, but the
 * invariants are checked either way. */
static int run_sequence(void)
{
    int steps = 0;

    trace("load chain");
    service_record_t *chain = dirload_service_set_load_service(sset, "chain", NULL, 0);
    if (chain == NULL) {
        check_graph("load chain failed");
        if (verbose) {
            fprintf(stderr, "   after failed load: %zu records\n", sset->base.records_count);
            for (size_t i = 0; i < sset->base.records_count; i++) {
                service_record_t *r = sset->base.records[i];
                fprintf(stderr, "    [%zu] %s deps=%zu\n", i,
                        r && service_record_get_name(r) ? service_record_get_name(r) : "(null)",
                        r ? r->depends_on_count : 0);
            }
        }
        /* The set must accept the same load once the allocator works again. */
        chain = dirload_service_set_load_service(sset, "chain", NULL, 0);
        if (chain == NULL) {
            problem("load chain still fails after the injection");
            return steps;
        }
        /* A failed attempt must not leave anything behind: the retry has to produce the
         * one and only record for 'chain'. */
        if (service_set_find_service(&sset->base, "chain", false) != chain) {
            problem("'chain' is not the record the set resolves to after a retry");
        }
        check_graph("load chain retry");
    }
    steps++;

    /* The dependency directory's entry is part of the description: a load that reports success
     * must have recorded it, and one that cannot record it must fail (never a smaller
     * dependency set than the directory lists, issue #15). */
    if (chain != NULL) {
        service_record_t *sd = service_set_find_service(&sset->base, "d", false);
        if (sd == NULL) {
            problem("'chain' loaded without the service named by its dependency directory");
        }
        else if (count_matching_deps(chain, sd, DT_REGULAR) != 1) {
            problem("'chain' lost the dependency-directory entry 'd' while reporting success");
        }
    }

    /* A load that reports success must have applied every setting it read: the names that
     * are stored with a plain copy are the ones an allocation failure can drop, and a record
     * that lost one would run differently from the description on disk. */
    if (chain != NULL) {
        service_record_t *sa = service_set_find_service(&sset->base, "a", false);
        service_record_t *sb = service_set_find_service(&sset->base, "b", false);
        if (sa != NULL) {
            base_process_service_t *ba = (base_process_service_t *)sa;
            if (ba->env_file == NULL) problem("'a' loaded without its env-file");
            if (ba->setup_incomplete) problem("'a' marked incomplete after a successful load");
            if (ba->working_dir == NULL) problem("'a' loaded without its working-dir");
            /* A resource limit the description asked for must not go missing from a load that
             * reported success: the service would then run with whatever it inherited. */
            bool have_nofile = false, have_core = false, have_data = false, have_addr = false;
            for (size_t i = 0; i < ba->rlimits.count; i++) {
                service_rlimits_t *rl = (service_rlimits_t *)dvec_get(&ba->rlimits, i);
                if (rl->resource_id == RLIMIT_NOFILE) have_nofile = true;
                if (rl->resource_id == RLIMIT_CORE) have_core = true;
                if (rl->resource_id == RLIMIT_DATA) have_data = true;
                if (rl->resource_id == RLIMIT_AS) have_addr = true;
            }
            if (!have_nofile) problem("'a' loaded without its rlimit-nofile");
            if (!have_core) problem("'a' loaded without its rlimit-core");
            if (!have_data) problem("'a' loaded without its rlimit-data");
            if (!have_addr) problem("'a' loaded without its rlimit-addrspace");
        }
        if (sb != NULL) {
            base_process_service_t *bb = (base_process_service_t *)sb;
            if (bb->working_dir == NULL) problem("'b' loaded without its working-dir");
        }
    }

    service_record_t *b = service_set_find_service(&sset->base, "b", false);
    service_record_t *a = service_set_find_service(&sset->base, "a", false);
    if (b == NULL || a == NULL) {
        if (verbose) {
            fprintf(stderr, "   set: %zu records\n", sset->base.records_count);
            for (size_t i = 0; i < sset->base.records_count; i++) {
                service_record_t *r = sset->base.records[i];
                fprintf(stderr, "   [%zu] %s type=%d deps=%zu dstates=%zu\n", i,
                        r && service_record_get_name(r) ? service_record_get_name(r) : "(null)",
                        r ? (int)r->record_type : -1, r ? r->depends_on_count : 0,
                        r ? r->dependents_count : 0);
                for (size_t j = 0; r && j < r->depends_on_count; j++) {
                    service_dep_t *d = r->depends_on[j];
                    fprintf(stderr, "        dep[%zu] type=%d to=%s from=%s\n", j,
                            d ? (int)d->dep_type : -1,
                            d && d->to ? (service_record_get_name(d->to) ?
                                    service_record_get_name(d->to) : "(noname)") : "(null)",
                            d && d->from == r ? "self" : "OTHER");
                }
            }
        }
        problem("dependent services were not loaded with 'chain'");
        return steps;
    }
    steps++;

    /* A second-order dependent of 'b': 'chain' holds b, and 'lf2' holds chain. The depth update
     * for 'b' discovers 'lf2' only while it is processing 'chain', so its walk needs chain's own
     * dependent snapshot (issue #24). */
    trace("load lf2");
    if (dirload_service_set_load_service(sset, "lf2", NULL, 0) == NULL) {
        check_graph("load lf2 failed");
    }
    else {
        steps++;
    }

    /* Reload 'b' while 'a' is its producer: the consumer link has to survive. Give it a deeper
     * dependency first, so the reload must raise the depth of 'b' and of 'chain' (which holds b
     * as a waits-for dependency) together - never one without the other. */
    if (!rewrite_service_raw("b", "type = process\ncommand = /bin/cat\nconsumer-of = a\n"
            "log-type = pipe\nworking-dir = /\ndepends-on = e3\n")) {
        problem("cannot rewrite the description of 'b'");
        return steps;
    }
    trace("reload b");
    service_record_t *b2 = dirload_service_set_reload_service(sset, b);
    if (b2 == NULL) {
        check_graph("reload b failed");
        b2 = service_set_find_service(&sset->base, "b", false);
        if (b2 == NULL) {
            problem("'b' disappeared after a failed reload");
            return steps;
        }
    }
    b = b2;
    steps++;

    /* A failed depth update must be dropped as a whole: committing the new depth for 'b' while
     * leaving its dependents 'chain' and 'lf2' at their old depths is a depth graph that never
     * existed (issue #24). When the update is dropped, 'b' keeps its previous depth (0) and the
     * dependents are untouched; when it is applied, all three move together. */
    {
        service_record_t *b_now = service_set_find_service(&sset->base, "b", false);
        if (b_now != NULL && service_record_get_dep_depth(b_now) != 0) {
            static const char *const moved[] = { "chain", "lf2" };
            for (size_t i = 0; i < sizeof(moved) / sizeof(moved[0]); i++) {
                service_record_t *r = service_set_find_service(&sset->base, moved[i], false);
                if (r == NULL) continue;
                unsigned stored = service_record_get_dep_depth(r);
                unsigned computed = service_record_compute_dep_depth(r);
                if (stored != computed) {
                    problem("'%s' depth %u disagrees with the graph (computed %u) after 'b'"
                            " moved to depth %u", moved[i], stored, computed,
                            service_record_get_dep_depth(b_now));
                }
            }
        }
    }

    /* Unload 'a': a placeholder has to take over the output pipe and the consumer. */
    trace("unload a");
    bool unloaded = service_set_unload_service(&sset->base, a);
    if (!unloaded) {
        check_graph("unload a refused");
    }
    else {
        steps++;
        service_record_t *ph = service_set_find_service(&sset->base, "a", true);
        if (ph == NULL) {
            problem("unloading 'a' left no placeholder (%zu records)", sset->base.records_count);
            for (size_t i = 0; verbose && i < sset->base.records_count; i++) {
                service_record_t *r = sset->base.records[i];
                fprintf(stderr, "   record %zu: name=%s type=%d\n", i,
                        r ? (service_record_get_name(r) ? service_record_get_name(r) : "(null)")
                          : "(rec null)",
                        r ? (int)r->record_type : -1);
            }
        }
        else if (ph->record_type != ST_PLACEHOLDER) {
            problem("unloading 'a' did not leave a placeholder (type %d)", (int)ph->record_type);
        }
        /* Load it back: the pipe and the consumer must move onto the new record. */
    trace("load a back");
        service_record_t *a2 = dirload_service_set_load_service(sset, "a", NULL, 0);
        if (a2 == NULL) {
            check_graph("reload a after unload failed");
        }
        else {
            steps++;
            if (service_record_get_log_consumer(a2) != (process_service_t *)b) {
                problem("consumer link was not transferred to the reloaded 'a'");
            }
        }
    }

    /* Dynamic dependency: add, then remove, both of which allocate.
     *
     * Count matches instead of assuming "no such dependency yet": if the unload of 'a'
     * was refused (the placeholder could not be allocated), the description's own
     * depends-on still names this very record, and adding a second one is legitimate --
     * service_record_add_dep() does not reject duplicates, and neither does upstream.
     * What must hold either way is that add_dep() adds exactly one link and rm_dep()
     * takes exactly one away. */
    service_record_t *chain_now = service_set_find_service(&sset->base, "chain", false);
    service_record_t *a_now = service_set_find_service(&sset->base, "a", false);
    if (chain_now != NULL && a_now != NULL) {
    trace("add dep");
        size_t matching_before = count_matching_deps(chain_now, a_now, DT_REGULAR);
        service_dep_t *dep = service_record_add_dep(chain_now, a_now, DT_REGULAR);
        if (dep == NULL) {
            check_graph("add-dep failed");
            if (count_matching_deps(chain_now, a_now, DT_REGULAR) != matching_before) {
                problem("failed add-dep still changed the dependency list");
            }
        }
        else {
            steps++;
            if (count_matching_deps(chain_now, a_now, DT_REGULAR) != matching_before + 1) {
                problem("add-dep added %zu links instead of one",
                        count_matching_deps(chain_now, a_now, DT_REGULAR) - matching_before);
            }
    trace("rm dep");
            if (!service_record_rm_dep(chain_now, a_now, DT_REGULAR)) {
                check_graph("rm-dep failed");
                problem("rm-dep did not find the link add-dep created");
            }
            else {
                steps++;
                size_t after_rm = count_matching_deps(chain_now, a_now, DT_REGULAR);
                if (after_rm != matching_before) {
                    problem("rm-dep left %zu links, expected %zu", after_rm, matching_before);
                }
            }
        }
    }

    check_graph("end of sequence");
    return steps;
}

/* --------------------------------------------------------------------------
 * Driver
 * -------------------------------------------------------------------------- */

/* --------------------------------------------------------------------------
 * Reloading a service that left a placeholder behind
 * -------------------------------------------------------------------------- */

/* No record may keep a pointer to a record that has been destroyed: every 'log_consumer'
 * must name a record that is still in the set. Comparing pointers only (never dereferencing
 * the candidate) is what makes this safe to run after a dangling pointer was created. */
static void check_dangling_consumers(const char *where)
{
    service_set_t *set = &sset->base;
    for (size_t i = 0; i < set->records_count; i++) {
        service_record_t *r = set->records[i];
        if (r == NULL) continue;
        process_service_t *consumer = service_record_get_log_consumer(r);
        if (consumer == NULL) continue;
        bool in_set = false;
        for (size_t j = 0; j < set->records_count; j++) {
            if (set->records[j] == (service_record_t *)consumer) { in_set = true; break; }
        }
        if (!in_set) {
            const char *name = service_record_get_name(r);
            problem("%s: %s names a consumer that is no longer in the service set", where,
                    name != NULL ? name : "(noname)");
        }
    }
}

/* 'p' is the producer; 'c' consumes it and is itself consumed by 'd', so unloading 'c'
 * leaves a placeholder that owns the pipe. Loading 'c' again has to absorb that
 * placeholder, and a failure part way through must leave no pointer behind: 'p' still
 * names 'c' as its consumer at that point. */
static int absorb_probe_one(long arm_at)
{
    if (!loader_init()) {
        printf("FATAL: cannot initialise the loader\n");
        return 2;
    }
    write_service("p", "type = process\ncommand = /bin/true\nlog-type = pipe\n");
    write_service("c", "type = process\ncommand = /bin/true\nconsumer-of = p\nlog-type = pipe\n");
    write_service("d", "type = process\ncommand = /bin/true\nconsumer-of = c\nlog-type = pipe\n");

    service_record_t *p = dirload_service_set_load_service(sset, "p", NULL, 0);
    service_record_t *c = dirload_service_set_load_service(sset, "c", NULL, 0);
    service_record_t *d = dirload_service_set_load_service(sset, "d", NULL, 0);
    if (p == NULL || c == NULL || d == NULL) {
        problem("baseline load of p/c/d failed");
        return 1;
    }
    if (!service_set_unload_service(&sset->base, c)) {
        problem("unloading 'c' was refused");
        return 1;
    }
    check_dangling_consumers("after unloading c");

    if (shim_arm != NULL) shim_arm(arm_at);
    service_record_t *c2 = dirload_service_set_load_service(sset, "c", NULL, 0);
    if (shim_disarm != NULL) shim_disarm();

    check_dangling_consumers("after reloading c");
    if (c2 == NULL) {
        c2 = dirload_service_set_load_service(sset, "c", NULL, 0);
        if (c2 == NULL) problem("arm=%ld: 'c' cannot be loaded after the injection", arm_at);
    }
    return problems == 0 ? 0 : 1;
}

/* --------------------------------------------------------------------------
 * The checker's export (issues #19, #20)
 * -------------------------------------------------------------------------- */

/* Every field the checker is handed has to be exportable, so the description sets them all. */
static void write_check_service(void)
{
    write_service("chk-dep", "type = internal\n");
    write_service("chk", "type = process\ncommand = /bin/true --flag\n"
            "stop-command = /bin/true\nchain-to = chk-dep\n"
            "depends-on = chk-dep\nwaits-for = chk-dep\n"
            "before = chk-dep\nafter = chk-dep\n"
            "log-type = file\nlogfile = /tmp/chk.log\n"
            "working-dir = /\npid-file = /tmp/chk.pid\n"
            "socket-listen = %s/chk.sock\n", svc_dir);
}

/* A successful export must carry every string the description set: the checker treats the
 * exported record as the description itself. */
static void verify_check_info(const check_service_info_t *info, long arm)
{
    if (info->name == nullptr) problem("arm=%ld: exported without a name", arm);
    if (info->chain_to == nullptr) problem("arm=%ld: exported without chain-to", arm);
    if (info->logfile == nullptr) problem("arm=%ld: exported without logfile", arm);
    if (info->working_dir == nullptr) problem("arm=%ld: exported without working-dir", arm);
    if (info->pid_file == nullptr) problem("arm=%ld: exported without pid-file", arm);
    if (info->has_command && info->command == nullptr) {
        problem("arm=%ld: command flag set without a command", arm);
    }
    if (info->has_stop_command && info->stop_command == nullptr) {
        problem("arm=%ld: stop-command flag set without a command", arm);
    }
    for (size_t i = 0; i < info->deps_count; i++) {
        if (info->deps[i].name == nullptr) {
            problem("arm=%ld: dependency %zu exported without a name", arm, i);
        }
    }
    for (size_t i = 0; i < info->before_count; i++) {
        if (info->before_svcs[i] == nullptr) problem("arm=%ld: before entry %zu is null", arm, i);
    }
    for (size_t i = 0; i < info->after_count; i++) {
        if (info->after_svcs[i] == nullptr) problem("arm=%ld: after entry %zu is null", arm, i);
    }
}

/* The checker reports every description problem through this hook and still exports what it
 * could read: that is its design (report as much as possible, then exit non-zero). An export
 * that silently loses a field without a single report is what issue #20 is about. */
static int export_reports;
static void export_report_hook(const char *service_name, const char *setting_name,
        const char *file, unsigned line, const char *msg, bool warning, bool comma_after_name,
        void *ctx)
{
    (void)service_name; (void)setting_name; (void)file; (void)line; (void)msg; (void)warning;
    (void)comma_after_name; (void)ctx;
    export_reports++;
}

static int check_export_probe_one(long arm_at)
{
    if (!loader_init()) {
        printf("FATAL: cannot initialise the loader\n");
        return 2;
    }
    write_check_service();

    service_dir_pathlist_t *paths = service_dir_opt_get_paths(&dir_opts);
    check_service_info_t info;
    memset(&info, 0, sizeof(info));

    export_reports = 0;
    load_set_report_hook(export_report_hook, NULL);
    if (shim_arm != NULL) shim_arm(arm_at);
    int r = load_service_for_check_res(paths, "chk", NULL, NULL, NULL, &info);
    if (shim_disarm != NULL) shim_disarm();
    load_set_report_hook(NULL, NULL);

    /* Only a successful result with nothing reported is required to be complete; a reported
     * problem means the checker saw it (and dinit-check exits non-zero for it). The result must
     * always be safe to free, crash-free. */
    if (r == CHECK_LOAD_OK && export_reports == 0) {
        verify_check_info(&info, arm_at);
    }
    check_service_info_free(&info);
    return problems == 0 ? 0 : 1;
}

/* Number of allocations a complete export makes. */
static long check_export_baseline(void)
{
    if (!loader_init()) return -1;
    write_check_service();
    service_dir_pathlist_t *paths = service_dir_opt_get_paths(&dir_opts);
    check_service_info_t info;
    memset(&info, 0, sizeof(info));

    if (shim_arm != NULL) shim_arm(0x7fffffffL);
    int r = load_service_for_check_res(paths, "chk", NULL, NULL, NULL, &info);
    long n = shim_count != NULL ? shim_count() : 0;
    if (shim_disarm != NULL) shim_disarm();
    check_service_info_free(&info);
    return r == CHECK_LOAD_OK ? n : -1;
}

/* A reload that would drop the output pipe cannot be carried out while another service
 * still consumes it. That refusal happens without any injection, and the record built for
 * the attempt has already been linked into the graph: destroying it must not leave the
 * producer naming a record that no longer exists. */
static void case_reload_type_change(void)
{
    if (!loader_init()) {
        problem("cannot initialise the loader for the type-change case");
        return;
    }
    write_service("p", "type = process\ncommand = /bin/true\nlog-type = pipe\n");
    write_service("c", "type = process\ncommand = /bin/true\nconsumer-of = p\nlog-type = pipe\n");
    write_service("d", "type = process\ncommand = /bin/true\nconsumer-of = c\nlog-type = pipe\n");

    service_record_t *p = dirload_service_set_load_service(sset, "p", NULL, 0);
    service_record_t *c = dirload_service_set_load_service(sset, "c", NULL, 0);
    service_record_t *d = dirload_service_set_load_service(sset, "d", NULL, 0);
    if (p == NULL || c == NULL || d == NULL) {
        problem("baseline load of p/c/d failed in the type-change case");
        return;
    }
    if (!service_set_unload_service(&sset->base, c)) {
        problem("unloading 'c' was refused in the type-change case");
        return;
    }

    /* Same service, same dependency, but no pipe to hand over. */
    write_service("c", "type = process\ncommand = /bin/true\nconsumer-of = p\nlog-type = none\n");
    service_record_t *c2 = dirload_service_set_load_service(sset, "c", NULL, 0);
    if (c2 != NULL) {
        problem("a reload that drops the log pipe was accepted");
    }
    check_dangling_consumers("after a refused reload");

    /* The description is fixed again: the service has to load normally. */
    write_service("c", "type = process\ncommand = /bin/true\nconsumer-of = p\nlog-type = pipe\n");
    c2 = dirload_service_set_load_service(sset, "c", NULL, 0);
    if (c2 == NULL) {
        problem("'c' cannot be loaded once its description is fixed");
    }
    check_dangling_consumers("after the corrected reload");
}

/* Number of allocations made by the reload of 'c'. */
static long absorb_baseline(void)
{
    if (!loader_init()) return -1;
    write_service("p", "type = process\ncommand = /bin/true\nlog-type = pipe\n");
    write_service("c", "type = process\ncommand = /bin/true\nconsumer-of = p\nlog-type = pipe\n");
    write_service("d", "type = process\ncommand = /bin/true\nconsumer-of = c\nlog-type = pipe\n");
    service_record_t *p = dirload_service_set_load_service(sset, "p", NULL, 0);
    service_record_t *c = dirload_service_set_load_service(sset, "c", NULL, 0);
    service_record_t *d = dirload_service_set_load_service(sset, "d", NULL, 0);
    if (p == NULL || c == NULL || d == NULL) return -1;
    if (!service_set_unload_service(&sset->base, c)) return -1;
    if (shim_arm != NULL) shim_arm(0x7fffffffL);
    service_record_t *c2 = dirload_service_set_load_service(sset, "c", NULL, 0);
    long n = shim_count != NULL ? shim_count() : 0;
    if (shim_disarm != NULL) shim_disarm();
    return c2 != NULL ? n : -1;
}

static int run_one(long arm_at)
{
    if (!loader_init()) {
        printf("FATAL: cannot initialise the loader\n");
        return 2;
    }

    if (shim_arm != NULL) shim_arm(arm_at);
    int steps = run_sequence();
    if (shim_disarm != NULL) shim_disarm();

    if (verbose) {
        printf("arm=%ld steps=%d allocations=%ld problems=%d\n", arm_at, steps,
                shim_count != NULL ? shim_count() : -1L, problems);
    }

    /* Steps are allowed to be fewer than the full run under injection, but the
     * uninjected baseline must complete all of them. */
    if (arm_at == 0 && steps < 6) {
        problem("baseline sequence stopped early (%d steps)", steps);
    }

    return problems == 0 ? 0 : 1;
}

/* The service set's record array is the one place a record can be created and then fail to
 * enter the set. `service_set_add_service()` used to be void and swallow that failure, leaving a
 * live record the set did not track (unfindable, unfreeable, still linked to dependencies).
 * This drives the exact state -- `records_count == records_capacity` -- and lets only the
 * growing realloc fail. */
/* --------------------------------------------------------------------------
 * Error classification
 * -------------------------------------------------------------------------- */

/* 'cls' has no dependencies, so every failure while loading it is a failure of its own
 * description or of applying its own settings (the socket path, chain-to, the settings
 * environment). The control protocol reports those as CP_RPLY_SERVICE_DESC_ERR; only a
 * dependency that cannot be loaded, a cyclic dependency, or a system error reading the
 * file is CP_RPLY_SERVICE_LOAD_ERR. The flag the two are derived from must therefore stay
 * false for this service at every injection point. */
static void write_class_service(void)
{
    write_service("cls", "type = process\ncommand = /bin/true\n"
            "socket-listen = %s/cls.sock\nchain-to = cls-target\n", svc_dir);
}

/* One attempt with the allocator failing at `arm_at`; the load must either succeed or be
 * reported as a description error, and it must be possible to load the service afterwards. */
static int class_probe_one(long arm_at)
{
    if (!loader_init()) {
        printf("FATAL: cannot initialise the loader\n");
        return 2;
    }
    write_class_service();

    if (shim_arm != NULL) shim_arm(arm_at);
    service_record_t *r = dirload_service_set_load_service(sset, "cls", NULL, 0);
    bool dep = load_service_last_error_external();
    if (shim_disarm != NULL) shim_disarm();

    if (r == NULL) {
        if (dep) {
            problem("arm=%ld: a failed load of a service without dependencies was reported "
                    "as a dependency load error", arm_at);
        }
        r = dirload_service_set_load_service(sset, "cls", NULL, 0);
        if (r == NULL) {
            problem("arm=%ld: 'cls' cannot be loaded once the injection is withdrawn", arm_at);
        }
    }
    return problems == 0 ? 0 : 1;
}

/* Number of allocations a clean load of 'cls' makes; each one is an injection point. */
static long class_baseline(void)
{
    if (!loader_init()) return -1;
    write_class_service();
    if (shim_arm != NULL) shim_arm(0x7fffffffL);
    service_record_t *r = dirload_service_set_load_service(sset, "cls", NULL, 0);
    long n = shim_count != NULL ? shim_count() : 0;
    if (shim_disarm != NULL) shim_disarm();
    if (r == NULL) return -1;
    return n;
}

static void case_add_service_oom(void)
{
    service_set_t set;
    memset(&set, 0, sizeof(set));

    uintptr_t fake[8] = { 0 };
    /* Fill to the first capacity boundary (4) so that the next add must grow the array. */
    for (int i = 0; i < 4; i++) {
        if (!service_set_add_service(&set, (service_record_t *)&fake[i])) {
            problem("add_service refused a record before any injection");
            free(set.records);
            return;
        }
    }
    if (set.records_count != set.records_capacity) {
        problem("add_service did not fill the array to its capacity (%zu/%zu)",
                set.records_count, set.records_capacity);
    }

    if (shim_arm != NULL) shim_arm(1);
    bool added = service_set_add_service(&set, (service_record_t *)&fake[4]);
    if (shim_disarm != NULL) shim_disarm();

    if (added) {
        problem("add_service reported success when the array could not grow");
    }
    if (set.records_count != 4) {
        problem("a refused add changed the record count to %zu", set.records_count);
    }
    for (size_t i = 0; i < set.records_count && i < 4; i++) {
        if (set.records[i] != (service_record_t *)&fake[i]) {
            problem("a refused add disturbed the existing records");
            break;
        }
    }

    /* Same record, allocator working again: it must go in. */
    if (!service_set_add_service(&set, (service_record_t *)&fake[4])) {
        problem("add_service still fails after the injection was withdrawn");
    }
    else if (set.records_count != 5) {
        problem("the retried add left %zu records", set.records_count);
    }

    free(set.records);
}

static void usage(void)
{
    printf("usage: LD_PRELOAD=<build>/libfailalloc.so %s [-v] [--trace] [--arm N]\n",
            "oom-tests");
}

/* Record-level configuration setters. A copy that fails must be reported and must leave the
 * previously configured value untouched: a service loaded without the 'socket-listen' it asked
 * for would create its socket somewhere else, and a lost 'chain-to' silently changes when it
 * starts. A failed copy makes the loader fail the service in upstream, so refusing the load is
 * the faithful behaviour. */
static void case_record_config_oom(void)
{
    service_record_t svc;
    memset(&svc, 0, sizeof(svc));

    /* socket-listen: the path and its permissions are committed together. */
    if (!service_record_set_socket_details(&svc, "old.sock", S_IRUSR | S_IWUSR, (uid_t)11, (gid_t)12)) {
        problem("socket details were refused before any injection");
    }
    if (shim_arm != NULL) shim_arm(1);
    bool ok = service_record_set_socket_details(&svc, "new.sock", S_IRUSR | S_IWUSR | S_IRGRP, (uid_t)21, (gid_t)22);
    if (shim_disarm != NULL) shim_disarm();
    if (ok) {
        if (svc.socket_path == NULL || strcmp(svc.socket_path, "new.sock") != 0) {
            problem("a committed socket path is \"%s\"",
                    svc.socket_path != NULL ? svc.socket_path : "(null)");
        }
    }
    else {
        if (svc.socket_path == NULL || strcmp(svc.socket_path, "old.sock") != 0) {
            problem("a failed socket copy destroyed the old path (\"%s\")",
                    svc.socket_path != NULL ? svc.socket_path : "(null)");
        }
        if (svc.socket_perms != (S_IRUSR | S_IWUSR) || svc.socket_uid != (uid_t)11
                || svc.socket_gid != (gid_t)12) {
            problem("a failed socket copy changed permissions or ownership");
        }
        if (!service_record_set_socket_details(&svc, "retry.sock", S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH, 1, 2)) {
            problem("socket details still failed after the injection was withdrawn");
        }
    }
    free(svc.socket_path);
    svc.socket_path = NULL;

    /* chain-to */
    if (!service_record_set_chain_to(&svc, "old-target")) {
        problem("chain-to was refused before any injection");
    }
    if (shim_arm != NULL) shim_arm(1);
    ok = service_record_set_chain_to(&svc, "new-target");
    if (shim_disarm != NULL) shim_disarm();
    if (ok) {
        if (svc.start_on_completion == NULL || strcmp(svc.start_on_completion, "new-target") != 0) {
            problem("a committed chain-to is \"%s\"",
                    svc.start_on_completion != NULL ? svc.start_on_completion : "(null)");
        }
    }
    else {
        if (svc.start_on_completion == NULL
                || strcmp(svc.start_on_completion, "old-target") != 0) {
            problem("a failed chain-to copy lost the old target (\"%s\")",
                    svc.start_on_completion != NULL ? svc.start_on_completion : "(null)");
        }
        if (!service_record_set_chain_to(&svc, "retry-target")) {
            problem("chain-to still failed after the injection was withdrawn");
        }
    }
    free(svc.start_on_completion);
    svc.start_on_completion = NULL;

    /* service description directory */
    if (!service_record_set_service_dsc_dir(&svc, "/old/dir")) {
        problem("description directory was refused before any injection");
    }
    if (shim_arm != NULL) shim_arm(1);
    ok = service_record_set_service_dsc_dir(&svc, "/new/dir");
    if (shim_disarm != NULL) shim_disarm();
    if (ok) {
        if (svc.service_dsc_dir == NULL || strcmp(svc.service_dsc_dir, "/new/dir") != 0) {
            problem("a committed description directory is \"%s\"",
                    svc.service_dsc_dir != NULL ? svc.service_dsc_dir : "(null)");
        }
    }
    else {
        if (svc.service_dsc_dir == NULL || strcmp(svc.service_dsc_dir, "/old/dir") != 0) {
            problem("a failed description-directory copy lost the old value (\"%s\")",
                    svc.service_dsc_dir != NULL ? svc.service_dsc_dir : "(null)");
        }
        if (!service_record_set_service_dsc_dir(&svc, "/retry/dir")) {
            problem("description directory still failed after the injection was withdrawn");
        }
    }
    free(svc.service_dsc_dir);
    svc.service_dsc_dir = NULL;

    /* init_loading: a record whose name could not be allocated must not be marked as loading
     * (the flag suppresses reloads and changes what the control protocol reports). */
    {
        service_set_t set;
        memset(&set, 0, sizeof(set));
        service_record_t fresh;
        if (shim_arm != NULL) shim_arm(1);
        bool init_ok = service_record_init_loading(&fresh, &set, "some-service");
        if (shim_disarm != NULL) shim_disarm();
        if (init_ok) {
            problem("init_loading reported success when the name could not be allocated");
        }
        else if (fresh.is_loading) {
            problem("a record whose name could not be allocated is marked as loading");
        }
        free(fresh.service_name);
        environment_free(&fresh.service_env);
    }
}

/* dirload_service_set_init_with_paths() used to be void and ignored what
 * service_dir_pathlist_add() returned, so an allocation failure while recording a search
 * directory silently produced a shorter search path: a same-named service would be resolved
 * from a later directory, or not found at all, with nothing in the log (issue #164).
 *
 * The daemon already turned to EXIT_FAILURE once the function could report failure; this
 * checks the reporting itself, at every allocation the function makes. */
static void case_dirload_paths_oom(void)
{
    if (shim_arm == NULL || shim_disarm == NULL || shim_count == NULL) {
        problem("the injection shim is not usable for the service-directory test");
        return;
    }

    /* Three entries: the loop has to be exercised more than once, and a partial list of
     * length 1 or 2 is exactly what used to reach the loader. */
    service_dir_opt_t opts;
    service_dir_opt_init(&opts);
    service_dir_opt_add_specified_service_dir(&opts, "/nonexistent/one");
    service_dir_opt_add_specified_service_dir(&opts, "/nonexistent/two");
    service_dir_opt_add_specified_service_dir(&opts, "/nonexistent/three");
    service_dir_opt_build_paths(&opts, false);
    const service_dir_pathlist_t *paths = service_dir_opt_get_paths(&opts);

    /* Baseline: no injection, count the allocations one call makes. */
    dirload_service_set_t set;
    shim_arm(0x7fffffffL);
    bool baseline_ok = dirload_service_set_init_with_paths(&set, paths);
    long allocs = shim_count();
    shim_disarm();
    if (!baseline_ok) {
        problem("the uninjected service-directory init failed");
    }
    else {
        if (set.service_dirs.count != 3) {
            problem("the uninjected service-directory init recorded %zu of 3 directories",
                    set.service_dirs.count);
        }
        dirload_service_set_destroy(&set);
    }
    if (allocs <= 0) {
        problem("the service-directory init made no measured allocation");
        service_dir_opt_free(&opts);
        return;
    }

    /* Every one of those allocations, failed in turn, must be reported. */
    for (long k = 1; k <= allocs; k++) {
        dirload_service_set_t victim;
        shim_arm(k);
        bool ok = dirload_service_set_init_with_paths(&victim, paths);
        shim_disarm();
        if (ok) {
            problem("arm=%ld: init reported success after an allocation failed", k);
        }
        /* The set is documented as initialised-but-partial on failure, so the caller can and
         * must destroy it; doing that here also covers the partial-list case. */
        dirload_service_set_destroy(&victim);
    }

    service_dir_opt_free(&opts);
}

/* service_dir_opt_build_paths() used to assign the result of add_suffix_dir() directly to
 * home_service_dir_set, so an allocation failure while recording the XDG or HOME service
 * directory was indistinguishable from "no user directory configured" and made the function
 * fall through to the system-wide search paths while returning success (issue #168). With
 * XDG_CONFIG_HOME=$HOME/.config the HOME fallback is deliberately skipped, so that case
 * silently dropped the user directory entirely.
 *
 * Exercise both XDG configurations (HOME skipped vs. HOME also added) and fail every
 * allocation the call makes: none of them may be reported as success. */
static void case_build_paths_oom(void)
{
    if (shim_arm == NULL || shim_disarm == NULL || shim_count == NULL) {
        problem("the injection shim is not usable for the service-directory path test");
        return;
    }

    const char *user_home = service_dir_opt_get_user_home();
    if (user_home == NULL || *user_home == '\0') {
        problem("cannot determine HOME for the service-directory path test");
        return;
    }

    char xdg_same[1024];
    char xdg_other[1024];
    char expected_first[1100];
    int n1 = snprintf(xdg_same, sizeof(xdg_same), "%s/.config", user_home);
    int n2 = snprintf(xdg_other, sizeof(xdg_other), "%s/xdg-alt", user_home);
    if (n1 < 0 || (size_t)n1 >= sizeof(xdg_same)
            || n2 < 0 || (size_t)n2 >= sizeof(xdg_other)) {
        problem("HOME is too long for the service-directory path test");
        return;
    }

    const char *saved_xdg = getenv("XDG_CONFIG_HOME");
    char *saved_xdg_copy = saved_xdg != NULL ? strdup(saved_xdg) : NULL;
    const char *const variants[] = { xdg_same, xdg_other };

    for (size_t v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
        if (setenv("XDG_CONFIG_HOME", variants[v], 1) != 0) {
            problem("setenv XDG_CONFIG_HOME failed");
            break;
        }

        /* Baseline: no injection, count the allocations one call makes and confirm that
         * the user path leads the search list rather than the system defaults. */
        service_dir_opt_t opts;
        service_dir_opt_init(&opts);
        shim_arm(0x7fffffffL);
        bool baseline_ok = service_dir_opt_build_paths(&opts, false);
        long allocs = shim_count();
        shim_disarm();
        if (!baseline_ok) {
            problem("uninjected build_paths failed (XDG=%s)", variants[v]);
            service_dir_opt_free(&opts);
            continue;
        }
        const service_dir_pathlist_t *paths = service_dir_opt_get_paths(&opts);
        snprintf(expected_first, sizeof(expected_first), "%s/dinit.d", variants[v]);
        if (paths->count < 4 || strcmp(paths->entries[0].dir, expected_first) != 0) {
            problem("uninjected build_paths (XDG=%s) recorded %zu paths, first=%s",
                    variants[v], paths->count,
                    paths->count > 0 ? paths->entries[0].dir : "(none)");
        }
        for (size_t i = 0; i < paths->count; i++) {
            if (strcmp(paths->entries[i].dir, "/etc/dinit.d") == 0) {
                problem("uninjected build_paths (XDG=%s) selected system default paths",
                        variants[v]);
                break;
            }
        }
        service_dir_opt_free(&opts);

        if (allocs <= 0) {
            problem("build_paths (XDG=%s) made no measured allocation", variants[v]);
            continue;
        }

        /* Every one of those allocations, failed in turn, must be reported. */
        for (long k = 1; k <= allocs; k++) {
            service_dir_opt_t victim;
            service_dir_opt_init(&victim);
            shim_arm(k);
            bool ok = service_dir_opt_build_paths(&victim, false);
            shim_disarm();
            if (ok) {
                problem("XDG=%s arm=%ld: build_paths reported success after an allocation failed",
                        variants[v], k);
            }
            service_dir_opt_free(&victim);
        }
    }

    if (saved_xdg_copy != NULL) {
        setenv("XDG_CONFIG_HOME", saved_xdg_copy, 1);
        free(saved_xdg_copy);
    }
    else {
        unsetenv("XDG_CONFIG_HOME");
    }
}

int main(int argc, char **argv)
{
    long single_arm = -1;
    int trace_shim = 0;
    install_crash_handler();

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) verbose = 1;
        else if (strcmp(argv[i], "--arm") == 0 && i + 1 < argc) { single_arm = (long)strtol(argv[++i], NULL, 10); }
        else if (strcmp(argv[i], "--trace") == 0) { trace_shim = 1; }
        else if (strcmp(argv[i], "--help") == 0) { usage(); return 0; }
        else { usage(); return 2; }
    }

    fn_symbol_resolve(&shim_arm, sizeof shim_arm, RTLD_DEFAULT, "failalloc_arm");
    fn_symbol_resolve(&shim_disarm, sizeof shim_disarm, RTLD_DEFAULT, "failalloc_disarm");
    fn_symbol_resolve(&shim_count, sizeof shim_count, RTLD_DEFAULT, "failalloc_count");
    fn_symbol_resolve(&shim_trace, sizeof shim_trace, RTLD_DEFAULT, "failalloc_trace");
    if (shim_arm == NULL) {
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

    if (trace_shim && shim_trace != NULL) shim_trace(1);

    case_add_service_oom();
    case_record_config_oom();
    case_dirload_paths_oom();
    case_build_paths_oom();

    if (single_arm >= 0) {
        int rc = run_one(single_arm);
        if (rc == 0) printf("arm=%ld OK\n", single_arm);
        return rc;
    }

    /* Baseline first: no injection, everything must work, and it tells us how many
     * allocations the sequence makes. */
    if (run_one(0) != 0) return 1;
    long total = shim_count ? shim_count() : 0;
    if (total <= 0 || total > MAX_ARM) {
        printf("FATAL: implausible allocation count in the baseline run (%ld)\n", total);
        return 2;
    }

    /* Error classification, one process per injection point so that a crash is attributed. */
    long class_total = class_baseline();
    if (class_total <= 0) {
        printf("FATAL: cannot measure the baseline load of the classification service\n");
        return 2;
    }
    int class_bad = 0;
    for (long k = 1; k <= class_total; k++) {
        pid_t pid = fork();
        if (pid == 0) _exit(class_probe_one(k));
        if (pid < 0) { printf("FATAL: fork: %s\n", strerror(errno)); return 2; }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            printf("FATAL: waitpid: %s\n", strerror(errno));
            return 2;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("FAIL: error-class arm=%ld%s\n", k,
                    WIFSIGNALED(status) ? " (crashed)" : "");
            class_bad++;
        }
    }
    if (class_bad != 0) {
        printf("error-class: %d of %ld injection points misclassified\n", class_bad, class_total);
        return 1;
    }
    printf("error-class: %ld injection points, all description errors\n", class_total);

    /* The checker's export: an allocation failure must never produce CHECK_LOAD_OK with a
     * field silently missing, and the partly built result must always be freeable. */
    long export_total = check_export_baseline();
    if (export_total <= 0) {
        printf("FATAL: cannot measure the baseline export of 'chk'\n");
        return 2;
    }
    int export_bad = 0;
    for (long k = 1; k <= export_total; k++) {
        pid_t pid = fork();
        if (pid == 0) _exit(check_export_probe_one(k));
        if (pid < 0) { printf("FATAL: fork: %s\n", strerror(errno)); return 2; }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            printf("FATAL: waitpid: %s\n", strerror(errno));
            return 2;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("FAIL: check-export arm=%ld%s\n", k,
                    WIFSIGNALED(status) ? " (crashed)" : "");
            export_bad++;
        }
    }
    if (export_bad != 0) {
        printf("check-export: %d of %ld injection points truncated the export\n",
                export_bad, export_total);
        return 1;
    }
    printf("check-export: %ld injection points, no truncated export\n", export_total);

    case_reload_type_change();

    /* Reload-with-placeholder: a failed absorption must not leave the producer pointing at
     * the destroyed record. */
    long absorb_total = absorb_baseline();
    if (absorb_total <= 0) {
        printf("FATAL: cannot measure the baseline reload of 'c'\n");
        return 2;
    }
    int absorb_bad = 0;
    for (long k = 1; k <= absorb_total; k++) {
        pid_t pid = fork();
        if (pid == 0) _exit(absorb_probe_one(k));
        if (pid < 0) { printf("FATAL: fork: %s\n", strerror(errno)); return 2; }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            printf("FATAL: waitpid: %s\n", strerror(errno));
            return 2;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("FAIL: absorb arm=%ld%s\n", k, WIFSIGNALED(status) ? " (crashed)" : "");
            absorb_bad++;
        }
    }
    if (absorb_bad != 0) {
        printf("absorb: %d of %ld injection points left a dangling link\n", absorb_bad, absorb_total);
        return 1;
    }
    printf("absorb: %ld injection points, no dangling link\n", absorb_total);

    char self[512];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) { printf("FATAL: cannot resolve /proc/self/exe\n"); return 2; }
    self[n] = '\0';

    int crashed = 0;
    int inconsistent = 0;
    for (long k = 1; k <= total; k++) {
        pid_t pid = fork();
        if (pid == 0) {
            /* Child: one arm point, its own copy of everything. */
            _exit(run_one(k));
        }
        if (pid < 0) { printf("FATAL: fork: %s\n", strerror(errno)); return 2; }

        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            printf("FATAL: waitpid: %s\n", strerror(errno));
            return 2;
        }
        if (WIFSIGNALED(status)) {
            printf("FAIL: arm=%ld died from signal %d\n", k, WTERMSIG(status));
            crashed++;
        }
        else if (WEXITSTATUS(status) != 0) {
            printf("known-inconsistent: arm=%ld\n", k);
            inconsistent++;
        }
    }

    if (crashed != 0) {
        printf("oom: %d of %ld injection points crashed\n", crashed, total);
        return 1;
    }
    /* Inconsistency points are known and listed in CONVERSION-REPORT.md: the consumer link
     * between a reloaded consumer and its producer is not restored when the reload fails
     * half way, so a later unload of the producer leaves the consumer pointing at a record
     * that no longer exists. That is a real defect, not an artefact of the harness; the
     * ceiling below exists so that a *new* one shows up as a failure while the known set
     * stays documented instead of silently ignored. */
    if (inconsistent > KNOWN_INCONSISTENT_MAX) {
        printf("oom: %d inconsistent injection points (known maximum %d)\n", inconsistent,
                KNOWN_INCONSISTENT_MAX);
        return 1;
    }
    printf("oom: %ld injection points OK (%d known inconsistent, ceiling %d)\n", total,
            inconsistent, KNOWN_INCONSISTENT_MAX);
    return 0;
}
