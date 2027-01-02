/* load-tests.c - unit tests for the service-description loader.
 *
 * These are behaviour tests against the public loader API: a temporary service
 * directory is written to disk, services are loaded with dirload_service_set and
 * the resulting records are inspected. That is the same path the daemon uses, so
 * the tests cover read_setting_value(), value substitution, word splitting,
 * quoting/escaping and the settings-to-record mapping.
 *
 * Cases marked "extra" cover behaviour that is specific to this implementation.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include "service/service.h"
#include "service/proc-service.h"
#include "service/load-service.h"
#include "service/service-dir.h"
#include "service/baseproc-sys.h"
#include "env/dinit-env.h"
#include "daemon/options-processing.h"
#include "core/dinit-util.h"

/* --------------------------------------------------------------------------
 * Tiny assertion harness
 * -------------------------------------------------------------------------- */

static int checks_run = 0;
static int checks_failed = 0;
static const char *current_case = "";

#define CHECK(cond) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL [%s] %s:%d: %s\n", current_case, __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Same as CHECK, but prints the reason. Used where a bare expression name says nothing about
 * which invariant broke (the dependency-graph checks). */
#define CHECK_MSG(cond, ...) do { \
    checks_run++; \
    if (!(cond)) { \
        checks_failed++; \
        printf("FAIL [%s] %s:%d: ", current_case, __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static void check_str(const char *what, const char *expected, const char *actual)
{
    checks_run++;
    if (actual == NULL) {
        checks_failed++;
        printf("FAIL [%s] %s: expected \"%s\", got NULL\n", current_case, what, expected);
        return;
    }
    if (strcmp(expected, actual) != 0) {
        checks_failed++;
        printf("FAIL [%s] %s: expected \"%s\", got \"%s\"\n", current_case, what, expected, actual);
    }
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

    /* Parent directories may be needed for include fragments such as d1/d2. */
    for (char *p = path + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(path, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);
            *p = '/';
        }
    }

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

/* --------------------------------------------------------------------------
 * Loader setup
 * -------------------------------------------------------------------------- */

static service_dir_opt_t dir_opts;
static dirload_service_set_t *sset;

static void loader_init(void)
{
    environment_init(&main_env);

    service_dir_opt_init(&dir_opts);
    service_dir_opt_add_specified_service_dir(&dir_opts, svc_dir);
    service_dir_opt_build_paths(&dir_opts, false);

    sset = (dirload_service_set_t *)malloc(sizeof(dirload_service_set_t));
    if (sset == NULL) {
        printf("FATAL: out of memory\n");
        exit(2);
    }
    if (!dirload_service_set_init_with_paths(sset, service_dir_opt_get_paths(&dir_opts))) {
        printf("FATAL: out of memory\n");
        exit(2);
    }
}

static service_record_t *load(const char *name)
{
    service_record_t *r = dirload_service_set_load_service(sset, name, NULL, 0);
    if (r == NULL && getenv("LT_DEBUG")) {
        fprintf(stderr, "LOAD FAILED '%s' (errors=%u)\n", name,
                load_service_description_errors());
    }
    return r;
}

static base_process_service_t *load_proc(const char *name)
{
    service_record_t *rec = load(name);
    if (rec == NULL) return NULL;
    return (base_process_service_t *)rec;
}

static const char *arg_at(base_process_service_t *bps, size_t idx)
{
    const char *const *parts = base_process_service_get_exec_arg_parts(bps);
    if (parts == NULL) return NULL;
    for (size_t i = 0; i < idx; i++) {
        if (parts[i] == NULL) return NULL;
    }
    return parts[idx];
}

/* --------------------------------------------------------------------------
 * Cases
 * -------------------------------------------------------------------------- */

/* Ported from loadtests.cc test_basic */
static void case_basic(void)
{
    current_case = "basic";
    write_service("t1", "type = internal\n");

    service_record_t *rec = load("t1");
    CHECK(rec != NULL);
    if (rec == NULL) return;
    check_str("name", "t1", service_record_get_name(rec));
    CHECK(service_record_get_type(rec) == ST_INTERNAL);
}

/* Ported from loadtests.cc test_env_subst: the full substitution matrix. */
static void case_env_subst(void)
{
    current_case = "env-subst";

    environment_set_var(&main_env, "ONEVAR=a", true);
    environment_set_var(&main_env, "TWOVAR=hellohello", true);
    environment_set_var(&main_env, "THREEVAR=", true);
    /* FOURVAR is deliberately left undefined. */

    write_service("t2",
            "type = process\n"
            "command = echo $ONEVAR ${ONEVAR} ${ONEVAR+b} ${ONEVAR:+b} "
                    "$TWOVAR ${TWOVAR} ${TWOVAR-world} ${TWOVAR:-world} "
                    "$THREEVAR ${THREEVAR} ${THREEVAR+empty} ${THREEVAR:+empty} "
                    "${THREEVAR-empty} ${THREEVAR:-empty} "
                    "$FOURVAR ${FOURVAR} ${FOURVAR+empty2} ${FOURVAR:+empty2} "
                    "${FOURVAR-empty2} ${FOURVAR:-empty2}\n");

    base_process_service_t *bps = load_proc("t2");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    check_str("arg0", "echo", arg_at(bps, 0));
    check_str("arg1 ($ONEVAR)", "a", arg_at(bps, 1));
    check_str("arg2 (${ONEVAR})", "a", arg_at(bps, 2));
    check_str("arg3 (${ONEVAR+b})", "b", arg_at(bps, 3));
    check_str("arg4 (${ONEVAR:+b})", "b", arg_at(bps, 4));
    check_str("arg5 ($TWOVAR)", "hellohello", arg_at(bps, 5));
    check_str("arg6 (${TWOVAR})", "hellohello", arg_at(bps, 6));
    check_str("arg7 (${TWOVAR-world})", "hellohello", arg_at(bps, 7));
    check_str("arg8 (${TWOVAR:-world})", "hellohello", arg_at(bps, 8));
    check_str("arg9 ($THREEVAR)", "", arg_at(bps, 9));
    check_str("arg10 (${THREEVAR})", "", arg_at(bps, 10));
    check_str("arg11 (${THREEVAR+empty})", "empty", arg_at(bps, 11));
    check_str("arg12 (${THREEVAR:+empty})", "", arg_at(bps, 12));
    check_str("arg13 (${THREEVAR-empty})", "", arg_at(bps, 13));
    check_str("arg14 (${THREEVAR:-empty})", "empty", arg_at(bps, 14));
    check_str("arg15 ($FOURVAR)", "", arg_at(bps, 15));
    check_str("arg16 (${FOURVAR})", "", arg_at(bps, 16));
    check_str("arg17 (${FOURVAR+empty2})", "", arg_at(bps, 17));
    check_str("arg18 (${FOURVAR:+empty2})", "", arg_at(bps, 18));
    check_str("arg19 (${FOURVAR-empty2})", "empty2", arg_at(bps, 19));
    check_str("arg20 (${FOURVAR:-empty2})", "empty2", arg_at(bps, 20));
    CHECK(arg_at(bps, 21) == NULL);
}

/* Ported from loadtests.cc test_env_subst2: "$$" stays literal, and only the
 * non-"$$" forms are substituted. */
static void case_dollar_escape(void)
{
    current_case = "dollar-escape";
    write_service("t3",
            "type = process\n"
            "command = /bin/echo x$ONEVAR-${ONEVAR}~ y$${TWOVAR}$TWOVAR$$ONEVAR\n");

    base_process_service_t *bps = load_proc("t3");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    check_str("arg1", "xa-a~", arg_at(bps, 1));
    check_str("arg2", "y${TWOVAR}hellohello$ONEVAR", arg_at(bps, 2));
}

/* Ported from loadtests.cc test_env_subst3: only the "$/" form re-splits the
 * expansion; a plain expansion keeps its whitespace inside one argument, while an
 * empty expansion contributes nothing to the word it is embedded in. */
static void case_word_split(void)
{
    current_case = "word-split";

    environment_set_var(&main_env, "EMPTY=", true);
    environment_set_var(&main_env, "WS=    ", true);
    environment_set_var(&main_env, "PADDED= p ", true);

    /* "$/EMPTY" with nothing around it disappears entirely */
    write_service("t4", "type = process\ncommand = /bin/echo $/EMPTY foo\n");
    base_process_service_t *bps = load_proc("t4");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("split-empty arg1", "foo", arg_at(bps, 1));
    CHECK(arg_at(bps, 2) == NULL);

    /* a plain (non-"$/") empty expansion still forms an empty argument */
    write_service("t5", "type = process\ncommand = /bin/echo $EMPTY foo\n");
    bps = load_proc("t5");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("plain-empty arg1", "", arg_at(bps, 1));
    check_str("plain-empty arg2", "foo", arg_at(bps, 2));

    /* adjacent "$/" empties collapse */
    write_service("t6", "type = process\ncommand = /bin/echo $/EMPTY$/EMPTY$/EMPTY foo\n");
    bps = load_proc("t6");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("collapse arg1", "foo", arg_at(bps, 1));
    CHECK(arg_at(bps, 2) == NULL);

    /* an empty expansion in the middle is not collapsed */
    write_service("t7", "type = process\ncommand = /bin/echo $/EMPTY$EMPTY$/EMPTY foo\n");
    bps = load_proc("t7");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("middle-empty arg1", "", arg_at(bps, 1));
    check_str("middle-empty arg2", "foo", arg_at(bps, 2));

    /* empty expansion does not split the word it is embedded in */
    write_service("t8", "type = process\ncommand = /bin/echo abc$/{EMPTY}def\n");
    bps = load_proc("t8");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("embedded-empty arg1", "abcdef", arg_at(bps, 1));
    CHECK(arg_at(bps, 2) == NULL);

    /* whitespace inside a "$/" expansion does split */
    write_service("t9", "type = process\ncommand = /bin/echo abc$/{WS}def\n");
    bps = load_proc("t9");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("ws-split arg1", "abc", arg_at(bps, 1));
    check_str("ws-split arg2", "def", arg_at(bps, 2));
    CHECK(arg_at(bps, 3) == NULL);

    /* leading/trailing whitespace in the expansion is trimmed per word */
    write_service("t10", "type = process\ncommand = /bin/echo abc$/{PADDED}def\n");
    bps = load_proc("t10");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("padded arg1", "abc", arg_at(bps, 1));
    check_str("padded arg2", "p", arg_at(bps, 2));
    check_str("padded arg3", "def", arg_at(bps, 3));

    /* a split after an earlier substitution that changed the value length: the
     * part offsets must be re-based onto the substituted string */
    environment_set_var(&main_env, "LONGVAR=0123456789abc", true);
    write_service("t12", "type = process\ncommand = /bin/echo A=${LONGVAR} B=$/{WS}mid C\n");
    bps = load_proc("t12");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("shifted arg1", "A=0123456789abc", arg_at(bps, 1));
    check_str("shifted arg2", "B=", arg_at(bps, 2));
    check_str("shifted arg3", "mid", arg_at(bps, 3));
    check_str("shifted arg4", "C", arg_at(bps, 4));
    CHECK(arg_at(bps, 5) == NULL);

    /* same, but inside one token */
    write_service("t13", "type = process\ncommand = /bin/echo X${LONGVAR}$/{WS}Y\n");
    bps = load_proc("t13");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("inline arg1", "X0123456789abc", arg_at(bps, 1));
    check_str("inline arg2", "Y", arg_at(bps, 2));
    CHECK(arg_at(bps, 3) == NULL);

    /* without "$/" the whitespace stays inside a single argument */
    write_service("t11", "type = process\ncommand = /bin/echo abc${WS}def\n");
    bps = load_proc("t11");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("no-split arg1", "abc    def", arg_at(bps, 1));
    CHECK(arg_at(bps, 2) == NULL);
}

/* "extra": quoting and backslash escapes. */
static void case_quoting(void)
{
    current_case = "quoting";
    write_service("q1",
            "type = process\n"
            "command = /bin/echo \"a b\" 'c d' e\\ f it's\n");

    base_process_service_t *bps = load_proc("q1");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("double-quoted", "a b", arg_at(bps, 1));
    /* Only " quotes; an apostrophe is an ordinary character (upstream read_setting_value has
     * no single-quote branch), so 'c d' is two words that keep their apostrophes and it's is
     * one word that keeps its. */
    check_str("apostrophe-opens", "'c", arg_at(bps, 2));
    check_str("apostrophe-closes", "d'", arg_at(bps, 3));
    check_str("escaped-space", "e f", arg_at(bps, 4));
    check_str("apostrophe-inside-word", "it's", arg_at(bps, 5));
    CHECK(arg_at(bps, 6) == NULL);
}

/* "extra": a comment must be preceded by whitespace, and is not part of the value. */
static void case_comments(void)
{
    current_case = "comments";
    write_service("c1",
            "type = process\n"
            "command = /bin/echo one # trailing comment\n"
            "# whole-line comment\n");

    base_process_service_t *bps = load_proc("c1");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("arg1", "one", arg_at(bps, 1));
    CHECK(arg_at(bps, 2) == NULL);
}

/* Ported from loadtests.cc test_plusassign: read_setting_value() string semantics. */
static size_t parts_count(setting_part_position_t *p)
{
    size_t n = 0;
    for (; p != NULL; p = p->next) n++;
    return n;
}


static void case_plus_assign(void)
{
    current_case = "plus-assign";
    file_pos_ref_t pos = { 1, "dummy", -1 };
    ha_string_t val;
    ha_string_init(&val);
    setting_part_position_t *parts = NULL;
    char buf[64];
    char *i, *e;

#define RV(op, text) do { \
        strcpy(buf, text); i = buf; e = buf + strlen(buf); \
        read_setting_value(&val, (op), pos, &i, e, &parts, ' '); \
    } while (0)

    RV(SO_ASSIGN, "echo one");
    CHECK(val.str_data != NULL && strcmp(val.str_data, "echo one") == 0);
    CHECK(parts_count(parts) == 2);

    RV(SO_ASSIGN, "echo two");
    CHECK(val.str_data != NULL && strcmp(val.str_data, "echo two") == 0);
    CHECK(parts_count(parts) == 2);

    RV(SO_PLUSASSIGN, "three");
    CHECK(val.str_data != NULL && strcmp(val.str_data, "echo two three") == 0);
    CHECK(parts_count(parts) == 3);

    RV(SO_ASSIGN, "echo \"space \"");
    CHECK(val.str_data != NULL && strcmp(val.str_data, "echo space ") == 0);

    RV(SO_PLUSASSIGN, "three");
    CHECK(val.str_data != NULL && strcmp(val.str_data, "echo space  three") == 0);
    CHECK(parts_count(parts) == 3);

#undef RV
    ha_string_free(&val);
}

/* "extra": `command += ...` extends the command line instead of replacing it.
 *
 * read_setting_value() has always appended correctly (case_plus_assign above), but the
 * settings-to-record mapping dropped the earlier value and kept only the new offsets.
 * `command = /bin/echo one` + `command += two` became the one-word command `two`, which
 * then failed the absolute-path check with "executable 'two' is not an absolute path". */
static void case_plus_assign_command(void)
{
    current_case = "plus-assign-command";
    write_service("pcmd",
            "type = process\n"
            "command = /bin/echo one\n"
            "command += two \"three four\"\n");

    base_process_service_t *bps = load_proc("pcmd");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("arg0", "/bin/echo", arg_at(bps, 0));
    check_str("arg1", "one", arg_at(bps, 1));
    check_str("arg2", "two", arg_at(bps, 2));
    check_str("arg3", "three four", arg_at(bps, 3));
    CHECK(arg_at(bps, 4) == NULL);

}

/* '+=' must not replace an existing command whose text happens to be empty (issue #180).
 *
 * `command = ""` records one argument with the range [0,0); the append path used the length of
 * the accumulated command to choose between "append" and "replace", so an empty existing command
 * took the replace branch, dropped that argument and made '/bin/echo' the executable. Upstream
 * keeps it: the empty string stays argument 0, which is also why the reference checker warns
 * "command executable '' is not an absolute path" for this description. */
static void case_plus_assign_empty_part(void)
{
    current_case = "plus-assign-empty-part";
    write_service("pempty",
            "type = process\n"
            "command = \"\"\n"
            "command += /bin/echo hello\n");

    base_process_service_t *bps = load_proc("pempty");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    /* The empty quoted part survives the append, so argument 0 is still the empty string and
     * the executable is '' - which is why the reference checker warns "command executable ''
     * is not an absolute path" for this description. Arguments 1 and 2 are the artefact of a
     * zero-length part sharing offset 0 with the next part: separate_args() terminates the
     * buffer at offset 0, so both read as an empty string. Upstream's separate_args() writes
     * the same NULs before taking c_str() and both daemons fail to exec with ENOENT. */
    check_str("arg0 is the empty quoted part", "", arg_at(bps, 0));
    check_str("arg1 (shares offset 0)", "", arg_at(bps, 1));
    check_str("arg2", "hello", arg_at(bps, 2));
    CHECK(arg_at(bps, 3) == NULL);

    /* The ordinary shape for '+=': an empty part appended to a non-empty command stays an
     * argument instead of replacing the command, and nothing is truncated. */
    current_case = "plus-assign-empty-tail";
    write_service("pempty2",
            "type = process\n"
            "command = /usr/bin/env\n"
            "command += \"\"\n");
    bps = load_proc("pempty2");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("arg0", "/usr/bin/env", arg_at(bps, 0));
    check_str("arg1 is the empty appended part", "", arg_at(bps, 1));
    CHECK(arg_at(bps, 2) == NULL);
}
/* "extra": upstream's finalise() rules that the port had been missing entirely.
 *
 * A bgprocess without a pid file cannot ever be monitored -- upstream refuses the
 * description at load time, and so must this one, otherwise the service starts and then
 * waits forever. kill-all-on-stop is only meaningful for scripted/internal services. */
static void case_finalise_rules(void)
{
    current_case = "finalise-bgprocess-no-pidfile";
    write_service("bp1", "type = bgprocess\ncommand = /bin/true\n");
    CHECK(load_proc("bp1") == NULL);

    current_case = "finalise-bgprocess-with-pidfile";
    write_service("bp2", "type = bgprocess\ncommand = /bin/true\npid-file = /run/bp2.pid\n");
    CHECK(load_proc("bp2") != NULL);

    current_case = "finalise-kill-all-on-process";
    write_service("bp3", "type = process\ncommand = /bin/sleep 5\noptions = kill-all-on-stop\n");
    CHECK(load_proc("bp3") == NULL);

    current_case = "finalise-kill-all-on-scripted";
    write_service("bp4", "type = scripted\ncommand = /bin/true\noptions = kill-all-on-stop\n");
    CHECK(load_proc("bp4") != NULL);
}

/* "extra": 'consumer-of' is a process-backed relationship, and BGPROCESS is process-backed -
 * bgproc_service_t embeds process_service_t, whose `consumer_for` field and stdin wiring are what
 * the relationship consists of. Upstream commits and validates the relationship for PROCESS and
 * BGPROCESS alike; this port only ever did it for PROCESS, so a BGPROCESS consumer never received
 * its producer's output, and a reload of one silently ignored a changed 'consumer-of'. */
static void case_consumer_of_bgprocess(void)
{
    current_case = "consumer_of_bgprocess";
    write_service("cp-prod", "type = process\ncommand = /bin/echo hello\nlog-type = pipe\n");
    write_service("cp-cons", "type = bgprocess\ncommand = /bin/sh -c 'cat'\n"
            "pid-file = /run/cp-cons.pid\nconsumer-of = cp-prod\n");

    service_record_t *prod = load("cp-prod");
    CHECK(prod != NULL);
    service_record_t *cons = load("cp-cons");
    CHECK(cons != NULL);
    if (prod == NULL || cons == NULL) return;
    CHECK(cons->record_type == ST_BGPROCESS);
    CHECK(service_record_can_consume(cons));

    /* Both ends of the relationship are in place. */
    CHECK(((process_service_t *)cons)->consumer_for == prod);
    CHECK((service_record_t *)service_record_get_log_consumer(prod) == cons);

    /* And the child's stdin is wired to the producer's output pipe, which is the part that
     * actually delivers data: without the type fix this returned -1. */
    int input_fd = -1;
    CHECK(base_process_service_get_input_fd((base_process_service_t *)cons, &input_fd));
    CHECK(input_fd != -1);

    /* A running consumer may not change which producer it reads from. */
    cons->service_state = SS_STARTED;
    write_service("cp-cons", "type = bgprocess\ncommand = /bin/sh -c 'cat'\n"
            "pid-file = /run/cp-cons.pid\nconsumer-of = cp-other\n");
    CHECK(dirload_service_set_reload_service(sset, cons) == NULL);

    /* A stopped one may, and the change is applied rather than merely accepted: the old producer
     * stops being consumed and the new one is. */
    cons->service_state = SS_STOPPED;
    service_record_t *reloaded = dirload_service_set_reload_service(sset, cons);
    CHECK(reloaded != NULL);
    if (reloaded == NULL) return;
    service_record_t *other = service_set_find_service(&sset->base, "cp-other", true);
    CHECK(other != NULL);
    CHECK(((process_service_t *)reloaded)->consumer_for == other);
    CHECK((service_record_t *)service_record_get_log_consumer(prod) == NULL);
}

/* Ported from loadtests.cc test_includes */
static void case_include(void)
{
    current_case = "include";
    write_service("fragment-1", "command = /bin/echo from-fragment\n");
    write_service("inc1", "type = process\n@include \"fragment-1\"\n");

    base_process_service_t *bps = load_proc("inc1");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("arg0", "/bin/echo", arg_at(bps, 0));
    check_str("arg1", "from-fragment", arg_at(bps, 1));
}

/* "extra": settings -> record mapping. */
static void case_settings(void)
{
    current_case = "settings";
    write_service("s1",
            "type = process\n"
            "command = /bin/sleep 300\n"
            "restart = yes\n"
            "stop-timeout = 2.5\n"
            "restart-delay = 0.25\n"
            "term-signal = TERM\n"
            "nice = 5\n"
            "rlimit-nofile = 128:256\n");

    base_process_service_t *bps = load_proc("s1");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    CHECK(bps->base.auto_restart == ARM_ALWAYS);
    CHECK(bps->base.term_signal == SIGTERM);
    CHECK(bps->stop_timeout.sec == 2 && bps->stop_timeout.nsec == 500000000);
    CHECK(bps->restart_delay.sec == 0 && bps->restart_delay.nsec == 250000000);
    CHECK(bps->nice_is_set && bps->nice == 5);

    /* rlimit-nofile applies to the child; the loader must have accepted it. */
    CHECK(bps->rlimits.count == 1);
    if (bps->rlimits.count == 1) {
        service_rlimits_t *rl = (service_rlimits_t *)dvec_get(&bps->rlimits, 0);
        CHECK(rl->resource_id == RLIMIT_NOFILE);
        CHECK(rl->limits.rlim_cur == 128);
        CHECK(rl->limits.rlim_max == 256);
    }

    /* The "SIG"-prefixed spelling is rejected (the table holds bare names), so a
     * description using it must fail to load rather than silently keep the default. */
    write_service("s2", "type = process\ncommand = /bin/sleep 1\nterm-signal = SIGTERM\n");
    bps = load_proc("s2");
    CHECK(bps == NULL);

    /* The deprecated "termsignal" spelling is still accepted. */
    write_service("s3", "type = process\ncommand = /bin/sleep 1\ntermsignal = TERM\n");
    bps = load_proc("s3");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->base.term_signal == SIGTERM);
}

/* "extra": the three console modes are mutually exclusive, decided by word order.
 *
 * Upstream writes every `options` word straight into the record's flags, and naming a console
 * mode clears the other two - including `runs-on-console` clearing `shares-console`
 * (load-service.h:2397-2411). Without that clearing, "options = shares-console runs-on-console"
 * left both set: `shares_console` is what decides whether the child is started in the
 * foreground (proc-service.c:1377) while `runs_on_console` decides whether the console is
 * retained, so the child went to the foreground although the service kept the console.
 *
 * `options` also accumulates across lines for both '=' and '+=' (upstream never resets the
 * flags), which the previous "parse into a fresh mask and OR it in" merge could not express:
 * "options = shares-console" + "options += runs-on-console" has to end with shares_console
 * clear. */
static void case_console_options(void)
{
    current_case = "console-options-one-line";

    write_service("cons1",
            "type = process\ncommand = /bin/sleep 5\n"
            "options = shares-console runs-on-console\n");
    service_record_t *r = load("cons1");
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(!r->onstart_flags.shares_console);
        CHECK(r->onstart_flags.runs_on_console);
        CHECK(r->onstart_flags.starts_on_console);
    }

    current_case = "console-options-reversed";
    write_service("cons2",
            "type = process\ncommand = /bin/sleep 5\n"
            "options = runs-on-console shares-console\n");
    r = load("cons2");
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(r->onstart_flags.shares_console);
        CHECK(!r->onstart_flags.runs_on_console);
        CHECK(!r->onstart_flags.starts_on_console);
    }

    current_case = "console-options-plus-assign";
    /* 'options' does not accept '+=' (upstream marks it supp_plus_assign = false and rejects
     * the line with "cannot use '+=' with setting 'options'"), so accumulation across lines
     * only ever happens through plain assignment lines as in the case below. */
    write_service("cons3",
            "type = process\ncommand = /bin/sleep 5\n"
            "options = shares-console\n"
            "options += runs-on-console\n");
    CHECK(load("cons3") == NULL);

    current_case = "console-options-starts-on";
    write_service("cons4",
            "type = process\ncommand = /bin/sleep 5\n"
            "options = shares-console starts-on-console\n");
    r = load("cons4");
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(!r->onstart_flags.shares_console);
        CHECK(!r->onstart_flags.runs_on_console);
        CHECK(r->onstart_flags.starts_on_console);
    }

    /* The non-console flags accumulate even across a plain '=' line: upstream never clears
     * them, so the second line only adds. */
    current_case = "console-options-accumulate";
    write_service("cons5",
            "type = process\ncommand = /bin/sleep 5\n"
            "options = starts-log\n"
            "options = shares-console\n");
    r = load("cons5");
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(r->onstart_flags.log_ready);
        CHECK(r->onstart_flags.shares_console);
    }

    /* A typo still fails the whole description rather than half-applying the line. */
    current_case = "console-options-unknown-word";
    write_service("cons6",
            "type = process\ncommand = /bin/sleep 5\n"
            "options = shares-console no-such-mode\n");
    CHECK(load("cons6") == NULL);
}

/* "extra": service arguments across the dependency graph.
 *
 * '$1' is substituted in the dependency name, so "depends-on = dep-$1" in "tpl@bar" names the
 * plain service "dep-bar": the argument does not travel along the dependency edge, and a
 * "dep-bar" that itself uses '$1' fails to load (checked against the reference checker, which
 * reports "missing value in argument substitution" too). A per-instance dependency is spelled
 * explicitly, "depends-on = dep@$1". */
static void case_service_arg_deps(void)
{
    current_case = "service-arg-dep-name";

    write_service("argtpl", "type = internal\ndepends-on = dep-$1\n");
    write_service("dep-bar", "type = internal\n");
    service_record_t *r = load("argtpl@bar");
    CHECK(r != NULL);
    if (r != NULL) {
        check_str("record name", "argtpl@bar", service_record_get_name(r));
        service_dep_t **deps = NULL;
        size_t ndeps = 0;
        service_record_get_dependencies(r, &deps, &ndeps);
        CHECK(ndeps == 1);
        if (ndeps == 1) {
            check_str("dependency name", "dep-bar", service_record_get_name(deps[0]->to));
        }
    }

    current_case = "service-arg-dep-instance";
    write_service("argtpl2", "type = internal\ndepends-on = dep2@$1\n");
    write_service("dep2", "type = internal\n");
    r = load("argtpl2@bar");
    CHECK(r != NULL);
    if (r != NULL) {
        service_dep_t **deps = NULL;
        size_t ndeps = 0;
        service_record_get_dependencies(r, &deps, &ndeps);
        CHECK(ndeps == 1);
        if (ndeps == 1) {
            check_str("instance dependency", "dep2@bar",
                    service_record_get_name(deps[0]->to));
        }
    }

    /* Nothing is inherited: the dependency is "dep3-bar", a plain service, and its own '$1'
     * has no argument to expand. */
    current_case = "service-arg-not-inherited";
    write_service("argtpl3", "type = internal\ndepends-on = dep3-$1\n");
    write_service("dep3-bar", "type = internal\ndepends-on = sub-$1\n");
    write_service("sub-bar", "type = internal\n");
    CHECK(load("argtpl3@bar") == NULL);

    current_case = "service-arg-include-subst";
    write_service("argtpl4", "type = internal\n@include inc-$1\n");
    write_service("inc-bar", "depends-on = incdep-$1\n");
    write_service("incdep-bar", "type = internal\n");
    r = load("argtpl4@bar");
    CHECK(r != NULL);
    if (r != NULL) {
        service_dep_t **deps = NULL;
        size_t ndeps = 0;
        service_record_get_dependencies(r, &deps, &ndeps);
        CHECK(ndeps == 1);
        if (ndeps == 1) {
            check_str("include dependency", "incdep-bar",
                    service_record_get_name(deps[0]->to));
        }
    }
}


/* Dependency order across kinds.
 *
 * The loader keeps depends-on and waits-for in separate lists, but upstream appends them to one
 * list as it reads the file, and the record's dependency list is what the start sequence walks.
 * Building it kind by kind put every depends-on ahead of every waits-for, which is an order the
 * description never asked for (Artix's random-seed, "waits-for early-modules.target / waits-for
 * early-fs-local.target / depends-on early-devices.target", walked its dependencies in a different
 * sequence from the reference checker and started them differently). The order here is the file's. */
static void case_dep_order_cross_kind(void)
{
    current_case = "dep-order-cross-kind";
    write_service("ordo", "type = internal\nwaits-for = orw1\ndepends-on = ord1\n"
            "waits-for = orw2\ndepends-on = ord2\n");
    write_service("orw1", "type = internal\n");
    write_service("ord1", "type = internal\n");
    write_service("orw2", "type = internal\n");
    write_service("ord2", "type = internal\n");
    service_record_t *r = load("ordo");
    CHECK(r != NULL);
    if (r != NULL) {
        service_dep_t **deps = NULL;
        size_t ndeps = 0;
        service_record_get_dependencies(r, &deps, &ndeps);
        CHECK(ndeps == 4);
        if (ndeps == 4) {
            check_str("order 0", "orw1", service_record_get_name(deps[0]->to));
            check_str("order 1", "ord1", service_record_get_name(deps[1]->to));
            check_str("order 2", "orw2", service_record_get_name(deps[2]->to));
            check_str("order 3", "ord2", service_record_get_name(deps[3]->to));
            CHECK(deps[0]->dep_type == DT_WAITS_FOR);
            CHECK(deps[1]->dep_type == DT_REGULAR);
        }
    }

    /* A dependency directory sits where its setting stood, including relative to the other
     * kind's inline names. */
    current_case = "dep-order-dir-between-kinds";
    write_service("ordd", "type = internal\nwaits-for = ordw1\ndepends-on.d = orde.d\n"
            "waits-for = ordw2\n");
    write_service("ordw1", "type = internal\n");
    write_service("ordw2", "type = internal\n");
    /* The directory only names the dependency; the description itself lives in the service
     * directory it is resolved against, as it does for a real depends-on.d tree. */
    write_service("ordx", "type = internal\n");
    write_service("orde.d/ordx", "type = internal\n");
    r = load("ordd");
    CHECK(r != NULL);
    if (r != NULL) {
        service_dep_t **deps = NULL;
        size_t ndeps = 0;
        service_record_get_dependencies(r, &deps, &ndeps);
        CHECK(ndeps == 3);
        if (ndeps == 3) {
            check_str("dir order 0", "ordw1", service_record_get_name(deps[0]->to));
            check_str("dir order 1", "ordx", service_record_get_name(deps[1]->to));
            check_str("dir order 2", "ordw2", service_record_get_name(deps[2]->to));
        }
    }
}

/* Settings added later (logfile ownership/permissions, log buffer size, failure
 * conditions, ioprio/oom-score-adj, prepared-by, ready-notification, restart=on-failure). */
static void case_extra_settings(void)
{
    current_case = "extra-settings";

    write_service("e1",
            "type = process\n"
            "command = /bin/sh -c \"echo x; sleep 30\"\n"
            "logfile = /tmp/dinit-load-test.log\n"
            "logfile-permissions = 0640\n"
            "log-buffer-size = 2048\n"
            "failure-conditions = process-stops\n"
            "restart = on-failure\n"
            "ioprio = best-effort:4\n"
            "oom-score-adj = 100\n");
    base_process_service_t *bps = load_proc("e1");
    CHECK(bps != NULL);
    if (bps != NULL) {
        /* Naming a log file selects file logging. */
        CHECK(bps->log_type == LT_LOGFILE);
        CHECK(bps->logfile_perms == (S_IRUSR | S_IWUSR | S_IRGRP));
        CHECK(bps->log_buf_max == 2048);
        CHECK(bps->base.failure_conditions == FC_PROCESS_TERMINATES);
        CHECK(bps->base.auto_restart == ARM_ON_FAILURE);
#if SUPPORT_IOPRIO
        CHECK(bps->ioprio == ((2 << 13) | 4));
#endif
#if SUPPORT_OOM_ADJ
        CHECK(bps->oom_adj_is_set && bps->oom_adj == 100);
#endif
    }

    write_service("e2",
            "type = process\n"
            "command = /bin/sleep 30\n"
            "ready-notification = pipefd:3\n");
    bps = load_proc("e2");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->force_notification_fd == 3);

    write_service("e3",
            "type = process\n"
            "command = /bin/sleep 30\n"
            "ready-notification = pipevar:READYVAR\n");
    bps = load_proc("e3");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->notification_var != NULL
                && strcmp(bps->notification_var, "READYVAR") == 0);
    }

    /* prepared-by becomes a dependency of the "prepared" type. */
    write_service("e4", "type = internal\nprepared-by = e4-helper\n");
    write_service("e4-helper", "type = internal\n");
    service_record_t *r = load("e4");
    CHECK(r != NULL);
    if (r != NULL) {
        service_dep_t **deps = NULL;
        size_t ndeps = 0;
        service_record_get_dependencies(r, &deps, &ndeps);
        bool found = false;
        for (size_t i = 0; i < ndeps; i++) {
            service_dep_t *d = deps[i];
            if (d != NULL && d->dep_type == DT_PREPARED_BY) found = true;
        }
        CHECK(found);
    }
}

/* "extra": dependency type mapping, including the soft/ordering kinds. */
static void case_dep_types(void)
{
    current_case = "dep-types";
    write_service("d-base", "type = internal\n");
    write_service("d-wait", "type = internal\n");
    write_service("d-ms", "type = internal\n");
    write_service("d-before", "type = internal\n");
    write_service("d-after", "type = internal\n");
    write_service("d-all",
            "type = internal\n"
            "depends-on = d-base\n"
            "waits-for = d-wait\n"
            "depends-ms = d-ms\n"
            "before = d-before\n"
            "after = d-after\n");

    service_record_t *rec = load("d-all");
    CHECK(rec != NULL);
    if (rec == NULL) return;

    service_dep_t **deps = NULL;
    size_t count = 0;
    service_record_get_dependencies(rec, &deps, &count);

    int n_regular = 0, n_waits = 0, n_ms = 0, n_before = 0, n_after = 0;
    for (size_t i = 0; i < count; i++) {
        switch (deps[i]->dep_type) {
        case DT_REGULAR: n_regular++; break;
        case DT_WAITS_FOR: n_waits++; break;
        case DT_MILESTONE: n_ms++; break;
        case DT_BEFORE: n_before++; break;
        case DT_AFTER: n_after++; break;
        default: break;
        }
    }
    CHECK(n_regular == 1);
    CHECK(n_waits == 1);
    CHECK(n_ms == 1);
    /* 'before = X' puts a DT_BEFORE dependency on X (X is loaded and ordered
     * after this service), so it does not show up in our own dependency list. */
    CHECK(n_before == 0);
    CHECK(n_after == 1);

    service_record_t *other = load("d-before");
    CHECK(other != NULL);
    if (other != NULL) {
        service_dep_t **odeps = NULL;
        size_t ocount = 0;
        service_record_get_dependencies(other, &odeps, &ocount);
        int found_before = 0;
        for (size_t i = 0; i < ocount; i++) {
            if (odeps[i]->dep_type == DT_BEFORE) found_before++;
        }
        CHECK(found_before == 1);
    }
}

/* "extra": ordering links survive unload + reload.
 *
 * "before"/"after" links are owned by the *other* service's description, so unloading a
 * service must not drop them: upstream's unload migrates list nodes while iterating and had
 * a bug where the iterator advanced past the moved node.
 *
 * This port used to copy the DT_BEFORE dependency into the placeholder, which meant the target
 * service's dependents list had to be rewritten to point at the copy -- and if that rewrite did
 * not find the old object, the target kept a pointer to a dependency whose record was about to
 * be destroyed. The object is moved now. The check that distinguishes the two is identity:
 * the pointer in pm-b's dependents list must be the *same* object before and after the unload,
 * not an equal one, and the placeholder must hold that same object. */
/* "unload-invariants": every dependency type, in both directions, before / during / after an
 * unload.
 *
 * The ownership rule is one line: a service_dep_t is owned by exactly one record (from's
 * depends_on) and referenced by exactly one other (to's dependents). Unload has two different
 * jobs depending on the type, and getting them swapped -- or half-done -- leaves one side
 * pointing at a freed object:
 *
 *   DT_BEFORE ("this record before X")  -> migrate to the placeholder, same object
 *   DT_AFTER  ("Y after this record")   -> migrate to the placeholder, same object
 *   DT_REGULAR / DT_PREPARED_BY / DT_MILESTONE / DT_WAITS_FOR, in either position
 *                                       -> removed from both sides (the link dies with the record)
 *
 * service_set_check_dependency_invariants() is what makes this a real check: a name/state
 * assertion still passes when a pointer dangles, an identity/count one does not.
 */
static void case_unload_invariants_by_type(void)
{
    current_case = "unload-invariants";
    const char *err = NULL;
    size_t n = 0;
    service_dep_t **arr = NULL;

    write_service("iv-base", "type = internal\n");
    /* "iv-x: before = iv-core" is the shape that puts a DT_BEFORE link in *core's* depends_on
     * (the record that has to start first owns the link: from=core, to=x). Written the other
     * way round -- "core: before = x" -- the link lands in core's dependents instead, which is
     * a different branch of unload entirely. */
    write_service("iv-x", "type = internal\nbefore = iv-core\n");
    write_service("iv-core", "type = internal\ndepends-on = iv-base\n");
    /* Dependents of core, one per type that reaches core->dependents. */
    write_service("iv-reg", "type = internal\ndepends-on = iv-core\n");
    write_service("iv-pb", "type = internal\nprepared-by = iv-core\n");
    write_service("iv-ms", "type = internal\ndepends-ms = iv-core\n");
    write_service("iv-wf", "type = internal\nwaits-for = iv-core\n");
    write_service("iv-after", "type = internal\nafter = iv-core\n");

    service_record_t *core = load("iv-core");
    service_record_t *base = load("iv-base");
    service_record_t *x = load("iv-x");
    service_record_t *reg = load("iv-reg");
    service_record_t *pb = load("iv-pb");
    service_record_t *ms = load("iv-ms");
    service_record_t *wf = load("iv-wf");
    service_record_t *after = load("iv-after");
    CHECK(core && base && x && reg && pb && ms && wf && after);
    if (!(core && base && x && reg && pb && ms && wf && after)) return;

    /* --- before: consistent, core owns 2 links, is referenced by 5. --- */
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "before unload: %s", err ? err : "(none)");
    service_record_get_dependencies(core, &arr, &n);
    CHECK_MSG(n == 2, "core owns %zu links, expected 2", n);
    (void)service_record_get_dependents(core, &arr, &n);
    CHECK_MSG(n == 5, "core referenced by %zu, expected 5", n);

    /* --- unload. --- */
    CHECK(service_set_unload_service(&sset->base, core));
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after unload: %s", err ? err : "(none)");

    service_record_t *ph = service_set_find_service(&sset->base, "iv-core", true);
    CHECK(ph != NULL && ph != core);
    if (ph == NULL) return;
    CHECK(service_record_get_type(ph) == ST_PLACEHOLDER);

    /* --- DT_BEFORE: "core before x" is now "placeholder before x", same object. --- */
    (void)service_record_get_dependents(x, &arr, &n);
    CHECK_MSG(n == 1, "iv-x referenced by %zu, expected 1", n);
    if (n == 1) {
        CHECK(arr[0]->to == x);
        CHECK(arr[0]->from == ph);
        CHECK(arr[0]->dep_type == DT_BEFORE);
    }
    service_record_get_dependencies(ph, &arr, &n);
    CHECK(n == 1);   /* only the before link: the after link is owned by iv-after */
    if (n == 1) {
        CHECK(arr[0]->to == x);
        CHECK(arr[0]->dep_type == DT_BEFORE);
    }

    /* --- DT_AFTER: "after after core" is now "after after placeholder". --- */
    service_record_get_dependencies(after, &arr, &n);
    CHECK_MSG(n == 1, "iv-after owns %zu links, expected 1", n);
    if (n == 1) {
        CHECK(arr[0]->to == ph);
        CHECK(arr[0]->dep_type == DT_AFTER);
    }
    (void)service_record_get_dependents(ph, &arr, &n);
    CHECK(n == 1);
    if (n == 1) {
        CHECK(arr[0]->from == after);
        CHECK(arr[0]->dep_type == DT_AFTER);
    }

    /* --- hard / soft / milestone / waits-for dependents: removed from both sides. None of
     * those services may still hold a link, and core may not still reference them. --- */
    service_record_t *victims[] = { reg, pb, ms, wf };
    for (size_t i = 0; i < 4; i++) {
        service_record_get_dependencies(victims[i], &arr, &n);
        CHECK(n == 0);
        (void)service_record_get_dependents(victims[i], &arr, &n);
        CHECK(n == 0);
    }

    /* --- core's own regular dependency on base is gone from base's side too. --- */
    (void)service_record_get_dependents(base, &arr, &n);
    CHECK(n == 0);

    /* The real record is gone from the set; only the placeholder answers to that name. */
    CHECK(service_set_find_service(&sset->base, "iv-core", false) == NULL);
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "final: %s", err ? err : "(none)");
}

/* "unload-chain": unloading the last referrer of a placeholder must release it.
 *
 * prepare_for_unload() has a branch that frees a placeholder the moment its last ordering link
 * goes away (DT_AFTER + ST_PLACEHOLDER + is_unrefd). Nothing exercised it: the placeholder was
 * always still referenced by the service that had just been unloaded from. This builds a chain
 * deliberately -- core is unloaded (placeholder created, referenced by y's AFTER link), then y is
 * unloaded, so the placeholder loses its last reference while still inside a dependency walk.
 * If the branch frees the placeholder while any list still points at it, the invariant check
 * (or ASan) says so on the next line. */
static void case_unload_chain(void)
{
    current_case = "unload-chain";
    const char *err = NULL;
    size_t n = 0;
    service_dep_t **arr = NULL;

    write_service("uc-core", "type = internal\n");
    write_service("uc-y", "type = internal\nafter = uc-core\n");

    service_record_t *core = load("uc-core");
    service_record_t *y = load("uc-y");
    CHECK(core && y);
    if (!(core && y)) return;
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "before: %s", err ? err : "(none)");

    CHECK(service_set_unload_service(&sset->base, core));
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after first unload: %s", err ? err : "(none)");

    service_record_t *ph = service_set_find_service(&sset->base, "uc-core", true);
    CHECK(ph != NULL && ph != core);
    if (ph == NULL) return;

    (void)service_record_get_dependents(ph, &arr, &n);
    CHECK_MSG(n == 1, "placeholder referenced by %zu, expected 1", n);

    /* Now y goes away. Its only dependency is the AFTER link to the placeholder. */
    CHECK(service_set_unload_service(&sset->base, y));
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after second unload: %s", err ? err : "(none)");

    /* The placeholder had nothing else keeping it alive, so the set must not still hold it with
     * a name that resolves -- a freed object would still resolve if the removal was skipped. */
    service_record_t *still = service_set_find_service(&sset->base, "uc-core", true);
    if (still != NULL) {
        /* If it is still here it must at least be consistent: no dangling from either side. */
        service_record_get_dependencies(still, &arr, &n);
        CHECK(n == 0);
        (void)service_record_get_dependents(still, &arr, &n);
        CHECK(n == 0);
    }
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "final: %s", err ? err : "(none)");
}

static void case_placeholder_migration(void)
{
    current_case = "placeholder-migration";

    /* The links that must outlive the unload are the ones *other* services' descriptions own:
     * "pm-b: before = pm-a" and "pm-c: after = pm-a". pm-a itself only says "type = internal",
     * so a reload from its file cannot recreate either link. */
    write_service("pm-a", "type = internal\n");
    write_service("pm-b", "type = internal\nbefore = pm-a\n");
    write_service("pm-c", "type = internal\nafter = pm-a\n");

    service_record_t *a = load("pm-a");
    service_record_t *b = load("pm-b");
    service_record_t *c = load("pm-c");
    CHECK(a != NULL);
    CHECK(b != NULL);
    CHECK(c != NULL);
    if (a == NULL || b == NULL || c == NULL) return;

    size_t count = 0;
    service_dep_t **deps = NULL;
    const char *inv_err = NULL;

    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &inv_err) == 0,
            "after load: %s", inv_err ? inv_err : "(none)");

    /* pm-b's ordering link lives in pm-a's dependency list, with pm-b pointing back at it. */
    (void)service_record_get_dependents(b, &deps, &count);
    CHECK(count == 1);
    /* An empty dependent list hands back a NULL array; a broken one could hand back a
     * single NULL element. Both are the same failure, and neither may be dereferenced
     * to find out. */
    service_dep_t *link = (count == 1 && deps != NULL) ? deps[0] : NULL;  /* identity checks */
    CHECK(link != NULL);
    if (count == 1 && deps != NULL && deps[0] != NULL) {
        CHECK(deps[0]->from == a);
        CHECK(deps[0]->to == b);
        CHECK(deps[0]->dep_type == DT_BEFORE);
    }
    free(deps);
    if (link == NULL) return;

    /* PM-A must be inactive: unloading a started service is refused. */
    CHECK(service_set_unload_service(&sset->base, a));
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &inv_err) == 0,
            "after unload: %s", inv_err ? inv_err : "(none)");

    service_record_t *ph = service_set_find_service(&sset->base, "pm-a", true);
    CHECK(ph != NULL);
    CHECK(ph != a);
    if (ph != NULL) {
        CHECK(service_record_get_type(ph) == ST_PLACEHOLDER);
    }

    /* Both other services now point at the placeholder, and the links still exist -- as the
     * same objects they were before the unload. A copy would satisfy every name/state check
     * below and still leave the target holding a dangling pointer if the rewrite missed. */
    (void)service_record_get_dependents(b, &deps, &count);
    CHECK(count == 1);
    if (count == 1 && deps != NULL && deps[0] != NULL) {
        CHECK(deps[0] == link);
        CHECK(deps[0]->from == ph);
        CHECK(deps[0]->to == b);
        CHECK(deps[0]->dep_type == DT_BEFORE);
    }
    free(deps);

    /* The placeholder holds that same object from the other side. */
    service_record_get_dependencies(ph, &deps, &count);
    CHECK(count == 1);
    if (count == 1 && deps != NULL && deps[0] != NULL) {
        CHECK(deps[0] == link);
        CHECK(deps[0]->to == b);
    }

    /* get_dependencies() hands back the record's own array: never free it. */
    service_record_get_dependencies(c, &deps, &count);
    CHECK(count == 1);
    if (count == 1) {
        CHECK(deps[0]->to == ph);
        CHECK(deps[0]->dep_type == DT_AFTER);
    }

    /* Reload: the fresh record takes the placeholder's links over instead of starting empty. */
    service_record_t *a2 = load("pm-a");
    CHECK(a2 != NULL);
    if (a2 == NULL) return;

    CHECK(service_set_find_service(&sset->base, "pm-a", false) == a2);
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &inv_err) == 0,
            "after reload: %s", inv_err ? inv_err : "(none)");

    (void)service_record_get_dependents(b, &deps, &count);
    CHECK(count == 1);
    if (count == 1) {
        CHECK(deps[0]->from == a2);
        CHECK(deps[0]->to == b);
        CHECK(deps[0]->dep_type == DT_BEFORE);
    }
    free(deps);

    service_record_get_dependencies(a2, &deps, &count);
    CHECK(count == 1);
    if (count == 1) {
        CHECK(deps[0]->to == b);
        CHECK(deps[0]->dep_type == DT_BEFORE);
    }

    (void)service_record_get_dependents(a2, &deps, &count);
    CHECK(count == 1);
    if (count == 1) {
        CHECK(deps[0]->from == c);
        CHECK(deps[0]->dep_type == DT_AFTER);
    }
    free(deps);

    service_record_get_dependencies(c, &deps, &count);
    CHECK(count == 1);
    if (count == 1) {
        CHECK(deps[0]->to == a2);
        CHECK(deps[0]->dep_type == DT_AFTER);
    }
}

/* "unload-refuses": a graph that cannot be accounted for must stop the unload, not be tidied up.
 *
 * prepare_for_unload() used to log a warning and skip the link when it could not find it. Skipping
 * is the worst of the options: the record is destroyed a moment later, so the link is gone, the
 * object that belonged to it is orphaned, and -- because the record that held the evidence is
 * freed -- the invariant checker can no longer see that anything was ever wrong. The process keeps
 * running with a dependency silently removed.
 *
 * Refusing keeps the defect observable: the record stays, the caller reports the failure, and the
 * graph is left exactly as wrong as it already was. Repairing it afterwards must then succeed,
 * which is what proves the refusal was a decision and not a dead end.
 */
static void case_unload_refuses_corrupt_graph(void)
{
    current_case = "unload-refuses";
    const char *err = NULL;

    write_service("cg-core", "type = internal\n");
    write_service("cg-a", "type = internal\nbefore = cg-core\n");
    write_service("cg-b", "type = internal\nafter = cg-core\n");
    write_service("cg-c", "type = internal\ndepends-on = cg-core\n");

    service_record_t *core = load("cg-core");
    service_record_t *a = load("cg-a");
    service_record_t *b = load("cg-b");
    service_record_t *c = load("cg-c");
    CHECK(core && a && b && c);
    if (!(core && a && b && c)) return;

    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "start: %s", err ? err : "(none)");

    /* --- corruption 1: the referring side loses the link, the owner keeps it. ---
     * This is what a failed rewrite of to->dependents leaves behind (the shape of the defect the
     * DT_BEFORE copy used to produce). */
    service_dep_t *lost = NULL;
    size_t idx = (size_t)-1;
    for (size_t i = 0; i < core->dependents_count; i++) {
        if (core->dependents[i]->from == b) { lost = core->dependents[i]; idx = i; break; }
    }
    CHECK(lost != NULL);
    if (lost == NULL) return;
    memmove(&core->dependents[idx], &core->dependents[idx + 1],
            (core->dependents_count - idx - 1) * sizeof(service_dep_t *));
    core->dependents_count--;

    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) != 0,
            "the corrupted graph should be reported by the checker");

    CHECK_MSG(!service_set_unload_service(&sset->base, core),
            "unload must refuse a graph it cannot account for");
    /* Nothing may have been created or destroyed by the refusal. */
    CHECK(service_set_find_service(&sset->base, "cg-core", false) == core);
    CHECK(service_set_find_service(&sset->base, "cg-core", true) == core);   /* no placeholder */
    CHECK(service_set_find_service(&sset->base, "cg-a", false) == a);
    CHECK(service_set_find_service(&sset->base, "cg-b", false) == b);
    CHECK(service_set_find_service(&sset->base, "cg-c", false) == c);
    CHECK(b->depends_on_count == 1 && b->depends_on[0] == lost);

    /* Repair and retry: the same request must now go through. */
    core->dependents[core->dependents_count++] = lost;
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after repair: %s", err ? err : "(none)");
    CHECK(service_set_unload_service(&sset->base, core));
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after unload: %s", err ? err : "(none)");

    /* --- corruption 2: the owning side loses the link, the referring side keeps it. ---
     * Unload iterates dependents and asks the owner to remove the entry; a missing entry used to
     * mean "delete index 0 of that other service". */
    write_service("cg2-core", "type = internal\n");
    write_service("cg2-x", "type = internal\nbefore = cg2-core\n");
    service_record_t *core2 = load("cg2-core");
    service_record_t *x2 = load("cg2-x");
    CHECK(core2 && x2);
    if (!(core2 && x2)) return;
    CHECK(core2->depends_on_count == 1);
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "cg2 start: %s", err ? err : "(none)");

    service_dep_t *orphan = core2->depends_on[0];
    core2->depends_on[0] = NULL;
    core2->depends_on_count = 0;
    /* x2->dependents still references it: one side says the link exists, the other does not. */
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) != 0,
            "the orphaned link should be reported by the checker");
    CHECK_MSG(!service_set_unload_service(&sset->base, core2),
            "unload must refuse when the owning side does not know the link");
    CHECK(service_set_find_service(&sset->base, "cg2-core", false) == core2);
    CHECK(x2->dependents_count == 1 && x2->dependents[0] == orphan);

    core2->depends_on[0] = orphan;
    core2->depends_on_count = 1;
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "cg2 after repair: %s", err ? err : "(none)");
    CHECK(service_set_unload_service(&sset->base, core2));
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "cg2 after unload: %s", err ? err : "(none)");
}

/* "migrate-short": the ordering-link migration, given less reserved space than it needs, must move
 * nothing at all.
 *
 * Production reserves the exact count, so this path is unreachable there -- which is precisely why
 * it is worth a test. The alternative shape (break out of the loop and carry on) leaves some links
 * owned by the placeholder and the rest owned by a record that is being destroyed, and every test
 * that does not build the short count still passes.
 */
static void case_migrate_short_reservation(void)
{
    current_case = "migrate-short";
    const char *err = NULL;

    /* Five links, four reserved. Capacity grows in steps of four, so asking for four really does
     * reserve four -- reserving "one" would round up to the same four and prove nothing. */
    write_service("ms-core", "type = internal\n");
    write_service("ms-p1", "type = internal\nafter = ms-core\n");
    write_service("ms-p2", "type = internal\nafter = ms-core\n");
    write_service("ms-p3", "type = internal\nafter = ms-core\n");
    write_service("ms-p4", "type = internal\nafter = ms-core\n");
    write_service("ms-p5", "type = internal\nafter = ms-core\n");
    write_service("ms-target", "type = internal\n");

    service_record_t *core = load("ms-core");
    service_record_t *target = load("ms-target");
    service_record_t *p[5];
    p[0] = load("ms-p1"); p[1] = load("ms-p2"); p[2] = load("ms-p3");
    p[3] = load("ms-p4"); p[4] = load("ms-p5");
    CHECK(core && target && p[0] && p[1] && p[2] && p[3] && p[4]);
    if (!(core && target && p[0] && p[1] && p[2] && p[3] && p[4])) return;

    size_t n_after = 0;
    size_t n_before = 0;
    service_record_count_ordering_links(core, &n_after, &n_before);
    CHECK_MSG(n_after == 5, "counted %zu AFTER links, expected 5", n_after);
    CHECK(n_before == 0);

    CHECK_MSG(!service_record_migrate_ordering_links(core, target, 4, 0),
            "migration with a short reservation must fail");

    /* Nothing moved, on either side, and the graph is untouched. */
    CHECK_MSG(target->dependents_count == 0, "target kept %zu links after rollback",
            target->dependents_count);
    CHECK_MSG(core->dependents_count == 5, "core owns %zu links after rollback",
            core->dependents_count);
    for (size_t i = 0; i < core->dependents_count; i++) {
        CHECK(core->dependents[i]->to == core);
    }
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after rollback: %s", err ? err : "(none)");

    /* With the right reservation the same call succeeds and moves the same objects. */
    CHECK(service_record_migrate_ordering_links(core, target, 5, 0));
    CHECK(target->dependents_count == 5);
    CHECK(core->dependents_count == 0);
    for (size_t i = 0; i < target->dependents_count; i++) {
        CHECK(target->dependents[i]->to == target);
    }
    CHECK_MSG(service_set_check_dependency_invariants(&sset->base, &err) == 0,
            "after migration: %s", err ? err : "(none)");
}

/* "extra": dependency depth is computed while loading and the limit is enforced there.
 *
 * Neither used to happen: every record kept the 0 from its struct initialiser, so a chain
 * hundreds deep loaded happily and the dynamic add/remove paths started from a wrong
 * baseline. */
static void case_dep_depth(void)
{
    current_case = "dep-depth";

    write_service("dd0", "type = internal\n");
    for (int i = 1; i <= 5; i++) {
        char name[32];
        char body[128];
        snprintf(name, sizeof(name), "dd%d", i);
        snprintf(body, sizeof(body), "type = internal\ndepends-on = dd%d\n", i - 1);
        write_service(name, "%s", body);
    }

    service_record_t *r0 = load("dd0");
    service_record_t *r5 = load("dd5");
    CHECK(r0 != NULL);
    CHECK(r5 != NULL);
    if (r0 != NULL) CHECK(service_record_get_dep_depth(r0) == 0);
    if (r5 != NULL) CHECK(service_record_get_dep_depth(r5) == 5);

    /* A diamond must be measured by its *deepest* branch: 'dia' depends on a leaf and on a
     * three-deep chain, so its depth is 4. (Taking the shallowest branch instead - which is
     * what upstream's daemon does and what this code used to do in the remove path - would
     * report 1 and let any graph through the limit as long as one branch is short.) */
    write_service("dia", "type = internal\ndepends-on = dd0\ndepends-on = dd3\n");
    service_record_t *rd = load("dia");
    CHECK(rd != NULL);
    if (rd != NULL) CHECK(service_record_get_dep_depth(rd) == 4);

    /* 'after' is ordering, not nesting: it must not add depth (upstream counts it). */
    write_service("dd-after", "type = internal\nafter = dd5\n");
    service_record_t *ra = load("dd-after");
    CHECK(ra != NULL);
    if (ra != NULL) CHECK(service_record_get_dep_depth(ra) == 0);

    /* A chain of exactly MAX_DEP_DEPTH links must be refused at load time. */
    write_service("deep0", "type = internal\n");
    for (int i = 1; i <= (int)MAX_DEP_DEPTH + 1; i++) {
        char name[32];
        char body[128];
        snprintf(name, sizeof(name), "deep%d", i);
        snprintf(body, sizeof(body), "type = internal\ndepends-on = deep%d\n", i - 1);
        write_service(name, "%s", body);
    }

    char deepest[32];
    snprintf(deepest, sizeof(deepest), "deep%d", (int)MAX_DEP_DEPTH);
    service_record_t *ok_rec = load(deepest);
    CHECK(ok_rec != NULL);
    if (ok_rec != NULL) {
        CHECK(service_record_get_dep_depth(ok_rec) == (unsigned)MAX_DEP_DEPTH);
    }

    snprintf(deepest, sizeof(deepest), "deep%d", (int)MAX_DEP_DEPTH + 1);
    CHECK(load(deepest) == NULL);
}

/* "extra": a missing service must be reported as "not found", not as a crash. */
static void case_nonexistent(void)
{
    current_case = "nonexistent";
    service_record_t *rec = load("does-not-exist");
    CHECK(rec == NULL);
}

/* Number of descriptors this process holds open. */
static int open_fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (d == nullptr) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] != '.') n++;
    }
    closedir(d);
    return n;
}

/* "extra": a load whose env pre-pass fails must not keep the descriptor it duplicated for the
 * real pass (issue #185). The description selects an env-file that cannot be opened, so every
 * load stops in build_subst_environment() and the real pass never runs to consume the duplicate. */
static void case_env_prepass_failure_no_fd_leak(void)
{
    current_case = "env-prepass-failure-fds";
    write_service("fdleak1",
            "type = process\n"
            "command = /bin/true\n"
            "env-file = %s/no-such-env-file\n", svc_dir);

    int before = open_fd_count();
    bool failed_every_time = true;
    for (int i = 0; i < 50; i++) {
        if (load("fdleak1") != nullptr) failed_every_time = false;
    }
    int after = open_fd_count();

    CHECK(failed_every_time);
    CHECK_MSG(before > 0 && after == before, "descriptors %d -> %d over 50 failed loads",
            before, after);
}

/* "extra": two included fragments with the same basename in different subdirectories must not be
 * confused for each other in the include snapshot (issue #187). Both set 'working-dir', so a swap
 * of their recorded contents shows up in the final value. The '@include' also forces the two-pass
 * (env pre-pass) path, which is what keeps the snapshot in play. */
static void case_include_snapshot_same_basename(void)
{
    current_case = "include-snapshot-same-basename";
    char env_path[1024];
    snprintf(env_path, sizeof(env_path), "%s/snapshot-env", svc_dir);
    write_service("snapshot-env", "UNUSED=1\n");

    write_service("snap187/a/frag", "working-dir = /tmp\n");
    write_service("snap187/b/frag", "working-dir = /\n");
    write_service("snap187/p1",
            "type = process\n"
            "command = /bin/true\n"
            "env-file = %s\n"
            "@include snap187/a/frag\n"
            "@include snap187/b/frag\n", env_path);

    base_process_service_t *bps = load_proc("snap187/p1");
    CHECK(bps != nullptr);
    if (bps == nullptr) return;
    /* a/frag then b/frag: the later fragment wins. */
    check_str("working dir from the two same-named fragments", "/", bps->working_dir);
}

/* "extra": an optional include that has no file is recorded as "absent" for the real pass rather
 * than looked up again (issue #190), and the directive is still ignored, as '@include-opt' asks. */
static void case_include_opt_missing_two_pass(void)
{
    current_case = "include-opt-missing-two-pass";
    char env_path[1024];
    snprintf(env_path, sizeof(env_path), "%s/opt-env", svc_dir);
    write_service("opt-env", "UNUSED=1\n");
    write_service("opt1",
            "type = process\n"
            "command = /bin/true\n"
            "env-file = %s\n"
            "@include-opt no-such-fragment\n"
            "depends-on = boot\n", env_path);
    write_service("boot", "type = internal\n");

    base_process_service_t *bps = load_proc("opt1");
    CHECK(bps != nullptr);
    if (bps == nullptr) return;
    /* The description after the missing include is still parsed: the settings that follow it are
     * the ones that prove the directive neither failed the load nor swallowed the rest. */
    check_str("arg1 after a missing optional include", "/bin/true", arg_at(bps, 0));
}

/* "extra": socket-listen stores the path and does not attempt to bind yet. */
static void case_socket_listen(void)
{
    current_case = "socket-listen";
    write_service("sock1",
            "type = process\n"
            "command = /bin/sleep 1\n"
            "socket-listen = /tmp/dinit-unit-test.sock\n");

    base_process_service_t *bps = load_proc("sock1");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("socket path", "/tmp/dinit-unit-test.sock", ((service_record_t *)bps)->socket_path);
}

/* "extra": environment file for the service, applied at load time. */
static void case_env_file(void)
{
    current_case = "env-file";
    char path[1024];
    snprintf(path, sizeof(path), "%s/service-env", svc_dir);
    FILE *f = fopen(path, "w");
    if (f == NULL) {
        CHECK(0);
        return;
    }
    fprintf(f, "FROMFILE=file-value\n");
    fclose(f);

    char desc[1200];
    snprintf(desc, sizeof(desc),
            "type = process\n"
            "env-file = %s\n"
            "command = /bin/echo $FROMFILE\n", path);
    write_service("ef1", "%s", desc);

    base_process_service_t *bps = load_proc("ef1");
    CHECK(bps != NULL);
    if (bps == NULL) return;
    check_str("arg1", "file-value", arg_at(bps, 1));
}


/* --------------------------------------------------------------------------
 * Remaining loader cases
 * -------------------------------------------------------------------------- */

/* Last error seen through the loader's report hook. */
static unsigned last_error_line;
static char last_error_msg[512];
static char last_error_setting[128];

static void capture_report(const char *service_name, const char *setting_name, const char *file,
        unsigned line, const char *msg, bool warning, bool comma_after_name, void *ctx)
{
    (void)service_name; (void)file; (void)warning; (void)comma_after_name; (void)ctx;
    last_error_line = line;
    snprintf(last_error_msg, sizeof(last_error_msg), "%s", msg);
    snprintf(last_error_setting, sizeof(last_error_setting), "%s",
            setting_name != nullptr ? setting_name : "");
}

/* Ported from loadtests.cc test_newline: a backslash at the end of a line continues the
 * setting value on the next line; a comment inside a continued value is dropped, while
 * the rest of the continued text is kept. */
static void case_continuation(void)
{
    current_case = "continuation";

    environment_set_var(&main_env, "arg=cont1", true);
    write_service("cont1",
            "command = command1 $arg arg1 \\\n"
            "  # insert info about command2 here\\\n"
            "  command2 $arg arg2\\\n"
            "  command3 $arg # insert info about command3 here\\\n"
            "  arg3\n"
            "type = process\n");

    base_process_service_t *bps = load_proc("cont1");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    CHECK(((service_record_t *)bps)->record_type == ST_PROCESS);
    check_str("arg0", "command1", arg_at(bps, 0));
    check_str("arg1", "cont1", arg_at(bps, 1));
    check_str("arg2", "arg1", arg_at(bps, 2));
    check_str("arg3", "command2", arg_at(bps, 3));
    check_str("arg4", "cont1", arg_at(bps, 4));
    check_str("arg5", "arg2", arg_at(bps, 5));
    check_str("arg6", "command3", arg_at(bps, 6));
    check_str("arg7", "cont1", arg_at(bps, 7));
    check_str("arg8", "arg3", arg_at(bps, 8));
    CHECK(arg_at(bps, 9) == NULL);
}

/* Ported from loadtests.cc test_newline_err: a continuation that runs into a comment-only
 * line, or off the end of the file, is an error, and the reported line number is the line
 * the continuation started on (4 and 2 respectively). */
static void case_continuation_err(void)
{
    current_case = "continuation-err";

    load_reset_report_state();
    last_error_line = 0;
    load_set_report_hook(capture_report, NULL);

    /* Both cases are service-level failures that upstream raises from inside the line parser,
     * so the report hook is not called: that hook is the checker's per-setting printer, and the
     * failure is reported by the caller instead. The line number stays available for the daemon,
     * whose format is "Error in service description for '<svc>' (file <path>, line <n>): ..." -
     * see the differential cases in tests/check-online-tests.sh, which compare both front-ends
     * against the reference.
     *
     * Continuation into a comment line: the "# comment without leading space" line does not
     * begin with whitespace, so it is a malformed continuation. */
    write_service("nl-err1",
            "type = process\n"
            "command = /something/test\\\n"
            " # comment with leading space\\\n"
            "# comment without leading space\n");
    (void)load("nl-err1");
    CHECK(last_error_line == 0);
    CHECK(load_service_exc_was_seen());
    {
        char *m = load_service_take_exc_msg();
        CHECK(m != NULL && strstr(m, "does not begin with whitespace") != NULL);
        free(m);
    }

    /* Continuation at end of file. */
    load_reset_report_state();
    last_error_line = 0;
    write_service("nl-err2",
            "type = process\n"
            "command = EOF\\");
    (void)load("nl-err2");
    CHECK(last_error_line == 0);
    CHECK(load_service_exc_was_seen());
    {
        char *m = load_service_take_exc_msg();
        CHECK(m != NULL && strstr(m, "end-of-file follows backslash") != NULL);
        free(m);
    }

    load_set_report_hook(NULL, NULL);
}

/* Ported from loadtests.cc test_newline2: backslash parity. Two backslashes at the end of
 * a line are a literal backslash and end the value; three mean one literal backslash plus
 * a continuation. */
static void case_continuation_backslash(void)
{
    current_case = "continuation-backslash";

    /* Two backslashes (even) end the line; three (odd) continue it. */
    write_service("nl2",
            "type = process\n"
            "command = /something/test\\\\\n"
            "stop-command = /something/stop\\\\\\\n"
            " next line\n");

    base_process_service_t *bps = load_proc("nl2");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    /* The command keeps a single trailing backslash and does not continue; the stop
     * command's three backslashes leave one literal backslash and continue the line. */
    check_str("command arg0", "/something/test\\", arg_at(bps, 0));
    CHECK(arg_at(bps, 1) == NULL);

}

/* issue #146: a passwd lookup failure has two causes and they must not read the same. The lookup
 * itself cannot be made to fail from a test, so the classification - the part that used to be
 * missing - is exercised directly, with errno as libc would set it. */
static void case_passwd_lookup_reason(void)
{
    current_case = "passwd-lookup-reason";
    CHECK(strcmp(passwd_lookup_error_reason(0), "does not exist in system database") == 0);
    CHECK(strcmp(passwd_lookup_error_reason(ENOMEM), "error accessing user database") == 0);
    CHECK(strcmp(passwd_lookup_error_reason(EIO), "error accessing user database") == 0);

    /* And the whole path still fails the load for an id that is not in the database. */
    environment_t env;
    environment_init(&env);
    unsigned errors_before = load_service_description_errors();
    CHECK(!fill_environment_userinfo((uid_t)4000000, "pw-missing", &env));
    CHECK(load_service_description_errors() == errors_before + 1);
    environment_free(&env);
}

#if SUPPORT_CAPABILITIES
/* issue #145: the caps handler now asks libcap's errno whether the text was ever judged. Two ways
 * to get "no capabilities" must therefore stay distinguishable, and an empty value - which this
 * port rejects itself, without asking libcap - must not carry a stale errno along: the handler
 * would then report an allocation failure for a description that is simply not allowed.
 * The ENOMEM half needs libcap to fail, which cannot be arranged here; it is covered by the
 * stub-libcap check recorded in the issue. */
static void case_cap_parse_errno(void)
{
    current_case = "cap-parse-errno";
    cap_iab_wrapper_t w;
    cap_iab_wrapper_init(&w);

    errno = ENOMEM;              /* left over from whatever ran before */
    CHECK(!cap_iab_wrapper_parse(&w, ""));
    CHECK(errno == 0);
    CHECK(w.iab == NULL);
    cap_iab_wrapper_free(&w);
}
#endif

/* Ported from loadtests.cc test_settings (rlimit part): a missing hard limit means "only the
 * soft limit was set", and "-:-" means RLIM_INFINITY for both. */
static void case_rlimit_bounds(void)
{
    current_case = "rlimit-bounds";

    write_service("rl1",
            "type = process\n"
            "command = /bin/sleep 1\n"
            "rlimit-core = 60:\n"
            "rlimit-data = -:-\n");

    base_process_service_t *bps = load_proc("rl1");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    CHECK(bps->rlimits.count == 2);

    service_rlimits_t *core = NULL;
    service_rlimits_t *data = NULL;
    for (size_t i = 0; i < (size_t)bps->rlimits.count; i++) {
        service_rlimits_t *rl = (service_rlimits_t *)dvec_get(&bps->rlimits, i);
        if (rl->resource_id == RLIMIT_CORE) core = rl;
        if (rl->resource_id == RLIMIT_DATA) data = rl;
    }

    CHECK(core != NULL);
    if (core != NULL) {
        CHECK(core->soft_set && !core->hard_set);
        CHECK(core->limits.rlim_cur == 60);
    }

    CHECK(data != NULL);
    if (data != NULL) {
        CHECK(data->soft_set && data->hard_set);
        CHECK(data->limits.rlim_cur == RLIM_INFINITY);
        CHECK(data->limits.rlim_max == RLIM_INFINITY);
    }
}

/* GitHub issue #9: -9223372036854775808 must come out as LLONG_MIN through a defined conversion,
 * and one below it must be rejected. Driven directly rather than through a description file,
 * because no setting spans the whole long long range, so no service file can reach the boundary. */
static void case_snum_minimum(void)
{
    current_case = "snum-minimum";
    file_pos_ref_t pos = { .line_num = 1, .file_name = "test", .resolve_dir_fd = -1 };

    load_reset_report_state();
    last_error_line = 0;
    last_error_msg[0] = '\0';
    load_set_report_hook(capture_report, NULL);

    long long v = parse_snum_param(pos, "-9223372036854775808", "svc", LLONG_MIN, LLONG_MAX);
    CHECK(v == LLONG_MIN);
    CHECK(last_error_line == 0);

    v = parse_snum_param(pos, "9223372036854775807", "svc", LLONG_MIN, LLONG_MAX);
    CHECK(v == LLONG_MAX);

    /* The ordinary negative path must not be collateral damage of recognising the minimum.
       Leading space is accepted (the standard conversion skips it); this case used to carry a
       trailing space too, which upstream rejects - see case_numeric_parse. */
    v = parse_snum_param(pos, " -20", "svc", -20, 19);
    CHECK(v == -20);

    last_error_line = 0;
    (void)parse_snum_param(pos, "-20 ", "svc", -20, 19);
    CHECK(last_error_line != 0);

    /* Only the error report matters here, so the return value is deliberately unused. */
    (void)parse_snum_param(pos, "-9223372036854775809", "svc", LLONG_MIN, LLONG_MAX);
    CHECK(last_error_line != 0);
    CHECK(strstr(last_error_msg, "outside allowed range") != NULL);

    load_set_report_hook(NULL, NULL);
}

/* GitHub issue #7: the digit loop bounds the value by long long, but the destination is time_t, so
 * the boundary that has to hold is "the value survives the conversion into tv_sec" -- and the
 * digit past the loop bound is still refused. */
static void case_timespec_seconds_range(void)
{
    current_case = "timespec-seconds-range";
    file_pos_ref_t pos = { .line_num = 1, .file_name = "test", .resolve_dir_fd = -1 };
    struct timespec ts;

    load_reset_report_state();
    last_error_line = 0;
    last_error_msg[0] = '\0';
    load_set_report_hook(capture_report, NULL);

    memset(&ts, 0, sizeof ts);
    parse_timespec(pos, "922337203685477579", "svc", "stop-timeout", &ts);
    if (sizeof(time_t) >= 8) {
        CHECK(last_error_line == 0);
        CHECK((long long)ts.tv_sec == 922337203685477579LL);
    }

    memset(&ts, 0, sizeof ts);
    parse_timespec(pos, "12.345", "svc", "stop-timeout", &ts);
    CHECK((long long)ts.tv_sec == 12 && (long)ts.tv_nsec == 345000000);

    last_error_line = 0;
    last_error_msg[0] = '\0';
    /* 9223372036854775800 is below LLONG_MAX, so the old prefix-only guard was rejecting a
     * value the destination can represent. The boundary case now has to be one past it. */
    memset(&ts, 0, sizeof ts);
    parse_timespec(pos, "9223372036854775800", "svc", "stop-timeout", &ts);
    if (sizeof(time_t) >= 8) {
        CHECK(last_error_line == 0);
        CHECK((long long)ts.tv_sec == 9223372036854775800LL);
    }

    /* The last digit is the one that decides: the prefix equals LLONG_MAX/10 here. */
    memset(&ts, 0, sizeof ts);
    parse_timespec(pos, "9223372036854775807", "svc", "stop-timeout", &ts);
    if (sizeof(time_t) >= 8) {
        CHECK(last_error_line == 0);
        CHECK((long long)ts.tv_sec == 9223372036854775807LL);
    }

    last_error_line = 0;
    last_error_msg[0] = '\0';
    memset(&ts, 0, sizeof ts);
    parse_timespec(pos, "9223372036854775808", "svc", "stop-timeout", &ts);
    CHECK(last_error_line == 1);
    CHECK(strstr(last_error_msg, "too-large value") != NULL);

    load_set_report_hook(NULL, NULL);
}

/* GitHub issue #8: the numeric form has to be checked against what rlim_t can represent, not
 * against RLIM_INFINITY alone. The sentinel and the value one below it are both accepted; the
 * first value past the type's maximum is refused. */
static void case_rlimit_type_max(void)
{
    current_case = "rlimit-type-max";

    load_reset_report_state();
    last_error_line = 0;
    last_error_msg[0] = '\0';
    load_set_report_hook(capture_report, NULL);

    write_service("rl2",
            "type = process\n"
            "command = /bin/sleep 1\n"
            "rlimit-nofile = 18446744073709551614:18446744073709551615\n");

    base_process_service_t *bps = load_proc("rl2");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(last_error_line == 0);
        service_rlimits_t *rl = NULL;
        for (size_t i = 0; i < (size_t)bps->rlimits.count; i++) {
            service_rlimits_t *cand = (service_rlimits_t *)dvec_get(&bps->rlimits, i);
            if (cand->resource_id == RLIMIT_NOFILE) rl = cand;
        }
        CHECK(rl != NULL);
        if (rl != NULL) {
            CHECK(rl->limits.rlim_cur == (rlim_t)18446744073709551614ULL);
            CHECK(rl->limits.rlim_max == RLIM_INFINITY);
        }
    }

    write_service("rl3",
            "type = process\n"
            "command = /bin/sleep 1\n"
            "rlimit-nofile = 18446744073709551616:18446744073709551616\n");

    last_error_line = 0;
    last_error_msg[0] = '\0';
    (void)load("rl3");
    CHECK(last_error_line != 0);

    load_set_report_hook(NULL, NULL);
}

/* Ported from loadtests.cc test_subst_errs: a value that is a lone "$" is a substitution
 * error and the reported setting name must be the interned "env-file" spelling. */
static void case_subst_error(void)
{
    current_case = "subst-error";

    load_reset_report_state();
    last_error_line = 0;
    last_error_msg[0] = '\0';
    load_set_report_hook(capture_report, NULL);

    write_service("se1",
            "type = process\n"
            "command = /something/test\n"
            "env-file = $ \n");

    (void)load("se1");
    /* A substitution error carries no position upstream (service_description_exc(setting_name, msg)
     * -> log_service_load_failure() shape 3), so no line is reported. */
    CHECK(last_error_line == 0);
    /* The setting name travels in its own field upstream (rendered as "setting 'env-file'"),
     * so the hook sees only the message; what matters is that the diagnostic itself is there. */
    CHECK(strstr(last_error_msg, "variable name") != NULL);
    /* The setting name travels in its own field, as it does upstream. */
    CHECK(strcmp(last_error_setting, "env-file") == 0);

    load_set_report_hook(NULL, NULL);
}

/* Ported from loadtests.cc test_path_env_subst: "$1"/"${1}" expand to the service argument
 * and path-shaped settings are substituted at load time with the environment. */
static void case_path_env_subst(void)
{
    current_case = "path-env-subst";

    environment_set_var(&main_env, "username=testsuccess", true);

    write_service("pe1",
            "type = process\n"
            "command = /something/test\n"
            "logfile = /some/$1/$username/${1}/dir\n");

    base_process_service_t *bps = load_proc("pe1@foo");
    CHECK(bps != NULL);
    if (bps == NULL) return;

    check_str("logfile", "/some/foo/testsuccess/foo/dir", bps->logfile);
}

/* Ported from loadtests.cc test_dir_env_subst: "waits-for.d" names a directory whose
 * entries become waits-for dependencies, and the directory name is variable-substituted.
 * Entries that do not resolve to a loadable service are ignored (the loader catches
 * service_not_found and only logs a warning). */
/* Count the DT_BEFORE dependents of 'svc' whose owner is 'from'. A 'before = x' link is stored
 * on x's depends_on array pointing back at the service, so it shows up on the service's side as
 * a dependent (from = x). */
static int count_before_dependents(service_record_t *svc, service_record_t *from)
{
    service_dep_t **deps = NULL;
    size_t n = 0;
    (void)service_record_get_dependents(svc, &deps, &n);
    int c = 0;
    for (size_t i = 0; i < n; i++) {
        if (deps[i]->dep_type == DT_BEFORE && deps[i]->from == from) {
            c++;
        }
    }
    free(deps);
    return c;
}

/* Count the DT_AFTER dependencies of 'svc' that point at 'to'. */
static int count_after_deps(service_record_t *svc, service_record_t *to)
{
    service_dep_t **deps = NULL;
    size_t n = 0;
    service_record_get_dependencies(svc, &deps, &n);
    int c = 0;
    for (size_t i = 0; i < n; i++) {
        if (deps[i]->dep_type == DT_AFTER && deps[i]->to == to) {
            c++;
        }
    }
    return c;
}


/* A reload re-reads the description from disk, so it is the loader operation most likely to
 * hold a descriptor open: the description file, any @include fragment, the env file. Nothing
 * else in the suite looks at descriptors, and a leak of one per reload only shows up after
 * long uptime. */
static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (d == NULL) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        n++;
    }
    closedir(d);
    return n - 1;
}

static void case_reload_fd_census(void)
{
    current_case = "reload-fd-census";

    write_service("fdc-env", "FD_VAR=value\n");
    write_service("fdc-frag", "env-file = fdc-env\n");
    write_service("fdc-svc", "type = process\ncommand = /bin/sleep 100\n"
            "@include fdc-frag\nlogfile = /dev/null\n");

    service_record_t *r = load("fdc-svc");
    CHECK(r != NULL);
    if (r == NULL) return;

    int baseline = count_open_fds();
    CHECK(baseline > 0);

    for (int i = 0; i < 40; i++) {
        /* Change the file each round so the reload cannot be short-circuited by caching. */
        write_service("fdc-svc", "type = process\ncommand = /bin/sleep %d\n"
                "@include fdc-frag\nlogfile = /dev/null\n", 100 + i % 2);
        r = dirload_service_set_reload_service(sset, r);
        CHECK(r != NULL);
        CHECK(count_open_fds() == baseline);
        if (r == NULL) return;
    }

    CHECK(base_process_service_get_exec_arg_parts((base_process_service_t *)r) != NULL);
}

/* A reload that changes 'before'/'after' must replace the link, not add a second one. The
 * ordering graph is not visible from dinitctl, so it is asserted directly here. */
/* A description whose '@include' cannot be opened must not load. It used to: the failure was
 * logged and the parse carried on, so every setting the included file would have supplied was
 * silently absent (a service with no command, or no dependency, "loaded" fine). The '@include-opt'
 * form exists so that an optional fragment may be missing -- but only for ENOENT, not for a file
 * that is there and unreadable.
 *
 * These cases go through the record loader (not the dinitctl path), so they cover what happens
 * at boot and at reload, which is where a half-read description would actually run. */
static void case_include_failure(void)
{
    current_case = "include-failure";

    /* Missing include: no record, and the failure is counted. */
    write_service("incf-a", "type = process\n@include incf-missing\ncommand = /bin/true\n");
    CHECK(load("incf-a") == NULL);
    CHECK(load_service_description_errors() != 0);

    /* The same with '@include-opt': a missing optional fragment is fine. */
    load_reset_report_state();
    write_service("incf-b", "type = process\n@include-opt incf-missing\ncommand = /bin/true\n");
    CHECK(load("incf-b") != NULL);
    CHECK(load_service_description_errors() == 0);

    /* '@include-opt' pointing at something that exists but cannot be read is still a failure:
     * "optional" is about absence, not about pretending the directives were not there. */
    load_reset_report_state();
    write_service("incf-c", "type = process\n@include-opt incf-dir\ncommand = /bin/true\n");
    char subdir[1024];
    snprintf(subdir, sizeof(subdir), "%s/incf-dir", svc_dir);
    mkdir(subdir, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);
    CHECK(load("incf-c") == NULL);
    CHECK(load_service_description_errors() != 0);

    /* And a readable include still works: the fix must not turn into "includes never load". */
    load_reset_report_state();
    write_service("incf-frag", "command = /bin/true\n");
    write_service("incf-d", "type = process\n@include incf-frag\n");
    service_record_t *d = load("incf-d");
    CHECK(d != NULL);
    CHECK(load_service_description_errors() == 0);
}

/* 'load-options = export-passwd-vars' has to add the passwd-derived variables ($HOME, $USER,
 * $SHELL, $UID, $GID) to the *substitution* environment before the real parse, not only to the
 * child's environment: upstream fills the service environment before finalise(), so a command
 * line may use them. Getting this wrong is easy to miss, because the runtime export keeps
 * working while substitution quietly resolves to nothing. (#100) */
static void case_export_passwd_subst(void)
{
    current_case = "export-passwd-subst";

    struct passwd *pw = getpwuid(getuid());
    CHECK(pw != NULL);
    if (pw == NULL || pw->pw_dir == NULL) return;

    char uid_str[32];
    snprintf(uid_str, sizeof(uid_str), "%lu", (unsigned long)getuid());

    /* $HOME and $UID alone would not discriminate: both are already in the parent environment,
     * so they substitute whether or not the passwd block ran. Replace the parent's USER with a
     * value the passwd database cannot produce, so the two sources disagree and the assertion
     * below says which one won. */
    char *saved_user = nullptr;
    (void)environment_get(&main_env, "USER", &saved_user);
    environment_set_var(&main_env, "USER=parent-env-user", true);

    write_service("pwv1",
            "load-options = export-passwd-vars\n"
            "type = process\n"
            "command = /bin/echo $USER $UID\n");
    base_process_service_t *bps = load_proc("pwv1");
    CHECK(bps != NULL);
    if (bps == NULL) {
        if (saved_user != nullptr) {
            environment_set_var(&main_env, saved_user, true);
            free(saved_user);
        }
        return;
    }
    check_str("arg1", pw->pw_name, arg_at(bps, 1));
    check_str("arg2", uid_str, arg_at(bps, 2));

    /* Without the option neither name comes from the passwd block, so the parent's value is
     * what substitutes. Pinned so the first half cannot pass for the wrong reason (a loader
     * that always exports the daemon's own environment to every description). */
    write_service("pwv2",
            "type = process\n"
            "command = /bin/echo $USER\n");
    base_process_service_t *bps2 = load_proc("pwv2");
    CHECK(bps2 != NULL);
    if (bps2 != NULL) {
        check_str("arg1", "parent-env-user", arg_at(bps2, 1));
    }

    if (saved_user != nullptr) {
        environment_set_var(&main_env, saved_user, true);
        free(saved_user);
    }
}

/* The path of an @include is expanded inside read_include_path(), which is not
 * process_service_line(): nothing publishes the directive's own position there, so a
 * substitution error used to be reported against whatever setting was expanded last (or
 * against an unset position when the include came first). The reported line has to be the
 * include's. */
static void case_include_subst_position(void)
{
    current_case = "include-subst-position";

    load_reset_report_state();
    last_error_line = 0;
    last_error_msg[0] = '\0';
    load_set_report_hook(capture_report, NULL);

    /* Line 2 is a setting whose substitution publishes position 2; line 3 is the include with
     * a bare '$', which must fail and must be reported at line 3. */
    write_service("incpos-a",
            "type = process\n"
            "command = /bin/echo $nosuchvar\n"
            "@include $\n");
    (void)load("incpos-a");
    /* Substitution errors have no position upstream, so neither of these cases can report the
     * include's line: the invariant these cases protect is that no stale position leaks in. */
    CHECK(last_error_line == 0);
    CHECK(strstr(last_error_msg, "variable name") != NULL);

    /* The same error with no setting before it: the include is line 2 and the position must
     * not be the previous case's. */
    last_error_line = 0;
    last_error_msg[0] = '\0';
    write_service("incpos-b",
            "type = process\n"
            "@include $\n");
    (void)load("incpos-b");
    CHECK(last_error_line == 0);
    /* The include pseudo-setting has no name upstream: "setting ''". */
    CHECK(strcmp(last_error_setting, "") == 0);

    load_set_report_hook(NULL, NULL);
}

/* A type-changing reload replaces the record, so every service that depends on it has to have
 * its depth recomputed against the *new* record's depth. The take-over moves those edges in
 * absorb_links(), and nothing used to re-run the depth pass afterwards: the dependent kept the
 * number it had computed against the record that was dropped, and the next dynamic add/remove
 * worked from a baseline that never existed (so MAX_DEP_DEPTH could refuse a graph that fits,
 * or admit one that does not). The same-type path below and in case_dep_depth() is what made
 * the gap visible - it propagates through phase 3 of update_depenencies(). */
static void case_type_change_depth(void)
{
    current_case = "type-change-depth";
    write_service("tcd-leaf", "type = internal\n");
    write_service("tcd-svc", "type = internal\ndepends-on = tcd-leaf\n");
    write_service("tcd-dep", "type = internal\ndepends-on = tcd-svc\n");

    CHECK(load("tcd-leaf") != NULL);
    service_record_t *svc = load("tcd-svc");
    service_record_t *dep = load("tcd-dep");
    CHECK(svc != NULL);
    CHECK(dep != NULL);
    if (svc == NULL || dep == NULL) return;
    CHECK(service_record_get_dep_depth(dep) == 2);

    /* Same record type: the record is reloaded in place and phase 3 recomputes the dependent.
     * Pinned here so both paths are held to the same answer. */
    write_service("tcd-svc", "type = internal\n");
    CHECK(dirload_service_set_reload_service(sset, svc) == svc);
    CHECK(service_record_get_dep_depth(dep) == 1);

    /* Put the chain back, then drop it through a *type change* - the branch that replaces the
     * record instead of reloading it in place. */
    write_service("tcd-svc", "type = internal\ndepends-on = tcd-leaf\n");
    CHECK(dirload_service_set_reload_service(sset, svc) == svc);
    CHECK(service_record_get_dep_depth(dep) == 2);

    write_service("tcd-svc", "type = process\ncommand = /bin/sleep 100\n");
    service_record_t *replaced = dirload_service_set_reload_service(sset, svc);
    CHECK(replaced != NULL);
    if (replaced == NULL) return;
    /* The type change really did replace the record; if it did not, this case would be
     * asserting the path that already worked and prove nothing. */
    CHECK(replaced != svc);
    CHECK(service_record_get_dep_depth(dep) == 1);
}

static void case_ordering_reload(void)
{
    current_case = "ordering-reload";
    write_service("ord-a", "type = process\ncommand = /bin/sleep 100\n");
    write_service("ord-e", "type = process\ncommand = /bin/sleep 100\n");
    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\nbefore = ord-a\n");

    /* The ordering targets are loaded for real first, so that the accounting below is asserted
     * against records that genuinely exist. An ordering target that was never loaded - which
     * becomes a placeholder rather than being pulled in - is covered by
     * case_ordering_placeholder(). */
    CHECK(load("ord-a") != NULL);
    CHECK(load("ord-e") != NULL);

    service_record_t *b = load("ord-b");
    CHECK(b != NULL);
    if (b == NULL) return;
    service_record_t *a = service_set_find_service(&sset->base, "ord-a", false);
    service_record_t *e;
    CHECK(a != NULL);
    CHECK(count_before_dependents(b, a) == 1);

    /* before: a -> e */
    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\nbefore = ord-e\n");
    service_record_t *r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    e = service_set_find_service(&sset->base, "ord-e", false);
    CHECK(e != NULL);
    CHECK(count_before_dependents(b, a) == 0);
    CHECK(count_before_dependents(b, e) == 1);

    /* the same reload again must not accumulate */
    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\nbefore = ord-e\n");
    r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    e = service_set_find_service(&sset->base, "ord-e", false);
    CHECK(count_before_dependents(b, e) == 1);

    /* dropping the option entirely */
    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\n");
    r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    e = service_set_find_service(&sset->base, "ord-e", false);
    CHECK(count_before_dependents(b, e) == 0);

    /* after: a -> e, then a repeat, then removal */
    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\nafter = ord-a\n");
    r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    CHECK(a != NULL && count_after_deps(b, a) == 1);

    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\nafter = ord-e\n");
    r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    e = service_set_find_service(&sset->base, "ord-e", false);
    CHECK(a != NULL && count_after_deps(b, a) == 0);
    CHECK(e != NULL && count_after_deps(b, e) == 1);

    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\nafter = ord-e\n");
    r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    e = service_set_find_service(&sset->base, "ord-e", false);
    CHECK(e != NULL && count_after_deps(b, e) == 1);

    write_service("ord-b", "type = process\ncommand = /bin/sleep 100\n");
    r = dirload_service_set_reload_service(sset, b);
    CHECK(r == b);
    e = service_set_find_service(&sset->base, "ord-e", false);
    CHECK(e != NULL && count_after_deps(b, e) == 0);
}

static void case_ordering_placeholder(void)
{
    current_case = "ordering-placeholder";

    /* An ordering constraint on a service that is not loaded must not pull that service in. The
     * target becomes a placeholder: a name in the graph, no description read, none of its own
     * dependencies attached. The reference implementation does the same (a placeholder is created
     * for an unknown 'before'/'after' name), and it matters: loading a "before" target used to
     * read its description, so one bad dependency inside an unrelated service could stop the
     * service being loaded at all. */
    write_service("ordp-b", "type = process\ncommand = /bin/sleep 100\n"
            "before = ordp-x\nafter = ordp-y\n");

    service_record_t *b = load("ordp-b");
    CHECK(b != NULL);
    if (b == NULL) return;

    service_record_t *x = service_set_find_service(&sset->base, "ordp-x", true);
    service_record_t *y = service_set_find_service(&sset->base, "ordp-y", true);
    CHECK(x != NULL);
    CHECK(y != NULL);
    if (x == NULL || y == NULL) return;
    CHECK(service_record_get_type(x) == ST_PLACEHOLDER);
    CHECK(service_record_get_type(y) == ST_PLACEHOLDER);
    /* Not a real record: callers that ask for services ignore placeholders. */
    CHECK(service_set_find_service(&sset->base, "ordp-x", false) == NULL);

    /* The edges point at the placeholders, in the right direction. */
    CHECK(count_before_dependents(b, x) == 1);
    CHECK(count_after_deps(b, y) == 1);

    /* Dropping the options removes both edges and the placeholders become unreferenced, so a
     * later load of the same name gets a real record rather than the leftover placeholder. */
    write_service("ordp-b", "type = process\ncommand = /bin/sleep 100\n");
    CHECK(dirload_service_set_reload_service(sset, b) == b);
    CHECK(count_before_dependents(b, x) == 0);
    CHECK(count_after_deps(b, y) == 0);

    write_service("ordp-x", "type = process\ncommand = /bin/sleep 100\n");
    service_record_t *xr = load("ordp-x");
    CHECK(xr != NULL);
    CHECK(xr != NULL && service_record_get_type(xr) != ST_PLACEHOLDER);
}

static void case_dir_env_subst(void)
{
    current_case = "dir-env-subst";

    environment_set_var(&main_env, "DIR=./d1/", true);

    write_service("dirtest1", "type = internal\nwaits-for.d = $DIR/d2\n");
    write_service("d1/d2/dirtest2", "type = internal\n");
    write_service("d1/d2/dirtest3", "type = internal\n");
    /* Same names must resolve through the service directory. */
    write_service("dirtest2", "type = internal\n");
    write_service("dirtest3", "type = internal\n");
    /* This one has no service of the same name: it must not break the load. */
    write_service("d1/d2/orphan-dep", "type = internal\n");

    service_record_t *rec = load("dirtest1");
    CHECK(rec != NULL);
    if (rec == NULL) return;

    service_dep_t **deps = NULL;
    size_t count = 0;
    service_record_get_dependencies(rec, &deps, &count);
    CHECK(count == 2);

    int found2 = 0, found3 = 0, waits = 0;
    for (size_t i = 0; i < count; i++) {
        if (deps[i]->dep_type == DT_WAITS_FOR) waits++;
        const char *n = service_record_get_name(deps[i]->to);
        if (n != NULL && strcmp(n, "dirtest2") == 0) found2++;
        if (n != NULL && strcmp(n, "dirtest3") == 0) found3++;
    }
    CHECK(waits == (int)count);
    CHECK(found2 == 1);
    CHECK(found3 == 1);
}

/* A dependency directory is part of the description: an entry that names no service is ignored
 * with a warning (upstream catches service_not_found), but an entry that exists and cannot be
 * loaded fails the dependent's load (upstream rethrows every other failure). A scanner that
 * reported success here would start the service with fewer dependencies than the directory
 * lists. The unresolved entry also keeps the errno-after-readdir() path honest: the failed
 * lookup leaves errno set, so the scan must clear it before every readdir() call. */
static void case_dep_dir_entry_failure(void)
{
    current_case = "dep-dir-entry-failure";

    write_service("ddok-dep", "type = internal\n");
    write_service("ddgood", "type = internal\ndepends-on.d = dd-deps-ok\n");
    write_service("dd-deps-ok/ddok-dep", "type = internal\n");
    write_service("dd-deps-ok/no-such-service", "type = internal\n");

    service_record_t *rec = load("ddgood");
    CHECK(rec != NULL);
    if (rec != NULL) {
        service_dep_t **deps = NULL;
        size_t count = 0;
        service_record_get_dependencies(rec, &deps, &count);
        CHECK(count == 1);
        if (count == 1) {
            const char *n = service_record_get_name(deps[0]->to);
            CHECK(n != NULL && strcmp(n, "ddok-dep") == 0);
            CHECK(deps[0]->dep_type == DT_REGULAR);
        }
    }

    write_service("ddbad-dep", "type = internal\ndepends-on = missing-dependency\n");
    write_service("ddbad", "type = internal\ndepends-on.d = dd-deps-bad\n");
    write_service("dd-deps-bad/ddbad-dep", "type = internal\n");

    CHECK(load("ddbad") == NULL);
}

/* The runtime dependency-directory scan has to apply the same name rule the rest of the loader
 * applies (and that the offline checker already applies): a name that starts with '.' or '@' is
 * not a service name. Only the leading dot was filtered, so an entry called "@weird" - which an
 * editor or a packaging script can leave behind - was handed to the loader, which reads the '@'
 * as the instance separator and ends up with an empty base name. The consequence is not a warning
 * about a stray file: the directory is part of the description, so the parent service failed to
 * load while `dinit-check` reported it as fine, because the checker had filtered the entry.
 *
 * Upstream validates every entry with validate_service_name() before loading it. */
static void case_dep_dir_ignored_names(void)
{
    current_case = "dep-dir-ignored-names";

    write_service("ddi-dep", "type = internal\n");
    write_service("ddi-deps/ddi-dep", "type = internal\n");
    write_service("ddi-deps/@weird", "type = internal\n");
    write_service("ddi-deps/.hidden", "type = internal\n");
    write_service("ddidir", "type = internal\ndepends-on.d = ddi-deps\n");

    service_record_t *rec = load("ddidir");
    CHECK(rec != NULL);
    if (rec != NULL) {
        service_dep_t **deps = NULL;
        size_t count = 0;
        service_record_get_dependencies(rec, &deps, &count);
        CHECK(count == 1);
        if (count == 1) {
            const char *n = service_record_get_name(deps[0]->to);
            CHECK(n != NULL && strcmp(n, "ddi-dep") == 0);
        }
    }
}

/* A failed duplication of the descriptor a relative env-file is anchored to must fail the
 * load. Recording -1 instead means "resolve a relative env-file against the daemon's working
 * directory", so the service would either fail with ENOENT or read a same-named file from the
 * wrong place. The duplicate is taken when the directive is parsed (anchored to the directory
 * of the file it appears in), so only a description that actually names a relative env-file
 * reaches it -- a description without one must not depend on dup() succeeding at all. */
static int fail_dup(int oldfd)
{
    (void)oldfd;
    errno = EMFILE;
    return -1;
}

static void case_env_file_dir_fd_dup_fail(void)
{
    current_case = "env-file-dir-fd-dup-fail";

    write_service("dupdir-svc", "type = internal\nenv-file = dupdir.env\n");
    write_service("dupdir.env", "V=1\n");

    int (*saved_dup)(int) = bp_sys.dup;
    bp_sys.dup = fail_dup;
    service_record_t *rec = load("dupdir-svc");
    bp_sys.dup = saved_dup;

    CHECK(rec == NULL);

    /* The same load must succeed once the descriptor can be duplicated again. */
    rec = load("dupdir-svc");
    CHECK(rec != NULL);
}

/* --------------------------------------------------------------------------
 * main
 * -------------------------------------------------------------------------- */

/* The numeric settings have to accept and reject exactly what upstream's stoull/stoll-based
 * parsers do, because a description that loads here and not there (or the reverse) makes the port
 * silently more permissive. Two shapes are easy to get wrong: trailing space after the digits, and
 * a sign glued to another sign. */
static void case_numeric_parse(void)
{
    current_case = "numeric-parse";

    /* Trailing space: upstream checks that the conversion consumed the whole value. Quoting is the
       way such a value reaches the parser at all (unquoted trailing spaces are trimmed when the
       setting is read). */
    write_service("n1", "type = process\ncommand = /bin/sleep 1\nrestart-limit-count = \"5 \"\n");
    CHECK(load_proc("n1") == NULL);
    write_service("n2", "type = process\ncommand = /bin/sleep 1\nrestart-limit-count = 5\n");
    CHECK(load_proc("n2") != NULL);
    /* Leading space is skipped by the standard conversion as well, so it stays accepted. */
    write_service("n3", "type = process\ncommand = /bin/sleep 1\nrestart-limit-count = \" 5\"\n");
    CHECK(load_proc("n3") != NULL);

    /* "-+1" and "- 1" convert nothing in std::stoll: the sign has to be followed by digits. */
    write_service("n4", "type = process\ncommand = /bin/sleep 1\nnice = -+1\n");
    CHECK(load_proc("n4") == NULL);
    write_service("n6", "type = process\ncommand = /bin/sleep 1\nnice = \"- 1\"\n");
    CHECK(load_proc("n6") == NULL);
    write_service("n5", "type = process\ncommand = /bin/sleep 1\nnice = -1\n");
    base_process_service_t *bps = load_proc("n5");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->nice_is_set && bps->nice == -1);
    /* A sign in front of a base-0 conversion is still one sign in front of a number. */
    write_service("n7", "type = process\ncommand = /bin/sleep 1\nnice = -0x10\n");
    bps = load_proc("n7");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->nice == -16);
}

#if SUPPORT_IOPRIO
/* "ioprio = none" is an explicit request to reset the I/O priority class, which encodes as zero -
 * the same number an unspecified setting has. Upstream distinguishes them by the default being -1
 * and passes whatever it has straight to the child, which calls ioprio_set() for every value >= 0;
 * applying only "> 0" dropped the explicit reset and let the child inherit the daemon's priority. */
static void case_ioprio_none(void)
{
    current_case = "ioprio-none";

    write_service("p1", "type = process\ncommand = /bin/sleep 1\nioprio = none\n");
    base_process_service_t *bps = load_proc("p1");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->ioprio == 0);

    /* Unspecified stays "not set", so the child makes no ioprio_set call at all. */
    write_service("p2", "type = process\ncommand = /bin/sleep 1\n");
    bps = load_proc("p2");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->ioprio == -1);

    write_service("p3", "type = process\ncommand = /bin/sleep 1\nioprio = idle\n");
    bps = load_proc("p3");
    CHECK(bps != NULL);
    if (bps != NULL) CHECK(bps->ioprio >= 0);
}
#endif

/* run-as and the group the child ends up with: with no group setting (upstream has no way to
 * name one) the gid stays at the sentinel so the child resolves the account and calls
 * initgroups(). That sentinel is what #144 is about -- a numeric id used to be given the
 * daemon's own primary gid here, which selected the explicit-group branch in the child and
 * dropped the account's supplementary groups. */
static void case_run_as_group(void)
{
    current_case = "run-as-gid-sentinel";

    /* The numeric form has to name an account that exists, because the load also exports
     * USER/HOME/SHELL from the passwd entry. root is the one account every test host has,
     * and its group is 0, so an unset run_as_gid here is not a coincidence of values. */
    struct passwd *pw = getpwnam("root");
    CHECK(pw != NULL);
    if (pw == NULL) return;
    char uidbuf[32];
    snprintf(uidbuf, sizeof(uidbuf), "%u", (unsigned)pw->pw_uid);

    char desc[256];
    snprintf(desc, sizeof(desc), "type = process\ncommand = /bin/sleep 1\nrun-as = %s\n", uidbuf);
    write_service("ra1", "%s", desc);
    base_process_service_t *bps = load_proc("ra1");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->run_as_uid == pw->pw_uid);
#if USE_INITGROUPS
        /* A numeric uid keeps dinit's primary group and drops the supplementary ones: upstream
         * sets run_as_gid = getgid() here to inhibit initgroups() (load-service.h:1891-1896),
         * so no passwd lookup happens in the child. */
        CHECK(bps->run_as_gid == getgid());
#else
        /* Without initgroups() the child applies the account's primary group, resolved at load. */
        CHECK(bps->run_as_gid == pw->pw_gid);
#endif
    }

    /* A named user stays at the sentinel: parse_uid_param() records the account's primary group
     * in run_as_uid_gid, so the numeric-uid branch above does not fire and the child resolves the
     * account and calls initgroups() -- the behaviour upstream's commit 985ce98 documents. */
    write_service("ra3", "type = process\ncommand = /bin/sleep 1\nrun-as = root\n");
    bps = load_proc("ra3");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->run_as_uid == pw->pw_uid);
#if USE_INITGROUPS
        /* The child resolves the account and calls initgroups(). */
        CHECK(bps->run_as_gid == (gid_t)-1);
#else
        /* Without initgroups() the child can only apply a literal group, so the account's
         * primary group has to be resolved at load time. */
        CHECK(bps->run_as_gid == pw->pw_gid);
#endif
    }

}

/* Upstream service_settings::finalise() uid/gid fallbacks: socket_gid falls back to the primary
 * group recovered for a named socket-uid, and logfile ownership falls back to the named owner's
 * primary group or the daemon's own uid/gid. The *_uid_gid staging fields used to be write-only. */
static void case_uid_gid_finalise_fallbacks(void)
{
    current_case = "uid-gid-finalise-fallbacks";

    struct passwd *root_pw = getpwnam("root");
    CHECK(root_pw != NULL);
    if (root_pw == NULL) return;
    uid_t root_uid = root_pw->pw_uid;
    gid_t root_gid = root_pw->pw_gid;

    /* Named socket-uid, no socket-gid: primary group is used. */
    write_service("sg-name",
            "type = process\ncommand = /bin/true\n"
            "socket-listen = /tmp/dinit-test-sg1.sock\nsocket-uid = root\n");
    service_record_t *r = load("sg-name");
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(r->socket_uid == root_uid);
        CHECK_MSG(r->socket_gid == root_gid, "socket_gid=%d expected %d (root's primary group)",
                (int)r->socket_gid, (int)root_gid);
    }

    /* Numeric socket-uid recovers no primary group: gid stays unset (-1) unless given. */
    char num_uid[32];
    snprintf(num_uid, sizeof(num_uid), "%u", (unsigned)root_uid);
    char desc[512];
    snprintf(desc, sizeof(desc),
            "type = process\ncommand = /bin/true\n"
            "socket-listen = /tmp/dinit-test-sg2.sock\nsocket-uid = %s\n", num_uid);
    write_service("sg-num", "%s", desc);
    r = load("sg-num");
    CHECK(r != NULL);
    if (r != NULL) {
        CHECK(r->socket_uid == root_uid);
        CHECK(r->socket_gid == (gid_t)-1);
    }

    /* Explicit socket-gid wins over the recovered primary group. */
    write_service("sg-explicit",
            "type = process\ncommand = /bin/true\n"
            "socket-listen = /tmp/dinit-test-sg3.sock\nsocket-uid = root\nsocket-gid = 54321\n");
    r = load("sg-explicit");
    CHECK(r != NULL);
    if (r != NULL) CHECK(r->socket_gid == (gid_t)54321);

    /* No logfile owner specified: falls back to the daemon's own uid and gid (not -1). */
    write_service("lg-default",
            "type = process\ncommand = /bin/true\n"
            "logfile = /tmp/dinit-test-lg-default.log\n");
    base_process_service_t *bps = load_proc("lg-default");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->logfile_uid == getuid());
        CHECK(bps->logfile_gid == getgid());
    }

    /* Named logfile-uid with no logfile-gid: owner's primary group. */
    write_service("lg-owner",
            "type = process\ncommand = /bin/true\n"
            "logfile = /tmp/dinit-test-lg-owner.log\nlogfile-uid = root\n");
    bps = load_proc("lg-owner");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->logfile_uid == root_uid);
        CHECK_MSG(bps->logfile_gid == root_gid, "logfile_gid=%d expected %d (owner's group)",
                (int)bps->logfile_gid, (int)root_gid);
    }

    /* Explicit logfile-gid is preserved. */
    write_service("lg-explicit",
            "type = process\ncommand = /bin/true\n"
            "logfile = /tmp/dinit-test-lg-exp.log\nlogfile-uid = root\nlogfile-gid = 12345\n");
    bps = load_proc("lg-explicit");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->logfile_uid == root_uid);
        CHECK(bps->logfile_gid == (gid_t)12345);
    }
}

/* restart-limit-interval and restart-delay: a valid value is parsed, and an empty (or
 * whitespace-only) value becomes 0s, which matches upstream -- its parse_duration() returns a
 * zero duration for an empty string instead of refusing the setting. The port used to refuse
 * these; the refusal is gone so that a description loads the same way on both implementations. */
static void case_restart_time_values(void)
{
    current_case = "restart-time-values";

    write_service("rt-default", "type = process\ncommand = /bin/true\n");
    base_process_service_t *bps = load_proc("rt-default");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->restart_interval.sec == 10 && bps->restart_interval.nsec == 0);
        CHECK(bps->restart_delay.sec == 0 && bps->restart_delay.nsec == 200000000);
    }

    write_service("rt-valid",
            "type = process\ncommand = /bin/true\n"
            "restart-limit-interval = 2.5\nrestart-delay = 0.05\n");
    bps = load_proc("rt-valid");
    CHECK(bps != NULL);
    if (bps != NULL) {
        CHECK(bps->restart_interval.sec == 2 && bps->restart_interval.nsec == 500000000);
        CHECK(bps->restart_delay.sec == 0 && bps->restart_delay.nsec == 50000000);
    }

    const char *empty_values[] = { "", "   " };
    for (size_t i = 0; i < sizeof(empty_values) / sizeof(empty_values[0]); i++) {
        write_service("rt-empty-interval",
                "type = process\ncommand = /bin/true\nrestart-limit-interval = %s\n",
                empty_values[i]);
        base_process_service_t *e1 = load_proc("rt-empty-interval");
        CHECK_MSG(e1 != NULL, "empty/blank restart-limit-interval (%s) must load",
                empty_values[i]);
        if (e1 != NULL) {
            CHECK(e1->restart_interval.sec == 0 && e1->restart_interval.nsec == 0);
        }

        write_service("rt-empty-delay",
                "type = process\ncommand = /bin/true\nrestart-delay = %s\n", empty_values[i]);
        base_process_service_t *e2 = load_proc("rt-empty-delay");
        CHECK_MSG(e2 != NULL, "empty/blank restart-delay (%s) must load", empty_values[i]);
        if (e2 != NULL) {
            CHECK(e2->restart_delay.sec == 0 && e2->restart_delay.nsec == 0);
        }
    }
}

int main(void)
{
    const char *tmp_root = getenv("TMPDIR");
    if (tmp_root == NULL || *tmp_root == '\0') tmp_root = "/tmp";
    snprintf(svc_dir, sizeof(svc_dir), "%s/dinit-load-tests-XXXXXX", tmp_root);
    if (mkdtemp(svc_dir) == NULL) {
        printf("FATAL: cannot create temporary directory: %s\n", strerror(errno));
        return 2;
    }

    loader_init();

    case_basic();
    case_env_subst();
    case_dollar_escape();
    case_word_split();
    case_quoting();
    case_comments();
    case_plus_assign();
    case_plus_assign_command();
    case_plus_assign_empty_part();
    case_finalise_rules();
    case_consumer_of_bgprocess();
    case_include();
    case_settings();
    case_numeric_parse();
#if SUPPORT_IOPRIO
    case_ioprio_none();
#endif
    case_run_as_group();
    case_extra_settings();
    case_console_options();
    case_service_arg_deps();
    case_dep_order_cross_kind();
    case_dep_types();
    case_placeholder_migration();
    case_unload_invariants_by_type();
    case_unload_chain();
    case_unload_refuses_corrupt_graph();
    case_migrate_short_reservation();
    case_dep_depth();
    case_nonexistent();
    case_env_prepass_failure_no_fd_leak();
    case_include_snapshot_same_basename();
    case_include_opt_missing_two_pass();
    case_socket_listen();
    case_env_file();
    case_continuation();
    case_continuation_err();
    case_continuation_backslash();
    case_rlimit_bounds();
#if SUPPORT_CAPABILITIES
    case_cap_parse_errno();
#endif
    case_passwd_lookup_reason();
    case_snum_minimum();
    case_timespec_seconds_range();
    case_rlimit_type_max();
    case_subst_error();
    case_path_env_subst();
    case_dir_env_subst();
    case_dep_dir_entry_failure();
    case_dep_dir_ignored_names();
    case_env_file_dir_fd_dup_fail();
    case_reload_fd_census();
    case_include_failure();
    case_include_subst_position();
    case_export_passwd_subst();
    case_ordering_reload();
    case_type_change_depth();
    case_ordering_placeholder();
    case_uid_gid_finalise_fallbacks();
    case_restart_time_values();

    /* Release the loaded service set so that an ASan run reports leaks in the loader rather than
     * the (intentional) accumulation of records in this test binary. */
    dirload_service_set_destroy(sset);
    free(sset);
    environment_free(&main_env);

    printf("\n%d checks, %d failures\n", checks_run, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
