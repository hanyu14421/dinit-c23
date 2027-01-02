/* SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 *
 * load-service.c - Service loading implementation.
 *
 * The service-description parser, the dependency resolver and the include stack.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <libgen.h>

#include "service/load-service.h"

#include "core/c23_ext.h"
#include "core/dinit-log.h"
#include "core/dinit-util.h"
#include "service/baseproc-sys.h"
#include "service/service.h"
#include "service/service-dir.h"
#include "service/proc-service.h"
#include "service/cgroups-state.h"
#include "env/dinit-env.h"
#include "core/dinit-iostream.h"
#include "core/file-input-stack.h"
#include "core/dinit-ll.h"
#include "daemon/options-processing.h"

/* When set, service-loading diagnostics are suppressed (see load_service_set_quiet()). */
static bool load_quiet = false;

/* Set while a *reload* is being processed. Upstream reports a reload failure from the control
 * connection ("Could not reload service <svc>: <msg>", message only, no file/line), while a fresh
 * load prints the positioned "Error in service description for '<svc>' (file <path>, line <n>)"
 * line. The loader therefore stays quiet in this mode and the plain message is kept for the
 * connection to print. */
static bool load_caller_reload = false;

void load_service_set_quiet(bool quiet)
{
    load_quiet = quiet;
}

void load_service_set_caller_reload(bool reload)
{
    load_caller_reload = reload;
}

/* Every diagnostic in this file goes through this rather than log_fmt_unknown()
 * directly, so a quiet load (dinit-check's syntax pass) can suppress them. */
#define load_log(...) do { if (!load_quiet) log_fmt_unknown(__VA_ARGS__); } while (0)

#ifndef UID_MAX
#define UID_MAX ((uid_t)-1)
#endif
#ifndef GID_MAX
#define GID_MAX ((gid_t)-1)
#endif

/* --------------------------------------------------------------------------
 * Internal helpers
 * -------------------------------------------------------------------------- */

/* Number of service-description errors reported so far. Upstream aborts loading a
 * service as soon as a description error is reported; the daemon uses this counter
 * to detect that a load saw an error even though parsing could continue. */
static unsigned load_description_errors;

/* The first error found in the service description currently being loaded. Upstream
 * aborts loading at the first error and reports it as
 * "dinit: <service>: error loading: <message>"; we do the same. */
static char *load_first_error;

/* The same message without the position wrapper. Upstream's exception keeps the two apart
 * (exc_description vs the file position it also carries), and the reload path prints only the
 * message: "Could not reload service <svc>: unknown setting: 'x'." (no file, no line). */
static char *load_first_error_plain;

/* Set when the failure did not come from a setting being rejected while the description was
 * being read. Those map to CP_RPLY_SERVICE_LOAD_ERR ("error loading service (or dependency of
 * service)"). A rejected setting -- an unparsable value, an unknown name, a failed copy while
 * applying a line -- maps to CP_RPLY_SERVICE_DESC_ERR ("error in service description"), which
 * is `false`.
 *
 * Upstream draws the same line by exception class: `service_description_exc` -> SERVICE_DESC_ERR,
 * every other `service_load_exc` -> SERVICE_LOAD_ERR. The cases that reach LOAD_ERR there are
 * not only dependencies, cycles and IO errors: `service_settings::finalise()` runs inside
 * `load_service()` *after* all lines are read and reports through a functor that throws
 * `service_load_exc` (load-service.cc: `auto report_err = [&](const char *msg){ throw
 * service_load_exc(name, msg); }`), so every post-parse check -- "'command' setting not
 * specified", "pid-file not specified for bgprocess service", "readiness notification ...
 * not supported for bgprocess", "kill-all-on-stop can only be set on scripted or internal",
 * "only a process or bgprocess service can be a log consumer", and a failed variable
 * substitution in a path -- answers SERVICE_LOAD_ERR upstream. Verified against the reference
 * build with `dinitctl start`: all of those print "error loading service (or dependency of
 * service)", while an unknown setting prints "error in service description". */
static bool load_error_external;

/* Set around the post-parse checks below so that they classify as finalise errors above.
 * Upstream raises those from finalise(), i.e. after the last line was read, which is why they
 * are service_load_exc and not service_description_exc. */
static bool in_finalise_checks;
static bool load_error_external;

/* Number of service-description errors reported so far (monotonic). Lets callers
 * distinguish "no such service" from "the description failed to load". */
unsigned load_service_description_errors(void)
{
    return load_description_errors;
}

/* Optional hook used by dinit-check to print each problem as it is found. */
static const char *current_service_name;

/* Directory of the file the current line came from, i.e. the resolve directory of the
 * topmost input frame. A relative 'env-file' is anchored to *this* directory, not to the
 * service description's (upstream: input_pos.get_resolve_fd()), so an env-file named inside
 * an '@include' fragment resolves beside that fragment. */
static int current_input_dir_fd = -1;

/* Set while a pre-load construct is being substituted: '@include' paths and the dependency
 * name settings resolve against the daemon environment (see resolve_var_service()). */
static bool subst_pre_load_phase;

static load_report_fn report_hook;
static void *report_hook_ctx;

/* C equivalent of upstream's service_load_exc: a failure that prevents the description
 * from being loaded at all, as opposed to a bad value on one line. Defined here because
 * load_reset_report_state() clears it; the reporter lives further down, next to
 * report_parse_error()/report_service_error(). */
static char *load_service_exc_msg;

/* Whether the recorded failure is "no such description". Upstream has a separate exception class
 * for it (service_not_found), whose description is the fixed string "service description not
 * found." -- the errno from the failed lookup is not part of it. The two front-ends word the
 * outcome differently ("<svc>: could not find service description." when the daemon starts the
 * service named on its command line, "Could not load service <svc>: service description not
 * found." for a client's LOADSERVICE), so the flag travels with the message. */
static bool load_exc_not_found;

/* Whether a service-level load failure happened, independent of whether its message could
 * be stored. Upstream throws service_load_exc, so the failure exists even if building the
 * exception's string throws bad_alloc; a caller still has to know that the description did
 * not load rather than that it failed to be found. */
static bool load_service_exc_seen;

void load_set_report_hook(load_report_fn fn, void *ctx)
{
    report_hook = fn;
    report_hook_ctx = ctx;
}

void load_reset_report_state(void)
{
    load_description_errors = 0;
    free(load_first_error);
    load_first_error = nullptr;
    free(load_first_error_plain);
    load_first_error_plain = nullptr;
    free(load_service_exc_msg);
    load_service_exc_msg = nullptr;
    load_service_exc_seen = false;
    load_exc_not_found = false;
    load_error_external = false;
}

DINIT_PRINTF_FMT(3, 4)
static void report_parse_error(file_pos_ref_t input_pos, const char *service_name,
        const char *fmt, ...)
{
    if (service_name == nullptr) {
        service_name = current_service_name;
    }
    load_description_errors++;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (report_hook != nullptr) {
        report_hook(service_name, nullptr, input_pos.file_name, input_pos.line_num, msg, false,
                false, report_hook_ctx);
    }

    load_error_external = false;
    if (load_first_error_plain == nullptr) {
        load_first_error_plain = strdup(msg);
    }
    if (load_first_error == nullptr) {
        /* Upstream formats description errors as
         *   Error in service description for '<svc>' (file <path>, line <n>): <msg>
         * (see log_service_load_failure() in service.h), and the daemon prints that line
         * verbatim. Keeping the same shape here means operators can grep for one pattern
         * regardless of which implementation produced the message. */
        char full[700];
        snprintf(full, sizeof(full), "Error in service description for '%s' (file %s, line %u): %s",
                service_name != nullptr ? service_name : "<unknown>",
                input_pos.file_name ? input_pos.file_name : "<unknown>", input_pos.line_num, msg);
        load_first_error = strdup(full);
    }
}

/* A failure that belongs to a setting *and* has a position. Upstream builds these with
 * service_description_exc(name, msg, details->setting_str, input_pos) -- the four-argument
 * constructor that carries the setting name -- and log_service_load_failure() renders them as
 *   Error in service description for '<svc>': setting '<setting>' (file <path>, line <n>): <msg>
 * (service.h:233). Gluing the setting name onto the front of the message instead produced a
 * different line for the same failure. */
static void report_setting_error_pos(file_pos_ref_t input_pos, const char *setting_name,
        const char *fmt, ...);

/* A failure that belongs to a *setting* but has no position: upstream raises these out of the
 * value-substitution pass (read_setting_value, includes/load-service.h:1386 onwards) with
 * service_description_exc(setting_name, ...), a constructor that leaves the position unset, and
 * log_service_load_failure() then renders them as
 *   Error in service description for '<svc>' setting '<setting>': <message>
 * with no file and no line (service.h:240). Reporting them with the directive's position and the
 * setting name glued to the front of the message produced a different string for the same
 * failure. */
static void report_setting_error(const char *setting_name, const char *fmt, ...)
{
    load_description_errors++;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (report_hook != nullptr) {
        report_hook(current_service_name, setting_name, nullptr, 0, msg, false, false,
                report_hook_ctx);
    }

    load_error_external = false;
    if (load_first_error_plain == nullptr) {
        load_first_error_plain = strdup(msg);
    }
    if (load_first_error == nullptr) {
        char full[700];
        snprintf(full, sizeof(full),
                "Error in service description for '%s' setting '%s': %s",
                current_service_name != nullptr ? current_service_name : "<unknown>",
                setting_name != nullptr ? setting_name : "<unknown>", msg);
        load_first_error = strdup(full);
    }
}

static void report_setting_error_pos(file_pos_ref_t input_pos, const char *setting_name,
        const char *fmt, ...)
{
    load_description_errors++;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (report_hook != nullptr) {
        report_hook(current_service_name, nullptr, input_pos.file_name, input_pos.line_num, msg,
                false, false, report_hook_ctx);
    }

    load_error_external = false;
    if (load_first_error_plain == nullptr) {
        load_first_error_plain = strdup(msg);
    }
    if (load_first_error == nullptr) {
        char full[800];
        snprintf(full, sizeof(full),
                "Error in service description for '%s': setting '%s' (file %s, line %u): %s",
                current_service_name != nullptr ? current_service_name : "<unknown>",
                setting_name != nullptr ? setting_name : "<unknown>",
                input_pos.file_name ? input_pos.file_name : "<unknown>",
                input_pos.line_num, msg);
        load_first_error = strdup(full);
    }
}

/* Report an allocation failure while applying one setting. This is the difference
 * between "the daemon could not read this service" and "the daemon read it as if the
 * line were not there": before this existed, every `goto cleanup` below simply
 * dropped the setting, so a `depends-on` that could not be copied turned into a
 * service that starts without its dependency -- no error, no log line, a silently
 * different service. Failing the load is the only safe answer. */
static void report_oom_in_description(file_pos_ref_t position, const char *service_name)
{
    report_parse_error(position, service_name, "out of memory");
}

/* Report a problem with a service description that is not tied to one line. Same
 * severity as report_parse_error, but the position is left empty so reporters print
 * `Service '<name>': <msg>` -- the shape upstream uses for description-level errors such
 * as an unreadable environment file or an unreadable dependency directory. */
/* Report a problem that carries no position. `comma_after_name` picks the punctuation upstream's
 * checker uses for the problems it raises from the loader itself rather than from the parser
 * ("Service 'x', <msg>" instead of "Service 'x': <msg>"). */
static void report_service_error_ex(const char *service_name, bool comma_after_name,
        const char *fmt, va_list ap)
{
    if (service_name == nullptr) {
        service_name = current_service_name;
    }
    load_description_errors++;
    char msg[512];
    vsnprintf(msg, sizeof(msg), fmt, ap);

    if (report_hook != nullptr) {
        report_hook(service_name, nullptr, "", 0, msg, false, comma_after_name,
                report_hook_ctx);
    }

    load_error_external = false;
    if (load_first_error == nullptr) {
        char full[700];
        snprintf(full, sizeof(full), "Error in service description for '%s': %s",
                service_name != nullptr ? service_name : "<unknown>", msg);
        load_first_error = strdup(full);
    }
}

DINIT_PRINTF_FMT(2, 3)
static void report_service_error(const char *service_name, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    report_service_error_ex(service_name, false, fmt, ap);
    va_end(ap);
}

DINIT_PRINTF_FMT(2, 3)
static void report_service_error_comma(const char *service_name, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    report_service_error_ex(service_name, true, fmt, ap);
    va_end(ap);
}

/* Service-level load failure, the C equivalent of upstream's service_load_exc.
 *
 * Upstream has two distinct failure classes and they are *not* interchangeable:
 * service_description_exc carries a file/line position and is reported as
 * "Error in service description for '<svc>' (file ..., line ...)"; service_load_exc
 * carries no position and is reported as "Unable to load service '<svc>': <msg>" by
 * dinit-check, or "<svc>: error loading: <msg>" by the daemon. A description that
 * cannot be read at all is the latter: there is no single line to blame.
 *
 * Only the first message is kept, matching the exception that propagates first.
 *
 * No service name is taken here on purpose: every caller already knows which service
 * it was loading and prints "Unable to load service '<name>': <msg>" itself (see
 * dinit-check.c and dinit.c). An extra parameter would only be assigned and dropped --
 * which is exactly what the analyzer's dead-store warning was pointing at. */
DINIT_PRINTF_FMT(1, 2)
static void report_service_load_exc(const char *fmt, ...)
{
    load_description_errors++;
    load_service_exc_seen = true;
    load_error_external = false;

    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (load_service_exc_msg == nullptr) {
        load_service_exc_msg = strdup(msg);
    }
}

/* A service-level load failure raised outside the line parser, with no position: the message is
 * kept in both slots so that the daemon prints "Could not load service <svc>: <msg>" and
 * dinit-check prints "Unable to load service '<svc>': <msg>", and the failure classifies as
 * SERVICE_LOAD_ERR like every non-description exception upstream. */
static bool report_service_load_failure(const char *msg)
{
    if (load_first_error == nullptr) {
        load_first_error = strdup(msg);
    }
    if (load_first_error_plain == nullptr) {
        load_first_error_plain = strdup(msg);
    }
    load_description_errors++;
    load_error_external = true;
    load_service_exc_seen = true;
    return false;
}

DINIT_PRINTF_FMT(1, 2)
static bool report_service_load_failuref(const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    return report_service_load_failure(msg);
}

/* A service-level failure that upstream raises from inside the line parser and that *does*
 * carry a position (a malformed line continuation): one exception, but the two front-ends
 * render it differently. dinit-check prints "Unable to load service '<svc>': <text>" because
 * its top-level catch uses the description text only; the daemon prints
 * "Error in service description for '<svc>' (file <path>, line <n>): <text>". So the plain
 * text goes into the service-level slot, the positioned form into load_first_error, and the
 * report hook is not called: that hook is dinit-check's per-setting printer, and calling it
 * would add a second, differently formatted line for the same failure.
 */
DINIT_PRINTF_FMT(2, 3)
static void report_description_exc_at(file_pos_ref_t input_pos, const char *fmt, ...)
{
    const char *service_name = current_service_name;
    load_description_errors++;
    load_service_exc_seen = true;
    load_error_external = false;

    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (load_service_exc_msg == nullptr) {
        load_service_exc_msg = strdup(msg);
    }
    if (load_first_error == nullptr) {
        char full[700];
        size_t file_len = input_pos.file_name != nullptr ? strlen(input_pos.file_name) : 0;
        /* One extra '\n' of slack for the snprintf return value. */
        if (file_len + sizeof(msg) + 96 < sizeof(full)) {
            snprintf(full, sizeof(full),
                    "Error in service description for '%s' (file %s, line %u): %s",
                    service_name != nullptr ? service_name : "<unknown>",
                    input_pos.file_name != nullptr ? input_pos.file_name : "<unknown>",
                    input_pos.line_num, msg);
            load_first_error = strdup(full);
        }
    }
}

/* Drop the service-level failure recorded by a load that ran *inside* this one (a failed
 * dependency). The message belongs to the dependency's own load attempt: the daemon has no
 * caller waiting to print it (the positioned line was logged where it happened), and leaving
 * it here made the dependent's failure print the dependency's message instead of its own
 * ("boot: error loading: end-of-file follows backslash ..." for a failure whose real cause is
 * "couldn't load dependency 'x'"). */
static void clear_nested_service_exc(void)
{
    free(load_service_exc_msg);
    load_service_exc_msg = nullptr;
    load_service_exc_seen = false;
    load_exc_not_found = false;
}

/* Read the recorded failure message without taking ownership. The control connection needs it to
 * log the failure the way upstream's control.cc does, which happens after the load returned. */
const char *load_service_peek_exc_msg(void)
{
    return load_service_exc_msg;
}

bool load_service_last_error_not_found(void)
{
    return load_exc_not_found;
}

const char *load_service_peek_plain_error(void)
{
    return load_first_error_plain != nullptr ? load_first_error_plain : load_service_exc_msg;
}

/* Hand the service-level failure message (if any) to the caller, transferring ownership.
 * Returns NULL when the description failed only at the setting level. */
char *load_service_take_exc_msg(void)
{
    char *r = load_service_exc_msg;
    load_service_exc_msg = nullptr;
    return r;
}

/* Whether the description just loaded failed at the service level (upstream
 * service_load_exc). Remains true after load_service_take_exc_msg(), so a caller can tell
 * "the message was lost" apart from "no service-level failure happened". Cleared by
 * load_reset_report_state(). */
bool load_service_exc_was_seen(void)
{
    return load_service_exc_seen;
}

/* Take (and clear) the first error message recorded for the description just loaded. */
static char *take_load_first_error(void)
{
    char *r = load_first_error;
    load_first_error = nullptr;
    return r;
}

bool load_service_last_error_external(void)
{
    return load_error_external;
}

/* --------------------------------------------------------------------------
 * File position references
 * -------------------------------------------------------------------------- */

void file_pos_ref_init(file_pos_ref_t *fpr, const char *file_name, unsigned line_num)
{
    fpr->file_name = file_name;
    fpr->line_num = line_num;
    fpr->resolve_dir_fd = -1;
}

/* --------------------------------------------------------------------------
 * Service load error
 * -------------------------------------------------------------------------- */

void service_load_error_init(service_load_error_t *err, const char *service_name,
        const char *source, int line, service_load_error_type_t type)
{
    err->service_name = service_name ? strdup(service_name) : nullptr;
    err->source = source;
    err->line = line;
    err->type = type;
}

void service_load_error_free(service_load_error_t *err)
{
    free(err->service_name);
    err->service_name = nullptr;
    err->source = nullptr;
    err->line = 0;
    err->type = SERVICE_LOAD_ERROR_GENERIC;
}

/* --------------------------------------------------------------------------
 * Setting part position helpers
 * -------------------------------------------------------------------------- */

static setting_part_position_t *part_position_new(unsigned start, unsigned end)
{
    setting_part_position_t *p = (setting_part_position_t *)malloc(sizeof(setting_part_position_t));
    if (p == nullptr) return nullptr;
    p->start = start;
    p->end = end;
    p->next = nullptr;
    return p;
}

static void part_positions_clear(setting_part_position_t **list)
{
    if (list == nullptr) return;
    while (*list != nullptr) {
        setting_part_position_t *p = *list;
        *list = p->next;
        free(p);
    }
}

/* RAII destructors for the loader's two compound local types. Together with
 * _cleanup_free_ from <core/c23_ext.h>, these let every OOM / early-return path
 * simply `return` instead of threading a `goto cleanup` ladder through the
 * parser. */
c23_always_inline void c23_part_positions_cleanup(void *p)
{
    part_positions_clear((setting_part_position_t **)p);
}
#define _cleanup_part_positions_ c23_cleanup(c23_part_positions_cleanup) __attribute__((unused))

/* --------------------------------------------------------------------------
 * read_config_name
 * -------------------------------------------------------------------------- */

/* Character class upstream gets from the classic locale's ctype<char> facet, used to accept a name
 * character: anything that is not control, space or punctuation. Bytes >= 0x80 belong to no class
 * in that facet, so they count as name characters -- which is what lets a UTF-8 environment
 * variable name be referenced from a service description. Using isalpha()/isalnum() here instead
 * would stop the name at the first non-ASCII byte and silently turn the rest into literal text
 * (`$café` became the variable `caf` followed by "é"). */
static bool setting_name_char(unsigned char c)
{
    if (c >= 0x80) return true;                    /* no class in the classic facet */
    if (c <= 0x20 || c == 0x7f) return false;      /* control, space */
    const char *punct = "!\"#$%&'()*+,-./:;<=>?@[\\]^`{|}~";
    for (const char *p = punct; *p != '\0'; p++) {
        if ((unsigned char)*p == c) return false;
    }
    return true;
}

static bool setting_name_digit(unsigned char c) { return c >= '0' && c <= '9'; }

char *read_config_name(char **i, const char *end, bool env_name, bool *num)
{
    char *start = *i;
    *num = false;

    /* For environment lookups, integers are valid names (particularly for argument) */
    if (env_name && *i != end && setting_name_digit((unsigned char)**i)) {
        while (*i != end && setting_name_digit((unsigned char)**i)) (*i)++;
        *num = true;
        return strndup(start, (size_t)(*i - start));
    }

    /* Don't allow an empty name, nor a leading digit, '-', or '.' */
    if (*i == end || **i == '-' || **i == '.' || setting_name_digit((unsigned char)**i)) {
        return nullptr;
    }

    /* Inside a name, allow '-' and '.' (but not for an environment name, which may not contain
     * them), '_', and any non-control, non-space, non-punctuation character. */
    while (*i != end && (((**i == '-' || **i == '.') && !env_name) || **i == '_'
            || setting_name_char((unsigned char)**i))) {
        (*i)++;
    }
    return strndup(start, (size_t)(*i - start));
}

/* --------------------------------------------------------------------------
 * read_setting_value
 * -------------------------------------------------------------------------- */

/* Append a [start,end) part range to the end of the list, preserving order. `*tail` must point
 * at the last node of `*head` (or be NULL when the list is empty); it is advanced to the new last
 * node. Passing the tail in makes one value with N parts O(N): searching for the tail on every
 * append made it O(N^2), which a long command line pays for at load time (and in dinit-check).
 *
 * A dropped part position silently drops an argument from the built command, so the failure
 * has to reach the parser instead of being swallowed here. */
static bool part_positions_append(setting_part_position_t **head,
        setting_part_position_t **tail, unsigned start, unsigned end)
{
    setting_part_position_t *p = part_position_new(start, end);
    if (p == nullptr) return false;
    if (*tail != nullptr) {
        (*tail)->next = p;
    }
    else {
        *head = p;
    }
    *tail = p;
    return true;
}

/* Last node of a part-position list (NULL when empty), for handing to part_positions_append(). */
static setting_part_position_t *part_positions_tail(setting_part_position_t *head)
{
    if (head == nullptr) return nullptr;
    while (head->next != nullptr) head = head->next;
    return head;
}

/* Append one line's part positions to an existing list, shifted by `offset`.
 *
 * `+=` builds one longer value out of several lines, and the part positions of the new
 * line are relative to that line only. Appending them unshifted would make the second
 * line's arguments point into the first line's text -- which is how `command += b` ended
 * up reporting "executable 'b' is not an absolute path" instead of appending to
 * `/bin/echo a`. */
static bool part_positions_append_shifted(setting_part_position_t **head,
        const setting_part_position_t *src, unsigned offset)
{
    /* The destination tail is found once, not once per appended node: appending a line's
     * positions to a long existing list is then linear in both lists together. */
    setting_part_position_t *tail = (head != nullptr) ? part_positions_tail(*head) : nullptr;
    for (const setting_part_position_t *p = src; p != nullptr; p = p->next) {
        if (!part_positions_append(head, &tail, p->start + offset, p->end + offset)) return false;
    }
    return true;
}


/*
 * Read a setting value.
 *
 * The whole value (which may span continuation lines and
 * contain comments) is consumed into setting_val with whitespace collapsed to single
 * spaces, quoting and backslash escapes are resolved, and part_positions (when given)
 * receives the [start,end) range of every whitespace-separated part.
 *
 * `delimiter` is only used to separate values on plus-assignment ("next = ..." appends).
 */
/* Report an allocation failure and produce the false return value in one
 * expression, so each OOM site is a plain `return` rather than a `goto oom`. */
static bool read_setting_value_oom(file_pos_ref_t input_pos)
{
    report_parse_error(input_pos, nullptr, "out of memory");
    return false;
}

bool read_setting_value(ha_string_t *setting_val, setting_op_t operation, file_pos_ref_t input_pos,
        char **i, const char *end, setting_part_position_t **part_positions, char delimiter)
{
    unsigned line_num = input_pos.line_num;

    *i = skip_ws_ln(*i, end, &line_num);

    if (operation == SO_PLUSASSIGN) {
        /* Keep appended values separated; for comma-separated settings it matters. */
        if (setting_val->str_len != 0
                && !ha_string_append_char(setting_val, delimiter)) {
            report_parse_error(input_pos, nullptr, "out of memory");
            return false;
        }
    }
    else {
        ha_string_clear(setting_val);
        part_positions_clear(part_positions);
    }

    bool new_part = true;
    unsigned part_start = 0;
    /* Tail of the list being built. On '+=' the caller's list may already hold parts (upstream
     * appends without clearing), so start from its real last node. */
    setting_part_position_t *parts_tail = (part_positions != nullptr)
            ? part_positions_tail(*part_positions) : nullptr;

    while (*i != end) {
        char c = **i;

        if (c == '"') {
            if (new_part) {
                part_start = (unsigned)setting_val->str_len;
                new_part = false;
            }
            (*i)++;
            while (*i != end) {
                c = **i;
                if (c == '"') break;
                if (c == '\\') {
                    (*i)++;
                    if (*i == end) break;
                    c = **i;
                }
                if (!ha_string_append_char(setting_val, c)) return read_setting_value_oom(input_pos);
                (*i)++;
            }
            if (*i == end) {
                report_parse_error(input_pos, nullptr, "unterminated quoted string");
                input_pos.line_num = line_num;
                return false;
            }
        }
        else if (c == '\\') {
            if (new_part) {
                part_start = (unsigned)setting_val->str_len;
                new_part = false;
            }
            (*i)++;
            if (*i == end) break;
            if (!ha_string_append_char(setting_val, **i)) return read_setting_value_oom(input_pos);
        }
        else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            if (!new_part && part_positions != nullptr) {
                if (!part_positions_append(part_positions, &parts_tail, part_start,
                            (unsigned)setting_val->str_len)) {
                    return read_setting_value_oom(input_pos);
                }
                new_part = true;
            }
            *i = skip_comment(*i, end, &line_num);
            if (*i == end) break;
            if (!ha_string_append_char(setting_val, ' ')) return read_setting_value_oom(input_pos);
            continue;
        }
        else if (c == '#') {
            /* Require whitespace before a comment, to reduce accidental comments. */
            report_parse_error(input_pos, nullptr,
                    "hashmark (`#') comment must be separated from setting value by whitespace");
            input_pos.line_num = line_num;
            return false;
        }
        else {
            if (new_part) {
                part_start = (unsigned)setting_val->str_len;
                new_part = false;
            }
            if (!ha_string_append_char(setting_val, c)) return read_setting_value_oom(input_pos);
        }
        (*i)++;
    }

    if (!new_part && part_positions != nullptr) {
        if (!part_positions_append(part_positions, &parts_tail, part_start,
                    (unsigned)setting_val->str_len)) {
            return read_setting_value_oom(input_pos);
        }
    }

    input_pos.line_num = line_num;
    return true;
}

/* --------------------------------------------------------------------------
 * ioprio encoding (mirrors <linux/ioprio.h>, which not every toolchain ships)
 * -------------------------------------------------------------------------- */

#ifndef IOPRIO_PRIO_VALUE
#define IOPRIO_CLASS_RT   1
#define IOPRIO_CLASS_BE   2
#define IOPRIO_CLASS_IDLE 3
#define IOPRIO_PRIO_VALUE(class, data) (((class) << 13) | (data))
#endif

/* --------------------------------------------------------------------------
 * fill_environment_userinfo
 * -------------------------------------------------------------------------- */

/* Why a passwd lookup failed. A zero lookup_errno means the id is simply not in the database;
 * anything else is a failure to read it. Kept separate from the logging call so that both
 * branches can be exercised without having to make libc fail in a particular way. */
const char *passwd_lookup_error_reason(int lookup_errno)
{
    return lookup_errno == 0 ? "does not exist in system database"
            : "error accessing user database";
}

bool fill_environment_userinfo(uid_t uid, const char *service_name, environment_t *env)
{
    if (uid == (uid_t)-1) {
        uid = geteuid();
    }

    errno = 0;
    struct passwd *pw = getpwuid(uid);
    if (pw == nullptr) {
        /* A zero errno means the id is simply not in the database; anything else means the lookup
         * itself failed (I/O, a bad database, an allocation inside libc). Both abort the load, but
         * reporting a database failure as "no such user" sends the reader to fix a service
         * description that is fine, and the wording matches the namesake path above, which has
         * made this distinction all along. */
        int lookup_err = errno;
        /* Upstream throws service_load_exc from here (includes/load-service.h:694-703) with
         * "user id '<digits>' does not exist in system database" or "error accessing user
         * database: <strerror>", so the front-ends print it as a load failure ("Unable to load
         * service '<svc>': <msg>" / "<svc>: error loading: <msg>"), not as a description error
         * with a "Service 'x':" prefix. */
        if (lookup_err == 0) {
            report_service_load_failuref("user id '%u' does not exist in system database",
                    (unsigned)uid);
        }
        else {
            report_service_load_failuref("error accessing user database: %s",
                    strerror(lookup_err));
        }
        (void)service_name;
        return false;
    }

    /* 'name=value' is allocated to fit: a home directory or shell path has no length limit
     * worth hard-coding, and a truncated HOME would silently point the service at the wrong
     * directory. An allocation failure at any point is reported to the caller: a service that
     * exports USER but not HOME (or the reverse) would run differently from its description,
     * so the load fails instead of applying a partial set. */
    bool ok = true;
    if (!environment_set_var_join(env, "USER", pw->pw_name)) ok = false;
    if (!environment_set_var_join(env, "LOGNAME", pw->pw_name)) ok = false;
    if (!environment_set_var_join(env, "HOME", pw->pw_dir)) ok = false;
    if (!environment_set_var_join(env, "SHELL", pw->pw_shell)) ok = false;
    /* UID/GID are non-standard but useful, and are exported by upstream. */
    char buf[48];
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)pw->pw_uid);
    if (!environment_set_var_join(env, "UID", buf)) ok = false;
    snprintf(buf, sizeof(buf), "%lu", (unsigned long)pw->pw_gid);
    if (!environment_set_var_join(env, "GID", buf)) ok = false;

    if (!ok) {
        load_log(DLOG_ERROR, "Service '%s': out of memory exporting passwd variables",
                service_name);
        load_description_errors++;
        load_error_external = false;
    }
    return ok;
}

/* --------------------------------------------------------------------------
 * Numeric / permission / timespec parsing
 * -------------------------------------------------------------------------- */

/* strtoull(s, &end, 0) semantics: optional whitespace, optional sign, then decimal, 0x hex
 * or leading-zero octal, and the whole string must be consumed. A sign is accepted and
 * negated -- callers that care compare against a range afterwards ("-1" for a uid is a
 * huge unsigned value, so it lands in the range error).
 *
 * Base 0 rather than base 10 matters: `stop-timeout = 010` is 8 seconds upstream and
 * would be 10 here, and `nice = 0x10` is 16 there and an error here. Diverging on
 * that silently is worse than the few lines it takes to match. */
static unsigned long long parse_uint_internal(const char *s, const char *end, bool *ok,
        bool *overflow)
{
    *ok = false;
    if (overflow != nullptr) *overflow = false;
    unsigned long long v = 0;
    bool neg = false;
    while (s != end && isspace((unsigned char)*s)) s++;
    if (s == end) return 0;
    if (*s == '+' || *s == '-') {
        neg = (*s == '-');
        s++;
    }
    if (s == end) return 0;

    int base = 10;
    if (*s == '0' && (end - s) > 1) {
        if ((s[1] == 'x' || s[1] == 'X') && (end - s) > 2) {
            base = 16;
            s += 2;
        }
        else {
            base = 8;
            s += 1; /* a single leading 0 is just zero; "00" and up are octal */
        }
    }

    bool any = false;
    while (s != end && !isspace((unsigned char)*s)) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else return 0;
        if (d >= base) return 0;
        if (v > (ULLONG_MAX - (unsigned)d) / (unsigned)base) {
            /* "Out of range" and "not a number" get different messages, so the
             * two cases must stay distinguishable here. */
            if (overflow != nullptr) *overflow = true;
            return 0;
        }
        v = v * (unsigned)base + (unsigned)d;
        any = true;
        s++;
    }
    if (!any) return 0;
    /* The conversion has to consume the whole value. Leading space is skipped above because the
     * standard conversion skips it too, but trailing space is not part of the number: upstream
     * checks `ind != param.length()` after std::stoull/std::stoll, so a value that arrives with a
     * trailing space (a quoted "5 ", for instance) is a description error there and must be one
     * here as well. Accepting it made this parser the more permissive of the two. */
    if (s != end) return 0;
    if (neg) v = (unsigned long long)0 - v;
    *ok = true;
    return v;
}

uid_t parse_uid_param(file_pos_ref_t input_pos, const char *param, const char *service_name,
        const char *setting_name, gid_t *group_p)
{
    if (group_p != nullptr) *group_p = (gid_t)-1;
    if (setting_name == nullptr) setting_name = "run-as";

    const char *p = param;
    while (*p == ' ' || *p == '\t') p++;
    /* No early return for an empty value: upstream's stoull("") throws
     * invalid_argument, which drops through to the user database lookup, so
     * `run-as = ` reports `specified user "" does not exist in system database.`
     * Rejecting it as a malformed number instead sent readers looking at the
     * numeric validation for a problem that was never there. */

    /* Upstream tries the numeric form first, so that a user who happens to have a numeric
     * name does not shadow the plain id. A value that merely STARTS with a digit but has
     * trailing junk ("9notanumber") is a malformed id, not a user name -- the 9 is
     * consumed and then the leftover characters rejected. Only a value
     * with no numeric prefix at all is looked up in the user database. */
    bool looks_numeric = isdigit((unsigned char)*p)
            || ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1]));
    if (looks_numeric) {
        bool ok = false;
        bool overflow = false;
        unsigned long long v = parse_uint_internal(p, p + strlen(p), &ok, &overflow);
        if (ok && v <= (unsigned long long)UID_MAX) {
            return (uid_t)v;
        }
        /* A number too large for the type raises a range error whose message carries no
         * "<setting>: " prefix; a number that fits but is beyond uid_t is reported with
         * the prefix. Both are reproduced. */
        if (overflow) {
            report_parse_error(input_pos, service_name,
                    "specified user id contains invalid numeric characters or is outside "
                    "allowed range.");
        }
        else {
            report_parse_error(input_pos, service_name,
                    "%s: specified user id contains invalid numeric characters or is outside "
                    "allowed range.", setting_name);
        }
        return (uid_t)-1;
    }

    errno = 0;
    struct passwd *pw = getpwnam(p);
    if (pw == nullptr) {
        if (errno == 0) {
            report_parse_error(input_pos, service_name,
                    "%s: specified user \"%s\" does not exist in system database.",
                    setting_name, p);
        }
        else {
            report_parse_error(input_pos, service_name,
                    "error accessing user database: %s", strerror(errno));
        }
        return (uid_t)-1;
    }
    if (group_p != nullptr) *group_p = pw->pw_gid;
    return pw->pw_uid;
}

gid_t parse_gid_param(file_pos_ref_t input_pos, const char *param, const char *service_name,
        const char *setting_name)
{
    if (setting_name == nullptr) setting_name = "run-as";
    const char *p = param;
    while (*p == ' ' || *p == '\t') p++;
    /* Same shape as parse_uid_param: an empty value is not a malformed number, it is a
     * group name that the group database does not know. */

    bool looks_numeric = isdigit((unsigned char)*p)
            || ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1]));
    if (looks_numeric) {
        bool ok = false;
        bool overflow = false;
        unsigned long long v = parse_uint_internal(p, p + strlen(p), &ok, &overflow);
        if (ok && v <= (unsigned long long)GID_MAX) {
            return (gid_t)v;
        }
        report_parse_error(input_pos, service_name,
                "%s: specified group id contains invalid numeric characters or is outside "
                "allowed range.", setting_name);
        return (gid_t)-1;
    }

    errno = 0;
    struct group *gr = getgrnam(p);
    if (gr == nullptr) {
        if (errno == 0) {
            report_parse_error(input_pos, service_name,
                    "%s: specified group \"%s\" does not exist in system database.",
                    setting_name, p);
        }
        else {
            report_parse_error(input_pos, service_name,
                    "error accessing group database: %s", strerror(errno));
        }
        return (gid_t)-1;
    }
    return gr->gr_gid;
}

int parse_perms(file_pos_ref_t input_pos, const char *paramval, [[maybe_unused]] const char *service_name,
        const char *setting_name)
{
    if (setting_name == nullptr) setting_name = "permissions";

    /* Base 8, no "0" prefix needed, whitespace and a
     * sign accepted, and anything beyond int range rejected. The value range is not
     * restricted to 07777 -- "076666" is accepted and then masked by the mode the
     * kernel applies -- so it is not restricted here either; rejecting a value the daemon
     * accepts would make dinit-check refuse a working service file. */
    const char *p = paramval;
    while (*p == ' ' || *p == '\t') p++;
    char *endptr = nullptr;
    errno = 0;
    long v = strtol(p, &endptr, 8);
    if (endptr == p || *endptr != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX) {
        /* Upstream prints only the setting name here because the message it passes has no
         * format specifier (a bug in the message, not in the check); the setting name is
         * kept, the missing explanation is added. */
        report_setting_error_pos(input_pos, setting_name,
                "badly-formed or out-of-range numeric value");
        return -1;
    }
    return (int)v;
}

/* The largest value `struct timespec.tv_sec` can hold, as a long long.
 *
 * Computed from the type, never by converting a value that might not fit: a 64-bit (or wider)
 * time_t cannot exceed LLONG_MAX here because the parser's accumulator is a long long, and a
 * narrower signed one is 2^(bits-1) - 1. */
static long long timespec_sec_max(void)
{
    if ((time_t)-1 > (time_t)0) {
        /* Unsigned time_t: its maximum is at or above LLONG_MAX, which the accumulator cannot pass. */
        return LLONG_MAX;
    }
    if (sizeof(time_t) >= sizeof(long long)) {
        return LLONG_MAX;
    }
    unsigned bits = (unsigned)sizeof(time_t) * 8u;
    return (long long)(((unsigned long long)1 << (bits - 1u)) - 1u);
}

void parse_timespec(file_pos_ref_t input_pos, const char *paramval, const char *servicename,
        const char *paramname, struct timespec *ts)
{
    ts->tv_sec = 0;
    ts->tv_nsec = 0;

    const char *p = paramval;
    while (*p == ' ' || *p == '\t') p++;
    /* An empty value is 0, exactly as upstream reads it: for stop-/start-timeout that means
     * "no timer, wait indefinitely", for restart-limit-interval "no limit" and for
     * restart-delay "restart at once". This port used to refuse it to keep a truncated line
     * from silently disabling throttling; the refusal was a divergence in what the language
     * accepts, so the value is read the way upstream reads it and the settings are simply
     * taken as written. */
    if (*p == '\0') return;

    /* Digit by digit rather than strtoull, because the accepted inputs differ:
     * upstream also takes ',' as the decimal separator, rejects a leading '+'
     * or '-', and caps the seconds at INT64_MAX/10 instead of wrapping. */
    const long long max_secs = LLONG_MAX / 10;
    long long isec = 0;

    while (*p != '\0' && *p != '.' && *p != ',') {
        if (*p < '0' || *p > '9') {
            report_parse_error(input_pos, servicename, "bad value for %s", paramname);
            return;
        }
        /* Reject only what actually would not fit: the previous digit count equal to
         * LLONG_MAX/10 still admits a last digit up to LLONG_MAX % 10. Comparing the prefix
         * alone rejected 9223372036854775800..9223372036854775807 as "too large". */
        if (isec > max_secs || (isec == max_secs && (*p - '0') > (int)(LLONG_MAX % 10))) {
            report_parse_error(input_pos, servicename, "too-large value for %s", paramname);
            return;
        }
        isec = isec * 10 + (*p - '0');
        p++;
    }

    long insec = 0;
    if (*p == '.' || *p == ',') {
        p++;
        long insec_m = 100000000; /* 10^8 */
        while (*p != '\0') {
            if (*p < '0' || *p > '9') {
                report_parse_error(input_pos, servicename, "bad value for %s", paramname);
                return;
            }
            insec += (*p - '0') * insec_m;
            insec_m /= 10; /* past the ninth digit the multiplier is 0 */
            p++;
        }
    }

    /* The digit loop above is bounded by the width of long long, but the destination is
     * `struct timespec.tv_sec`, whose type is time_t: on an ABI with 32-bit time_t a value that
     * passes the loop is still unrepresentable here, and the conversion would silently wrap the
     * configured timeout. So the accepted range is the destination's range -- what upstream
     * derives with decltype(ts.tv_sec) -- and it is compared before any conversion, because
     * converting an out-of-range value to time_t is exactly the implementation-defined step this
     * port refuses to depend on (see the LLONG_MIN handling in parse_snum_param). */
    if (isec > timespec_sec_max()) {
        report_parse_error(input_pos, servicename, "too-large value for %s", paramname);
        return;
    }

    ts->tv_sec = (time_t)isec;
    ts->tv_nsec = insec;
}

unsigned long long parse_unum_param(file_pos_ref_t input_pos, const char *param,
        const char *service_name, unsigned long long max)
{
    bool ok = false;
    bool overflow = false;
    unsigned long long v = parse_uint_internal(param, param + strlen(param), &ok, &overflow);
    /* One message for both "not a number" and "out of range" -- upstream has a single
     * throw for the two, and the value is not echoed back. */
    if (!ok || v > max) {
        report_parse_error(input_pos, service_name,
                "specified value contains invalid numeric characters or is outside allowed range.");
        return 0;
    }
    return v;
}

long long parse_snum_param(file_pos_ref_t input_pos, const char *param, const char *service_name,
        long long min, long long max)
{
    bool neg = false;
    const char *s = param;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') {
        neg = true;
        s++;
        /* Upstream converts the whole signed value with std::stoll, which accepts one sign and
         * then digits: "-+1" and "- 1" convert nothing and are rejected. Stripping the minus here
         * and handing the rest to the unsigned parser would accept both, so the remainder has to
         * start with a digit before that call. */
        if (!isdigit((unsigned char)*s)) {
            report_parse_error(input_pos, service_name,
                    "specified value contains invalid numeric characters or is outside allowed range.");
            return 0;
        }
    }
    bool ok = false;
    bool overflow = false;
    unsigned long long uv = parse_uint_internal(s, s + strlen(s), &ok, &overflow);
    if (!ok) {
        report_parse_error(input_pos, service_name,
                "specified value contains invalid numeric characters or is outside allowed range.");
        return 0;
    }
    long long v;
    if (neg) {
        /* -LLONG_MIN has no signed representation, so the magnitude is compared and assigned in
         * unsigned terms and the minimum is recognised explicitly. Computing `(long long)(0 - uv)`
         * -- the earlier form -- converts an out-of-range unsigned value to signed, which C leaves
         * implementation-defined; it happens to give LLONG_MIN on two's-complement targets, and
         * "happens to" is not a contract this port keeps. */
        const unsigned long long min_magnitude = (unsigned long long)LLONG_MAX + 1;
        if (uv > min_magnitude) {
            report_parse_error(input_pos, service_name,
                    "specified value contains invalid numeric characters or is outside allowed range.");
            return 0;
        }
        v = (uv == min_magnitude) ? LLONG_MIN : -(long long)uv;
    }
    else {
        if (uv > (unsigned long long)LLONG_MAX) {
            report_parse_error(input_pos, service_name,
                    "specified value contains invalid numeric characters or is outside allowed range.");
            return 0;
        }
        v = (long long)uv;
    }
    if (v < min || v > max) {
        report_parse_error(input_pos, service_name,
                "specified value contains invalid numeric characters or is outside allowed range.");
        return 0;
    }
    return v;
}

/* --------------------------------------------------------------------------
 * Resource limits
 * -------------------------------------------------------------------------- */

service_rlimits_t *find_rlimits(dinit_vector_t *all_rlimits, int resource_id)
{
    for (size_t i = 0; i < all_rlimits->count; i++) {
        service_rlimits_t *rl = (service_rlimits_t *)dvec_get(all_rlimits, i);
        if (rl->resource_id == resource_id) return rl;
    }
    service_rlimits_t *new_rl = (service_rlimits_t *)dvec_push_back(all_rlimits);
    if (new_rl == nullptr) return nullptr;
    service_rlimits_init(new_rl, resource_id);
    return new_rl;
}

/* The largest value a numeric resource limit may name: the maximum representable rlim_t.
 *
 * Comparing against RLIM_INFINITY instead -- the earlier form -- conflates two different things:
 * the sentinel that means "unlimited" and the type's upper bound. They are equal on the ABIs we
 * build for, so nothing is
 * observable here, but on an ABI where the sentinel sits below the maximum, the numeric form would
 * reject values the unlimited form accepts. Derived from the type, not from the sentinel.
 */
static unsigned long long rlimit_max_value(void)
{
    if ((rlim_t)-1 > (rlim_t)0) {
        /* Unsigned rlim_t (what Linux uses): (rlim_t)-1 is already the maximum. */
        return (unsigned long long)(rlim_t)-1;
    }
    /* Signed rlim_t: maximum is 2^(bits-1) - 1. Computed in unsigned long long, whose width is at
     * least that of rlim_t, so the shift itself is defined. */
    unsigned long long bits = (unsigned long long)sizeof(rlim_t) * 8u;
    return ((unsigned long long)1 << (bits - 1u)) - 1u;
}

void parse_rlimit(const char *line, file_pos_ref_t input_pos, const char *service_name,
        const char *param_name, service_rlimits_t *rlimit)
{
    if (line == nullptr || line[0] == '\0') {
        report_parse_error(input_pos, service_name, "%s: bad value.", param_name);
        return;
    }

    rlimit->hard_set = false;
    rlimit->soft_set = false;

    const char *index = line;
    if (index[0] != ':') {
        rlimit->soft_set = true;
        if (index[0] == '-') {
            rlimit->limits.rlim_cur = RLIM_INFINITY;
            index = line + 1;
        }
        else {
            char *nindex;
            errno = 0;
            unsigned long long limit = strtoull(index, &nindex, 0);
            if (errno == ERANGE || limit > rlimit_max_value()) {
                report_parse_error(input_pos, service_name, "%s: too-large value.", param_name);
                return;
            }
            if (nindex == index) {
                report_parse_error(input_pos, service_name, "%s: bad value.", param_name);
                return;
            }
            index = nindex;
            rlimit->limits.rlim_cur = (rlim_t)limit;
        }

        if (*index == '\0') {
            rlimit->hard_set = true;
            rlimit->limits.rlim_max = rlimit->limits.rlim_cur;
            return;
        }

        if (*index != ':') {
            report_parse_error(input_pos, service_name, "%s: bad value.", param_name);
            return;
        }
    }

    index++;
    if (*index == '\0') return;

    rlimit->hard_set = true;

    if (*index == '-') {
        rlimit->limits.rlim_max = RLIM_INFINITY;
        if (index[1] != '\0') {
            report_parse_error(input_pos, service_name, "%s: bad value.", param_name);
            return;
        }
    }
    else {
        const char *hard_start = index;
        char *nindex;
        errno = 0;
        unsigned long long limit = strtoull(hard_start, &nindex, 0);
        if (errno == ERANGE || limit > rlimit_max_value()) {
            report_parse_error(input_pos, service_name, "%s: too-large value.", param_name);
            return;
        }
        if (nindex == hard_start) {
            report_parse_error(input_pos, service_name, "%s: bad value.", param_name);
            return;
        }
        /* A numeric prefix is not a limit: "10:20junk" used to parse as soft 10, hard 20,
         * silently discarding the suffix. Only the end of the string may follow the digits. */
        if (*nindex != '\0') {
            report_parse_error(input_pos, service_name, "%s: bad value.", param_name);
            return;
        }
        rlimit->limits.rlim_max = (rlim_t)limit;
    }
}

/* --------------------------------------------------------------------------
 * file_input_stack implementation
 * -------------------------------------------------------------------------- */

void file_input_stack_init(file_input_stack_t *s)
{
    s->top = nullptr;
    ha_string_init(&s->line);
    s->stopped_early = false;
    s->stopped_for_memory = false;
    s->stopped_errno = 0;
}

/* Record why a frame stopped: allocation failure in the line buffer, or a read error.
 * The first cause wins; the frame is about to be freed, so nothing else can report it. */
static void file_input_note_stop(file_input_stack_t *s, const dio_istream_t *stream)
{
    if (s->stopped_early) return;
    s->stopped_early = true;
    if (stream->string_failed) {
        s->stopped_for_memory = true;
    }
    else {
        s->stopped_errno = stream->io_error != 0 ? stream->io_error : EIO;
    }
}

bool file_input_stack_push(file_input_stack_t *s, const char *file_name,
        dio_istream_t *stream, int resolve_dir_fd)
{
    file_input_frame_t *f = (file_input_frame_t *)malloc(sizeof(file_input_frame_t));
    if (f == nullptr) return false;
    f->file_name = strdup(file_name);
    if (f->file_name == nullptr) {
        free(f);
        return false;
    }
    f->stream = *stream;
    f->resolve_dir_fd = resolve_dir_fd;
    f->line_num = 0;
    f->next = s->top;
    s->top = f;
    dio_istream_init(stream);
    return true;
}

const char *file_input_stack_current_file_name(const file_input_stack_t *s)
{
    return s->top ? s->top->file_name : nullptr;
}

unsigned file_input_stack_current_line(const file_input_stack_t *s)
{
    return s->top ? s->top->line_num : 0;
}

int file_input_stack_current_resolve_dir(const file_input_stack_t *s)
{
    return s->top ? s->top->resolve_dir_fd : -1;
}

bool file_input_stack_getline(file_input_stack_t *s, ha_string_t *rline)
{
    while (s->top != nullptr) {
        file_input_frame_t *f = s->top;
        if (dio_istream_get_line(&f->stream, rline, '\n')) {
            f->line_num++;
            return true;
        }
        /* End of this file, or it stopped being readable: get_line() cannot tell the
         * caller which, so look at the stream before the frame is closed. */
        if (f->stream.string_failed || f->stream.io_error != 0) {
            file_input_note_stop(s, &f->stream);
        }
        s->top = f->next;
        dio_istream_close(&f->stream);
        if (f->resolve_dir_fd != -1) bp_close(f->resolve_dir_fd);
        free(f->file_name);
        free(f);
    }
    return false;
}

bool file_input_stack_getline_same_file(file_input_stack_t *s, ha_string_t *rline)
{
    if (s->top == nullptr) return false;
    file_input_frame_t *f = s->top;
    if (!dio_istream_get_line(&f->stream, rline, '\n')) return false;
    f->line_num++;
    return true;
}

void file_input_stack_destroy(file_input_stack_t *s)
{
    if (s == nullptr) return;
    file_input_frame_t *f = s->top;
    while (f != nullptr) {
        file_input_frame_t *next = f->next;
        dio_istream_close(&f->stream);
        if (f->resolve_dir_fd != -1) bp_close(f->resolve_dir_fd);
        free(f->file_name);
        free(f);
        f = next;
    }
    ha_string_free(&s->line);
    s->top = nullptr;
}

/* --------------------------------------------------------------------------
 * process_service_file
 * -------------------------------------------------------------------------- */

static char *read_include_path(file_pos_ref_t input_pos, char **i, const char *end,
        const char *directive_name, const char *argval,
        resolve_var_fn resolve_var, void *resolve_var_ctx)
{
    ha_string_t rval;
    ha_string_init(&rval);
    setting_part_position_t *parts = nullptr;
    if (!read_setting_value(&rval, SO_ASSIGN, input_pos, i, end, &parts, ' ')) {
        ha_string_free(&rval);
        part_positions_clear(&parts);
        return nullptr;
    }

    if (parts == nullptr || parts->next != nullptr) {
        report_parse_error(input_pos, nullptr, "'@%s' requires a single argument", directive_name);
        ha_string_free(&rval);
        part_positions_clear(&parts);
        return nullptr;
    }

    setting_part_position_t *offsets = part_position_new(0, (unsigned)rval.str_len);
    /* The path is expanded here, not by process_service_line(), so nothing has published this
     * directive's position: without this the substitution errors below are reported against
     * whatever setting was expanded last, or against an unset position if the @include comes
     * first. */
    load_set_value_pos(input_pos);
    /* The directive is not a setting, and upstream's include path has no setting name to carry:
     * its substitution errors therefore render as "setting ''" (service.h:240). Passing the
     * directive name here printed 'include' where upstream prints nothing. */
    value_var_subst("", &rval, &offsets, resolve_var, resolve_var_ctx, argval);

    char *result = strdup(ha_string_cstr(&rval));
    if (result == nullptr) {
        report_parse_error(input_pos, nullptr, "out of memory");
    }
    part_positions_clear(&offsets);
    ha_string_free(&rval);
    part_positions_clear(&parts);
    return result;
}

/* --------------------------------------------------------------------------
 * Input snapshot for the two-pass parse
 *
 * When a description can change the substitution environment, the loader parses it twice: an
 * env-only pre-pass builds the environment, then the real pass parses for real. Both passes walk
 * the same '@include' graph, and reopening a fragment by path for the real pass could read
 * different bytes than the pre-pass did (the fragment replaced, a symlink retargeted, a file
 * rewritten in place), which would leave the record's settings coming from one version of the
 * graph and its substitutions from another (issue #171). The top-level description is handled by
 * duplicating its descriptor; fragments are handled here: the pre-pass records the content it
 * reads, and the real pass parses that recorded content instead of reopening anything.
 *
 * Upstream has no such split - it parses a description once - so this restores its observable
 * behaviour rather than building a new one.
 * -------------------------------------------------------------------------- */

typedef struct input_cache_entry {
    char *key;
    char *data;
    size_t len;
    int parent_dir_fd;              /* the fragment's real parent directory, or -1 */
    bool absent;                    /* '@include-opt' found no file here (issue #190) */
    bool taken;
    struct input_cache_entry *next;
} input_cache_entry_t;

typedef struct input_cache {
    input_cache_entry_t *head;
    input_cache_entry_t *tail;      /* entries are consumed in the order they were recorded */
    bool replay;                    /* the real pass: serve from the snapshot */
} input_cache_t;

static input_cache_t *current_input_cache = nullptr;

/* Identity of a fragment as the parser reaches it: the directory it was resolved against plus the
 * name it was looked up under, exactly as written (including any relative subdirectory, so that
 * '@include a/fragment' and '@include b/fragment' are different entries - issue #187). Keying on
 * the directory's device/inode rather than its path keeps a fragment reached through a different
 * spelling of the *same* directory (a symlink, a bind mount) the same entry. */
static char *input_cache_key(int dir_fd, const char *name)
{
    char buf[PATH_MAX + 64];
    struct stat st;
    if (dir_fd >= 0 && fstat(dir_fd, &st) == 0) {
        snprintf(buf, sizeof(buf), "%ju:%ju:%s", (uintmax_t)st.st_dev, (uintmax_t)st.st_ino, name);
    }
    else {
        snprintf(buf, sizeof(buf), "-:%s", name);
    }
    return strdup(buf);
}

/* Record the fragment's content while the pre-pass reads it. Anything that cannot be snapshotted
 * (not a regular file, huge, out of memory) is simply not recorded: the real pass then reopens it
 * by path, which is the behaviour this snapshot replaces. */
/* Record the fragment's content while the pre-pass reads it, and return the entry so the pre-pass
 * can parse exactly these bytes too. Anything that cannot be snapshotted (not a regular file,
 * huge, out of memory) is simply not recorded: the fragment is then read from its descriptor and
 * the real pass reopens it by path, which is the behaviour this snapshot replaces. */
static input_cache_entry_t *input_cache_record(input_cache_t *c, int fd, int parent_dir_fd,
        const char *key)
{
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return nullptr;
    if (st.st_size < 0 || (uintmax_t)st.st_size > (uintmax_t)8 * 1024 * 1024) return nullptr;
    size_t size = (size_t)st.st_size;
    char *data = malloc(size != 0 ? size : 1);
    if (data == nullptr) return nullptr;
    size_t got = 0;
    while (got < size) {
        /* pread, so the parser's own position in the fragment is untouched. */
        ssize_t n = pread(fd, data + got, size - got, (off_t)got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(data);
            return nullptr;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    input_cache_entry_t *e = calloc(1, sizeof(*e));
    if (e == nullptr) {
        free(data);
        return nullptr;
    }
    e->key = strdup(key);
    if (e->key == nullptr) {
        free(e);
        free(data);
        return nullptr;
    }
    /* The fragment's real parent directory is part of what the replay needs: a nested relative
     * '@include' inside the fragment resolves against it. An entry that cannot carry the
     * directory is not recorded at all, and the real pass reopens the fragment by path
     * (issue #186). */
    e->parent_dir_fd = -1;
    if (parent_dir_fd >= 0) {
        e->parent_dir_fd = bp_dup(parent_dir_fd);
        if (e->parent_dir_fd < 0) {
            free(e->key);
            free(e);
            free(data);
            return nullptr;
        }
    }
    e->data = data;
    e->len = got;
    /* Appended, not prepended: the real pass walks the same directives in the same order, so
     * repeated includes of one file must be consumed in the order they were recorded (#189). */
    e->next = nullptr;
    if (c->tail != nullptr) c->tail->next = e;
    else c->head = e;
    c->tail = e;
    return e;
}

/* Record that an '@include-opt' lookup found nothing: the real pass must reach the same verdict
 * instead of looking again and possibly finding a file that appeared in between (issue #190). The
 * entry carries no content and no directory; the replay turns it back into ENOENT. */
static void input_cache_record_absent(input_cache_t *c, const char *key)
{
    input_cache_entry_t *e = calloc(1, sizeof(*e));
    if (e == nullptr) return;
    e->key = strdup(key);
    if (e->key == nullptr) {
        free(e);
        return;
    }
    e->parent_dir_fd = -1;
    e->absent = true;
    e->next = nullptr;
    if (c->tail != nullptr) c->tail->next = e;
    else c->head = e;
    c->tail = e;
}

/* Drop an entry that the pre-pass could not be served from, so the real pass reopens the fragment
 * instead of replaying content the pre-pass never used. */
static void input_cache_discard(input_cache_t *c, input_cache_entry_t *target)
{
    input_cache_entry_t *prev = nullptr;
    for (input_cache_entry_t *e = c->head; e != nullptr; prev = e, e = e->next) {
        if (e != target) continue;
        if (prev != nullptr) prev->next = e->next;
        else c->head = e->next;
        if (c->tail == e) c->tail = prev;
        free(e->key);
        free(e->data);
        if (e->parent_dir_fd >= 0) bp_close(e->parent_dir_fd);
        free(e);
        return;
    }
}

static input_cache_entry_t *input_cache_take(input_cache_t *c, const char *key)
{
    for (input_cache_entry_t *e = c->head; e != nullptr; e = e->next) {
        if (!e->taken && strcmp(e->key, key) == 0) {
            e->taken = true;
            return e;
        }
    }
    return nullptr;
}

/* A read-only stream over the recorded bytes. A memfd keeps the snapshot off the filesystem and
 * gives the parser an ordinary descriptor; where one cannot be created the caller reopens by
 * path instead. */
static int input_cache_stream_fd(const input_cache_entry_t *e)
{
    int fd = memfd_create("dinit-input", MFD_CLOEXEC);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < e->len) {
        ssize_t n = write(fd, e->data + off, e->len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            bp_close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    if (lseek(fd, 0, SEEK_SET) != (off_t)0) {
        bp_close(fd);
        return -1;
    }
    return fd;
}

static void input_cache_destroy(input_cache_t *c)
{
    if (c == nullptr) return;
    input_cache_entry_t *e = c->head;
    while (e != nullptr) {
        input_cache_entry_t *next = e->next;
        free(e->key);
        free(e->data);
        if (e->parent_dir_fd >= 0) bp_close(e->parent_dir_fd);
        free(e);
        e = next;
    }
    free(c);
}

void process_service_file(const char *name, file_input_stack_t *service_input,
        process_line_fn process_line_func, void *process_line_ctx, const char *argval,
        resolve_var_fn resolve_var, void *resolve_var_ctx,
        process_meta_fn process_meta, void *process_meta_ctx)
{
    ha_string_t line;
    ha_string_init(&line);

    const char *saved_service_name = current_service_name;
    current_service_name = name;

    while (file_input_stack_getline(service_input, &line)) {
        unsigned line_num = file_input_stack_current_line(service_input);
        /* The frame this line came from: a relative env-file inside an included fragment is
         * anchored to that fragment's directory, not to the service description's. */
        current_input_dir_fd = file_input_stack_current_resolve_dir(service_input);

        /* Read with the const view (a cleared line has no buffer at all), then take the
         * writable pointer: the line parser terminates values in place. It is non-NULL here
         * precisely because the line is not empty. */
        const char *line_cstr = ha_string_cstr(&line);
        if (line_cstr[0] == '\0') {
            ha_string_clear(&line);
            continue;
        }
        char *c_line = line.str_data;

        size_t linelen = strlen(c_line);
        /* A malformed continuation means the line that follows cannot be assembled. Upstream
         * throws here and abandons the whole description; continuing would parse the truncated
         * prefix as a complete setting ("command = /bin/echo \\" at EOF runs /bin/echo), so the
         * flag stops the file, not just the continuation loop. */
        bool abandon_description = false;
        while (linelen > 0 && c_line[linelen - 1] == '\\') {
            bool is_odd = true;
            size_t r = linelen - 1;
            while (r > 0) {
                r--;
                if (c_line[r] != '\\') break;
                is_odd = !is_odd;
            }
            if (!is_odd) break;

            /* Replace the continuation backslash with a newline and append the next line,
             * exactly as upstream does: the newline keeps a trailing comment inside the
             * continued value from swallowing the rest of it, and the value parser treats it
             * as whitespace. */
            ha_string_erase(&line, linelen - 1, 1);
            if (!ha_string_append_char(&line, '\n')) {
                /* The continuation line would be glued onto a truncated value; the rest of
                 * the description would then be parsed from the wrong text. */
                file_pos_ref_t oompos;
                file_pos_ref_init(&oompos, file_input_stack_current_file_name(service_input),
                        file_input_stack_current_line(service_input));
                report_parse_error(oompos, name, "out of memory");
                abandon_description = true;
                break;
            }
            c_line = line.str_data;
            linelen = strlen(c_line);

            ha_string_t nextline;
            ha_string_init(&nextline);
            if (!file_input_stack_getline_same_file(service_input, &nextline)) {
                /* Upstream throws out of the line parser here: no truncated setting is parsed,
                 * and the service does not load at all. */
                file_pos_ref_t fpr;
                file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input),
                        file_input_stack_current_line(service_input));
                report_description_exc_at(fpr,
                        "end-of-file follows backslash escape character (`\\')");
                ha_string_free(&nextline);
                abandon_description = true;
                break;
            }
            char *j = nextline.str_data;
            const char *endnext = j + strlen(j);
            unsigned dummy = 0;
            j = skip_ws_ln(j, endnext, &dummy);
            if (j == ha_string_cstr(&nextline)) {
                /* Same failure class as above. */
                file_pos_ref_t fpr;
                file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input),
                        file_input_stack_current_line(service_input));
                report_description_exc_at(fpr,
                        "line following line-continuation backslash (`\\') does not begin with whitespace character");
                ha_string_free(&nextline);
                abandon_description = true;
                break;
            }
            if (!ha_string_append_cstr(&line, ha_string_cstr(&nextline))) {
                /* A half-merged continuation line would be parsed as a shorter setting with the
                 * same name -- silently a different command. */
                file_pos_ref_t fpr;
                file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input),
                        file_input_stack_current_line(service_input));
                report_parse_error(fpr, name, "out of memory");
                ha_string_free(&nextline);
                abandon_description = true;
                break;
            }
            ha_string_free(&nextline);
            c_line = line.str_data;
            linelen = strlen(c_line);
        }

        if (abandon_description) {
            break;
        }

        char *i = c_line;
        const char *end = c_line + linelen;
        unsigned cur_line = line_num;
        i = skip_ws_ln(i, end, &cur_line);
        if (i == end) continue;
        if (*i == '#') continue;

        if (*i == '@') {
            i++;
            bool num_dummy = false;
            char *meta_cmd = read_config_name(&i, end, false, &num_dummy);
            bool is_include_opt = (meta_cmd != nullptr && strcmp(meta_cmd, "include-opt") == 0);
            if (meta_cmd != nullptr && (strcmp(meta_cmd, "include") == 0 || is_include_opt)) {
                file_pos_ref_t input_pos;
                file_pos_ref_init(&input_pos,
                        file_input_stack_current_file_name(service_input), line_num);
                /* An '@include' path is a pre-load construct: upstream resolves it with the
                 * daemon environment while reading, before any env-file is read, so a
                 * variable defined only by the service env file cannot redirect the include. */
                subst_pre_load_phase = true;
                char *include_name = read_include_path(input_pos, &i, end, meta_cmd, argval,
                        resolve_var, resolve_var_ctx);
                subst_pre_load_phase = false;
                if (include_name != nullptr) {
                    /* Keyed on the path as written, before it is split into directory and
                     * basename: the subdirectory is part of the fragment's identity (#187). */
                    char *cache_key = current_input_cache != nullptr
                            ? input_cache_key(file_input_stack_current_resolve_dir(service_input),
                                    include_name)
                            : nullptr;
                    const char *include_name_base = base_name(include_name);
                    const char *include_name_dir;
                    size_t nul_pos = (size_t)-1;
                    if (include_name_base == include_name) {
                        include_name_dir = "";
                    }
                    else if (include_name_base == include_name + 1) {
                        include_name_dir = "/";
                    }
                    else {
                        include_name_dir = include_name;
                        nul_pos = (size_t)(include_name_base - include_name_dir - 1);
                        include_name[nul_pos] = '\0';
                    }

                    int include_resolve_fd = file_input_stack_current_resolve_dir(service_input);
                    open_with_dir_result_t fds;
                    fds.parent_fd = -1;
                    fds.file_fd = -1;
                    bool from_cache = false;
                    if (cache_key != nullptr && current_input_cache->replay) {
                        input_cache_entry_t *hit = input_cache_take(current_input_cache, cache_key);
                        if (hit != nullptr && hit->absent) {
                            /* Nothing was there during the pre-pass; say the same now instead of
                             * looking again (issue #190). */
                            fds.file_fd = -ENOENT;
                            fds.parent_fd = -1;
                            from_cache = true;
                        }
                        else if (hit != nullptr) {
                            int mfd = input_cache_stream_fd(hit);
                            int pdfd = -1;
                            bool dir_ok = true;
                            if (hit->parent_dir_fd >= 0) {
                                pdfd = bp_dup(hit->parent_dir_fd);
                                /* A hit that cannot carry the fragment's directory is not usable:
                                 * the fragment's nested relative includes would resolve against
                                 * the wrong place (issue #186). Reopen by path instead. */
                                if (pdfd < 0) dir_ok = false;
                            }
                            if (mfd >= 0 && dir_ok) {
                                fds.file_fd = mfd;
                                fds.parent_fd = pdfd;
                                from_cache = true;
                            }
                            else if (mfd >= 0) {
                                bp_close(mfd);
                            }
                        }
                    }
                    if (!from_cache) {
                        fds = open_with_dir(include_name_dir, include_name_base, include_resolve_fd);
                        if (cache_key != nullptr && !current_input_cache->replay
                                && fds.file_fd >= 0) {
                            input_cache_entry_t *rec = input_cache_record(current_input_cache,
                                    fds.file_fd, fds.parent_fd, cache_key);
                            if (rec != nullptr) {
                                /* Parse the pre-pass from the recorded bytes as well, not from the
                                 * descriptor: the file could be rewritten in place between the
                                 * recording and the parse, which would leave the two passes reading
                                 * different versions - the very thing the snapshot exists to
                                 * prevent (issue #188). */
                                int mfd = input_cache_stream_fd(rec);
                                if (mfd >= 0) {
                                    bp_close(fds.file_fd);
                                    fds.file_fd = mfd;
                                }
                                else {
                                    /* Parsing the descriptor would not match what was recorded,
                                     * so drop the entry and let the real pass reopen by path. */
                                    input_cache_discard(current_input_cache, rec);
                                }
                            }
                        }
                    }

                    if (nul_pos != (size_t)-1) {
                        include_name[nul_pos] = '/';
                    }

                    if (fds.file_fd < 0) {
                        int err = -fds.file_fd;
                        if (is_include_opt && err == ENOENT && cache_key != nullptr
                                && !current_input_cache->replay) {
                            /* Remember the absence so the real pass makes the same decision
                             * (issue #190). */
                            input_cache_record_absent(current_input_cache, cache_key);
                        }
                        if (!is_include_opt || err != ENOENT) {
                            /* This used to be a log line and nothing else, so a description whose
                             * '@include' could not be opened was loaded as if the directive were
                             * not there: every setting the included file would have supplied
                             * (command, depends-on, waits-for.d, ...) was simply missing, and the
                             * service started half-configured with only a log message to show for
                             * it. Upstream throws and fails the load; so does this now. The
                             * '@include-opt' form still ignores ENOENT, which is its whole point,
                             * but a permission error or an I/O error there is still a failure.
                             *
                             * The failure is service-level, not setting-level: upstream throws
                             * service_load_exc here, which dinit-check reports as
                             * "Unable to load service '<name>': <msg>" -- there is no line to
                             * point at once the file cannot be read. Stop parsing for the same
                             * reason: upstream abandons the description at the throw, so any
                             * diagnostics from the remaining lines would be messages it never
                             * prints. */
                            report_service_load_exc("%s: cannot open: %s",
                                    include_name, strerror(err));
                            /* `break` leaves the line loop, so nothing after the include
                             * block runs: release this line's allocations here or both
                             * strings leak on every failed load (the analyzer caught
                             * exactly this with unix.Malloc). */
                            free(meta_cmd);
                            free(include_name);
                            free(cache_key);
                            break;
                        }
                    }
                    else {
                        dio_istream_t stream;
                        dio_istream_init(&stream);
                        if (dio_istream_init_fd(&stream, fds.file_fd)) {
                            if (!file_input_stack_push(service_input, include_name, &stream,
                                    fds.parent_fd)) {
                                /* The include cannot be read: half a description is not a
                                 * description, so fail the load instead of continuing as if
                                 * the directive were not there. */
                                dio_istream_close(&stream);
                                if (fds.parent_fd >= 0) bp_close(fds.parent_fd);
                                report_parse_error(input_pos, name,
                                        "%s: out of memory reading include file", include_name);
                            }
                        }
                        else {
                            /* Same reasoning as above: the file was opened but cannot be read. */
                            report_parse_error(input_pos, name, "%s: cannot read: %s",
                                    include_name, strerror(errno));
                            bp_close(fds.file_fd);
                            bp_close(fds.parent_fd);
                        }
                    }
                    free(cache_key);
                }
                free(meta_cmd);
                free(include_name);
            }
            else if (meta_cmd != nullptr && strcmp(meta_cmd, "meta") == 0) {
                if (process_meta != nullptr) {
                    process_meta(process_meta_ctx, i, end);
                }
                free(meta_cmd);
            }
            else {
                file_pos_ref_t fpr;
                file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input), line_num);
                report_parse_error(fpr, name, "bad meta command");
                free(meta_cmd);
            }
            continue;
        }

        bool num_dummy = false;
        char *setting = read_config_name(&i, end, false, &num_dummy);
        i = skip_ws_ln(i, end, &cur_line);

        setting_op_t setting_op;
        bool bad_line = false;
        if (setting == nullptr) {
            bad_line = true;
        }
        else if (*i == '=') {
            setting_op = SO_ASSIGN;
        }
        else if (*i == ':') {
            setting_op = SO_COLON;
        }
        else if (*i == '+') {
            i++;
            if (i != end && *i == '=') {
                setting_op = SO_PLUSASSIGN;
            }
            else {
                bad_line = true;
            }
        }
        else {
            bad_line = true;
        }

        if (bad_line) {
            file_pos_ref_t fpr;
            file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input), line_num);
            report_parse_error(fpr, name, "badly formed line.");
            free(setting);
            continue;
        }

        i = skip_ws_ln(++i, end, &cur_line);

        file_pos_ref_t fpr;
        file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input), line_num);
        process_line_func(process_line_ctx, c_line, fpr, setting, setting_op, i, end);
        free(setting);
        ha_string_clear(&line);
    }

    /* A description that stopped being readable half way through is not a description:
     * accepting the settings read so far is exactly how a service ends up without the
     * dependencies its author wrote down. getline() cannot distinguish this from EOF, so
     * the stack records it and the load fails here. */
    if (service_input->stopped_early) {
        if (service_input->stopped_for_memory) {
            report_service_error(name, "out of memory reading service description");
        }
        else {
            report_service_error_comma(name, "error reading service description: %s",
                    strerror(service_input->stopped_errno));
        }
    }

    current_service_name = saved_service_name;
    ha_string_free(&line);
}

/* --------------------------------------------------------------------------
 * value_var_subst
 * -------------------------------------------------------------------------- */

static setting_part_position_t *offsets_clone(setting_part_position_t *src)
{
    setting_part_position_t *head = nullptr;
    setting_part_position_t **tail = &head;
    while (src != nullptr) {
        setting_part_position_t *n = part_position_new(src->start, src->end);
        if (n == nullptr) {
            part_positions_clear(&head);
            return nullptr;
        }
        *tail = n;
        tail = &n->next;
        src = src->next;
    }
    return head;
}

static size_t find_dollar(const char *s, size_t start, size_t end)
{
    /* Bounded by the terminator as well as by 'end'. Callers pass the string length as 'end',
     * which equals strlen() for a live string; but ha_string_cstr() on an empty string hands back
     * a one-byte literal, and a caller whose length and buffer ever disagree would then read past
     * the terminator. Stopping at '\0' costs one comparison and makes the scan safe for every
     * pair of arguments rather than only for the ones that happen to be consistent
     * (clang-analyzer-security.ArrayBound). */
    for (size_t i = start; i < end && s[i] != '\0'; i++) {
        if (s[i] == '$') return i;
    }
    return (size_t)-1;
}

static const char *find_ws_local(const char *i, const char *end)
{
    while (i != end) {
        char c = *i;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            return i;
        }
        i++;
    }
    return end;
}

static const char *skip_ws_local(const char *i, const char *end)
{
    while (i != end) {
        char c = *i;
        if (!(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')) {
            return i;
        }
        i++;
    }
    return end;
}

/* Position of the setting value currently being substituted, so that substitution errors are
 * reported against the right file/line (upstream carries the position in the exception). */
static file_pos_ref_t current_value_pos;

void load_set_value_pos(file_pos_ref_t pos)
{
    current_value_pos = pos;
}

/* Report substitution OOM as a void-returning expression. With the destructors
 * above, failure paths need no `goto subst_cleanup` ladder. */
static void value_var_subst_oom(const char *setting_name)
{
    report_setting_error(setting_name, "out of memory");
}

void value_var_subst(const char *setting_name, ha_string_t *line,
        setting_part_position_t **offsets, resolve_var_fn var_resolve, void *var_resolve_ctx,
        const char *argval)
{
    const char *orig = ha_string_cstr(line);
    size_t orig_len = line->str_len;
    if (find_dollar(orig, 0, orig_len) == (size_t)-1) return;

    if (orig_len > INT_MAX) {
        report_setting_error(setting_name, "value too long");
        return;
    }

    /* Skipping the substitution would leave "$FOO" literally in the command line, which the
     * service would then run as an argument. Report it instead: the description fails to parse. */
    _cleanup_part_positions_ setting_part_position_t *offs = offsets_clone(*offsets);
    if (offs == nullptr) {
        report_setting_error(setting_name, "out of memory");
        return;
    }

    _cleanup_ha_string_ ha_string_t r_line;
    ha_string_init(&r_line);
    size_t src_pos = 0;

    setting_part_position_t *cur = offs;
    while (cur != nullptr) {
        if (cur->start > src_pos) {
            if (!ha_string_append_parts(&r_line, orig + src_pos, cur->start - src_pos)) {
                value_var_subst_oom(setting_name);
                return;
            }
            src_pos = cur->start;
        }

        size_t new_start = r_line.str_len;
        size_t tok_orig_end = cur->end;
        bool inhibit_collapse = false;
        bool do_collapse = false;

        while (src_pos < tok_orig_end) {
            size_t dindx = find_dollar(orig, src_pos, tok_orig_end);
            if (dindx == (size_t)-1) {
                if (!ha_string_append_parts(&r_line, orig + src_pos, tok_orig_end - src_pos)) {
                    value_var_subst_oom(setting_name);
                    return;
                }
                src_pos = tok_orig_end;
                break;
            }

            if (!ha_string_append_parts(&r_line, orig + src_pos, dindx - src_pos)) {
                value_var_subst_oom(setting_name);
                return;
            }

            size_t vpos = dindx + 1;
            if (vpos < tok_orig_end && orig[vpos] == '$') {
                if (!ha_string_append_char(&r_line, '$')) {
                    report_setting_error(setting_name, "out of memory");
                    return;
                }
                src_pos = vpos + 1;
                continue;
            }

            bool wsplit = false;
            if (vpos < tok_orig_end && orig[vpos] == '/') {
                wsplit = true;
                vpos++;
            }

            bool brace = false;
            if (vpos < tok_orig_end && orig[vpos] == '{') {
                brace = true;
                vpos++;
            }

            /* read_config_name() only reads [orig,name_end) and returns a pointer into it. */
            char *name_i = (char *)(uintptr_t)orig + vpos;
            const char *name_end = orig + tok_orig_end;
            bool is_arg = false;
            _cleanup_free_ char *name = read_config_name(&name_i, name_end, true, &is_arg);
            if (name == nullptr || name[0] == '\0') {
                report_setting_error(setting_name, "invalid/missing variable name after '$'");
                return;
            }
            if (is_arg && strcmp(name, "1") != 0) {
                report_setting_error(setting_name, "only one service argument may be present");
                return;
            }

            char altmode = '\0';
            bool colon = false;
            const char *altbeg = name_i;
            const char *altend = name_i;
            if (brace) {
                if (name_i != name_end && *name_i == ':') {
                    colon = true;
                    name_i++;
                    /* The colon is only meaningful as the introducer of ':' and ':+' (and
                     * their '-' forms): upstream rejects anything else with "invalid syntax
                     * in variable substitution". Without this check '${foo:}' parsed as a
                     * plain reference, so a typo intended as a conditional expansion loaded
                     * and ran with the unmodified value instead of failing. */
                    if (name_i == name_end || (*name_i != '+' && *name_i != '-')) {
                        report_setting_error(setting_name, "invalid syntax in variable substitution");
                        return;
                    }
                }
                if (name_i != name_end && (*name_i == '+' || *name_i == '-')) {
                    altmode = *name_i;
                    altbeg = ++name_i;
                    while (name_i != name_end && *name_i != '}') name_i++;
                    altend = name_i;
                }
                if (name_i == name_end || *name_i != '}') {
                    report_setting_error(setting_name, "unmatched '{' in variable substitution");
                    return;
                }
                name_i++;
            }

            size_t xpos = (size_t)(name_i - orig);

            const char *resolved = is_arg ? argval : var_resolve(var_resolve_ctx, name);
            dinit_string_view_t resolved_vw = dsv_from_parts(nullptr, 0);
            if (resolved != nullptr) {
                resolved_vw = dsv_from_cstr(resolved);
            }

            if (altmode == '-') {
                if (resolved == nullptr || (colon && resolved_vw.len == 0)) {
                    resolved_vw = dsv_from_parts(altbeg, (size_t)(altend - altbeg));
                }
            }
            else if (altmode == '+') {
                if (resolved != nullptr && (!colon || resolved_vw.len > 0)) {
                    resolved_vw = dsv_from_parts(altbeg, (size_t)(altend - altbeg));
                }
            }
            else if (is_arg && argval == nullptr) {
                report_setting_error(setting_name, "missing value in argument substitution");
                return;
            }

            if (!wsplit) {
                inhibit_collapse = true;
                do_collapse = false;
                if (resolved_vw.len > 0) {
                    if (!ha_string_append_parts(&r_line, resolved_vw.s, resolved_vw.len)) {
                        value_var_subst_oom(setting_name);
                        return;
                    }
                }
            }
            else {
                /* An empty view may carry a null pointer; subtracting one null from another
                 * is undefined even when the loop never runs. */
                const char *r_vw_beg = (resolved_vw.s != nullptr) ? resolved_vw.s : "";
                const char *r_vw_end = r_vw_beg + resolved_vw.len;
                const char *wsp = find_ws_local(r_vw_beg, r_vw_end);
                while (wsp != r_vw_end) {
                    if (wsp != r_vw_beg) {
                        if (!ha_string_append_parts(&r_line, r_vw_beg, (size_t)(wsp - r_vw_beg))) {
                            value_var_subst_oom(setting_name);
                            return;
                        }
                    }

                    size_t line_len_after = r_line.str_len;
                    if (new_start == line_len_after && !inhibit_collapse) {
                        r_vw_beg = skip_ws_local(wsp, r_vw_end);
                        wsp = find_ws_local(r_vw_beg, r_vw_end);
                        inhibit_collapse = false;
                        continue;
                    }

                    /* The word may have been shifted by earlier substitutions, so
                     * its start must be re-based onto the new string as well. */
                    cur->start = (unsigned)new_start;
                    cur->end = (unsigned)line_len_after;
                    if (!ha_string_append_char(&r_line, ' ')) {
                        report_setting_error(setting_name, "out of memory");
                        return;
                    }
                    line_len_after++;
                    if (line_len_after > INT_MAX) {
                        report_setting_error(setting_name, "value too long (after substitution)");
                        return;
                    }

                    setting_part_position_t *new_node = part_position_new(
                            (unsigned)line_len_after, (unsigned)tok_orig_end);
                    if (new_node == nullptr) {
                        /* Without the new part position the offsets no longer describe the
                         * string; fail the load rather than write through a null pointer. */
                        value_var_subst_oom(setting_name);
                        return;
                    }
                    new_node->next = cur->next;
                    cur->next = new_node;
                    cur = new_node;
                    new_start = line_len_after;
                    inhibit_collapse = false;
                    r_vw_beg = skip_ws_local(wsp, r_vw_end);
                    wsp = find_ws_local(r_vw_beg, r_vw_end);
                }

                if (r_vw_beg != r_vw_end) {
                    if (!ha_string_append_parts(&r_line, r_vw_beg, (size_t)(r_vw_end - r_vw_beg))) {
                        value_var_subst_oom(setting_name);
                        return;
                    }
                }
                do_collapse = !inhibit_collapse;
            }

            src_pos = xpos;
        }

        cur->start = (unsigned)new_start;
        cur->end = (unsigned)r_line.str_len;

        if (do_collapse && cur->start == cur->end) {
            setting_part_position_t *to_free = cur;
            if (to_free == offs) {
                offs = offs->next;
                cur = offs;
            }
            else {
                setting_part_position_t *prev = offs;
                while (prev->next != to_free) prev = prev->next;
                prev->next = to_free->next;
                cur = prev->next;
            }
            free(to_free);
        }
        else {
            cur = cur->next;
        }
    }

    if (src_pos < orig_len) {
        if (!ha_string_append_parts(&r_line, orig + src_pos, orig_len - src_pos)) {
            value_var_subst_oom(setting_name);
            return;
        }
    }

    size_t r_line_len = r_line.str_len;
    line->str_data = ha_string_release(&r_line);
    line->str_len = r_line_len;

    part_positions_clear(offsets);
    *offsets = offs;
    offs = nullptr;   /* ownership transferred to *offsets */
}


/* ==========================================================================
 * Daemon service settings and the top-level load/reload orchestration.
 * ========================================================================== */

/* Forward declarations. */
static service_record_t *dirload_service_set_load_reload_service(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg);

/* --------------------------------------------------------------------------
 * daemon_settings_t - C23 equivalent of service_settings_wrapper<prelim_dep>.
 * -------------------------------------------------------------------------- */

typedef enum dep_dir_kind {
    DEP_DIR_DEPENDS_ON,
    DEP_DIR_DEPENDS_MS,
    DEP_DIR_WAITS_FOR
} dep_dir_kind_t;

typedef struct dep_dir_named {
    char *path;
    int dir_fd;             /* -1: resolve against the working directory */
    dep_dir_kind_t kind;
    /* Position among the inline dependencies of the same kind at the moment this occurrence was
     * read. Upstream resolves the directory as the line is read, so its dependencies sit exactly
     * there in the list; the deferred scan uses this index to put them back in that place instead
     * of after every inline name (which would change the start order). */
    size_t insert_at;
    /* The same position, counted across both kinds (see prelim_dep_t::order): every dependency the
     * directory yields is stamped with it, so the entries land where the setting stood in the file
     * even relative to the other kind's inline dependencies. */
    size_t order;
} dep_dir_named_t;

typedef struct daemon_settings {
    char *name;
    service_type_t service_type;

    ha_string_t command;
    setting_part_position_t *command_offsets;

    ha_string_t stop_command;
    setting_part_position_t *stop_command_offsets;

    char *working_dir;
    char *pid_file;
    char *env_file;
    int env_file_dir_fd;
    bool export_passwd_vars;
    bool export_service_name;

    dinit_vector_t depends;      /* prelim_dep_t */
    dinit_vector_t waits_for;    /* prelim_dep_t */
    /* The next value handed out for prelim_dep_t::order / dep_dir_named_t::order. Reset with the
     * rest of the settings, so a second parse pass numbers the description the same way again. */
    size_t dep_order_next;
    dinit_vector_t before_svcs;  /* char * */
    dinit_vector_t after_svcs;   /* char * */

    log_type_id_t log_type;
    bool log_type_set;
    char *logfile;
    int logfile_perms;
    uid_t logfile_uid;
    gid_t logfile_uid_gid;
    gid_t logfile_gid;
    unsigned max_log_buffer_sz;

    service_flags_t onstart_flags;
    int term_signal;
    auto_restart_mode_t auto_restart;
    failure_conditions_t failure_conditions;
    bool smooth_recovery;

    char *socket_path;
    int socket_perms;
    uid_t socket_uid;
    gid_t socket_uid_gid;
    gid_t socket_gid;

    struct timespec restart_interval;
    int max_restarts;
    struct timespec restart_delay;
    struct timespec stop_timeout;
    struct timespec start_timeout;

    dinit_vector_t rlimits;      /* service_rlimits_t */

    int readiness_fd;
    char *readiness_var;

    uid_t run_as_uid;
    gid_t run_as_uid_gid;
    gid_t run_as_gid;

    bool nice_is_set;
    int nice;

    char *chain_to_name;
    char *consumer_of_name;

#if SUPPORT_CGROUPS
    char *run_in_cgroup;         /* run-in-cgroup */
#endif
#if SUPPORT_CAPABILITIES
    cap_iab_wrapper_t capabilities;
    unsigned long secbits;       /* securebits */
#endif
#if SUPPORT_IOPRIO
    int ioprio;                  /* ioprio */
    bool ioprio_is_set;          /* 'ioprio = none' encodes as 0, the default */
#endif
#if SUPPORT_OOM_ADJ
    short oom_adj;
    bool oom_adj_is_set;
#endif

    /* Dependency directories named in the service description (upstream: waits-for.d,
     * depends-on.d, depends-ms.d), one entry per occurrence and in the order the occurrences
     * were read. Upstream resolves each occurrence while the line is being read, so repeating
     * the setting adds dependencies from every directory named; keeping a single path per
     * setting meant the last one silently replaced the others (issue #183). Paths are already
     * variable-substituted. The scan itself still happens once the whole description (with its
     * '@include' fragments) has been read, because it loads the dependencies it finds and the
     * loader must not recurse into itself mid-parse. */
    dep_dir_named_t *dep_dirs;
    size_t dep_dirs_count;
    size_t dep_dirs_cap;

    environment_t settings_env;  /* per-service environment from 'env-file' */
    env_map_t settings_envmap;   /* settings_env layered over the main environment */
    /* The pre-load substitution environment: upstream builds this as
     * 'srv_envmap = main_env.build()' and keeps it for the constructs it resolves while the
     * description is still being read ('@include' paths and the dependency-name settings),
     * before any env-file has been consulted. Built only when the description actually has an
     * env-file or load-options; otherwise settings_envmap already is the daemon environment
     * and the two are the same. */
    env_map_t pre_envmap;
    bool pre_envmap_valid;
    bool subst_pre_load;         /* currently substituting a pre-load construct */
    const char *argval;          /* service argument (for '$1' substitution) */
    service_set_t *get_service_set;
    bool env_only_pass;          /* pre-pass: only collect load-options / env-file */
    /* errno of an env-file that could not be read (0: none). The description still gets parsed
     * and reported in full: upstream reads the env-file in finalise(), after the whole file has
     * been read, so a broken env-file never costs the administrator the diagnostics for the rest
     * of the file. The message itself is emitted after the parse for the same reason. */
    int env_file_error;
    /* Optional caller-supplied variable resolver (used by dinit-check, which must resolve
     * against the daemon's environment rather than the service's own). NULL = default. */
    void *res_ctx;
    check_resolve_env_fn res_fn;

#if USE_UTMPX
    char *inittab_id;
    char *inittab_line;
#endif
} daemon_settings_t;

/* Returns false only when the name cannot be copied. Callers must not continue with a
 * settings block whose name is NULL: the name is used for the record itself, for every
 * diagnostic, and for the final strdup that gives the record its identity, so a caller that
 * ignores this and carries on dereferences NULL deep inside the load (found by
 * oom-tests, injection point 8). */
static bool daemon_settings_init(daemon_settings_t *s, const char *name)
{
    memset(s, 0, sizeof(*s));
    s->name = name ? strdup(name) : nullptr;
    if (name != nullptr && s->name == nullptr) {
        return false;
    }
    s->service_type = ST_INTERNAL;
    s->term_signal = SIGTERM;
    /* Upstream takes this from DEFAULT_AUTO_RESTART, which configure sets to ALWAYS:
     * a service that says nothing about restarting is restarted forever. Writing
     * ARM_NEVER here made every description without `restart =` a one-shot service,
     * which is a behavioural difference, not a simplification. The numeric macro is
     * pinned to the enum by the assertion below. */
    _Static_assert(DEFAULT_AUTO_RESTART == ARM_NEVER || DEFAULT_AUTO_RESTART == ARM_ALWAYS
            || DEFAULT_AUTO_RESTART == ARM_ON_FAILURE,
            "DEFAULT_AUTO_RESTART must match an auto_restart_mode_t value");
    s->auto_restart = (auto_restart_mode_t)DEFAULT_AUTO_RESTART;
    /* Upstream defaults to PROCESS_ERR: a non-zero exit or an unexpected signal
     * counts as failure, which is what `restart = on-failure` reacts to. */
    s->failure_conditions = FC_PROCESS_ERR;
    service_flags_init(&s->onstart_flags);
    s->run_as_uid = (uid_t)-1;
    s->run_as_uid_gid = (gid_t)-1;
    s->run_as_gid = (gid_t)-1;
    s->logfile_perms = S_IRUSR | S_IWUSR;  /* 0600: upstream default, -rw------- */
    s->logfile_uid = (uid_t)-1;
    s->logfile_uid_gid = (gid_t)-1;
    s->logfile_gid = (gid_t)-1;
    s->socket_perms = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
    s->socket_uid = (uid_t)-1;
    s->socket_uid_gid = (gid_t)-1;
    s->socket_gid = (gid_t)-1;
    s->readiness_fd = -1;
    s->log_type = LT_NONE;   /* upstream default: services do not capture output unless asked */
    s->max_log_buffer_sz = 4096;
    s->restart_interval.tv_sec = 10;
    s->max_restarts = 3;
    s->restart_delay.tv_sec = 0;
    s->restart_delay.tv_nsec = 200000000;
    s->stop_timeout.tv_sec = 10;
    s->start_timeout.tv_sec = 60;
    s->env_file_dir_fd = -1;
    s->dep_dirs = nullptr;
    s->dep_dirs_count = 0;
    s->dep_dirs_cap = 0;
    ha_string_init(&s->command);
    ha_string_init(&s->stop_command);
    dvec_init(&s->depends, sizeof(prelim_dep_t));
    dvec_init(&s->waits_for, sizeof(prelim_dep_t));
    s->dep_order_next = 0;
    dvec_init(&s->before_svcs, sizeof(char *));
    dvec_init(&s->after_svcs, sizeof(char *));
    dvec_init(&s->rlimits, sizeof(service_rlimits_t));
    environment_init(&s->settings_env);
    env_map_init(&s->pre_envmap);
    s->pre_envmap_valid = false;
    s->subst_pre_load = false;
    s->env_file_error = 0;
    s->settings_envmap = environment_build(&main_env);
    /* The settings environment is the base every substitution is resolved against; a failed
     * build would silently resolve against nothing. */
    if (env_map_failed(&s->settings_envmap)) return false;
    return true;
}

static void daemon_settings_free(daemon_settings_t *s)
{
    free(s->name);
    ha_string_free(&s->command);
    part_positions_clear(&s->command_offsets);
    ha_string_free(&s->stop_command);
    part_positions_clear(&s->stop_command_offsets);
    free(s->working_dir);
    free(s->pid_file);
    free(s->env_file);
    if (s->env_file_dir_fd >= 0) {
        bp_close(s->env_file_dir_fd);
        s->env_file_dir_fd = -1;
    }
    free(s->logfile);
    free(s->socket_path);
    free(s->readiness_var);
    free(s->chain_to_name);
    free(s->consumer_of_name);
#if SUPPORT_CGROUPS
    free(s->run_in_cgroup);
#endif
#if SUPPORT_CAPABILITIES
    cap_iab_wrapper_free(&s->capabilities);
#endif
    for (size_t i = 0; i < s->dep_dirs_count; i++) {
        free(s->dep_dirs[i].path);
        if (s->dep_dirs[i].dir_fd >= 0) bp_close(s->dep_dirs[i].dir_fd);
    }
    free(s->dep_dirs);
#if USE_UTMPX
    free(s->inittab_id);
    free(s->inittab_line);
#endif

    dvec_free(&s->depends);
    dvec_free(&s->waits_for);

    for (size_t i = 0; i < s->before_svcs.count; i++) {
        char **pp = (char **)dvec_get(&s->before_svcs, i);
        free(*pp);
    }
    dvec_free(&s->before_svcs);
    for (size_t i = 0; i < s->after_svcs.count; i++) {
        char **pp = (char **)dvec_get(&s->after_svcs, i);
        free(*pp);
    }
    dvec_free(&s->after_svcs);
    dvec_free(&s->rlimits);
    environment_free(&s->settings_env);
    env_map_free(&s->settings_envmap);
    env_map_free(&s->pre_envmap);
    s->pre_envmap_valid = false;
}

c23_always_inline void c23_daemon_settings_cleanup(void *p)
{
    daemon_settings_free((daemon_settings_t *)p);
}
#define _cleanup_daemon_settings_ c23_cleanup(c23_daemon_settings_cleanup) __attribute__((unused))

static bool add_prelim_dep(dinit_vector_t *vec, char *name, dependency_type_t type, size_t order)
{
    prelim_dep_t dep;
    dep.to = (service_record_t *)name; /* initially holds the name string */
    dep.dep_type = type;
    dep.order = order;
    prelim_dep_t *p = (prelim_dep_t *)dvec_push_back(vec);
    if (p == nullptr) return false;
    *p = dep;
    return true;
}

/* Reject dependency names the daemon would refuse (empty, or starting with '.' / '@'). */
static bool dep_name_is_valid(const char *name)
{
    dinit_string_view_t sv = dsv_from_cstr(name);
    return validate_service_name(&sv);
}

static bool daemon_settings_add_dep(daemon_settings_t *s, char *name, dependency_type_t type)
{
    size_t order = s->dep_order_next;
    if (type == DT_WAITS_FOR) {
        if (!add_prelim_dep(&s->waits_for, name, type, order)) return false;
    }
    else if (!add_prelim_dep(&s->depends, name, type, order)) {
        return false;
    }
    s->dep_order_next++;
    return true;
}

/* Walk the two dependency lists in the order the settings actually appeared in the description,
 * which is the order upstream keeps them in its single preliminary list. Each list is non-
 * decreasing in prelim_dep_t::order (dependency-directory entries inherit the position of the
 * setting that named the directory and are spliced back in there), so a two-way merge restores the
 * original sequence. Callers that build or report the dependency list must use this rather than
 * iterating one list and then the other: doing the latter groups every depends-on ahead of every
 * waits-for, which changes the order the record's dependencies - and therefore the start order -
 * come out in. */
typedef struct dep_cursor {
    daemon_settings_t *s;
    size_t i;
    size_t j;
} dep_cursor_t;

static prelim_dep_t *dep_next_in_order(dep_cursor_t *c)
{
    prelim_dep_t *a = c->i < c->s->depends.count ? (prelim_dep_t *)dvec_get(&c->s->depends, c->i) : nullptr;
    prelim_dep_t *b = c->j < c->s->waits_for.count
            ? (prelim_dep_t *)dvec_get(&c->s->waits_for, c->j) : nullptr;
    if (a == nullptr && b == nullptr) return nullptr;
    if (b == nullptr) { c->i++; return a; }
    if (a == nullptr) { c->j++; return b; }
    if (a->order <= b->order) { c->i++; return a; }
    c->j++;
    return b;
}

/* Variable resolver for the real parse pass. Which map a reference is resolved against
 * depends on what is being substituted, not on where the line sits in the file:
 *
 *   - pre-load constructs ('@include' paths, dependency names, the env-file path) use the
 *     daemon environment, exactly as upstream does while the description is still being
 *     read -- a variable that only the service env file defines must not be able to select a
 *     dependency or redirect an include;
 *   - every other setting uses the service environment, which is what upstream's finalise()
 *     substitutes with.
 *
 * When the description has no env-file and no load-options the two maps are identical and
 * pre_envmap is not built at all.
 *
 * A caller-supplied resolver (dinit-check for its offline warning, the enable path for its own
 * environment) is called first, but its answer is only a fallback: its map is the daemon
 * environment, which is a subset of the one built here -- 'settings_envmap' is 'settings_env'
 * layered over it -- so taking the value from it dropped exactly the variables the description
 * added. That was #100 on the checker path: '$DINIT_SERVICE' and every env-file variable were
 * invisible to 'working-dir', 'command' and the rest, while the daemon resolved them. The value
 * therefore comes from the map, the caller is still consulted for what it does on the side (the
 * offline warning) and for the names the map does not define. */
static const char *resolve_var_service(void *ctx, const char *name)
{
    daemon_settings_t *s = (daemon_settings_t *)ctx;
    env_map_t *map = ((s->subst_pre_load || subst_pre_load_phase) && s->pre_envmap_valid)
            ? &s->pre_envmap : &s->settings_envmap;
    const char *theirs = s->res_fn != nullptr ? s->res_fn(s->res_ctx, name) : nullptr;
    const char *ours = resolve_env_var(map, name);
    return ours != nullptr ? ours : theirs;
}

/* Validate a value that names another service. The class comes from the table
 * (setting_details_t::name_kind), so a setting cannot be added without deciding
 * what kind of name it holds, and the parser enforces it in one place instead of
 * each case body remembering. Upstream has three distinct messages here and uses
 * the offending name as the report context for dependency names only; both are
 * reproduced below.
 *
 * Returns false when the value was rejected (the error has been reported). */
static bool validate_name_setting(const setting_details_t *details, const char *value,
        const char *service_name, file_pos_ref_t position)
{
    if (details == nullptr) return true;

    switch ((setting_name_kind_t)details->name_kind) {
    case SV_NONE:
        return true;
    case SV_SERVICE_NAME:
        if (!dep_name_is_valid(value)) {
            report_parse_error(position, service_name, "invalid service name '%s'", value);
            return false;
        }
        return true;
    case SV_CHAIN_TO_NAME:
        if (!dep_name_is_valid(value)) {
            report_parse_error(position, service_name, "invalid chain-to service name '%s'",
                    value);
            return false;
        }
        return true;
    case SV_DEP_NAME:
        if (!dep_name_is_valid(value)) {
            /* The name being rejected is the useful context here, not the service that
             * asked for the dependency; upstream falls back to the asking service's
             * name only when the dependency name is empty (and so cannot be shown). */
            report_parse_error(position, value[0] != '\0' ? value : service_name,
                    "invalid dependency name '%s'", value);
            return false;
        }
        return true;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * process_service_line - parses one line of a service description.
 * -------------------------------------------------------------------------- */

/* An unrecognised value here is a hard error, not a warning: upstream throws and
 * the service is not loaded. Warning and carrying on means `type = prosess`
 * silently becomes whatever the zeroed default happened to be, and the service
 * starts with the wrong lifetime model -- which is not a thing you can see from
 * the outside until a stop goes wrong. */
static void handle_log_type(daemon_settings_t *s, const char *val, file_pos_ref_t position)
{
    s->log_type_set = true;
    if (strcmp(val, "none") == 0) s->log_type = LT_NONE;
    else if (strcmp(val, "buffer") == 0) s->log_type = LT_BUFFER;
    else if (strcmp(val, "file") == 0) s->log_type = LT_LOGFILE;
    else if (strcmp(val, "pipe") == 0) s->log_type = LT_PIPE;
    else report_setting_error_pos(position, "log-type", "log type must be one of: \"file\", \"buffer\","
            " \"pipe\", or \"none\"");
}

static void handle_service_type(daemon_settings_t *s, const char *val, file_pos_ref_t position)
{
    if (strcmp(val, "process") == 0) s->service_type = ST_PROCESS;
    else if (strcmp(val, "bgprocess") == 0) s->service_type = ST_BGPROCESS;
    else if (strcmp(val, "scripted") == 0) s->service_type = ST_SCRIPTED;
    else if (strcmp(val, "internal") == 0) s->service_type = ST_INTERNAL;
    else if (strcmp(val, "triggered") == 0) s->service_type = ST_TRIGGERED;
    else report_setting_error_pos(position, "type", "service type must be one of: \"scripted\","
            " \"process\", \"bgprocess\", \"internal\" or \"triggered\"");
}

/* Recognise one `options` word. Upstream matches each word exactly; the previous
 * implementation used strstr over the whole value, so `options = xstarts-on-console` set
 * the console flag and `starts-log` was silently impossible to spell (only "log-ready"
 * matched). Words map to the same flags, including upstream's side effects: naming any
 * console mode clears the other two. The three console modes are exclusive in both
 * directions - `runs-on-console` clears `shares-console` as well (upstream
 * load-service.h:2398-2401), because `shares_console` decides whether the child is started
 * in the foreground while `runs_on_console` decides whether the console is retained. */
static bool apply_onstart_flag(service_flags_t *flags, const char *word)
{
    if (strcmp(word, "starts-rwfs") == 0) {
        flags->rw_ready = true;
    }
    else if (strcmp(word, "starts-log") == 0) {
        flags->log_ready = true;
    }
    else if (strcmp(word, "runs-on-console") == 0) {
        flags->runs_on_console = true;
        flags->starts_on_console = true;
        flags->shares_console = false;
    }
    else if (strcmp(word, "starts-on-console") == 0) {
        flags->starts_on_console = true;
        flags->shares_console = false;
    }
    else if (strcmp(word, "shares-console") == 0) {
        flags->shares_console = true;
        flags->runs_on_console = false;
        flags->starts_on_console = false;
    }
    else if (strcmp(word, "unmask-intr") == 0) {
        flags->unmask_intr = true;
    }
    else if (strcmp(word, "pass-cs-fd") == 0) {
        flags->pass_cs_fd = true;
    }
    else if (strcmp(word, "start-interruptible") == 0) {
        flags->start_interruptible = true;
    }
    else if (strcmp(word, "skippable") == 0) {
        flags->skippable = true;
    }
    else if (strcmp(word, "signal-process-only") == 0) {
        flags->signal_process_only = true;
    }
    else if (strcmp(word, "always-chain") == 0) {
        flags->always_chain = true;
    }
    else if (strcmp(word, "kill-all-on-stop") == 0) {
        flags->kill_all_on_stop = true;
    }
#if SUPPORT_CAPABILITIES
    /* Upstream guards this word the same way, and for the same reason: the child issues
     * PR_SET_NO_NEW_PRIVS inside the SUPPORT_CAPABILITIES block of proc-service.c, so on a
     * build without libcap the option could only be stored, never applied. Accepting it there
     * would report a restriction as configured that the child never receives; falling through
     * to the unknown-option error is what the reference implementation does. */
    else if (strcmp(word, "no-new-privs") == 0) {
        flags->no_new_privs = true;
    }
#endif
    else {
        return false;
    }
    return true;
}

static void handle_onstart_flags(daemon_settings_t *s, const char *val,
        [[maybe_unused]] setting_op_t op, [[maybe_unused]] const char *service_name,
        file_pos_ref_t position)
{
    /* Upstream writes each word straight into the record's flags, so 'options' accumulates
     * across lines for both '=' and '+=' and the console exclusivity is decided by the order
     * of the words, not by the operator. Testing the words on a copy reproduces that
     * (including "options = shares-console" followed by "options += runs-on-console", where
     * '|=' of a separately parsed word mask would have left shares_console set), and keeps
     * the record untouched when a word turns out to be a typo. */
    service_flags_t flags = s->onstart_flags;

    const char *p = val;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') p++;
        const char *word = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') p++;
        if (p == word) break;

        size_t wlen = (size_t)(p - word);
        char buf[64];
        if (wlen >= sizeof(buf)) wlen = sizeof(buf) - 1;
        memcpy(buf, word, wlen);
        buf[wlen] = '\0';

        if (!apply_onstart_flag(&flags, buf)) {
            /* Unknown words are a typo, not a hint to ignore: upstream rejects the line
             * with exactly this text and no setting prefix, and stops at the first one. */
            report_setting_error_pos(position, "options", "unknown option: %s", buf);
            return;
        }
    }

    s->onstart_flags = flags;
}

/* Publish "DINIT_SERVICE=<name>" into env. environment_set_var() copies the
 * string, so the constructed buffer is RAII-owned here. */
static bool export_service_name_to(environment_t *env, const char *service_name)
{
    size_t nlen = strlen(service_name);
    size_t envname_sz;
    if (ckd_add(&envname_sz, sizeof("DINIT_SERVICE="), nlen)) return false;
    _cleanup_free_ char *envname = (char *)malloc(envname_sz);
    if (envname == nullptr) return false;
    memcpy(envname, "DINIT_SERVICE=", sizeof("DINIT_SERVICE=") - 1);
    memcpy(envname + sizeof("DINIT_SERVICE=") - 1, service_name, nlen + 1);
    return environment_set_var(env, envname, false);
}

/* Anchor a deferred dependency-directory scan to the directory of the file that named the
 * directory. The scan happens after the whole description has been read, when the input frame
 * (and its directory descriptor) is already gone, so the descriptor is duplicated here. The
 * consequence is that "depends-on.d = dropins" inside an '@include'd fragment looks for
 * "dropins" beside the fragment, which is what upstream does - it scans while the line is
 * being read, against input_stack.current_file_name(). Leaving the scan anchored to the
 * top-level description silently changed the dependency set (issue #172).
 * With no frame directory (a synthetic stack) the caller keeps the old cwd-relative
 * resolution, which is also upstream's answer when the name has no directory part. */
/* One dependency directory named in a service description, together with the directory of the
 * file that named it: a relative 'x.d' resolves beside that file, which inside an '@include'
 * fragment is the fragment's directory, not the top-level description's (issue #172). Deferring
 * the scan means the input frame is gone by then, so the descriptor is duplicated here. */

static bool dep_dir_named_add(daemon_settings_t *s, const char *path, dep_dir_kind_t kind,
        file_pos_ref_t position, const char *service_name)
{
    unsigned errs_before = load_description_errors;
    char *copy = strdup(path);
    if (copy == nullptr) {
        report_oom_in_description(position, service_name);
        return false;
    }
    if (s->dep_dirs_count == s->dep_dirs_cap
            && !c23_array_grow(s->dep_dirs, s->dep_dirs_cap, 4)) {
        free(copy);
        report_oom_in_description(position, service_name);
        return false;
    }
    int fd = -1;
    if (current_input_dir_fd >= 0) {
        fd = bp_dup(current_input_dir_fd);
        if (fd < 0) {
            int dup_errno = errno;
            free(copy);
            report_parse_error(position, service_name,
                    "cannot duplicate service directory descriptor: %s", strerror(dup_errno));
            errno = dup_errno;
            return false;
        }
    }
    s->dep_dirs[s->dep_dirs_count].path = copy;
    s->dep_dirs[s->dep_dirs_count].dir_fd = fd;
    s->dep_dirs[s->dep_dirs_count].kind = kind;
    s->dep_dirs[s->dep_dirs_count].insert_at = kind == DEP_DIR_WAITS_FOR
            ? s->waits_for.count : s->depends.count;
    s->dep_dirs[s->dep_dirs_count].order = s->dep_order_next++;
    s->dep_dirs_count++;
    (void)errs_before;
    return true;
}

/* Replace *dst with a fresh copy of str. On OOM the old value stays intact
 * (no half-written state in a description we are about to abandon) and the
 * parse error is reported with the original message. */
static bool replace_strdup(char **dst, const char *str, file_pos_ref_t position,
        const char *service_name)
{
    char *copy = strdup(str);
    if (copy == nullptr) {
        report_oom_in_description(position, service_name);
        return false;
    }
    free(*dst);
    *dst = copy;
    return true;
}

/* Apply a command setting. `+=` extends an existing command while keeping the
 * earlier part positions aligned; `=` replaces both the value and the parts.
 * Note ha_string_free() (not ha_string_clear()) before stealing val's buffer:
 * clear only NUL-terminates and would leak the previous command buffer. */
static bool apply_command_setting(ha_string_t *dst, setting_part_position_t **dst_parts,
        ha_string_t *val, setting_part_position_t **parts, setting_op_t op)
{
    if (op == SO_PLUSASSIGN) {
        /* '+=' never replaces: upstream's read_setting_value() appends to the accumulated value
         * and appends the new part positions to the existing ones, using the delimiter only when
         * the value is non-empty. Testing the value length here to choose between append and
         * replace threw away an existing argument that happened to be empty:
         *   command = ""            -> one argument, range [0,0)
         *   command += /bin/echo    -> that empty argument stays argument 0, so the executable
         *                              is still '' and '/bin/echo' is argument 1
         * The port instead replaced the command and ran /bin/echo. */
        unsigned offset = (unsigned)dst->str_len;
        bool need_delim = dst->str_len != 0;
        if (need_delim) {
            if (!ha_string_append_char(dst, ' ')) return false;
            offset += 1;
        }
        if (!ha_string_append_cstr(dst, ha_string_cstr(val))) {
            return false;
        }
        return part_positions_append_shifted(dst_parts, *parts, offset);
    }
    ha_string_free(dst);
    part_positions_clear(dst_parts);
    *dst = *val;
    val->str_data = nullptr;
    val->str_len = 0;
    *dst_parts = *parts;
    *parts = nullptr;
    return true;
}

/* Record one resource limit from a description.
 *
 * Failing to allocate the entry is a load error, not a reason to carry on without the limit: a
 * service whose description asked for a limit and started with the inherited one instead would be
 * running under restrictions nobody wrote, and nothing in its state would show the difference.
 * Upstream fails the load here as well, by letting the equivalent allocation throw. */
static void apply_rlimit_setting(daemon_settings_t *s, const ha_string_t *val,
        file_pos_ref_t position, const char *service_name, const char *setting, int resource_id)
{
    service_rlimits_t *rl = find_rlimits(&s->rlimits, resource_id);
    if (rl == nullptr) {
        report_oom_in_description(position, service_name);
        return;
    }
    parse_rlimit(ha_string_cstr(val), position, service_name, setting, rl);
}

static void process_service_line(void *ctx, [[maybe_unused]] const char *line,
        file_pos_ref_t position, const char *setting, setting_op_t op, char *i, const char *end)
{
    daemon_settings_t *s = (daemon_settings_t *)ctx;
    const char *service_name = s->name;

    _cleanup_ha_string_ ha_string_t val;
    ha_string_init(&val);
    _cleanup_part_positions_ setting_part_position_t *parts = nullptr;
    if (!read_setting_value(&val, op, position, &i, end, &parts, ' ')) {
        /* The value was malformed (reported already); upstream abandons the line, so the
         * setting must not take effect: a dependency must not be registered from a value
         * that failed to parse. */
        return;
    }

    /* Which setting this line is, and what may be done with it, both come from
     * all_settings[] (settings.c). Unknown names are still reported after the value
     * has been read and substituted, so the diagnostics for a malformed line stay
     * in the same order they have always been in. */
    const setting_details_t *details = lookup_setting(setting);
    const setting_id_t sid = (details != nullptr) ? details->setting_id
            : SETTING_LAST; /* sentinel: no such setting in the table */

    /* '+=' is only defined for the accumulating settings; upstream rejects it
     * everywhere else before the value is even looked at. */
    if (op == SO_PLUSASSIGN && details != nullptr && !details->supp_plus_assign) {
        report_parse_error(position, service_name, "cannot use '+=' with setting '%s'", setting);
        return;
    }

    if (s->env_only_pass && !(details != nullptr && details->env_pre_pass)) {
        /* Pre-pass: only the settings which define the substitution environment matter
         * here; the value has been consumed so that parsing continues in step. Which
         * settings those are is a property of the settings table (env_pre_pass), so adding
         * one there cannot leave the pre-pass behind. */
        return;
    }

    /* Resolve $VAR / ${VAR...} / $/word-split / $$ references. Upstream does this
     * inside read_setting_value(); here it is a separate pass over the finished
     * value so that the part list stays in sync with the substituted text. */
    load_set_value_pos(position);
    unsigned errs_before_subst = load_description_errors;
    /* Which environment this value is substituted from is a property of the setting, not of
     * its position in the file: upstream resolves the dependency-name settings and the
     * env-file path while reading (main environment only) and everything else in finalise()
     * (service environment). See resolve_var_service(), which also chains to the caller's
     * resolver when one was given. */
    /* Only the settings the reference implementation resolves are resolved. A '$' anywhere else
     * is an ordinary character there: `term-signal = $` is an unknown signal, `restart-limit-count
     * = $` is "invalid numeric characters", and a value that happens to contain a shell fragment
     * stays intact. Substituting every setting turned all three into substitution errors, and
     * made descriptions that upstream loads fail here. */
    if (details != nullptr && (details->value_subst || details->pre_load_subst)) {
        s->subst_pre_load = details->pre_load_subst;
        value_var_subst(setting, &val, &parts, resolve_var_service, s, s->argval);
        s->subst_pre_load = false;
    }
    if (load_description_errors != errs_before_subst) {
        /* Upstream throws out of the line at this point, so nothing from a value whose
         * substitution failed is stored. Continuing anyway was storing the literal "$"
         * and then reporting a second, unrelated error about it. Other errors in the file
         * are still collected; it is the line that is abandoned, not the parse. */
        return;
    }

    /* Names get validated before anything is stored, from the table's name_kind
     * rather than from per-case checks. This is the one place the rule lives. */
    if (!validate_name_setting(details, ha_string_cstr(&val), service_name, position)) {
        return;
    }

    switch (sid) {
    case SETTING_TYPE: {
        handle_service_type(s, ha_string_cstr(&val), position);
    } break;
    case SETTING_COMMAND: {
        if (!apply_command_setting(&s->command, &s->command_offsets, &val, &parts, op)) {
            report_oom_in_description(position, service_name);
            return;
        }
    } break;
    case SETTING_STOP_COMMAND: {
        if (!apply_command_setting(&s->stop_command, &s->stop_command_offsets, &val, &parts, op)) {
            report_oom_in_description(position, service_name);
            return;
        }
    } break;
    case SETTING_WORKING_DIR: {
        if (!replace_strdup(&s->working_dir, ha_string_cstr(&val), position, service_name))
            return;
    } break;
    case SETTING_PID_FILE: {
        if (!replace_strdup(&s->pid_file, ha_string_cstr(&val), position, service_name))
            return;
    } break;
    case SETTING_LOAD_OPTIONS: {
        for (setting_part_position_t *p = parts; p != nullptr; p = p->next) {
            size_t len = p->end - p->start;
            const char *opt = ha_string_cstr(&val) + p->start;
            if (len == 18 && strncmp(opt, "export-passwd-vars", 18) == 0) {
                s->export_passwd_vars = true;
            }
            else if (len == 19 && strncmp(opt, "export-service-name", 19) == 0) {
                /* Only the flag is recorded here. The variable itself is put into the
                 * substitution environment by build_subst_environment(), which runs after the
                 * pre-pass and in upstream's order (passwd vars, then DINIT_SERVICE, then the
                 * selected env-file), so '$DINIT_SERVICE' is visible to every setting in the
                 * file and an env-file may still override it. */
                s->export_service_name = true;
            }
            else if (len == 8 && strncmp(opt, "sub-vars", 8) == 0) {
                /* no-op: accepted for backwards compatibility (upstream does the same) */
            }
            else {
                char optbuf[64];
                size_t n = len < sizeof(optbuf) - 1 ? len : sizeof(optbuf) - 1;
                memcpy(optbuf, opt, n);
                optbuf[n] = '\0';
                report_setting_error_pos(position, "load-options", "unknown load option: %s", optbuf);
                return;
            }
        }
    } break;
    case SETTING_ENV_FILE: {
        /* Only the last setting counts, and nothing is opened here: upstream stores the path
         * (plus the directory it was resolved against) and reads that single file once the
         * whole description is complete. Reading it at the directive instead meant an
         * env-file that a later line overrides -- or clears with an empty value -- could
         * still fail the load, which upstream never even opens.
         *
         * The file is read by build_subst_environment(), after the env-only pre-pass has
         * found the final selection. */
        if (s->env_file_dir_fd >= 0) {
            bp_close(s->env_file_dir_fd);
            s->env_file_dir_fd = -1;
        }
        if (ha_string_cstr(&val)[0] == '\0') {
            /* Empty means "no environment file": upstream's read on an empty name is a
             * no-op, and treating it as a path to open made a blank line a hard error. */
            free(s->env_file);
            s->env_file = nullptr;
            break;
        }
        if (!replace_strdup(&s->env_file, ha_string_cstr(&val), position, service_name))
            return;
        /* A relative path is anchored to the directory of the file the directive appears in,
         * which is the current input frame's resolve directory -- not the service
         * description's directory and not the daemon's working directory. Upstream duplicates
         * input_pos.get_resolve_fd() here for the same reason: the frame is gone by the time
         * the file is read. */
        if (s->env_file[0] != '/' && current_input_dir_fd >= 0) {
            s->env_file_dir_fd = bp_dup(current_input_dir_fd);
            if (s->env_file_dir_fd == -1) {
                /* Falling back to -1 would resolve the path against the daemon's working
                 * directory: the load would fail with ENOENT, or silently read a same-named
                 * file that has nothing to do with this service. */
                int dup_errno = errno;
                report_service_error(service_name,
                        "cannot duplicate service directory descriptor: %s",
                        strerror(dup_errno));
                errno = dup_errno;
                return;
            }
        }
    } break;
    case SETTING_SOCKET_LISTEN: {
        if (!replace_strdup(&s->socket_path, ha_string_cstr(&val), position, service_name))
            return;
    } break;
    case SETTING_SOCKET_PERMISSIONS: {
        s->socket_perms = parse_perms(position, ha_string_cstr(&val), service_name,
                "socket-permissions");
    } break;
    case SETTING_SOCKET_UID: {
        s->socket_uid = parse_uid_param(position, ha_string_cstr(&val), service_name,
                "socket-uid", &s->socket_uid_gid);
    } break;
    case SETTING_SOCKET_GID: {
        s->socket_gid = parse_gid_param(position, ha_string_cstr(&val), service_name,
                "socket-gid");
    } break;
    case SETTING_DEPENDS_ON: {
        /* One dependency per setting. Upstream does not split the value on
         * whitespace: a list written on one line is a single (invalid) name.
         * The name has already been validated against the table's SV_DEP_NAME. */
        _cleanup_free_ char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr || !daemon_settings_add_dep(s, dn, DT_REGULAR)) {
            report_oom_in_description(position, service_name);
            return;
        }
        dn = nullptr;  /* ownership moved into s->depends */
    } break;
    case SETTING_DEPENDS_MS: {
        /* One dependency per setting. Upstream does not split the value on
         * whitespace: a list written on one line is a single (invalid) name.
         * The name has already been validated against the table's SV_DEP_NAME. */
        _cleanup_free_ char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr || !daemon_settings_add_dep(s, dn, DT_MILESTONE)) {
            report_oom_in_description(position, service_name);
            return;
        }
        dn = nullptr;  /* ownership moved into s->depends */
    } break;
    case SETTING_WAITS_FOR: {
        /* One dependency per setting. Upstream does not split the value on
         * whitespace: a list written on one line is a single (invalid) name.
         * The name has already been validated against the table's SV_DEP_NAME. */
        _cleanup_free_ char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr || !daemon_settings_add_dep(s, dn, DT_WAITS_FOR)) {
            report_oom_in_description(position, service_name);
            return;
        }
        dn = nullptr;  /* ownership moved into s->waits_for */
    } break;
    case SETTING_WAITS_FOR_D: {
        if (!dep_dir_named_add(s, ha_string_cstr(&val), DEP_DIR_WAITS_FOR, position,
                service_name))
            return;
    } break;
    case SETTING_DEPENDS_ON_D: {
        if (!dep_dir_named_add(s, ha_string_cstr(&val), DEP_DIR_DEPENDS_ON, position,
                service_name))
            return;
    } break;
    case SETTING_DEPENDS_MS_D: {
        if (!dep_dir_named_add(s, ha_string_cstr(&val), DEP_DIR_DEPENDS_MS, position,
                service_name))
            return;
    } break;
    case SETTING_BEFORE: {
        /* Same rule as the dependency settings: the whole value is one name. */
        _cleanup_free_ char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr) {
            report_oom_in_description(position, service_name);
            return;
        }
        char **slot = (char **)dvec_push_back(&s->before_svcs);
        if (slot == nullptr) {
            /* Reserve the slot after the copy: growing first would leave a NULL entry
             * behind in a vector the load is about to abandon anyway, but the order
             * keeps the failure path free of half-written state. */
            report_oom_in_description(position, service_name);
            return;
        }
        *slot = dn;
        dn = nullptr;  /* ownership moved into s->before_svcs */
    } break;
    case SETTING_AFTER: {
        /* Same rule as the dependency settings: the whole value is one name. */
        _cleanup_free_ char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr) {
            report_oom_in_description(position, service_name);
            return;
        }
        char **slot = (char **)dvec_push_back(&s->after_svcs);
        if (slot == nullptr) {
            /* Reserve the slot after the copy: growing first would leave a NULL entry
             * behind in a vector the load is about to abandon anyway, but the order
             * keeps the failure path free of half-written state. */
            report_oom_in_description(position, service_name);
            return;
        }
        *slot = dn;
        dn = nullptr;  /* ownership moved into s->after_svcs */
    } break;
    case SETTING_PREPARED_BY: {
        _cleanup_free_ char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr || !daemon_settings_add_dep(s, dn, DT_PREPARED_BY)) {
            report_oom_in_description(position, service_name);
            return;
        }
        dn = nullptr;  /* ownership moved into s->depends */
    } break;
    case SETTING_CHAIN_TO: {
        if (!replace_strdup(&s->chain_to_name, ha_string_cstr(&val), position, service_name))
            return;
    } break;
    case SETTING_CONSUMER_OF: {
        const char *v = ha_string_cstr(&val);
        if (strcmp(v, service_name) == 0) {
            report_parse_error(position, service_name, "service cannot be its own consumer");
        }
        else {
            free(s->consumer_of_name);
            s->consumer_of_name = strdup(v);
            if (s->consumer_of_name == nullptr) {
                report_oom_in_description(position, service_name);
                return;
            }
        }
    } break;
    case SETTING_LOG_TYPE: {
        handle_log_type(s, ha_string_cstr(&val), position);
    } break;
    case SETTING_LOGFILE: {
        if (!replace_strdup(&s->logfile, ha_string_cstr(&val), position, service_name))
            return;
        /* Upstream: naming a log file implicitly selects file logging unless log-type gave
         * an explicit mode. */
        if (s->logfile[0] != '\0' && s->log_type == LT_NONE) s->log_type = LT_LOGFILE;
    } break;
    case SETTING_LOGFILE_PERMISSIONS: {
        s->logfile_perms = parse_perms(position, ha_string_cstr(&val), service_name, setting);
    } break;
    case SETTING_LOGFILE_UID: {
        s->logfile_uid = parse_uid_param(position, ha_string_cstr(&val), service_name, setting,
                &s->logfile_uid_gid);
    } break;
    case SETTING_LOGFILE_GID: {
        s->logfile_gid = parse_gid_param(position, ha_string_cstr(&val), service_name, setting);
    } break;
    case SETTING_LOG_BUFFER_SIZE: {
        s->max_log_buffer_sz = (unsigned)parse_unum_param(position, ha_string_cstr(&val),
                service_name, UINT_MAX / 2);
    } break;
    case SETTING_RESTART: {
        const char *v = ha_string_cstr(&val);
        if (strcmp(v, "yes") == 0 || strcmp(v, "true") == 0) s->auto_restart = ARM_ALWAYS;
        else if (strcmp(v, "no") == 0 || strcmp(v, "false") == 0) s->auto_restart = ARM_NEVER;
        /* Upstream spells this "on-failure"; "failure" is accepted as a legacy alias. */
        else if (strcmp(v, "on-failure") == 0 || strcmp(v, "failure") == 0)
            s->auto_restart = ARM_ON_FAILURE;
        else
            report_setting_error_pos(position, setting,
                    "restart must be one of: \"yes\", \"true\", \"no\", \"false\" or \"on-failure\"");
    } break;
    case SETTING_SMOOTH_RECOVERY: {
        /* Exact words only. The previous prefix test accepted "yellow"/"1abc", which is a
         * silent behaviour change rather than a rejected typo. */
        const char *v = ha_string_cstr(&val);
        if (strcmp(v, "yes") == 0 || strcmp(v, "true") == 0) {
            s->smooth_recovery = true;
        }
        else if (strcmp(v, "no") == 0 || strcmp(v, "false") == 0) {
            s->smooth_recovery = false;
        }
        else {
            report_setting_error_pos(position, setting,
                    "smooth-recovery must be one of: \"yes\", \"true\", \"no\" or \"false\"");
        }
    } break;
    case SETTING_OPTIONS: {
        handle_onstart_flags(s, ha_string_cstr(&val), op, service_name, position);
    } break;
    case SETTING_TERM_SIGNAL:
    case SETTING_TERMSIGNAL: {
        /* "termsignal" is the pre-0.16 spelling, still accepted by upstream. */
        int sn = signal_name_to_number(ha_string_cstr(&val));
        if (sn >= 0) s->term_signal = sn;
        else report_setting_error_pos(position, setting,
                "unknown/unsupported termination signal: %s", ha_string_cstr(&val));
    } break;
    case SETTING_FAILURE_CONDITIONS: {
        const char *v = ha_string_cstr(&val);
        if (strcmp(v, "none") == 0) s->failure_conditions = FC_NONE;
        else if (strcmp(v, "process-fails") == 0) s->failure_conditions = FC_PROCESS_ERR;
        else if (strcmp(v, "process-stops") == 0) s->failure_conditions = FC_PROCESS_TERMINATES;
        else report_parse_error(position, service_name,
                "failure-conditions value can contain only: \"none\", \"process-fails\", and "
                "\"process-stops\"");
    } break;
    case SETTING_RESTART_LIMIT_INTERVAL: {
        /* "" is 0s here, as upstream reads it: the restart limit is then disabled (0 = no
         * limit) rather than left at the 10s default. */
        parse_timespec(position, ha_string_cstr(&val), service_name,
                details->setting_str, &s->restart_interval);
    } break;
    case SETTING_RESTART_DELAY: {
        /* "" is 0s: restart with no delay, as upstream reads it. */
        parse_timespec(position, ha_string_cstr(&val), service_name, "restart-delay",
                &s->restart_delay);
    } break;
    case SETTING_RESTART_LIMIT_COUNT: {
        s->max_restarts = (int)parse_snum_param(position, ha_string_cstr(&val), service_name, 0,
                INT_MAX);
    } break;
    case SETTING_STOP_TIMEOUT: {
        parse_timespec(position, ha_string_cstr(&val), service_name, "stop-timeout",
                &s->stop_timeout);
    } break;
    case SETTING_START_TIMEOUT: {
        parse_timespec(position, ha_string_cstr(&val), service_name, "start-timeout",
                &s->start_timeout);
    } break;
    case SETTING_RUN_AS: {
        s->run_as_uid = parse_uid_param(position, ha_string_cstr(&val), service_name, "run-as",
                &s->run_as_uid_gid);
    } break;
    case SETTING_NICE: {
        /* The bound is upstream's, exactly: it passes INT_MIN/2 .. INT_MAX/2 (see
         * load-service.h, `case setting_id_t::NICE`), not the scheduler's -20..19 band,
         * because the kernel clamps and setpriority() is where an out-of-range value can
         * be reported. Enforcing -20..19 made `nice = 077` -- a valid octal 63 upstream --
         * fail to load. Widening to the full int range would go the other way and accept
         * values upstream rejects, so the halved range stays. */
        s->nice = (int)parse_snum_param(position, ha_string_cstr(&val), service_name,
                INT_MIN / 2, INT_MAX / 2);
        s->nice_is_set = true;
    } break;
    case SETTING_READY_NOTIFICATION: {
        /* Upstream 0.18 syntax: 'ready-notification = pipefd:N' / 'pipevar:VAR'. */
        const char *v = ha_string_cstr(&val);
        if (strncmp(v, "pipefd:", 7) == 0) {
            s->readiness_fd = (int)parse_unum_param(position, v + 7, service_name, INT_MAX);
        }
        else if (strncmp(v, "pipevar:", 8) == 0) {
            if (v[8] == '\0') {
                report_parse_error(position, service_name, "invalid pipevar variable name");
            }
            else {
                free(s->readiness_var);
                s->readiness_var = strdup(v + 8);
                if (s->readiness_var == nullptr) {
                    report_oom_in_description(position, service_name);
                    return;
                }
            }
        }
        else {
            report_setting_error_pos(position, "ready-notification", "unrecognised setting: %s", v);
        }
    } break;
#if SUPPORT_CGROUPS
    case SETTING_RUN_IN_CGROUP: {
        /* An empty value is a no-op, not an error: upstream stores whatever the line held
         * (`settings.run_in_cgroup = read_setting_value(...)`, load-service.h:2024-2026) and every
         * consumer tests the string for emptiness before using it
         * (proc-service.cc: `if (!run_in_cgroup.empty())`), so `run-in-cgroup =` starts the
         * service in the daemon's own cgroup. Refusing here failed a description the daemon
         * runs, which is the one thing a checker must not do. */
        /* The remaining checks are this port's own hardening, and they do reject values upstream
         * accepts verbatim: "/" (or any run of slashes) names the cgroup root, where a
         * cgroup.kill cleanup reaches every process on the system, and a ".." component names a
         * cgroup outside the tree the rest of the code assumes. Both would fail to start at
         * entry time anyway - every start, with the reason visible only in the child's exit
         * status - so the description is rejected as a whole instead. */
        if (ha_string_cstr(&val)[0] == '\0') {
            s->run_in_cgroup = nullptr;
            break;
        }
        /* "/" (or any run of slashes) names the cgroup root. The daemon refuses to start a
         * service placed there - a cgroup-wide kill would reach every process on the system -
         * and a checker that says "No problems found" for a description the daemon will not
         * start is the wrong half to be lenient. */
        const char *cg_val = ha_string_cstr(&val);
        const char *cg_p = cg_val;
        while (*cg_p == '/') cg_p++;
        if (*cg_p == '\0') {
            report_parse_error(position, service_name,
                    "run-in-cgroup cannot name the cgroup root");
            return;
        }
        if (!cgroup_path_valid(ha_string_cstr(&val))) {
            report_parse_error(position, service_name,
                    "invalid path '%s' (a '..' component is not allowed)", ha_string_cstr(&val));
            return;
        }
        if (!replace_strdup(&s->run_in_cgroup, ha_string_cstr(&val), position, service_name))
            return;
    } break;
#endif
#if SUPPORT_CAPABILITIES
    case SETTING_CAPABILITIES: {
        /* libcap's text format is comma-separated ("cap_chown,cap_net_bind_service") and
         * rejects blanks, so the value is handed over verbatim - exactly what upstream does
         * with its comma-separated read_setting_value() result. */
        const char *list = ha_string_cstr(&val);
        cap_iab_wrapper_free(&s->capabilities);
        if (!cap_iab_wrapper_parse(&s->capabilities, list)) {
            /* Capture first: reporting goes through code that may set errno itself. */
            int parse_errno = errno;
            if (parse_errno == ENOMEM) {
                /* libcap could not allocate, so the text was never judged: the load fails as an
                 * allocation failure, matching upstream's bad_alloc, rather than claiming the
                 * description is malformed (issue #145). */
                report_oom_in_description(position, service_name);
            }
            else {
                report_setting_error_pos(position, "capabilities", "invalid capabilities: %s", list);
            }
        }
    } break;
    case SETTING_SECUREBITS: {
        if (op != SO_PLUSASSIGN) s->secbits = 0;
        for (setting_part_position_t *p = parts; p != nullptr; p = p->next) {
            size_t plen = p->end - p->start;
            const char *ptxt = ha_string_cstr(&val) + p->start;
            unsigned long bit;
            if (plen == 9 && strncmp(ptxt, "keep-caps", 9) == 0) bit = SECBIT_KEEP_CAPS;
            else if (plen == 16 && strncmp(ptxt, "keep-caps-locked", 16) == 0)
                bit = SECBIT_KEEP_CAPS_LOCKED;
            else if (plen == 15 && strncmp(ptxt, "no-setuid-fixup", 15) == 0)
                bit = SECBIT_NO_SETUID_FIXUP;
            else if (plen == 22 && strncmp(ptxt, "no-setuid-fixup-locked", 22) == 0)
                bit = SECBIT_NO_SETUID_FIXUP_LOCKED;
            else if (plen == 6 && strncmp(ptxt, "noroot", 6) == 0) bit = SECBIT_NOROOT;
            else if (plen == 13 && strncmp(ptxt, "noroot-locked", 13) == 0)
                bit = SECBIT_NOROOT_LOCKED;
            else {
                _cleanup_free_ char *tmp = strndup(ptxt, plen);
                report_setting_error_pos(position, "securebits", "unknown securebits flag: %s",
                        tmp != nullptr ? tmp : "?");
                /* Upstream throws service_description_exc at the first unknown flag, which
                 * abandons the rest of this setting's word list. Keep the bits accepted so
                 * far and stop scanning, otherwise a description with two bad flags reports
                 * two messages where the reference reports one. */
                break;
            }
            s->secbits |= bit;
        }
    } break;
#endif
#if SUPPORT_IOPRIO
    case SETTING_IOPRIO: {
        const char *v = ha_string_cstr(&val);
        s->ioprio_is_set = true;
        if (strcmp(v, "none") == 0) {
            s->ioprio = 0;
        }
        else if (strncmp(v, "realtime:", 9) == 0) {
            s->ioprio = IOPRIO_PRIO_VALUE(IOPRIO_CLASS_RT,
                    (int)parse_unum_param(position, v + 9, service_name, 7));
        }
        else if (strncmp(v, "best-effort:", 12) == 0) {
            s->ioprio = IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE,
                    (int)parse_unum_param(position, v + 12, service_name, 7));
        }
        else if (strcmp(v, "idle") == 0) {
            s->ioprio = IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0);
        }
        else {
            report_setting_error_pos(position, "ioprio", "invalid value for ioprio: %s", v);
        }
    } break;
#endif
#if SUPPORT_OOM_ADJ
    case SETTING_OOM_SCORE_ADJ: {
        s->oom_adj_is_set = true;
        s->oom_adj = (short)parse_snum_param(position, ha_string_cstr(&val), service_name,
                -1000, 1000);
    } break;
#endif
    case SETTING_RLIMIT_NOFILE: {
        apply_rlimit_setting(s, &val, position, service_name, setting, RLIMIT_NOFILE);
    } break;
    case SETTING_RLIMIT_CORE: {
        apply_rlimit_setting(s, &val, position, service_name, setting, RLIMIT_CORE);
    } break;
    case SETTING_RLIMIT_DATA: {
        apply_rlimit_setting(s, &val, position, service_name, setting, RLIMIT_DATA);
    } break;
    case SETTING_RLIMIT_ADDRSPACE: {
        apply_rlimit_setting(s, &val, position, service_name, setting, RLIMIT_AS);
    } break;
    case SETTING_INITTAB_ID: {
#if USE_UTMPX
        const char *v = ha_string_cstr(&val);
        /* Bounded by the utmp record field it is copied into, exactly like upstream. */
        if (strlen(v) > sizeof(((struct utmpx *)0)->ut_id)) {
            report_parse_error(position, service_name, "inittab-id setting is too long");
        }
        else {
            free(s->inittab_id);
            s->inittab_id = strdup(v);
            if (s->inittab_id == nullptr) {
                report_oom_in_description(position, service_name);
                return;
            }
        }
#endif
    } break;
    case SETTING_INITTAB_LINE: {
#if USE_UTMPX
        const char *v = ha_string_cstr(&val);
        if (strlen(v) > sizeof(((struct utmpx *)0)->ut_line)) {
            report_parse_error(position, service_name, "inittab-line setting is too long");
        }
        else {
            free(s->inittab_line);
            s->inittab_line = strdup(v);
            if (s->inittab_line == nullptr) {
                report_oom_in_description(position, service_name);
                return;
            }
        }
#endif
    } break;
    case SETTING_LAST: {
        report_parse_error(position, service_name, "unknown setting: '%s'.", setting);
    }

    }

}

/* --------------------------------------------------------------------------
 * find_service_file
 * -------------------------------------------------------------------------- */

/* Open the directory containing `path`, for resolving relative includes and env-files.
 * AT_FDCWD is returned only when the path has no directory part (the file really does live
 * in the working directory); a directory that cannot be opened is reported as -errno, which
 * the callers treat as a load failure. Substituting AT_FDCWD for a directory that failed to
 * open - what this did - resolves relative '@include' and 'env-file' paths against the
 * daemon's working directory instead, so a same-named file there is silently consumed. */
static int open_parent_dir_fd(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == nullptr) return AT_FDCWD;

    char dir[PATH_MAX];
    size_t len = (slash == path) ? 1 : (size_t)(slash - path);
    if (len >= sizeof(dir)) return -ENAMETOOLONG;
    memcpy(dir, path, len);
    dir[len] = '\0';

    /* Upstream's open_with_dir() asks for O_PATH on Linux: traversing a directory needs
     * search permission, not read permission, and O_RDONLY made a service directory that is
     * searchable but not listable (mode 0711, or a restrictive ACL) look unopenable. The
     * descriptor is only ever used as the dirfd of openat()/dup, for which O_PATH suffices. */
#ifdef O_PATH
    int fd = bp_open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
#else
    int fd = bp_open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
    return fd >= 0 ? fd : -errno;
}

/* True when open_parent_dir_fd() failed outright: every negative value except AT_FDCWD. */
static inline bool dir_fd_failed(int fd)
{
    return fd < 0 && fd != AT_FDCWD;
}

/* Find and open a service description. `file_fd_out` receives an open read descriptor for
 * the description and `parent_fd_out` the descriptor of its *real* parent directory - for a
 * description that is a symbolic link, the directory containing the link target, exactly as
 * upstream's open_with_dir() returns. Relative '@include' and 'env-file' paths resolve against
 * that descriptor, so a symlinked service resolves them beside its target rather than beside
 * the link. `full_path` receives the lexical "<dir>/<name>" form for diagnostics.
 *
 * The name is resolved against every configured service directory the way upstream passes it
 * to open_with_dir(service_dir, name): a relative name containing '/' is relative to each
 * service directory, not to the daemon's working directory (an absolute name stays absolute).
 *
 * The first errno other than ENOENT is remembered and reported, as upstream does: a
 * description file that exists but cannot be opened is not "not found". */
static int find_service_file(const service_dir_pathlist_t *dirs, const char *name,
        char *full_path, size_t full_path_len, int *file_fd_out, int *parent_fd_out)
{
    int fail_errno = 0;
    for (size_t d = 0; d < dirs->count; d++) {
        const char *dir = dirs->entries[d].dir;
        int n = snprintf(full_path, full_path_len, "%s/%s", dir, name);
        if (n < 0 || (size_t)n >= full_path_len) return -ENAMETOOLONG;

        open_with_dir_result_t fds = open_with_dir(dir, name, AT_FDCWD);
        if (fds.file_fd >= 0) {
            *file_fd_out = fds.file_fd;
            *parent_fd_out = fds.parent_fd;
            return 0;
        }
        int err = fds.file_fd < 0 ? -fds.file_fd : EIO;
        if (err != ENOENT && fail_errno == 0) fail_errno = err;
    }
    return fail_errno != 0 ? -fail_errno : -ENOENT;
}

/* --------------------------------------------------------------------------
 * create_service_from_settings
 * -------------------------------------------------------------------------- */

/* Returns false when a setting could not be installed. Callers must not report success then: a
 * reload that answers "reloaded" while a setting stayed behind is what #72 was about. */
/* Put every optional setting back to the value a freshly initialised record carries.
 *
 * The apply pass below sets only the settings the description actually contains, which is what
 * makes this necessary: without it, a reload whose description dropped `env-file` (or the working
 * directory, the readiness variable, the rlimits, the logfile, the privilege overrides, the nice /
 * ioprio / oom-score-adj adjustments, the cgroup, the capabilities or the stop command) kept the
 * old value forever while reporting the reload as successful. Upstream gets the same result by
 * moving an unset value into place.
 *
 * Run-time state - pids, the log buffer, the acquisition counts, the exec argv, the recorded
 * environment - is deliberately left alone. The record may be stopped, but it is not new. */
static void reset_optional_proc_settings(base_process_service_t *bps)
{
    free(bps->working_dir);
    bps->working_dir = nullptr;
    free(bps->env_file);
    bps->env_file = nullptr;
    free(bps->notification_var);
    bps->notification_var = nullptr;
    bps->force_notification_fd = -1;

    dvec_free(&bps->rlimits);
    dvec_init(&bps->rlimits, sizeof(service_rlimits_t));

#if SUPPORT_CGROUPS
    free(bps->run_in_cgroup);
    bps->run_in_cgroup = nullptr;
#endif

    free(bps->logfile);
    bps->logfile = nullptr;
    bps->logfile_perms = 0;
    bps->logfile_uid = (uid_t)-1;
    bps->logfile_gid = (gid_t)-1;

    bps->nice = 0;
    bps->nice_is_set = false;
#if SUPPORT_OOM_ADJ
    bps->oom_adj = 0;
    bps->oom_adj_is_set = false;
#endif
#if SUPPORT_IOPRIO
    bps->ioprio = -1;
#endif

    bps->run_as_uid = (uid_t)-1;
    bps->run_as_gid = (gid_t)-1;

#if SUPPORT_CAPABILITIES
    /* Through the setter: it releases the inherited IAB. Passing NULL means "no capabilities of
     * our own", which is what a record that never mentioned them has. */
    base_process_service_set_cap(bps, nullptr, 0);
#endif

    /* A description that dropped `stop-command` must stop using the old one; the empty argv is
     * how this layer spells "stop with the termination signal alone". */
    base_process_service_set_stop_command(bps, nullptr, nullptr);
}

/* Mirror the uid/gid defaults from upstream service_settings::finalise() that only take
 * effect once parsing has succeeded. `socket-uid` and `logfile-uid` given by name record the
 * account's primary group in *_uid_gid; `logfile_uid`/`logfile_gid` otherwise default to the
 * daemon's own ids so log files are created with an owner dinit can hand over. Without these
 * the *_uid_gid fields were written and never read, and socket_gid/logfile_uid/logfile_gid
 * reached chown() as -1. */
static void finalise_uid_gid_fallbacks(daemon_settings_t *s)
{
    if (s->socket_gid == (gid_t)-1) s->socket_gid = s->socket_uid_gid;
    if (s->logfile_uid == (uid_t)-1) s->logfile_uid = getuid();
    if (s->logfile_gid == (gid_t)-1) s->logfile_gid = s->logfile_uid_gid;
    if (s->logfile_gid == (gid_t)-1) s->logfile_gid = getgid();
}

static bool apply_common_proc_settings(base_process_service_t *bps, daemon_settings_t *settings)
{
    /* 'stop-command' was previously only applied on the reload path (via
     * update_command_and_dependencies()), so a freshly loaded service silently lost its
     * stop command and was stopped with the plain termination signal. */
    if (settings->stop_command.str_len > 0) {
        const char **stop_parts = separate_args(&settings->stop_command,
                settings->stop_command_offsets);
        if (stop_parts == nullptr) {
            /* Keep the settings-owned string out of the record and let the loader reject it:
             * starting a stop command whose argv does not exist only leads to a child that
             * dies before exec, leaving the service stuck in STOPPING. */
            bps->setup_incomplete = true;
        }
        else {
            base_process_service_set_stop_command(bps, &settings->stop_command, stop_parts);
        }
        settings->stop_command_offsets = nullptr;
        ha_string_clear(&settings->stop_command);
    }
    if (settings->working_dir != nullptr) {
        base_process_service_set_working_dir(bps, settings->working_dir);
        settings->working_dir = nullptr;
    }
    if (settings->env_file != nullptr) {
        base_process_service_set_env_file(bps, settings->env_file);
        settings->env_file = nullptr;
    }
    if (settings->run_as_uid != (uid_t)-1) {
        bps->run_as_uid = settings->run_as_uid;
#if USE_INITGROUPS
        /* With initgroups() the child picks its path from the group value alone: a group means
         * "set this group, drop the supplementary ones", the sentinel means "resolve the account
         * with getpwuid() and call initgroups()".
         *
         * Upstream fills in the daemon's own gid for a *numeric* uid and leaves the sentinel for a
         * named one (includes/load-service.h:1891-1896):
         *   run_as_gid = getgid();   // run-as-UID specified by number; inhibit supplementary groups
         * Numeric run-as exists so a service can be described before the passwd database is
         * available (early initramfs), so it must not require a lookup in the child -- it keeps
         * dinit's primary group and drops the supplementary groups. A named run-as names an
         * account, so parse_uid_param() records its primary group in run_as_uid_gid, this branch
         * does not fire, and the child does resolve the account. */
        if (settings->run_as_uid_gid == (gid_t)-1 && settings->run_as_gid == (gid_t)-1) {
            bps->run_as_gid = getgid();
        }
#else
        /* Without initgroups() the child can only apply a literal group, so the account's
         * primary group has to be resolved here; parse_uid_param() supplies it only when
         * `run-as` named a user. */
        if (settings->run_as_gid == (gid_t)-1) {
            bps->run_as_gid = settings->run_as_uid_gid;
        }
#endif
    }
    if (settings->run_as_gid != (gid_t)-1) {
        bps->run_as_gid = settings->run_as_gid;
    }
    if (settings->nice_is_set) {
        base_process_service_set_nice(bps, settings->nice, true);
    }
    /* Readiness notification is a process-service concept: upstream transfers the fd and the
     * variable to the record only in the PROCESS construction branch. A scripted service has no
     * long-running child to notify from, so the setting stays unset here and the caller warns
     * about it (issue #154). bgprocess is refused during validation instead. */
    if (bps->base.record_type == ST_PROCESS) {
        if (settings->readiness_fd >= 0) {
            base_process_service_set_notification_fd(bps, settings->readiness_fd);
        }
        if (settings->readiness_var != nullptr) {
            base_process_service_set_notification_var(bps, settings->readiness_var);
            settings->readiness_var = nullptr;
        }
    }
    if (settings->rlimits.count > 0) {
        base_process_service_set_rlimits(bps, &settings->rlimits);
    }
#if SUPPORT_CGROUPS
    if (settings->run_in_cgroup != nullptr) {
        base_process_service_set_cgroup(bps, settings->run_in_cgroup);
        settings->run_in_cgroup = nullptr;
    }
#endif
#if SUPPORT_CAPABILITIES
    if (settings->capabilities.iab != nullptr || settings->secbits != 0) {
        /* Hand ownership of the IAB to the service: moving it out (instead of copying the
         * pointer and then freeing the source) is what keeps bps->cap_iab from ending up as
         * a dangling pointer that cap_iab_set_proc() would later read as garbage (EINVAL). */
        cap_iab_wrapper_t moved;
        cap_iab_wrapper_init(&moved);
        cap_iab_wrapper_move(&moved, &settings->capabilities);
        base_process_service_set_cap(bps, moved.iab,
                (unsigned int)settings->secbits);
    }
#endif
#if SUPPORT_IOPRIO
    /* `ioprio = none` asks for IOPRIO_CLASS_NONE and encodes as zero - the same value an
     * unspecified setting carries - so the flag, not the value, says whether to apply it.
     * Upstream passes settings.ioprio straight through (default -1) and the child calls
     * ioprio_set() for every value >= 0; gating on "> 0" here silently dropped the explicit
     * reset, leaving the child to inherit the daemon's I/O priority. */
    if (settings->ioprio_is_set) {
        bps->ioprio = settings->ioprio;
    }
#endif
#if SUPPORT_OOM_ADJ
    if (settings->oom_adj_is_set) {
        base_process_service_set_oom_adj(bps, settings->oom_adj, true);
    }
#endif
    if (settings->logfile != nullptr) {
        base_process_service_set_logfile_details(bps, settings->logfile, settings->logfile_perms,
                settings->logfile_uid, settings->logfile_gid);
        settings->logfile = nullptr;
    }
    base_process_service_set_log_mode(bps, settings->log_type);
    bps->log_buf_max = settings->max_log_buffer_sz;
    base_process_service_set_restart_interval(bps, &settings->restart_interval,
            settings->max_restarts);
    base_process_service_set_restart_delay(bps, &settings->restart_delay);
    base_process_service_set_stop_timeout(bps, &settings->stop_timeout);
    base_process_service_set_start_timeout(bps, &settings->start_timeout);
    bps->base.term_signal = settings->term_signal;

    return true;
}
/* Allocate a service record. A failure here is a load error, not "no such service": callers
 * distinguish a missing service from a failed one by load_description_errors, and an entry in a
 * dependency directory that could not be created used to be dropped as if it did not exist. */
static void *alloc_service_record(size_t size)
{
    void *p = malloc(size);
    if (p == nullptr) {
        load_description_errors++;
        if (load_first_error == nullptr) {
            load_first_error = strdup("out of memory creating service record");
        }
    }
    return p;
}

/* Build the environment a description asks for into `out`, which must already be initialised.
 *
 * Split out because both the fresh-load path and the in-place reload path need it: the reload
 * used to keep the environment of the *previous* description, so a service reloaded after its
 * environment directives (or its env-file) changed kept starting with the old variables. */
static bool build_service_environment(const daemon_settings_t *settings, environment_t *out)
{
    /* 'load-options': passwd-derived variables and/or the service name, before the env file, so
     * that a value given in the env file wins (e.g. a service may override SHELL). */
    if (settings->export_passwd_vars
            && !fill_environment_userinfo(settings->run_as_uid, settings->name, out)) {
        return false;
    }
    if (settings->export_service_name && !export_service_name_to(out, settings->name)) {
        return false;
    }
    /* The per-service environment must reach the process dinit eventually execs, not only the
     * load-time substitutions. Applied last so that the env file takes precedence. */
    return environment_merge_from(out, &settings->settings_env);
}

/* The settings every record type carries, plus the service environment, gathered here while
 * nothing has been written to the record yet.
 *
 * The reload path needs this split: reporting a failed reload has to mean the record is exactly as
 * it was, and the settings below used to be committed one setter at a time, so a failure in the
 * second copy left the first one already applied. Preparing the owned strings and the environment
 * up front and committing them in one non-failing step removes that window. */
typedef struct common_record_prep {
    environment_t env;
    char *socket_path;
    char *chain_to_name;
} common_record_prep_t;

static void common_record_prep_init(common_record_prep_t *prep)
{
    environment_init(&prep->env);
    prep->socket_path = nullptr;
    prep->chain_to_name = nullptr;
}

static void common_record_prep_free(common_record_prep_t *prep)
{
    environment_free(&prep->env);
    free(prep->socket_path);
    free(prep->chain_to_name);
    prep->socket_path = nullptr;
    prep->chain_to_name = nullptr;
}

static bool prepare_common_record_settings(const daemon_settings_t *settings,
        common_record_prep_t *prep)
{
    if (!build_service_environment(settings, &prep->env)) {
        return false;
    }
    /* NULL means "no such setting", which is what a description that dropped 'socket-listen' or
     * 'chain-to' asks for; a fresh record starts out empty, so the same value serves both paths. */
    if (settings->socket_path != nullptr) {
        prep->socket_path = strdup(settings->socket_path);
        if (prep->socket_path == nullptr) {
            return false;
        }
    }
    if (settings->chain_to_name != nullptr) {
        prep->chain_to_name = strdup(settings->chain_to_name);
        if (prep->chain_to_name == nullptr) {
            return false;
        }
    }
    return true;
}

/* Commit what prepare_common_record_settings() gathered. Free and assign only: nothing here can
 * fail, which is the point of the split.
 *
 * Deliberately not routed through service_record_set_socket_details()/set_chain_to(): those copy
 * their argument so that a failed copy leaves the old value in place, and calling them here would
 * put a second allocation back into the commit, reintroducing the very window this split closes. */
static void commit_common_record_settings(service_record_t *rval, common_record_prep_t *prep,
        daemon_settings_t *settings)
{
    free(rval->socket_path);
    rval->socket_path = prep->socket_path;
    prep->socket_path = nullptr;
    rval->socket_perms = settings->socket_perms;
    rval->socket_uid = settings->socket_uid;
    rval->socket_gid = settings->socket_gid;

    free(rval->start_on_completion);
    rval->start_on_completion = prep->chain_to_name;
    prep->chain_to_name = nullptr;

    environment_free(&rval->service_env);
    rval->service_env = prep->env;
    environment_init(&prep->env);

    rval->auto_restart = settings->auto_restart;
    rval->smooth_recovery = settings->smooth_recovery;
    rval->onstart_flags = settings->onstart_flags;
    rval->term_signal = settings->term_signal;
    rval->failure_conditions = settings->failure_conditions;

    free(settings->chain_to_name);
    settings->chain_to_name = nullptr;
}

/* The two steps together, for the fresh-load path: there is no previous record to preserve, so
 * preparing and committing back to back is all it needs. */
static bool apply_common_record_settings(service_record_t *rval, daemon_settings_t *settings)
{
    common_record_prep_t prep;
    common_record_prep_init(&prep);
    if (!prepare_common_record_settings(settings, &prep)) {
        common_record_prep_free(&prep);
        return false;
    }
    commit_common_record_settings(rval, &prep, settings);
    common_record_prep_free(&prep);
    return true;
}

/* Report one of the post-parse problems and fail the load. Upstream raises these from
 * service_settings::finalise(), whose report_error functor throws service_load_exc, so they are
 * classified as external failures (SERVICE_LOAD_ERR) rather than rejected settings. */
static bool report_finalise_error(const char *msg)
{
    if (load_first_error == nullptr) {
        load_first_error = strdup(msg);
    }
    /* These carry no position, so the plain and the wrapped form are the same text; a reload
     * reports the plain one. */
    if (load_first_error_plain == nullptr) {
        load_first_error_plain = strdup(msg);
    }
    load_description_errors++;
    load_error_external = in_finalise_checks;
    return false;
}

/* The post-parse checks, in service_settings::finalise()'s order. Order matters because only the
 * first failure is reported, so a description that is wrong twice must fail the same way as
 * upstream: 'command' first, then the two bgprocess checks, then kill-all-on-stop, then
 * consumer-of. */
/* Returns the first problem finalise() would report, or nullptr. Pure: the caller decides
 * *when* to report it, because a fresh load resolves dependencies first and only reports the
 * finalise problem when they are fine (upstream's order), while a reload reports it at once. */
static const char *finalise_settings_problem(const daemon_settings_t *settings)
{
    bool proc_type = settings->service_type == ST_PROCESS
            || settings->service_type == ST_BGPROCESS
            || settings->service_type == ST_SCRIPTED;

    if (proc_type && settings->command.str_len == 0) {
        return "'command' setting not specified.";
    }

    if (settings->service_type == ST_BGPROCESS) {
        if (settings->pid_file == nullptr || settings->pid_file[0] == '\0') {
            return "process ID file ('pid-file') not specified for bgprocess service.";
        }
        if (settings->readiness_fd != -1
                || (settings->readiness_var != nullptr && settings->readiness_var[0] != '\0')) {
            return "readiness notification ('ready-notification') is not supported for"
                    " bgprocess services.";
        }
    }

    if (settings->onstart_flags.kill_all_on_stop
            && settings->service_type != ST_INTERNAL
            && settings->service_type != ST_SCRIPTED) {
        return "kill-all-on-stop can only be set on scripted or internal services.";
    }

    /* Only a service that produces output can consume another's. The port accepted the setting
     * on every type and then quietly did nothing with it; upstream refuses the description. */
    if (settings->service_type != ST_PROCESS && settings->service_type != ST_BGPROCESS
            && settings->consumer_of_name != nullptr && settings->consumer_of_name[0] != '\0') {
        return "only a process or bgprocess service can be a log consumer ('consumer-of')"
                " another service.";
    }

    return nullptr;
}

static service_record_t *create_service_from_settings(dirload_service_set_t *sset,
        daemon_settings_t *settings, [[maybe_unused]] const char *service_arg,
        const char **finalise_problem_out)
{
    service_record_t *rval = nullptr;

    /* finalise() is not *reported* here, but it is evaluated: creating the record consumes the
     * command, so the check cannot be deferred to after it. Upstream validates after the
     * dependencies have been loaded (dependencies are loaded while the description is parsed,
     * finalise() is called at load-service.cc:586), so a description that is wrong twice reports
     * the dependency failure first; the caller holds this answer and reports it once the
     * dependencies are in place. */
    const char *finalise_problem = finalise_settings_problem(settings);
    if (finalise_problem_out != nullptr) {
        *finalise_problem_out = finalise_problem;
    }

    if (settings->service_type == ST_PROCESS || settings->service_type == ST_BGPROCESS
            || settings->service_type == ST_SCRIPTED) {
        if (settings->service_type == ST_BGPROCESS) {
            bgproc_service_t *bs = (bgproc_service_t *)alloc_service_record(sizeof(bgproc_service_t));
            if (bs == nullptr) return nullptr;
            if (!bgproc_service_init(bs, &sset->base, settings->name, &settings->command,
                    settings->command_offsets,
                    nullptr, 0)) {
                free(bs);
                load_description_errors++;
                if (load_first_error == nullptr) {
                    load_first_error = strdup("out of memory creating service record");
                }
                return nullptr;
            }
            if (settings->pid_file != nullptr) {
                bgproc_service_set_pid_file(bs, settings->pid_file);
                settings->pid_file = nullptr;
            }
            if (!apply_common_proc_settings(&bs->base.base, settings)) {
                /* Reported through the record: the check below the switch refuses the
                 * load instead of letting a service start without its env-file. */
                ((base_process_service_t *)&bs->base.base)->setup_incomplete = true;
            }
            rval = &bs->base.base.base;
        }
        else if (settings->service_type == ST_SCRIPTED) {
            if (settings->readiness_fd != -1
                    || (settings->readiness_var != nullptr && settings->readiness_var[0] != '\0')) {
                /* Not an error: upstream accepts the description and simply does not wire the
                 * notification up. Say so instead of accepting it silently (#154). */
                load_log(DLOG_WARN, "Service '%s': 'ready-notification' has no effect for"
                        " scripted services and is ignored.", settings->name);
            }
            scripted_service_t *ss = (scripted_service_t *)alloc_service_record(sizeof(scripted_service_t));
            if (ss == nullptr) return nullptr;
            if (!scripted_service_init(ss, &sset->base, settings->name, &settings->command,
                    settings->command_offsets,
                    nullptr, 0)) {
                free(ss);
                load_description_errors++;
                if (load_first_error == nullptr) {
                    load_first_error = strdup("out of memory creating service record");
                }
                return nullptr;
            }
            if (!apply_common_proc_settings(&ss->base, settings)) {
                /* Reported through the record: the check below the switch refuses the
                 * load instead of letting a service start without its env-file. */
                ((base_process_service_t *)&ss->base)->setup_incomplete = true;
            }
            rval = &ss->base.base;
        }
        else {
            process_service_t *ps = (process_service_t *)alloc_service_record(sizeof(process_service_t));
            if (ps == nullptr) return nullptr;
            if (!process_service_init_default(ps, &sset->base, settings->name, &settings->command,
                    settings->command_offsets,
                    nullptr, 0)) {
                free(ps);
                load_description_errors++;
                if (load_first_error == nullptr) {
                    load_first_error = strdup("out of memory creating service record");
                }
                return nullptr;
            }
            if (!apply_common_proc_settings(&ps->base, settings)) {
                /* Reported through the record: the check below the switch refuses the
                 * load instead of letting a service start without its env-file. */
                ((base_process_service_t *)&ps->base)->setup_incomplete = true;
            }
#if USE_UTMPX
            if (settings->inittab_id != nullptr) {
                process_service_set_utmp_id(ps, settings->inittab_id);
                settings->inittab_id = nullptr;
            }
            if (settings->inittab_line != nullptr) {
                process_service_set_utmp_line(ps, settings->inittab_line);
                settings->inittab_line = nullptr;
            }
#endif
            rval = &ps->base.base;
        }

        ha_string_clear(&settings->command);
        part_positions_clear(&settings->command_offsets);
    }
    else if (settings->service_type == ST_TRIGGERED) {
        triggered_service_t *ts = (triggered_service_t *)alloc_service_record(sizeof(triggered_service_t));
        if (ts == nullptr) return nullptr;
        /* Dependencies are added by update_depenencies() once the names in
         * settings->depends have been resolved to service records; at this point
         * they still hold the dependency name strings. */
        if (!triggered_service_init(ts, &sset->base, settings->name)) {
            service_record_destroy(&ts->base);
            free(ts);
            load_description_errors++;
            if (load_first_error == nullptr) {
                load_first_error = strdup("out of memory creating service record");
            }
            return nullptr;
        }
        rval = &ts->base;
    }
    else {
        service_record_t *svc = (service_record_t *)alloc_service_record(sizeof(service_record_t));
        if (svc == nullptr) return nullptr;
        if (!service_record_init(svc, &sset->base, settings->name)) {
            service_record_destroy(svc);
            free(svc);
            load_description_errors++;
            if (load_first_error == nullptr) {
                load_first_error = strdup("out of memory creating service record");
            }
            return nullptr;
        }
        svc->record_type = settings->service_type;
        rval = svc;
    }

    /* A setting that is stored with a plain copy can fail to be copied (the setters cannot
     * report it). Failing the load here is what keeps the service from running with the
     * setting silently missing -- the same rule the description reader applies to every
     * other allocation (see report_oom_in_description). */
    if (rval != nullptr
            && rval->record_type != ST_INTERNAL
            && rval->record_type != ST_TRIGGERED
            && rval->record_type != ST_PLACEHOLDER
            && ((base_process_service_t *)rval)->setup_incomplete) {
        service_record_destroy_record(rval);
        load_log(DLOG_ERROR, "Service '%s': out of memory", settings->name);
        if (load_first_error == nullptr) load_first_error = strdup("out of memory");
        load_description_errors++;
        load_error_external = false;
        return nullptr;
    }

    /* No record may leave this block without a name: it is the key for every lookup, and
     * every diagnostic prints it. Bail out here instead of carrying a nameless record into
     * dependency resolution (found by oom-tests, injection points 279-495). */
    if (rval != nullptr && service_record_get_name(rval) == nullptr) {
        service_record_destroy_record(rval);
        load_log(DLOG_ERROR, "Service '%s': out of memory", settings->name);
        if (load_first_error == nullptr) load_first_error = strdup("out of memory");
        load_description_errors++;
        load_error_external = false;
        return nullptr;
    }

    /* The environment, the common service flags and the socket / chain-to details. One function
     * serves this path and the reload path: loading without the socket path (or the chain-to
     * target) would start a service whose 'socket-listen' was silently dropped, so a failure
     * here refuses the load. */
    unsigned common_errors_before = load_description_errors;
    if (!apply_common_record_settings(rval, settings)) {
        /* Only an allocation failure here needs this message; when the failure came from a
         * setting applied above (a failed passwd lookup for 'export-passwd-vars' is the one that
         * reaches this path) it has already been reported with its real reason, and upstream
         * propagates that exception without adding anything (issue #191). */
        if (load_description_errors == common_errors_before) {
            load_log(DLOG_ERROR, "%s: error loading: out of memory preparing the environment or "
                    "the record's settings", settings->name);
            load_description_errors++;
            load_error_external = false;
        }
        /* The record is a complete concrete object here - its type-specific init already ran and
         * installed the vtable - so it has to go through its own destructor, the way upstream's
         * destruction of the throwing load does. The common cleanup only clears the base fields
         * and frees the base arrays; the enclosing allocation and everything that type's
         * destructor owns would be abandoned. */
        service_record_destroy_record(rval);
        return nullptr;
    }

    return rval;
}

/* Put the dependency-directory blocks back at the positions their occurrences had among the
 * inline names of the same kind. `dest` holds the inline dependencies (counted by `inline_count`)
 * plus whatever the blocks are merged in; the block contents are copied and the blocks may be
 * freed afterwards. */
typedef struct dep_dir_block {
    size_t at;
    dinit_vector_t deps;
} dep_dir_block_t;

static bool dvec_merge_dep_blocks(dinit_vector_t *dest, size_t inline_count,
        dep_dir_block_t *blocks, size_t nblocks)
{
    dinit_vector_t out;
    dvec_init(&out, dest->elem_size);
    if (!dvec_resize(&out, inline_count)) return false;
    memcpy(out.data, dest->data, inline_count * dest->elem_size);

    /* Rebuild in position order: everything the occurrence at position `at` contributed, then the
     * inline entry that was already there at `at`. */
    dinit_vector_t rebuilt;
    dvec_init(&rebuilt, dest->elem_size);
    size_t k = 0;
    for (size_t at = 0; at <= inline_count; at++) {
        for (size_t b = 0; b < nblocks; b++) {
            if (blocks[b].at != at) continue;
            for (size_t j = 0; j < blocks[b].deps.count; j++) {
                void *slot = dvec_push_back(&rebuilt);
                if (slot == nullptr) {
                    dvec_free(&rebuilt);
                    dvec_free(&out);
                    return false;
                }
                memcpy(slot, dvec_get(&blocks[b].deps, j), dest->elem_size);
            }
        }
        if (at < inline_count) {
            void *slot = dvec_push_back(&rebuilt);
            if (slot == nullptr) {
                dvec_free(&rebuilt);
                dvec_free(&out);
                return false;
            }
            memcpy(slot, dvec_get(&out, at), dest->elem_size);
            k++;
        }
    }
    (void)k;
    dvec_free(&out);
    dvec_free(dest);
    *dest = rebuilt;
    return true;
}

/* Scan a dependency directory named explicitly in the service description
 * ("waits-for.d", "depends-on.d", "depends-ms.d"). A relative path is interpreted relative to
 * the directory holding the service description, as upstream does. These are the only dependency
 * directories: upstream derives every one of them from a setting (src/load-service.cc passes the
 * resolved setting value to process_dep_dir), so there is no implicit "<service>.d" beside the
 * description and nothing is scanned unless the description asks for it.
 * Returns false when an entry cannot be recorded because an allocation failed: the directory is
 * part of the service description, so silently dropping an entry would start the service with a
 * dependency set that differs from the one on disk. Upstream reports the allocation failure as a
 * failed load (std::list::emplace_back throws), and so does this. */
static bool process_named_dep_dir(dirload_service_set_t *sset, const char *service_name,
        int base_dir_fd, const char *service_filename, const char *dirpath,
        dinit_vector_t *deplist, dependency_type_t dep_type, size_t order)
{
    if (dirpath == nullptr || dirpath[0] == '\0') return true;

    /* A relative directory belongs beside the file that named it - which for a setting inside an
     * '@include' fragment is the fragment, not the top-level description (issue #172). That
     * directory is known as a descriptor (base_dir_fd) rather than a path, so the scan opens it
     * with openat() and never has to reconstruct a path at all. The lexical-directory fallback
     * below is for stacks that carry no descriptor. */
    char depdir_path[PATH_MAX];
    int open_base_fd = -1;
    if (dirpath[0] != '/' && base_dir_fd >= 0) {
        if (snprintf(depdir_path, sizeof(depdir_path), "%s", dirpath) >= (int)sizeof(depdir_path)) {
            load_log(DLOG_ERROR, "Service '%s': dependency directory path too long",
                    service_name);
            return true;
        }
        open_base_fd = base_dir_fd;
    }
    else if (dirpath[0] == '/') {
        if (snprintf(depdir_path, sizeof(depdir_path), "%s", dirpath) >= (int)sizeof(depdir_path)) {
            load_log(DLOG_ERROR, "Service '%s': dependency directory path too long",
                    service_name);
            return true;
        }
    }
    else {
        char dir_buf[PATH_MAX];
        const char *slash = service_filename != nullptr ? strrchr(service_filename, '/') : nullptr;
        if (slash == nullptr) {
            dir_buf[0] = '\0';
        }
        else {
            size_t dlen = (size_t)(slash - service_filename) + 1;
            if (dlen >= sizeof(dir_buf)) {
                load_log(DLOG_ERROR, "Service '%s': dependency directory path too long",
                        service_name);
                return true;
            }
            memcpy(dir_buf, service_filename, dlen);
            dir_buf[dlen] = '\0';
        }
        if (snprintf(depdir_path, sizeof(depdir_path), "%s%s", dir_buf, dirpath)
                >= (int)sizeof(depdir_path)) {
            load_log(DLOG_ERROR, "Service '%s': dependency directory path too long",
                    service_name);
            return true;
        }
    }

    errno = 0;
    DIR *dir = nullptr;
    if (open_base_fd >= 0) {
        int dfd = openat(open_base_fd, dirpath, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            dir = fdopendir(dfd);
            if (dir == nullptr) {
                int fdopendir_errno = errno;
                close(dfd);
                errno = fdopendir_errno;
            }
        }
    }
    else {
        dir = opendir(depdir_path);
    }
    if (dir == nullptr) {
        int dir_errno = errno;
        if (dir_errno == 0 || dir_errno == ENOMEM) {
            /* glibc leaves errno unset when opendir()'s own
             * allocation fails, and the dependency set is unknown either way. */
            load_log(DLOG_ERROR, "Service '%s': out of memory reading dependency directory '%s'",
                    service_name, depdir_path);
            return false;
        }
        if (report_hook != nullptr) {
            /* Offline checking is an audit: a dependency directory that cannot be read
             * means the dependency set being checked is not the one that will be used, so
             * it is an error there (upstream's checker does the same). The daemon keeps
             * loading: refusing to start a service because an optional drop-in directory
             * vanished would be worse than launching with fewer dependencies, and upstream
             * only warns. */
            report_service_error_comma(service_name,
                    "error reading dependencies from directory %s: %s",
                    dirpath, strerror(dir_errno));
        }
        else {
            load_log(DLOG_WARN, "Service '%s': could not open dependency directory '%s': %s",
                    service_name, depdir_path, strerror(dir_errno));
        }
        return true;
    }

    bool oom = false;
    struct dirent *ent;
    /* errno immediately before readdir() is the error indicator, and
     * the work done in the loop body clobbers it. */
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (ent == nullptr) break;
        const char *dn = ent->d_name;
        /* The same name rule the rest of the loader uses, and that check_expand_dep_dir()
         * already applied: a leading '.' or '@' does not start a service name. Filtering only
         * '.' handed an entry called "@foo" to the loader, which reads the '@' as the instance
         * separator, ends up with an empty base name and fails the parent's load - while the
         * offline checker had filtered the entry and reported the description as fine.
         * An entry named "*.d" is a legitimate service name. */
        if (!dep_name_is_valid(dn)) continue;

        /* Same policy as the default "<service>.d" directory: a name that does not resolve
         * is ignored with a warning rather than failing the whole description. */
        unsigned errs_before = load_description_errors;
        service_record_t *loaded = dirload_service_set_load_service(sset, dn, nullptr, 0);
        if (loaded == nullptr && load_description_errors == errs_before) {
            load_log(DLOG_WARN, "Service '%s': ignoring unresolved dependency '%s' in"
                    " dependency directory '%s'", service_name, dn, depdir_path);
            continue;
        }
        if (loaded == nullptr) {
            /* The entry exists but could not be loaded; upstream fails the dependent's load
             * in that case, and continuing would drop a dependency that is on disk. */
            load_log(DLOG_ERROR, "Service '%s': could not load dependency '%s' from dependency"
                    " directory '%s'", service_name, dn, depdir_path);
            closedir(dir);
            return false;
        }

        char *dep_name = strdup(dn);
        if (dep_name == nullptr) {
            oom = true;
            break;
        }
        prelim_dep_t *pd = (prelim_dep_t *)dvec_push_back(deplist);
        if (pd == nullptr) {
            free(dep_name);
            oom = true;
            break;
        }
        pd->to = (service_record_t *)dep_name;
        pd->dep_type = dep_type;
        pd->order = order;
    }
    int read_errno = errno;
    closedir(dir);

    if (oom) {
        load_log(DLOG_ERROR, "Service '%s': out of memory reading dependency directory '%s'",
                service_name, depdir_path);
        return false;
    }
    if (read_errno != 0) {
        load_log(DLOG_ERROR, "Service '%s': error reading dependency directory '%s': %s",
                service_name, depdir_path, strerror(read_errno));
        return false;
    }
    return true;
}

/* Directory of dependencies declared by a `depends-on.d` / `depends-ms.d` /
 * `waits-for.d` setting inside a service description, as seen from the checker: every
 * entry whose name could be a service becomes a dependency name. Nothing is loaded here.
 * An unreadable directory is reported (an empty one is not an error); a setting that is
 * empty means "no directory", not "the directory this file lives in". */
static void check_expand_dep_dir(const char *service_name, int base_dir_fd,
        const char *service_filename, const char *dirpath, dinit_vector_t *deplist,
        dependency_type_t dep_type, size_t order)
{
    if (dirpath == nullptr || dirpath[0] == '\0') return;

    /* Same rule as the daemon-side scan: a relative directory sits beside the file that named
     * it (issue #172), which is known here as a descriptor. The checker has to agree with the
     * daemon, otherwise the audit reports a dependency set the daemon never builds. */
    char depdir_path[PATH_MAX];
    int open_base_fd = -1;
    if (dirpath[0] != '/' && base_dir_fd >= 0) {
        if (snprintf(depdir_path, sizeof(depdir_path), "%s", dirpath) >= (int)sizeof(depdir_path)) {
            report_service_error(service_name, "dependency directory path too long: %s", dirpath);
            return;
        }
        open_base_fd = base_dir_fd;
    }
    else if (dirpath[0] == '/') {
        if (snprintf(depdir_path, sizeof(depdir_path), "%s", dirpath) >= (int)sizeof(depdir_path)) {
            report_service_error(service_name, "dependency directory path too long: %s", dirpath);
            return;
        }
    }
    else {
        const char *slash = service_filename != nullptr ? strrchr(service_filename, '/') : nullptr;
        size_t dlen = slash != nullptr ? (size_t)(slash - service_filename) + 1 : 0;
        if (dlen + strlen(dirpath) + 1 > sizeof(depdir_path)) {
            report_service_error(service_name, "dependency directory path too long: %s", dirpath);
            return;
        }
        memcpy(depdir_path, service_filename != nullptr ? service_filename : "", dlen);
        snprintf(depdir_path + dlen, sizeof(depdir_path) - dlen, "%s", dirpath);
    }

    DIR *dir = nullptr;
    if (open_base_fd >= 0) {
        int dfd = openat(open_base_fd, dirpath, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            dir = fdopendir(dfd);
            if (dir == nullptr) close(dfd);
        }
    }
    else {
        dir = opendir(depdir_path);
    }
    if (dir == nullptr) {
        report_service_error_comma(service_name,
                "error reading dependencies from directory %s: %s",
                dirpath, strerror(errno));
        return;
    }

    struct dirent *ent;
    /* Clear errno immediately before each readdir(): only that tells the end of the directory
     * apart from a read error, and the work in the loop body changes errno. */
    bool oom = false;
    for (;;) {
        errno = 0;
        ent = readdir(dir);
        if (ent == nullptr) break;
        if (!dep_name_is_valid(ent->d_name)) continue;
        char *dep_name = strdup(ent->d_name);
        if (dep_name == nullptr) {
            oom = true;
            break;
        }
        prelim_dep_t *pd = (prelim_dep_t *)dvec_push_back(deplist);
        if (pd == nullptr) {
            /* Same rule as the strdup above: the entry exists on disk, so the checked set must
             * not come out smaller than the directory. 'continue' dropped it silently. */
            free(dep_name);
            oom = true;
            break;
        }
        pd->to = (service_record_t *)dep_name;
        pd->dep_type = dep_type;
        pd->order = order;
    }
    int read_errno = errno;
    closedir(dir);

    if (oom) {
        /* The same rule as the other two scanners: an entry that cannot be recorded must not
         * make the checked dependency set look smaller than the one on disk. */
        report_service_error(service_name, "out of memory reading dependencies from directory %s",
                dirpath);
        return;
    }

    if (read_errno != 0) {
        /* Entries after the error were never seen, so the dependency list being checked is
         * incomplete - exactly what this checker exists to catch. */
        report_service_error_comma(service_name,
                "error reading dependencies from directory %s: %s",
                dirpath, strerror(read_errno));
    }
}

/* --------------------------------------------------------------------------
 * Dependency update helpers
 * -------------------------------------------------------------------------- */

static bool service_has_dependency(service_record_t *svc, service_record_t *target,
        dependency_type_t type)
{
    service_dep_t **deps = nullptr;
    size_t n = 0;
    service_record_get_dependencies(svc, &deps, &n);
    for (size_t i = 0; i < n; i++) {
        if (deps[i]->to == target && deps[i]->dep_type == type) return true;
    }
    return false;
}

static bool resolve_prelim_dep(dirload_service_set_t *sset, prelim_dep_t *pd,
        service_record_t *avoid_circular)
{
    const char *name = (const char *)pd->to;
    service_record_t *svc = dirload_service_set_load_service(sset, name, avoid_circular, 0);
    if (svc == nullptr) return false;
    if (svc == avoid_circular) return false;
    pd->to = svc;
    return true;
}

/* Whether the dependency graph contains a cycle. Ordering constraints ("before"/"after")
 * take part in the graph exactly like real dependencies, since they dictate start order. */
/* Depth-first reachability over every depends_on entry, including the DT_BEFORE / DT_AFTER
 * ordering links: a chain that closes through ordering links still produces an impossible
 * start order, and that is precisely the case this check exists to reject.
 *
 * Every record is entered at most once. That is what bounds the search: the graph may be
 * acyclic and still converge, so exploring every *path* is exponential in the number of
 * layers, while exploring every *node* is linear.
 *
 * The "already entered" test is a stamp in the record, not a visited container. A container
 * has to be sized or allocated, and both are wrong here: a fixed capacity rejects a perfectly
 * legal acyclic graph with more services than the cap (the same failure the old depth bound
 * had, moved from depth to width), while a heap allocation adds a way for loading to fail that
 * did not exist before, and an allocation failure would have to be reported as either "no
 * cycle" (accepting a cycle) or "cycle" (refusing a good graph). One unsigned per record has
 * neither problem, and the walk needs no depth bound either: each record is entered once, so
 * recursion depth cannot exceed the number of records.
 *
 * A record's stamp is zero after init, and generation zero is never handed out, so a fresh
 * record cannot look entered. The counter does wrap eventually, and a stale stamp would then
 * collide with the new generation; see next_cycle_search_gen() for what happens at the wrap. */
/* Is `dep` the node the search is looking for?
 *
 * A placeholder and the record it stands in for are the same service in two objects: an
 * ordering-only target becomes a placeholder, and that placeholder is only absorbed by the real
 * record after its dependencies have been updated. So when the cycle check runs, an edge can
 * still point at the placeholder where the real record is the one being checked - 'a after = b'
 * plus 'b after = a', with neither loaded beforehand, gives exactly that, and comparing object
 * identity alone missed the cycle and let the pair through to a start that waits forever.
 * Upstream never sees it because it turns the placeholder into the very record it is loading
 * before the dependencies are updated. Comparing names while the dep is still a placeholder
 * recovers the same answer without moving the absorption. */
static bool dep_is_target(service_record_t *dep, service_record_t *target)
{
    if (dep == target) {
        return true;
    }
    if (dep == nullptr || target == nullptr || dep->record_type != ST_PLACEHOLDER) {
        return false;
    }
    const char *dep_name = service_record_get_name(dep);
    const char *target_name = service_record_get_name(target);
    return dep_name != nullptr && target_name != nullptr && strcmp(dep_name, target_name) == 0;
}

static bool dep_graph_reaches_self(service_record_t *start, service_record_t *target,
        unsigned gen, bool *unchecked)
{
    if (start == nullptr) {
        return false;
    }

    /* The search is an explicit-stack depth-first walk. The recursion it replaces put one stack
     * frame per edge, and the graph has no depth limit for ordering edges (MAX_DEP_DEPTH applies
     * to "depends-on"/"waits-for" loading, not to "before"/"after"), so a service whose ordered
     * chain is longer than the daemon's stack aborted the load with SIGSEGV - a crash where the
     * search was meant to report a cycle or the absence of one. A chain of ordering links can be
     * built one link at a time (each "start" loads only the new service), so the depth needed to
     * reach that point is not limited by the loader's own recursion limit. */
    dinit_vector_t stack;
    dvec_init(&stack, sizeof(service_record_t *));
    bool reached = false;

    service_record_t **slot = (service_record_t **)dvec_push_back(&stack);
    if (slot == nullptr) {
        /* The search cannot be run. Report that instead of a cycle: the caller refuses the load
         * either way, but an allocation failure is not a property of the description. */
        *unchecked = true;
        return false;
    }
    *slot = start;

    while (stack.count != 0) {
        service_record_t *node = *(service_record_t **)dvec_get(&stack, stack.count - 1);
        dvec_pop_back(&stack);
        if (node == nullptr) {
            continue;
        }
        if (node->cycle_check_gen == gen) {
            /* Already entered in this search: its subtree was explored without reaching the
             * target, so skipping it cannot hide a path. */
            continue;
        }
        node->cycle_check_gen = gen;

        for (size_t i = 0; i < node->depends_on_count; i++) {
            service_record_t *dep = node->depends_on[i]->to;
            if (dep_is_target(dep, target)) {
                reached = true;
                break;
            }
            if (dep == nullptr) {
                continue;
            }
            service_record_t **child = (service_record_t **)dvec_push_back(&stack);
            if (child == nullptr) {
                /* As above: the walk cannot be completed. */
                *unchecked = true;
                break;
            }
            *child = dep;
        }
        if (reached) {
            break;
        }
    }

    dvec_free(&stack);
    return reached;
}
static unsigned next_cycle_search_gen(service_set_t *set)
{
    if (set == nullptr) {
        /* Every record is initialised with the set it belongs to, so this is not expected; a
         * counter that simply never repeats keeps the caller safe without clearing anything. */
        static unsigned loose_gen;
        if (++loose_gen == 0) {
            loose_gen = 1;   /* zero means "never entered"; never hand it out */
        }
        return loose_gen;
    }

    if (++set->cycle_search_gen == 0) {
        /* Wrapped. Every stamp in this set is now four billion generations old, and the number
         * the new generation will use is one of the ones already sitting in those records - a
         * record stamped back then would look entered by the search that is about to start, and
         * a cycle through it would be missed. Clear them. Because the counter belongs to the
         * set, this pass reaches every record that could hold such a stamp. */
        for (size_t i = 0; i < set->records_count; i++) {
            if (set->records[i] != nullptr) {
                set->records[i]->cycle_check_gen = 0;
            }
        }
        set->cycle_search_gen = 1;   /* zero means "never entered"; never hand it out */
    }
    return set->cycle_search_gen;
}

/* One complete search: advance the generation and ask whether `svc` can reach itself.
 * Returns true when it can. Sets *unchecked when the search ran out of memory before it could
 * finish; the answer is then "no cycle found", and the caller must not start the service. */
bool dirload_cycle_check(service_record_t *svc, bool *unchecked)
{
    *unchecked = false;
    unsigned gen = next_cycle_search_gen(svc->services);
    return dep_graph_reaches_self(svc, svc, gen, unchecked);
}


/* Resolve a 'before' / 'after' name to the record it orders against, creating a placeholder
 * when the target is not loaded. Upstream does not load ordering-only targets: it looks them up
 * with find_service(name, true) and adds a placeholder when there is none, so an ordering
 * constraint on a service that is not (yet) loaded costs a record, not a full description load -
 * and it does not pull in that service's own dependencies either. Returns NULL only when the
 * placeholder could not be allocated. */
static service_record_t *ordering_target(dirload_service_set_t *sset, const char *svc_name,
        const char *keyword, const char *target_name)
{
    service_record_t *rec = service_set_find_service(&sset->base, target_name, true);
    if (rec != nullptr) {
        return rec;
    }
    rec = service_set_get_or_create_placeholder(&sset->base, target_name);
    if (rec == nullptr) {
        load_log(DLOG_ERROR, "Service '%s': out of memory recording the '%s' service '%s'",
                svc_name, keyword, target_name);
    }
    return rec;
}

/* An ordering constraint ("before"/"after") that points back at a service still being loaded
 * closes a cycle. Upstream throws it while parsing the constraint, against the service whose
 * description carries it (load-service.cc:670/674: `after_ent == name` or
 * `after_svc->check_is_loading()`), which is why the cycle is reported on the inner service and
 * its loader re-wraps it as "could not load dependency."; detecting it later by walking the graph
 * would blame the outer service instead. */
static bool report_ordering_cycle(const char *svc_name)
{
    if (load_first_error == nullptr) {
        load_first_error = strdup("has cyclic dependency.");
    }
    load_service_exc_seen = true;
    free(load_service_exc_msg);
    load_service_exc_msg = strdup("has cyclic dependency.");
    load_error_external = true;
    load_description_errors++;
    (void)svc_name;
    return false;
}

static bool update_depenencies(service_record_t *service, daemon_settings_t *settings,
        dinit_vector_t *before_deps)
{
    dirload_service_set_t *sset = (dirload_service_set_t *)settings->get_service_set;
    const char *svc_name = service_record_get_name(service);

    /* One counter for the whole update. Any failure below fails the update as a whole, and
     * must do so before the graph is touched: a "false" that arrives after links were
     * already changed would leave the service describing something nobody asked for. */
    unsigned errs_on_entry = load_description_errors;

    /* ---- Phase 1: everything that can fail, done before any link is changed ---- */

    /* Resolve depends-on / waits-for, in the order the description listed them: which missing
     * dependency is reported first is the file's order, as it is upstream. */
    dep_cursor_t cur = { .s = settings, .i = 0, .j = 0 };
    for (prelim_dep_t *pd = dep_next_in_order(&cur); pd != nullptr;
            pd = dep_next_in_order(&cur)) {
        if (pd->to == nullptr) continue;
        if (!resolve_prelim_dep(sset, pd, service)) {
            /* Upstream's dependency catch (load_service_n) logs the dependency's own failure and
             * then rethrows this service's "could not load dependency." -- so a chain of failed
             * loads prints one line per level, innermost first, all with the same wording:
             *   dinit: Could not load service nosuch: service description not found.
             *   dinit: Could not load service p1: could not load dependency.
             * The nested message is dropped afterwards; it belongs to the dependency's attempt.
             * A dependency that failed inside its own description has already had its positioned
             * line printed, and prints nothing here. */
            if (load_service_exc_msg != nullptr && !load_quiet) {
                log_fmt_unknown(DLOG_ERROR, "Could not load service %s: %s",
                        (const char *)pd->to, load_service_exc_msg);
            }
            /* A missing dependency makes the whole description unloadable (upstream throws);
             * clear the entry so that it can't be mistaken for a resolved dependency. */
            if (load_first_error == nullptr) {
                load_first_error = strdup("could not load dependency.");
            }
            /* Unconditionally: a dependency that failed to load makes *this* service's load
             * a load error (upstream rethrows every dependency failure as service_load_exc),
             * no matter what the dependency's own failure was classified as. Leaving the flag
             * alone when a message already existed reported the dependent as a description
             * error instead. */
            clear_nested_service_exc();
            load_service_exc_seen = true;
            if (load_service_exc_msg == nullptr) {
                load_service_exc_msg = strdup("could not load dependency.");
            }
            load_error_external = true;
            load_description_errors++;
            pd->to = nullptr;
        }
    }

    if (load_description_errors != errs_on_entry) {
        /* Nothing has been modified yet; the caller keeps the previous graph. */
        return false;
    }

    /* Resolve the ordering services now rather than while adding links: loading one can fail,
     * and that must not happen half-way through the update. */
    service_record_t **before_list = nullptr;
    size_t before_n = 0;
    if (settings->before_svcs.count > 0) {
        before_list = (service_record_t **)calloc(settings->before_svcs.count,
                sizeof(service_record_t *));
        if (before_list == nullptr) {
            return false;
        }
        for (size_t i = 0; i < settings->before_svcs.count; i++) {
            char **pp = (char **)dvec_get(&settings->before_svcs, i);
            service_record_t *bs = ordering_target(sset, svc_name, "before", *pp);
            if (bs == nullptr) {
                free(before_list);
                return false;
            }
            /* Only a "before" link that names the service itself is a cycle here. A target that
             * is still loading is *not*: "service before = boot" while boot (transitively) loads
             * service is the pseudo-cycle upstream keeps working (igr-tests/pseudo-cycle), because
             * "before" constrains the start order rather than adding a dependency edge. Upstream
             * checks that direction by walking this service's own dependencies instead
             * (check_cycle(settings.depends, before_svc, name)), which the graph walk below still
             * does. */
            if (bs == service) {
                free(before_list);
                return report_ordering_cycle(svc_name);
            }
            before_list[before_n++] = bs;
        }
    }

    service_record_t **after_list = nullptr;
    size_t after_n = 0;
    if (settings->after_svcs.count > 0) {
        after_list = (service_record_t **)calloc(settings->after_svcs.count,
                sizeof(service_record_t *));
        if (after_list == nullptr) {
            free(before_list);
            return false;
        }
        for (size_t i = 0; i < settings->after_svcs.count; i++) {
            char **pp = (char **)dvec_get(&settings->after_svcs, i);
            service_record_t *as = ordering_target(sset, svc_name, "after", *pp);
            if (as == nullptr) {
                free(before_list);
                free(after_list);
                return false;
            }
            if (as == service || as->load_in_progress) {
                free(before_list);
                free(after_list);
                return report_ordering_cycle(svc_name);
            }
            after_list[after_n++] = as;
        }
    }

    /* Snapshot the current dependencies: the array is the record's own storage and is
     * reallocated by the additions below. */
    service_dep_t **old_view = nullptr;
    size_t old_n = 0;
    service_record_get_dependencies(service, &old_view, &old_n);
    service_dep_t **old_deps = nullptr;
    if (old_n > 0) {
        old_deps = (service_dep_t **)malloc(old_n * sizeof(service_dep_t *));
        if (old_deps == nullptr) {
            load_log(DLOG_ERROR, "%s: out of memory updating dependencies", svc_name);
            free(after_list);
            free(before_list);
            return false;
        }
        memcpy(old_deps, old_view, old_n * sizeof(service_dep_t *));
    }

    /* Snapshot the dependents as well, here and not in phase 3: get_dependents() allocates,
     * and an allocation failure down there would silently skip removing the stale 'before'
     * links while the function still reported success. Taken before any link is added, which
     * is fine: the additions are all in the new before list and must survive the cleanup. */
    service_dep_t **dependents = nullptr;
    size_t dependents_n = 0;
    if (!service_record_get_dependents(service, &dependents, &dependents_n)) {
        load_log(DLOG_ERROR, "%s: out of memory updating dependencies", svc_name);
        free(old_deps);
        free(after_list);
        free(before_list);
        return false;
    }

    /* ---- Phase 2: add the new links; each addition is remembered so it can be undone ---- */

    size_t max_new = settings->depends.count + settings->waits_for.count;
    service_dep_t **added = nullptr;
    if (max_new > 0) {
        added = (service_dep_t **)malloc(max_new * sizeof(service_dep_t *));
        if (added == nullptr) {
            free(dependents);
            free(old_deps);
            free(after_list);
            free(before_list);
            load_log(DLOG_ERROR, "%s: out of memory updating dependencies", svc_name);
            return false;
        }
    }
    size_t added_n = 0;
    bool add_ok = true;

    /* Links are added in the description's own order (see dep_cursor_t): the record's dependency
     * list is what the start sequence walks, so appending every depends-on before every waits-for
     * would start them in an order upstream never uses. */
    dep_cursor_t add_cur = { .s = settings, .i = 0, .j = 0 };
    for (prelim_dep_t *pd = dep_next_in_order(&add_cur); add_ok && pd != nullptr;
            pd = dep_next_in_order(&add_cur)) {
        if (pd->to == nullptr) continue;
        if (service_has_dependency(service, pd->to, pd->dep_type)) continue;
        service_dep_t *nd = service_record_add_dep(service, pd->to, pd->dep_type);
        if (nd == nullptr) {
            add_ok = false;
        }
        else {
            added[added_n++] = nd;
        }
    }

    /* Ordering links, likewise remembered. */
    struct undo_link {
        service_record_t *owner;
        service_record_t *target;
        dependency_type_t type;
    };
    struct undo_link *undo = nullptr;
    size_t undo_n = 0;
    if (add_ok && before_n + after_n > 0) {
        undo = (struct undo_link *)calloc(before_n + after_n, sizeof(struct undo_link));
        if (undo == nullptr) {
            add_ok = false;
        }
    }

    for (size_t i = 0; add_ok && i < before_n; i++) {
        service_record_t *before_svc = before_list[i];
        if (before_svc == nullptr) continue;
        if (!service_has_dependency(before_svc, service, DT_BEFORE)) {
            if (service_record_add_dep(before_svc, service, DT_BEFORE) == nullptr) {
                add_ok = false;
                break;
            }
            undo[undo_n].owner = before_svc;
            undo[undo_n].target = service;
            undo[undo_n].type = DT_BEFORE;
            undo_n++;
        }
        if (before_deps != nullptr) {
            service_record_t **slot = (service_record_t **)dvec_push_back(before_deps);
            if (slot == nullptr) {
                add_ok = false;
                break;
            }
            *slot = before_svc;
        }
    }

    for (size_t i = 0; add_ok && i < after_n; i++) {
        service_record_t *after_svc = after_list[i];
        if (after_svc == nullptr) continue;
        if (!service_has_dependency(service, after_svc, DT_AFTER)) {
            if (service_record_add_dep(service, after_svc, DT_AFTER) == nullptr) {
                add_ok = false;
                break;
            }
            undo[undo_n].owner = service;
            undo[undo_n].target = after_svc;
            undo[undo_n].type = DT_AFTER;
            undo_n++;
        }
    }

    if (!add_ok) {
        /* Undo this call's additions in reverse order. The stale links have not been removed
         * yet, so afterwards the graph is exactly as it was on entry. */
        for (size_t k = undo_n; k > 0; k--) {
            service_record_rm_dep(undo[k - 1].owner, undo[k - 1].target, undo[k - 1].type);
        }
        for (size_t k = added_n; k > 0; k--) {
            service_record_rm_dep(service, added[k - 1]->to, added[k - 1]->dep_type);
        }
        free(undo);
        free(added);
        free(old_deps);
        free(dependents);
        free(after_list);
        free(before_list);
        load_log(DLOG_ERROR, "%s: out of memory adding dependency", svc_name);
        return false;
    }
    /* ---- Phase 2.5: what the graph looks like now ---- */

    /* A graph that closes on itself has no depth worth computing: service_record_compute_dep_depth()
     * derives a number from whatever the immediate dependencies already carry, so a cycle gets
     * ordinary values and sails through the depth check below. Upstream rejects the cycle from
     * inside its dependency update, and this is the same place for the same reason - the reload
     * path comes through here too and had no cycle check of its own, so reloading B to depend on
     * a service that already depends on B used to commit the cycle.
     *
     * The stale links are still attached at this point (phase 3 drops them), so a reload that
     * both removes and adds can be refused for a cycle it would not really have. That is the
     * same trade the depth check makes: a loud refusal, never a silently wrong graph. */
    bool cycle_unchecked = false;
    bool cycle_found = dirload_cycle_check(service, &cycle_unchecked);
    if (cycle_found || cycle_unchecked) {
        for (size_t k = undo_n; k > 0; k--) {
            service_record_rm_dep(undo[k - 1].owner, undo[k - 1].target, undo[k - 1].type);
        }
        for (size_t k = added_n; k > 0; k--) {
            service_record_rm_dep(service, added[k - 1]->to, added[k - 1]->dep_type);
        }
        /* A cycle is classified as a dependency error, the same as the cycle checks elsewhere:
         * the description itself is fine, the graph it asks for is not. A search that could not
         * be completed is an allocation failure instead, and must not be reported as one. */
        /* Upstream raises service_cyclic_dependency, whose description is the fixed
         * "has cyclic dependency." -- and it does not log it: the level that caught the failure
         * logs it once, under the name of the service it was loading. */
        if (load_first_error == nullptr) {
            load_first_error = strdup(cycle_found ? "has cyclic dependency." : "out of memory");
        }
        load_description_errors++;
        load_error_external = cycle_found;
        free(old_deps);
        free(dependents);
        free(after_list);
        free(before_list);
        free(undo);
        free(added);
        return false;
    }

    /* ---- Phase 2.5: dependency depth ---- */

    /* Nothing initialised this before: every freshly loaded record kept the 0 from its
     * struct initialiser, so the depth limit could never fire for a statically loaded graph
     * and the dynamic add/remove paths started from a wrong baseline. Dependencies are
     * loaded before the dependent (the loader recurses), so their depths are final here.
     *
     * The limit is enforced at this point, where the additions made above can still be
     * undone. On reload the old links are still attached (they are dropped in phase 3), so a
     * reload that both removes and adds can be refused for a depth it would not really have;
     * removals only ever lower a depth, so that is a loud refusal, never a silent wrong
     * number. */
    unsigned depth_on_entry = service_record_get_dep_depth(service);
    {
        unsigned my_depth = service_record_compute_dep_depth(service);
        if (my_depth > MAX_DEP_DEPTH) {
            for (size_t k = undo_n; k > 0; k--) {
                service_record_rm_dep(undo[k - 1].owner, undo[k - 1].target, undo[k - 1].type);
            }
            for (size_t k = added_n; k > 0; k--) {
                service_record_rm_dep(service, added[k - 1]->to, added[k - 1]->dep_type);
            }
            load_log(DLOG_ERROR, "%s: error loading: maximum recursion depth exceeded",
                    svc_name);
            if (load_first_error == nullptr) {
                load_first_error = strdup("maximum recursion depth exceeded");
            }
            load_description_errors++;
            free(old_deps);
            free(dependents);
            free(after_list);
            free(before_list);
            /* The scratch arrays are freed on the success path below; this early return used
             * to leave both of them allocated. */
            free(undo);
            free(added);
            return false;
        }
        service_record_set_dep_depth(service, my_depth);
    }

    free(undo);
    free(added);

    /* ---- Phase 3: nothing can fail from here on ---- */

    /* Drop the dependencies that are no longer wanted. DT_BEFORE entries are the other side
     * of somebody else's 'before = <this service>' link and are removed with the dependents
     * below, not here. */
    for (size_t i = old_n; i > 0; i--) {
        service_dep_t *od = old_deps[i - 1];
        if (od->dep_type == DT_BEFORE) {
            continue;
        }
        /* Every type that a description can drop has to be listed here. DT_PREPARED_BY was
         * missing: 'prepared-by = X' lives in settings->depends like 'depends-on', so the
         * addition phase created the edge, but this phase skipped it as "not ours to remove"
         * and a reload that dropped the setting reported success while the hard dependency
         * stayed - the dependent kept holding X and would have restarted it on every start. */
        if (od->dep_type != DT_REGULAR && od->dep_type != DT_MILESTONE
                && od->dep_type != DT_WAITS_FOR && od->dep_type != DT_SOFT
                && od->dep_type != DT_AFTER && od->dep_type != DT_PREPARED_BY) {
            continue;
        }
        bool found = false;
        if (od->dep_type == DT_AFTER) {
            /* 'after' links live on this record, pointing at the service to wait for. */
            for (size_t j = 0; j < after_n; j++) {
                if (after_list[j] == od->to) { found = true; break; }
            }
        }
        else {
            dinit_vector_t *src = (od->dep_type == DT_WAITS_FOR)
                    ? &settings->waits_for : &settings->depends;
            for (size_t j = 0; j < src->count; j++) {
                prelim_dep_t *pd = (prelim_dep_t *)dvec_get(src, j);
                /* The type is part of the identity here, exactly as in the addition phase
                 * (service_has_dependency): a reload that changes the kind of dependency on an
                 * unchanged target has to replace the edge, not keep the old one next to a new
                 * one of a different kind. */
                if (pd->to == od->to && pd->dep_type == od->dep_type) {
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            service_record_rm_dep(service, od->to, od->dep_type);
        }
    }

    /* 'before' links live on the record that has to start first: it holds a DT_BEFORE entry
     * pointing at us, so they show up as our dependents. Drop the ones no longer listed. The
     * snapshot was taken in phase 1 so that this loop cannot fail. */
    for (size_t i = 0; i < dependents_n; i++) {
        service_dep_t *d = dependents[i];
        if (d->dep_type != DT_BEFORE) continue;
        bool found = false;
        for (size_t j = 0; j < before_n; j++) {
            if (before_list[j] == d->from) { found = true; break; }
        }
        if (!found) {
            service_record_rm_dep(d->from, service, DT_BEFORE);
        }
    }
    /* Phase 3 may have dropped links, so the depth recorded above can be stale; recompute it
     * and let the change travel to the dependents (a reload that removes a dependency must
     * lower the depths of everything above it, otherwise the next dynamic add/remove works
     * from a wrong baseline). Failure here is not fatal: the graph is already updated and the
     * depths are a hint, so log and carry on rather than refuse a reload that succeeded. */
    {
        dep_depth_updater_t updater;
        dep_depth_updater_init(&updater);
        bool ok = dep_depth_updater_add_potential_update(&updater, service);
        service_dep_t **dept = nullptr;
        size_t dept_n = 0;
        if (ok) {
            /* Committing the updates gathered without a snapshot would apply the new depth to
             * this record and leave its dependents at the old one, which is a depth graph that
             * never existed. Skip the whole update; depths are only a hint. */
            ok = service_record_get_dependents(service, &dept, &dept_n);
        }
        for (size_t i = 0; ok && i < dept_n; i++) {
            ok = dep_depth_updater_add_potential_update(&updater, dept[i]->from);
        }
        free(dept);
        if (ok) {
            ok = dep_depth_updater_process_updates(&updater);
        }
        if (ok) {
            dep_depth_updater_commit(&updater);
        }
        dep_depth_updater_destroy(&updater);
        if (!ok) {
            /* Nothing was committed, and the depth written in phase 2.5 belongs to this update
             * as much as the ones the updater queues: leaving it behind would give this record
             * a new depth while its dependents keep the old one. Depths are a hint, so the
             * whole update is dropped rather than half of it. */
            service_record_set_dep_depth(service, depth_on_entry);
            load_log(DLOG_WARN,
                    "%s: dependency depth not updated (cycle or maximum depth exceeded)",
                    svc_name);
        }
    }

    free(dependents);
    free(old_deps);
    free(after_list);
    free(before_list);

    return true;
}

static bool update_command_and_dependencies(base_process_service_t *service,
        daemon_settings_t *settings, dinit_vector_t *before_deps)
{
    /* Stage every fallible step before committing any of them.
     *
     * separate_args() is the only part of the command update that allocates, and it also writes
     * the part terminators into `settings`' strings. Those strings belong to this reload attempt
     * and are dropped if the reload is refused, so mutating them here is safe: the live record is
     * not touched until the commit block below. update_depenencies() stages its own work the same
     * way and rolls back if it cannot finish.
     *
     * The stop command and the working directory are deliberately *not* handled here. The reload
     * path resets every optional process setting before applying the new description, and that
     * reset runs after this function; a stop command or working directory set here would be
     * cleared again by the reset, so both are applied by apply_common_proc_settings() instead,
     * which runs on the cleared record.
     *
     * The order matters. An earlier version updated dependencies first, then replaced the main
     * command, then the stop command; if the stop argv build failed, the record kept the new
     * dependencies and the new main command while the caller reported the reload as refused. */
    const char **cmd_parts = nullptr;

    if (settings->command.str_len > 0) {
        cmd_parts = separate_args(&settings->command, settings->command_offsets);
        if (cmd_parts == nullptr) {
            return false;
        }
    }

    if (!update_depenencies(&service->base, settings, before_deps)) {
        free(cmd_parts);
        return false;
    }

    /* Nothing below can fail; the record transitions from the old configuration to the new
     * one in one step. */
    if (cmd_parts != nullptr) {
        base_process_service_set_command(service, &settings->command, cmd_parts);
        settings->command_offsets = nullptr;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * check_settings_for_reload
 * -------------------------------------------------------------------------- */

/* Equality for settings that may be unset (nullptr meaning 'not specified'). */
static bool nullable_str_equal(const char *a, const char *b)
{
    if (a == nullptr || b == nullptr) {
        return a == b;
    }
    return strcmp(a, b) == 0;
}

/* A refusal to reload is not a description syntax error; it still needs a reason in the log,
 * because the client only sees a NAK. service_load_error_t carries no message of its own. */
static const char *load_error_reason(const service_load_error_t *err)
{
    switch (err->type) {
    case SERVICE_LOAD_ERROR_NOT_FOUND: return "service description not found";
    case SERVICE_LOAD_ERROR_CYCLIC: return "has cyclic dependency";
    case SERVICE_LOAD_ERROR_DESCRIPTION: return "description is not suitable for a reload";
    default: return "could not be reloaded";
    }
}

static bool check_settings_for_reload(service_record_t *service, daemon_settings_t *settings,
        service_load_error_t *err)
{
    const char *name = service_record_get_name(service);

    if (service->service_state == SS_STOPPED) {
        /* Every setting is fair game for a stopped service. A change of record type is not
         * checked here: load_reload_inner() replaces the record instead of filling it (the
         * layout of a record is fixed by its type), so it never reaches this function with a
         * type that differs from the loaded one. */
        return true;
    }

    /* Non-stopped services must keep their type and may only be reloaded once fully
     * started; a started service may not gain dependencies that are not themselves
     * started (it would have to wait for them, which a running service cannot do). */
    if (settings->service_type != service->record_type) {
        service_load_error_init(err, name, nullptr, 0,
                SERVICE_LOAD_ERROR_DESCRIPTION);
        return false;
    }

    if (service->service_state != SS_STARTED) {
        service_load_error_init(err, name, nullptr, 0,
                SERVICE_LOAD_ERROR_DESCRIPTION);
        return false;
    }

    for (size_t i = 0; i < settings->depends.count; i++) {
        prelim_dep_t *nd = (prelim_dep_t *)dvec_get(&settings->depends, i);
        if (nd->dep_type == DT_REGULAR || nd->dep_type == DT_PREPARED_BY) {
            /* Dependencies have not been resolved into records yet (that happens in
             * update_depenencies()), so 'to' still holds the dependency name. */
            const char *dep_name = (const char *)nd->to;
            service_record_t *dep_svc = (dep_name != nullptr && settings->get_service_set != nullptr)
                    ? service_set_find_service(settings->get_service_set, dep_name, false) : nullptr;
            if (dep_svc == nullptr || dep_svc->service_state != SS_STARTED) {
                service_load_error_init(err, name, nullptr, 0,
                        SERVICE_LOAD_ERROR_DESCRIPTION);
                return false;
            }
        }
    }

    /* Flags and settings a running service cannot change. Upstream rejects the reload for
     * these; without the check the new value is accepted and then silently dropped, because
     * the in-place update only rewrites the command, stop-command, working directory and
     * dependencies. */
    service_flags_t cur_flags = service->onstart_flags;
    if (cur_flags.starts_on_console != settings->onstart_flags.starts_on_console
            || cur_flags.shares_console != settings->onstart_flags.shares_console) {
        service_load_error_init(err, name, nullptr, 0,
                SERVICE_LOAD_ERROR_DESCRIPTION);
        return false;
    }

    if (service->record_type == ST_BGPROCESS) {
        const char *cur_pid_file = ((const bgproc_service_t *)service)->pid_file;
        if (!nullable_str_equal(cur_pid_file, settings->pid_file)) {
            service_load_error_init(err, name, nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
    }

#if SUPPORT_CGROUPS
    /* The cgroup records where the running process tree was placed. Changing the setting now
     * would leave the processes in the old group while the force-stop cleanup looks in the new
     * one, so descendants that escaped the process group would survive; removing the setting
     * would disable that cleanup altogether. Only a stopped service may change it, because a
     * stopped service has no process tree to leave behind. */
    if (service->record_type == ST_PROCESS || service->record_type == ST_BGPROCESS
            || service->record_type == ST_SCRIPTED) {
        const base_process_service_t *bps = (const base_process_service_t *)service;
        if (!nullable_str_equal(bps->run_in_cgroup, settings->run_in_cgroup)) {
            service_load_error_init(err, name, nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
    }
#endif

#if USE_UTMPX
    if (service->record_type == ST_PROCESS) {
        process_service_t *ps = (process_service_t *)service;
        if (!nullable_str_equal(ps->inittab_id, settings->inittab_id)
                || !nullable_str_equal(ps->inittab_line, settings->inittab_line)) {
            service_load_error_init(err, name, nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
    }
#endif

    /* A consumer's input is the producer's output pipe, bound while the service runs; the
     * pointer cannot be swapped underneath it. Upstream refuses a change of 'consumer-of' on a
     * service that is not stopped - and without the check the reload here was accepted while
     * the change was silently dropped, which reads as "the description is live" to any caller. */
    if (service_record_can_consume(service)) {
        service_record_t *current = ((process_service_t *)service)->consumer_for;
        const char *current_name = current != nullptr ? service_record_get_name(current) : nullptr;
        if (!nullable_str_equal(current_name, settings->consumer_of_name)) {
            service_load_error_init(err, name, nullptr, 0, SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
    }

    if (service->record_type == ST_PROCESS || service->record_type == ST_BGPROCESS
            || service->record_type == ST_SCRIPTED) {
        if (base_process_service_get_log_mode((base_process_service_t *)service) != settings->log_type) {
            service_load_error_init(err, name, nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
    }

    return true;
}

/* --------------------------------------------------------------------------
 * dirload_service_set_load_reload_service
 * -------------------------------------------------------------------------- */

/* Modification time of the description that was actually read; zero if the descriptor cannot
 * be stat()ed. Taken from the descriptor itself, not from the path: the record has to describe
 * the bytes that were parsed, and between the open and the end of parsing the path may name a
 * different file (an editor swapping it in, a retargeted symlink). Sampling by path then stored
 * the replacement's timestamp against content from the original, and dinitctl compared the path
 * against that timestamp and concluded the description had not changed - so the warning about a
 * stale load was suppressed exactly when it was needed (issue #170). Upstream fstat()s the
 * descriptor it opened. */
static struct timespec file_fd_mod_time(int fd)
{
    struct timespec result = {0, 0};
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0) {
        result = st.st_mtim;
    }
    return result;
}

#define LOAD_STACK_MAX 64

/* Names currently being loaded (outermost first). A service that reappears while its own
 * load is still in progress means the dependency graph has a cycle; upstream detects the
 * same situation while building the record graph. */
static const char *loading_names[LOAD_STACK_MAX];
static size_t loading_depth;

/* The spellings this scanner recognises. Exported so that settings-tests can check them
 * against the settings table: an entry with env_pre_pass that is missing here would silently
 * stop triggering the pre-pass, and the description would substitute against an environment it
 * asked for and did not get. */
const char *const load_env_prepass_needles[] = { "load-options", "env-file", "@include" };
const size_t load_env_prepass_needle_count =
        sizeof(load_env_prepass_needles) / sizeof(load_env_prepass_needles[0]);

/* A service description can only change the substitution environment through 'load-options'
 * (export-service-name / export-passwd-vars) or 'env-file', or by pulling such settings in via
 * an '@include'. When none of those can occur, the env-only pre-pass reads and parses the very
 * same file a second time for no effect: the environment during parsing is the daemon
 * environment either way. Scan the raw bytes once (pread leaves the stream offset untouched)
 * to decide; anything unusual, oversized or unreadable takes the conservative two-pass path. */
/* Second descriptor for the real pass after the env-only pre-pass: a duplicate of the file the
 * pre-pass is about to read, rewound only when the real pass starts (a duplicate shares the file
 * offset with the original, so seeking now would not survive the pre-pass). Both passes then see
 * the same inode and the same bytes; reopening the description by path put whatever the path names
 * at that later moment into the record (a file replaced between the passes, a retargeted symlink),
 * while upstream reads a description once. */
static int replay_description_fd(int fd)
{
    return bp_dup(fd);
}

/* Rewind a duplicated description for the real pass. Returns false when the source cannot be
 * seeked (a pipe, say); the caller then falls back to reopening it by path. */
static bool rewind_description(int fd)
{
    return lseek(fd, 0, SEEK_SET) != (off_t)-1;
}

static bool service_file_has_subst_env_settings(int fd)
{
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return true;
    if (st.st_size <= 0) return false;
    if ((uintmax_t)st.st_size > 64 * 1024) return true;
    /* Read to the limit rather than to the size fstat reported: a description rewritten
     * between the fstat and the read (an editor saving it, dinitctl reload racing an
     * administrator) would otherwise leave the new tail unscanned, and a missed 'env-file'
     * there is not a missed optimisation but a wrong substitution environment. */
    size_t size = 64 * 1024;
    char *buf = malloc(size);
    if (buf == nullptr) return true;
    size_t got = 0;
    while (got < size) {
        ssize_t n = pread(fd, buf + got, size - got, (off_t)got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return true;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    bool found = false;
    for (size_t k = 0; k < load_env_prepass_needle_count && !found; k++) {
        size_t nlen = strlen(load_env_prepass_needles[k]);
        for (size_t i = 0; i + nlen <= got; i++) {
            if (buf[i] == load_env_prepass_needles[k][0]
                    && memcmp(buf + i, load_env_prepass_needles[k], nlen) == 0) {
                found = true;
                break;
            }
        }
    }
    free(buf);
    return found;
}

/* Build the environment the real parse substitutes from, in upstream's order:
 *
 *   passwd-derived variables ('load-options = export-passwd-vars'), then DINIT_SERVICE
 *   ('load-options = export-service-name'), then the selected env-file -- which overrides
 *   both, because upstream reads it last -- and finally the layered map.
 *
 * Everything here happens after the env-only pre-pass has determined *which* env-file the
 * description finally selects (a later or empty 'env-file' wins), so a path that was
 * overridden is never opened. Returns false after reporting the problem. */
static bool build_subst_environment(daemon_settings_t *s, const char *name)
{
    if (s->export_passwd_vars
            && !fill_environment_userinfo(s->run_as_uid, name, &s->settings_env)) {
        /* The helper reports its own failure -- a failed passwd lookup as a load failure with
         * the database's reason, an allocation failure as "out of memory exporting passwd
         * variables". Adding "out of memory building the environment" here labelled a missing
         * passwd entry as an allocation failure (issue #191); upstream throws the lookup error
         * out of finalise() and nothing is appended to it. */
        return false;
    }
    if (s->export_service_name && !export_service_name_to(&s->settings_env, name)) {
        report_service_error(name, "out of memory exporting the service name");
        return false;
    }
    if (s->env_file != nullptr
            && !read_env_file(s->env_file, s->env_file_dir_fd, true, &s->settings_env, true)) {
        /* Upstream reads the env-file in finalise(), after the description has been read, and the
         * exception it throws there ends the load before any value is substituted. Reporting here
         * and returning false abandoned the real parse pass entirely, so a service with a mistyped
         * env-file lost every diagnostic below that line (an unknown setting, a bad numeric value)
         * while upstream still printed them - in the file's own order, with the env-file failure
         * last. Remember the failure, let the parse run for its diagnostics, and emit the message
         * where upstream emits it. */
        int env_errno = errno;
        s->env_file_error = env_errno != 0 ? env_errno : ENOENT;
    }

    env_map_free(&s->settings_envmap);
    s->settings_envmap = environment_build_from_parent(&s->settings_env, &main_env);
    if (env_map_failed(&s->settings_envmap)) {
        report_service_error(name, "out of memory building the environment");
        return false;
    }

    /* The pre-load constructs keep resolving against the daemon environment, exactly as
     * upstream's 'srv_envmap = main_env.build()' did before it read the env-file. */
    env_map_free(&s->pre_envmap);
    s->pre_envmap = environment_build(&main_env);
    if (env_map_failed(&s->pre_envmap)) {
        report_service_error(name, "out of memory building the environment");
        return false;
    }
    s->pre_envmap_valid = true;
    return true;
}

static service_record_t *load_reload_inner(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg);

static service_record_t *dirload_service_set_load_reload_service(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg)
{
    for (size_t i = 0; i < loading_depth; i++) {
        if (strcmp(loading_names[i], fullname) == 0) {
            if (load_first_error == nullptr) {
                load_first_error = strdup("has cyclic dependency.");
            }
            load_description_errors++;
            load_error_external = true;
            return nullptr;
        }
    }
    if (loading_depth >= LOAD_STACK_MAX) {
        /* Reaching the depth bound is a load *failure*, not "service not found". Callers such
         * as process_named_dep_dir() compares load_description_errors
         * before and after the nested load to tell a failed load from an ordinary unresolved
         * entry; returning nullptr without recording an error made them warn and continue,
         * so a dependency that exists on disk was silently dropped and the service loaded
         * without it. Record the same way the cycle branch above does. */
        if (load_first_error == nullptr) {
            load_first_error = strdup("dependency nesting too deep");
        }
        load_description_errors++;
        load_error_external = true;
        return nullptr;
    }

    loading_names[loading_depth++] = fullname;
    service_record_t *rval = load_reload_inner(sset, fullname, reload_svc, service_arg);
    loading_depth--;
    return rval;
}

/* Point `ps` at the producer its (possibly new) description names, moving both ends of the link:
 * the consumer's forward pointer and the producer's log_consumer back reference.
 *
 * The old producer is released only after the new relationship is known to be usable, and a
 * producer that already has a different consumer refuses the reload rather than being
 * overwritten - an output pipe has one reader, and the previous one would be left holding a pipe
 * whose back reference no longer points at it.
 *
 * Returns false with `err` set to a description error the caller reports. */
/* Prepare moving a reloaded service onto a different producer, without touching either end.
 *
 * Split from the commit so that the reload can refuse for every reason it knows about before a
 * single field is written: a reload that fails has to leave the record as it was, and half a
 * rewired pipe is not something the caller can undo. */
/* Whether `producer` may be the source end of a consumer-of link.
 *
 * Upstream validates this before it touches either side of the relationship, and for the same
 * reasons: only a process-backed type ever owns an output pipe, and it only has one to hand over
 * when the description asked for `log-type = pipe`. A placeholder is the one exception - nothing
 * is loaded yet, the link rides on it, and the record that absorbs it is validated at that point.
 * The "somebody else is already reading it" check is separate, because that depends on which
 * consumer is asking. */
static bool producer_can_be_consumed(service_record_t *producer)
{
    if (producer->record_type == ST_PLACEHOLDER) {
        return true;
    }
    /* log_type lives on the base process service, which every pipe-capable record embeds. */
    return (producer->record_type == ST_PROCESS || producer->record_type == ST_BGPROCESS
            || producer->record_type == ST_SCRIPTED)
            && ((base_process_service_t *)producer)->log_type == LT_PIPE;
}

static bool prepare_reload_consumer_of(dirload_service_set_t *sset, process_service_t *ps,
        daemon_settings_t *settings, service_load_error_t *err, service_record_t **want_out,
        service_record_t **created_out)
{
    service_record_t *current = ps->consumer_for;
    service_record_t *want = nullptr;
    *created_out = nullptr;

    if (settings->consumer_of_name != nullptr) {
        /* Same rule as the new-record path: a 'consumer-of' name is resolved, not loaded. A
         * reload must not read the producer's description or pull in its dependencies either,
         * and it must not fail because a producer that is not loaded has a broken description. */
        want = service_set_find_service(&sset->base, settings->consumer_of_name, true);
        if (want == nullptr) {
            want = service_set_get_or_create_placeholder(&sset->base, settings->consumer_of_name);
            if (want == nullptr) {
                if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                return false;
            }
            *created_out = want;
        }
        if (!producer_can_be_consumed(want)) {
            service_load_error_init(err, service_record_get_name(&ps->base.base), nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
        if (want != current) {
            service_record_t *other = (service_record_t *)
                    service_record_get_log_consumer(want);
            if (other != nullptr && (service_record_t *)ps != other) {
                /* Some other service already reads this producer's output. */
                service_load_error_init(err, service_record_get_name(&ps->base.base), nullptr, 0,
                        SERVICE_LOAD_ERROR_DESCRIPTION);
                return false;
            }
        }
    }

    *want_out = want;
    return true;
}

/* Move the service onto the prepared producer. Free and assign only: nothing here can fail, which
 * is why the reload calls it after every other setting has been accepted. */
static void commit_reload_consumer_of(process_service_t *ps, service_record_t *want)
{
    service_record_t *current = ps->consumer_for;
    if (want == current) {
        return;
    }
    /* Only clear the old producer's back reference if it still points here: a linkage left over
     * from an earlier load must not be removed from a record it no longer refers to. */
    if (current != nullptr && (service_record_t *)service_record_get_log_consumer(current)
            == (service_record_t *)ps) {
        service_record_set_log_consumer(current, nullptr);
    }
    process_service_set_consumer_for(ps, want);
    if (want != nullptr) {
        service_record_set_log_consumer(want, ps);
    }
}

/* Undo the 'consumer-of' link a failed load had already made: the consumed service keeps a
 * back pointer to the record about to be destroyed, and the record points back at it. */
static void load_service_undo_consumer_link(service_record_t *rval, service_record_t *consumed)
{
    if (consumed == nullptr || !service_record_can_consume(rval)) return;
    if ((service_record_t *)service_record_get_log_consumer(consumed) == rval) {
        service_record_set_log_consumer(consumed, nullptr);
    }
    process_service_set_consumer_for((process_service_t *)rval, nullptr);
}

static service_record_t *load_reload_inner(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg)
{
    const char *name = fullname;
    char name_buf[PATH_MAX];
    char *argval = nullptr;

    /* Each load is a self-contained attempt: a message left over from a previous (failed)
     * load must not be reported as this service's error. The service-level failure state
     * is reset too, so that a caller cannot attribute an earlier '@include' failure to
     * this service. */
    free(load_first_error);
    load_first_error = nullptr;
    free(load_first_error_plain);
    load_first_error_plain = nullptr;
    free(load_service_exc_msg);
    load_service_exc_msg = nullptr;
    load_service_exc_seen = false;
    load_error_external = false;

    /* A service name given as "name@arg" carries a service argument (used for '$1' in the
     * description). Only '@' separates the argument: '=' is an ordinary character in a
     * service name for upstream and this port's validators, and splitting on it made a
     * literal service named "worker=blue" load "worker" instead. */
    const char *argsep = strchr(fullname, '@');
    if (argsep != nullptr) {
        size_t nlen = (size_t)(argsep - fullname);
        if (nlen >= sizeof(name_buf)) return nullptr;
        memcpy(name_buf, fullname, nlen);
        name_buf[nlen] = '\0';
        name = name_buf;
        /* A trailing '@' ("worker@") is an EMPTY argument, not "no argument" (#173 claimed
         * otherwise and was wrong). Upstream is
         *   const auto *argp = strchr(fullname, '@'); if (!argp) argp = fullname + strlen(...);
         *   auto *argval = *argp ? argp + 1 : nullptr;
         * so the nullptr branch is taken only when there is no '@' at all: for "worker@" the
         * pointer stands on the '@', which is non-zero, and argval becomes "". Measured, not
         * assumed: upstream's dinit-check reports "missing value in argument substitution" for
         * "worker", but "No problems found" for "worker@". Keep the empty string. */
        argval = strdup(argsep + 1);
        if (argval == nullptr) {
            /* The argument is part of this service's own description; a failure to keep it
             * must fail the load and be reported as a description error, not fall through
             * to 'service not found'. */
            load_log(DLOG_ERROR, "Service '%s': out of memory", fullname);
            load_description_errors++;
            load_error_external = false;
            if (load_first_error == nullptr) load_first_error = strdup("out of memory");
            return nullptr;
        }
    }
    else if (service_arg != nullptr) {
        argval = strdup(service_arg);
        if (argval == nullptr) {
            load_log(DLOG_ERROR, "Service '%s': out of memory", fullname);
            load_description_errors++;
            load_error_external = false;
            if (load_first_error == nullptr) load_first_error = strdup("out of memory");
            return nullptr;
        }
    }

    /* If the previous instance of this service was unloaded, a placeholder record may
     * remain, holding the "before" links that other services still reference. Loading the
     * service again has to adopt those links (upstream turns the placeholder into a
     * reload). */
    service_record_t *absorb_ph = nullptr;
    if (reload_svc == nullptr) {
        /* By full name: a parameterised instance's placeholder is named 'worker@blue', like
         * every other record, so looking up the bare base name 'worker' never finds it. The
         * placeholder then survives next to the freshly loaded instance as a second record
         * with the same name, holding the "before" links that other services still reference,
         * and the instance that was asked for gets none of them. Upstream looks up
         * string(fullname) here. */
        service_record_t *ex = service_set_find_service(&sset->base, fullname, true);
        if (ex != nullptr && service_record_get_type(ex) == ST_PLACEHOLDER) {
            absorb_ph = ex;
        }
    }

    char full_path[PATH_MAX];
    int file_fd = -1;
    int parent_dir_fd = -1;
    int found = find_service_file(&sset->service_dirs, name, full_path, sizeof(full_path),
            &file_fd, &parent_dir_fd);
    if (found != 0) {
        /* Upstream raises service_not_found here: the description is fixed and carries no errno,
         * and nothing is logged from inside the loader. The caller words it: "Could not load
         * service <svc>: service description not found." when a client asked, or
         * "<svc>: could not find service description." when the daemon started it itself.
         * (Logging the strerror() from the failed lookup was an extra line upstream never
         * prints, and the two front-ends above print the outcome once.) */
        load_exc_not_found = true;
        load_service_exc_seen = true;
        if (load_service_exc_msg == nullptr) {
            load_service_exc_msg = strdup("service description not found.");
        }
        free(argval);
        return nullptr;
    }

    /* Timestamp of the description this load will parse, sampled from the descriptor while it
     * still names the bytes that will be read (issue #170). */
    struct timespec desc_mod_time = file_fd_mod_time(file_fd);

    daemon_settings_t settings;
    /* The record keeps the full name (including any "@arg" part), exactly as upstream does;
     * only the description file lookup uses the base name. */
    if (!daemon_settings_init(&settings, fullname)) {
        load_log(DLOG_ERROR, "Service '%s': out of memory", fullname);
        free(argval);
        load_description_errors++;
        load_error_external = false;
        if (load_first_error == nullptr) load_first_error = strdup("out of memory");
        return nullptr;
    }
    settings.get_service_set = &sset->base;

    dio_istream_t stream;
    dio_istream_init(&stream);
    int fd = file_fd;

    if (!dio_istream_init_fd(&stream, fd)) {
        bp_close(fd);
        bp_close(parent_dir_fd);
        load_log(DLOG_ERROR, "Service '%s': out of memory reading description", name);
        load_description_errors++;
        load_error_external = false;
        if (load_first_error == nullptr) load_first_error = strdup("out of memory");
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    file_input_stack_t input_stack;
    file_input_stack_init(&input_stack);
    /* The parent directory descriptor comes from open_with_dir(): for a symlinked description
     * it is the target's directory, so relative '@include' paths resolve beside the target.
     * Pushing transfers ownership of the descriptor to the stack. */
    int svc_dir_fd = parent_dir_fd;
    parent_dir_fd = -1;
    if (!file_input_stack_push(&input_stack, full_path, &stream, svc_dir_fd)) {
        /* Nothing could be read: without this check the loader went on with an empty
         * description and produced a service with no settings at all -- no dependency,
         * no command, no error. */
        dio_istream_close(&stream);
        if (svc_dir_fd >= 0) bp_close(svc_dir_fd);
        load_log(DLOG_ERROR, "Service '%s': out of memory reading description", name);
        load_description_errors++;
        load_error_external = false;
        if (load_first_error == nullptr) load_first_error = strdup("out of memory");
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    settings.argval = argval;
    /* 'env_file_dir_fd' is not preset: SETTING_ENV_FILE anchors a relative env-file to the
     * directory of the file the directive appears in (current_input_dir_fd), which also makes
     * an env-file named inside an '@include' fragment resolve beside that fragment. */
    unsigned errs_before = load_description_errors;

    /* The substitution environment ('env-file' plus 'load-options') applies to the whole
     * service description, not just to the settings that follow it (upstream builds it
     * before running the finalisation pass). When the file can set neither (and pulls in no
     * '@include' that could), that pre-pass would parse the identical file with an
     * environment it cannot change, so run the real pass directly on the stream already
     * prepared above. */
    bool needs_env_prepass = service_file_has_subst_env_settings(fd);

    if (needs_env_prepass) {
        /* Duplicate the description (and its directory, for relative '@include' paths) before
         * the pre-pass consumes and closes the originals: the real pass must read this very file,
         * not whatever the path resolves to at that later moment. Both descriptors are rewound
         * above their own copies, so the pre-pass' position does not matter. */
        int replay_fd = replay_description_fd(fd);
        int replay_dir_fd = -1;
        if (replay_fd >= 0 && svc_dir_fd >= 0) {
            replay_dir_fd = bp_dup(svc_dir_fd);
            if (replay_dir_fd < 0) {
                bp_close(replay_fd);
                replay_fd = -1;
            }
        }

        /* The pre-pass records the content of every '@include' fragment it reads and the real pass
         * parses those bytes instead of reopening the files (issue #171). */
        input_cache_t *input_cache = calloc(1, sizeof(*input_cache));
        if (input_cache == nullptr) {
            if (replay_fd >= 0) bp_close(replay_fd);
            if (replay_dir_fd >= 0) bp_close(replay_dir_fd);
            file_input_stack_destroy(&input_stack);
            daemon_settings_free(&settings);
            free(argval);
            load_log(DLOG_ERROR, "Service '%s': out of memory reading description", name);
            load_description_errors++;
            load_error_external = false;
            if (load_first_error == nullptr) load_first_error = strdup("out of memory");
            return nullptr;
        }
        input_cache->replay = false;
        current_input_cache = input_cache;

        settings.env_only_pass = true;
        process_service_file(name, &input_stack, process_service_line, &settings, argval,
                resolve_env_var, &settings.settings_envmap, null_process_meta, nullptr);
        settings.env_only_pass = false;

        /* The pre-pass recorded which env-file the description finally selects and whether
         * the load-options export anything. Building the environment here - after the whole
         * file has been read, and in upstream's order - is what makes an overridden env-file
         * harmless (it is never opened) and makes the exported variables visible to the real
         * pass whatever their line order. */
        if (!build_subst_environment(&settings, name)) {
            /* The real pass never runs, so its duplicated description and directory are this
             * frame's to close (issue #185). */
            if (replay_fd >= 0) bp_close(replay_fd);
            if (replay_dir_fd >= 0) bp_close(replay_dir_fd);
            current_input_cache = nullptr;
            input_cache_destroy(input_cache);
            file_input_stack_destroy(&input_stack);
            daemon_settings_free(&settings);
            free(argval);
            return nullptr;
        }

        input_cache->replay = true;

        dio_istream_t stream2;
        dio_istream_init(&stream2);
        int fd2 = -1;
        int svc_dir_fd2 = -1;
        int found2 = 0;
        if (replay_fd >= 0 && rewind_description(replay_fd)) {
            fd2 = replay_fd;
            svc_dir_fd2 = replay_dir_fd;
            replay_fd = -1;
            replay_dir_fd = -1;
        }
        else {
            /* Unseekable source (or no descriptor to duplicate): fall back to reopening it. */
            if (replay_fd >= 0) bp_close(replay_fd);
            if (replay_dir_fd >= 0) bp_close(replay_dir_fd);
            found2 = find_service_file(&sset->service_dirs, name, full_path, sizeof(full_path),
                    &fd2, &svc_dir_fd2);
        }
        /* Skipping the real pass is not a harmless degradation: everything the pre-pass
         * deliberately ignores (every setting except env-file and load-options) would never
         * be applied, and the service would be loaded with no dependencies, no command and
         * no error whatsoever. A second read that cannot be set up fails the load. */
        if (found2 != 0) {
            report_service_error_comma(name, "error reading service description: %s", strerror(-found2));
        }
        else if (!dio_istream_init_fd(&stream2, fd2)) {
            bp_close(fd2);
            bp_close(svc_dir_fd2);
            report_service_error(name, "out of memory reading service description");
        }
        else {
            /* The real pass parses a duplicate of the descriptor the pre-pass read, so this is
             * the description the record describes and the timestamp describes it too. */
            desc_mod_time = file_fd_mod_time(fd2);
            file_input_stack_t input_stack2;
            file_input_stack_init(&input_stack2);
            if (!file_input_stack_push(&input_stack2, full_path, &stream2, svc_dir_fd2)) {
                /* The real pass must read the whole file too; an empty second pass would
                 * silently undo the pre-pass and load a service with no settings. */
                dio_istream_close(&stream2);
                bp_close(svc_dir_fd2);
                report_service_error(name, "out of memory reading service description");
            }
            else {
                process_service_file(name, &input_stack2, process_service_line, &settings, argval,
                        resolve_env_var, &settings.settings_envmap, null_process_meta, nullptr);
            }

            file_input_stack_destroy(&input_stack2);
        }

        current_input_cache = nullptr;
        input_cache_destroy(input_cache);
    }
    else {
        /* Nothing in the description can alter the substitution environment, so one pass
         * over the already-opened stream is the whole parse; the pre-pass' second
         * open/read/parse would change nothing. */
        process_service_file(name, &input_stack, process_service_line, &settings, argval,
                resolve_env_var, &settings.settings_envmap, null_process_meta, nullptr);
    }

    file_input_stack_destroy(&input_stack);

    /* The env-file failure, reported where upstream reports it: after everything the description
     * itself had to say (finalise() reads the env-file first and throws, so nothing below it in the
     * description is substituted or validated either - see the value_subst gate in
     * process_settings_line()). The load fails as upstream's does; the diagnostics above survive,
     * which is the point: a mistyped env-file used to hide every problem below that line. */
    if (settings.env_file_error != 0) {
        /* Upstream's wording carries the path, and the failure is a load failure (the
         * exception is a service_load_exc), so the front end prints it as
         * "Could not load service <svc>: could not load environment file: <path>: <errno text>"
         * instead of a positioned description error that nothing prints. */
        char env_msg[PATH_MAX + 128];
        snprintf(env_msg, sizeof(env_msg), "could not load environment file: %s: %s",
                settings.env_file != nullptr ? settings.env_file : "",
                strerror(settings.env_file_error));
        in_finalise_checks = true;
        report_finalise_error(env_msg);
        in_finalise_checks = false;
        free(take_load_first_error());
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    if (load_description_errors != errs_before) {
        if (load_service_exc_seen) {
            /* A service-level failure that still carried a position (a malformed line
             * continuation) is printed the way the daemon prints any positioned description
             * error, which is how upstream renders the same exception; the caller then adds
             * its own "loading failed" line. Without the position (an '@include' that cannot
             * be opened) the message belongs to the caller alone. */
            {
                char *err = take_load_first_error();
                if (err != nullptr && strncmp(err, "Error in service description for '", 34) == 0) {
                    load_log(DLOG_ERROR, "%s", err);
                }
                free(err);
            }
            /* A service-level failure (upstream service_load_exc, e.g. an '@include' that
             * cannot be opened). The message is kept in load_service_exc_msg and reported by
             * the caller, as "<svc>: error loading: <msg>" by the daemon or
             * "Unable to load service '<svc>': <msg>" by dinit-check. Printing a generic
             * line here as well made the daemon emit both lines where upstream emits one. */
            daemon_settings_free(&settings);
            free(argval);
            return nullptr;
        }

        /* A malformed service description must not be loaded (upstream throws out of
         * the loader); otherwise a mistyped substitution would silently become a
         * literal argument. Report the error the way upstream does:
         *   dinit: <service>: error loading: <message> */
        char *err = take_load_first_error();
        if (err != nullptr && strncmp(err, "Error in service description for '", 34) == 0) {
            /* Already carries the full upstream wording (service, file, line). A reload keeps
             * quiet here: its failure is reported by the connection as
             * "Could not reload service <svc>: <msg>", with the message only. */
            if (!load_caller_reload) {
                load_log(DLOG_ERROR, "%s", err);
            }
        }
        else {
            load_log(DLOG_ERROR, "%s: error loading: %s", name,
                    err != nullptr ? err : "service description error");
        }
        free(err);
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }
    free(take_load_first_error());

    finalise_uid_gid_fallbacks(&settings);

    /* Process the dependency directories named in the description. A scanner only reports failure
     * for an allocation failure; continuing would start the service with a dependency set that
     * silently differs from the directory contents. */
    bool dep_dirs_ok = true;
    if (settings.dep_dirs_count != 0) {
        const size_t inline_depends = settings.depends.count;
        const size_t inline_waits = settings.waits_for.count;
        /* One block per occurrence: the scan appends into its own block, and the blocks are then
         * merged back at the positions the occurrences had among the inline names (see
         * dvec_merge_dep_blocks()). Every block is initialised up front, so the cleanup below is
         * valid even when the loop stops early. */
        dep_dir_block_t *blocks = calloc(settings.dep_dirs_count, sizeof(*blocks));
        dep_dir_block_t *dep_blocks = calloc(settings.dep_dirs_count, sizeof(*dep_blocks));
        dep_dir_block_t *wait_blocks = calloc(settings.dep_dirs_count, sizeof(*wait_blocks));
        if (blocks == nullptr || dep_blocks == nullptr || wait_blocks == nullptr) {
            dep_dirs_ok = false;
        }
        size_t ndep = 0, nwait = 0;
        for (size_t i = 0; dep_dirs_ok && i < settings.dep_dirs_count; i++) {
            const dep_dir_named_t *dd = &settings.dep_dirs[i];
            dinit_vector_t *inline_list = dd->kind == DEP_DIR_WAITS_FOR
                    ? &settings.waits_for : &settings.depends;
            dependency_type_t type = dd->kind == DEP_DIR_WAITS_FOR ? DT_WAITS_FOR
                    : dd->kind == DEP_DIR_DEPENDS_MS ? DT_MILESTONE : DT_REGULAR;
            dvec_init(&blocks[i].deps, inline_list->elem_size);
            blocks[i].at = dd->insert_at;
            if (!process_named_dep_dir(sset, name, dd->dir_fd, full_path, dd->path,
                    &blocks[i].deps, type, dd->order)) {
                dep_dirs_ok = false;
                break;
            }
        }
        if (dep_dirs_ok) {
            /* 'depends' carries both the regular and the milestone dependencies, 'waits_for' only
             * its own, so the blocks are split by target vector before merging. */
            for (size_t i = 0; i < settings.dep_dirs_count; i++) {
                if (settings.dep_dirs[i].kind == DEP_DIR_WAITS_FOR) {
                    wait_blocks[nwait++] = blocks[i];
                }
                else {
                    dep_blocks[ndep++] = blocks[i];
                }
            }
            dep_dirs_ok = dvec_merge_dep_blocks(&settings.depends, inline_depends, dep_blocks,
                    ndep)
                    && dvec_merge_dep_blocks(&settings.waits_for, inline_waits, wait_blocks,
                            nwait);
        }
        if (blocks != nullptr) {
            for (size_t i = 0; i < settings.dep_dirs_count; i++) dvec_free(&blocks[i].deps);
        }
        free(dep_blocks);
        free(wait_blocks);
        free(blocks);
    }
    if (!dep_dirs_ok) {
        /* A dependency that exists but could not be loaded has already been recorded (and
         * classified) by its own load; the scanner's own failure is an allocation failure. */
        if (load_description_errors == errs_before) {
            load_description_errors++;
            load_error_external = false;
            if (load_first_error == nullptr) load_first_error = strdup("out of memory");
        }
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    /* A stopped service whose description changes its type is replaced, not reloaded in place.
     * The record layout is fixed by the type - a process record has child, pipe and log fields
     * that an internal record does not - so there is nothing sane to mutate; upstream loads a
     * new record and moves the old one's links across. Do the same: take the old record out of
     * the set (so the new one can take its name and be found by it) and hand its links over once
     * the new record exists.
     *
     * Only a stopped service is replaced. A running one keeps its type, because its process,
     * its output pipe and its control-protocol handle all belong to the record that is running;
     * check_settings_for_reload() refuses that case before this point. */
    /* A reload is finalised here: a description that would not be accepted as a new service must
     * not be applied to an existing one either. Without this, a reload that removed 'command'
     * from a process service, or introduced any other post-parse problem, was applied and
     * reported as successful where upstream refuses it. (A fresh load is finalised by
     * create_service_from_settings(), which runs after the dependencies have been resolved, so a
     * broken dependency still takes precedence there, as it does upstream.) */
    bool finalise_ok = true;
    if (reload_svc != nullptr) {
        in_finalise_checks = true;
        const char *problem = finalise_settings_problem(&settings);
        if (problem != nullptr) {
            finalise_ok = report_finalise_error(problem);
        }
        in_finalise_checks = false;
    }
    if (!finalise_ok) {
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    service_record_t *replaced = nullptr;
    if (reload_svc != nullptr && reload_svc->service_state == SS_STOPPED
            && settings.service_type != reload_svc->record_type) {
        replaced = reload_svc;
        service_set_remove_service(&sset->base, replaced);
        reload_svc = nullptr;
    }

    service_record_t *rval = nullptr;
    if (reload_svc != nullptr) {
        service_load_error_t err;
        service_load_error_init(&err, nullptr, nullptr, 0, SERVICE_LOAD_ERROR_GENERIC);
        if (check_settings_for_reload(reload_svc, &settings, &err)) {
            /* Two phases, and the boundary between them is strict: everything that can fail runs
             * first and writes nothing to the live record, then every remaining step is a free or
             * an assignment.
             *
             * This is what "the reload failed" has to mean. The earlier shape reset the optional
             * process settings, then updated the command and dependencies, then committed the
             * environment and the common flags one setter at a time; a failure anywhere left the
             * service with a mixture of the old and the new description, while the caller was
             * told nothing had been applied. */
            common_record_prep_t prep;
            common_record_prep_init(&prep);
            service_record_t *want_consumer = nullptr;
            service_record_t *created_consumer_ph = nullptr;
            bool prepared = prepare_common_record_settings(&settings, &prep);
            if (prepared && service_record_can_consume(reload_svc)) {
                prepared = prepare_reload_consumer_of(sset, (process_service_t *)reload_svc,
                        &settings, &err, &want_consumer, &created_consumer_ph);
            }

            /* 'stop-command' is applied by the shared proc-settings pass, which runs after the
             * reset in the commit phase. Building its argv there would put an allocation back
             * into the commit, where the only thing left to do with a failure is mark the record
             * incomplete - a record changed by a reload that reported failure. Build it here, so
             * that a failed build refuses the reload and leaves the old stop command alone. */
            const char **stop_parts = nullptr;
            if (prepared && (reload_svc->record_type == ST_PROCESS
                    || reload_svc->record_type == ST_BGPROCESS
                    || reload_svc->record_type == ST_SCRIPTED)
                    && settings.stop_command.str_len > 0) {
                stop_parts = separate_args(&settings.stop_command, settings.stop_command_offsets);
                if (stop_parts == nullptr) {
                    prepared = false;
                    if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                }
            }

            bool updated = false;
            if (prepared) {
                if (reload_svc->record_type == ST_PROCESS
                        || reload_svc->record_type == ST_BGPROCESS
                        || reload_svc->record_type == ST_SCRIPTED) {
                    updated = update_command_and_dependencies(
                            (base_process_service_t *)reload_svc, &settings, nullptr);
                }
                else {
                    updated = update_depenencies(reload_svc, &settings, nullptr);
                }
            }

            if (!prepared || !updated) {
                /* The command update stages its own work and the dependency update rolls itself
                 * back, so nothing has been written: the live record is exactly as it was and the
                 * reload is simply refused. */
                load_log(DLOG_ERROR, "%s: could not be reloaded: %s", name,
                        load_error_reason(&err));
                load_description_errors++;
                load_error_external = false;
                if (load_first_error == nullptr && !prepared
                        && err.type == SERVICE_LOAD_ERROR_GENERIC) {
                    /* The only generic failure left in the preparation phase is an allocation. */
                    load_first_error = strdup("out of memory");
                }
                common_record_prep_free(&prep);
                free(stop_parts);
                if (created_consumer_ph != nullptr
                        && service_record_get_log_consumer(created_consumer_ph) == nullptr) {
                    /* The refused reload created this placeholder and nothing has been linked to
                     * it, so undo it instead of leaving a record for a name no description in the
                     * set mentions. */
                    service_set_remove_service(&sset->base, created_consumer_ph);
                    /* A placeholder is an allocation of its own with its own destructor (it owns
                     * a pipe fd when nothing took it over); the common cleanup would leave the
                     * object itself unreleased. */
                    service_record_destroy_record(created_consumer_ph);
                }
                daemon_settings_free(&settings);
                free(argval);
                service_load_error_free(&err);
                return nullptr;
            }

            /* ---- Commit. Nothing below can fail. ---- */

            /* The environment, the common flags and the socket / chain-to details. */
            commit_common_record_settings(reload_svc, &prep, &settings);
            common_record_prep_free(&prep);

            if (reload_svc->record_type == ST_PROCESS || reload_svc->record_type == ST_BGPROCESS
                    || reload_svc->record_type == ST_SCRIPTED) {
                base_process_service_t *bps = (base_process_service_t *)reload_svc;

                /* Every optional process setting goes back to the value a freshly created record
                 * has, before the new description is applied, so that a directive the description
                 * dropped is actually gone. It has to happen after the command and dependency
                 * update and before the application below: before the update, a failed update
                 * would have destroyed these settings for a reload that never happened; after the
                 * application, it would erase what the application just set. Releases and clears
                 * only, so it cannot fail. */
                reset_optional_proc_settings(bps);

                /* The argv was built in the preparation phase and the reset above has just
                 * cleared the old stop command; handing it over here keeps the shared pass from
                 * rebuilding it (its settings string is cleared below, so its condition no
                 * longer fires). */
                if (stop_parts != nullptr) {
                    base_process_service_set_stop_command(bps, &settings.stop_command, stop_parts);
                    settings.stop_command_offsets = nullptr;
                    ha_string_clear(&settings.stop_command);
                    stop_parts = nullptr;
                }

                /* Settings that belong to the concrete type rather than the shared process
                 * fields. A stopped service may change both (check_settings_for_reload() only
                 * guards them for a service that is not stopped). */
                if (reload_svc->record_type == ST_BGPROCESS && settings.pid_file != nullptr) {
                    bgproc_service_set_pid_file((bgproc_service_t *)reload_svc, settings.pid_file);
                    settings.pid_file = nullptr;
                }
#if USE_UTMPX
                if (reload_svc->record_type == ST_PROCESS) {
                    if (settings.inittab_id != nullptr) {
                        process_service_set_utmp_id((process_service_t *)reload_svc,
                                settings.inittab_id);
                        settings.inittab_id = nullptr;
                    }
                    if (settings.inittab_line != nullptr) {
                        process_service_set_utmp_line((process_service_t *)reload_svc,
                                settings.inittab_line);
                        settings.inittab_line = nullptr;
                    }
                }
#endif
                /* Everything the description carries for a process-like record: env-file,
                 * run-as uid/gid, readiness-fd/var, rlimits, nice / ioprio / oom-score-adj,
                 * cgroup, capabilities, logfile details and log buffer size, restart interval /
                 * count / delay, start and stop timeouts, termination signal, stop command,
                 * working directory.
                 *
                 * A stop command whose argv cannot be built is not a reload failure: it is
                 * recorded on the service, and the start is refused rather than run with a stop
                 * command that does not exist. */
                apply_common_proc_settings(bps, &settings);
            }

            /* A stopped service may also change which producer it reads from: the relationship
             * is part of the record's configuration, and the reload used to accept the new
             * description while leaving both ends pointing at the old producer. Rejected earlier
             * for a service that is not stopped. */
            if (service_record_can_consume(reload_svc)) {
                commit_reload_consumer_of((process_service_t *)reload_svc, want_consumer);
            }

            /* The reload replaced the record's view of the description, so the timestamp that
             * clients use to spot a stale load has to move with it. */
            reload_svc->sdf_mod_time = desc_mod_time;
            rval = reload_svc;
        }
        else {
            load_log(DLOG_ERROR, "%s: could not be reloaded: %s", name,
                    load_error_reason(&err));
        }
        service_load_error_free(&err);
    }
    else {
        const char *finalise_problem = nullptr;
        rval = create_service_from_settings(sset, &settings, argval, &finalise_problem);
        if (rval != nullptr) {
            if (!service_set_add_service(&sset->base, rval)) {
                /* The record never entered the set: nothing links to it yet, so it is
                 * destroyed here and the load fails instead of returning a record the set
                 * does not track (it would be unfindable, unfreeable and un-startable). */
                load_log(DLOG_ERROR, "%s: error loading: out of memory", name);
                load_description_errors++;
                load_error_external = false;
                if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                /* Nothing links to the record yet, but it is a complete object of its declared
                 * type: destroy it through that type's destructor. */
                service_record_destroy_record(rval);
                daemon_settings_free(&settings);
                free(argval);
                return nullptr;
            }
            rval->load_in_progress = true;

            if (!update_depenencies(rval, &settings, nullptr)
                    && load_description_errors == errs_before) {
                /* update_depenencies() reports "did not apply" for both allocation failure and
                 * a dependency that could not be loaded, and only the error counter tells them
                 * apart. Treating both as OOM logged "out of memory adding dependencies" for a
                 * missing dependency or an ordering cycle, and - because the OOM branch forces
                 * load_error_external to false - made the daemon answer SERVICE_DESC_ERR where
                 * upstream answers SERVICE_LOAD_ERR ("error in service description" instead of
                 * "error loading service (or dependency of service)"). A dependency failure now
                 * falls through to the generic block below, which keeps the classification
                 * update_depenencies() already made. */
                load_log(DLOG_ERROR, "%s: error loading: out of memory adding dependencies",
                        name);
                load_description_errors++;
                load_error_external = false;
                if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                rval->load_in_progress = false;
                service_set_remove_service(&sset->base, rval);
                /* update_depenencies() rolled back the links it had added, so the record is out
                 * of the graph; what is left is a complete concrete object to destruct. */
                service_record_destroy_record(rval);
                daemon_settings_free(&settings);
                free(argval);
                return nullptr;
            }

            /* The settings are validated only now, with the record and its dependencies in
             * place: upstream loads dependencies while parsing and calls finalise() afterwards,
             * so "a dependency is missing" is reported before "'command' setting not
             * specified." for a description that has both problems. */

            if (load_description_errors == errs_before && finalise_problem != nullptr) {
                /* Recorded, not returned here: the common failure block below unloads the record
                 * and hands the message to the front end, which is what makes the daemon print
                 * "<svc>: error loading: <message>" for it. */
                in_finalise_checks = true;
                report_finalise_error(finalise_problem);
                in_finalise_checks = false;
            }

            /* Refuse to keep a service whose dependencies (including ordering constraints)
             * form a cycle; upstream detects this while adding dependencies. */
            /* Only the service just added can have introduced a cycle; scanning the whole
             * service set would blame an unrelated earlier cycle on this description. */
            rval->load_in_progress = false;
            if (load_description_errors == errs_before) {
                bool unchecked = false;
                bool cycle = dirload_cycle_check(rval, &unchecked);
                if (cycle || unchecked) {
                    if (load_first_error == nullptr) {
                        load_first_error = strdup(cycle ? "has cyclic dependency." : "out of memory");
                    }
                    load_description_errors++;
                    load_error_external = cycle;
                }
            }

            if (load_description_errors != errs_before) {
                /* The description referenced something that could not be loaded. Undo the
                 * partial load, exactly as upstream does by throwing out of the loader. */
                char *err = take_load_first_error();
                /* The failure is reported by the caller, which words it per front-end; upstream
                 * never logs it from inside the loader, and that is what keeps a dependency chain
                 * to one line per level. A setting-level failure was already printed with its
                 * file/line above, so only a service-level one is handed over. */
                if (load_error_external) {
                    if (load_service_exc_msg == nullptr) {
                        load_service_exc_msg = err != nullptr ? err : strdup("service description error");
                        err = nullptr;
                    }
                    load_service_exc_seen = true;
                }
                free(err);
                /* The record already carries the dependencies phase 2 added, and its targets
                 * carry the matching back-references. Destroying it without unlinking leaves
                 * those targets holding a pointer into freed memory, which the next depth
                 * update or dependent walk dereferences. */
                rval->load_in_progress = false;
                service_record_prepare_for_unload(rval);
                service_set_remove_service(&sset->base, rval);
                /* Links detached first, then the record is destructed by its own type. */
                service_record_destroy_record(rval);
                daemon_settings_free(&settings);
                free(argval);
                return nullptr;
            }
            /* Record the directory from which the service description was loaded. The path is
             * stored in absolute form, as upstream does (dinitctl relies on this). Done before
             * the record is linked into the graph (consumer-of, absorbed placeholder) so that a
             * failed copy can destroy it without leaving a dangling reference behind. */
            char *path_copy = nullptr;
            if (full_path[0] == '/') {
                path_copy = strdup(full_path);
            }
            else {
                char *cwd = getcwd(nullptr, 0);
                if (cwd != nullptr) {
                    size_t need = strlen(cwd) + 1 + strlen(full_path) + 1;
                    path_copy = malloc(need);
                    if (path_copy != nullptr) {
                        snprintf(path_copy, need, "%s/%s", cwd, full_path);
                    }
                    free(cwd);
                }
            }
            if (path_copy == nullptr) {
                path_copy = strdup(full_path);
            }
            if (path_copy == nullptr) {
                /* The directory is what 'dinitctl' shows and what an enable/disable acts on;
                 * loading without it leaves the record looking like it has no description. */
                load_log(DLOG_ERROR,
                        "%s: error loading: out of memory recording the description directory",
                        name);
                /* Dependency links were established before this point: destroying the record
                 * without unlinking it leaves every dependent holding a dangling pointer. */
                service_record_prepare_for_unload(rval);
                service_set_remove_service(&sset->base, rval);
                service_record_destroy_record(rval);
                load_description_errors++;
                load_error_external = false;
                if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                daemon_settings_free(&settings);
                free(argval);
                return nullptr;
            }
            {
                char *dir = dirname(path_copy);
                bool dsc_ok = service_record_set_service_dsc_dir(rval, dir);
                free(path_copy);
                if (!dsc_ok) {
                    load_log(DLOG_ERROR,
                            "%s: error loading: out of memory copying the description directory",
                            name);
                    service_record_prepare_for_unload(rval);
                    service_set_remove_service(&sset->base, rval);
                    service_record_destroy_record(rval);
                    load_description_errors++;
                    load_error_external = false;
                    if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                    daemon_settings_free(&settings);
                    free(argval);
                    return nullptr;
                }
            }
            /* Remember the description file modification time, so that clients can
             * tell whether the on-disk description differs from the loaded one. */
            rval->sdf_mod_time = desc_mod_time;
            /* Connect the "consumer-of" relationship (a process service reads its stdin from
             * the output pipe of the service it consumes). This is not a dependency: the
             * consumed service can be started and stopped independently. */
            service_record_t *consumer_of_svc = nullptr;
            if (settings.consumer_of_name != nullptr && service_record_can_consume(rval)) {
                /* The producer is looked up as a name, not asked to load. Upstream uses
                 * find_service(name, true) and creates a placeholder when nothing is loaded
                 * under the name, so declaring 'consumer-of' reads no description and attaches
                 * none of the producer's dependencies: a broken dependency inside a producer
                 * that is not even in use made the *consumer* fail to load. A valid but
                 * not-yet-loaded producer was loaded outright, which also changed the service
                 * set as a side effect of a different service's description. The placeholder
                 * carries the relationship until the real record is loaded and absorbs it. */
                service_record_t *consumed =
                        service_set_find_service(&sset->base, settings.consumer_of_name, true);
                if (consumed == nullptr) {
                    consumed = service_set_get_or_create_placeholder(&sset->base,
                            settings.consumer_of_name);
                    if (consumed == nullptr) {
                        load_log(DLOG_ERROR, "%s: error loading: out of memory", name);
                        load_description_errors++;
                        load_error_external = false;
                        if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                    }
                }
                bool consumed_ok = consumed != nullptr
                        && producer_can_be_consumed(consumed)
                        /* A second consumer would overwrite the producer's back reference while
                         * the first one still points at it, leaving one of the two believing it
                         * owns a pipe it does not. */
                        && (service_record_get_log_consumer(consumed) == nullptr
                            || (service_record_t *)service_record_get_log_consumer(consumed)
                                    == rval);
                if (consumed_ok) {
                    process_service_set_consumer_for((process_service_t *)rval, consumed);
                    /* Record the back reference, so that unloading the consumed service can
                     * hand its output pipe to a placeholder. */
                    service_record_set_log_consumer(consumed, (process_service_t *)rval);
                    consumer_of_svc = consumed;
                }
                else {
                    /* Refuse the load rather than keep a consumer whose stdin will never be
                     * connected. Upstream validates the producer before it mutates either side
                     * for the same reason. When the named producer could not be loaded at all,
                     * that failure has already been recorded and is the better message; the two
                     * ways a loaded producer can be unusable are reported on their own. */
                    if (load_description_errors == errs_before) {
                        const char *why =
                                (consumed != nullptr
                                 && service_record_get_log_consumer(consumed) != nullptr
                                 && (service_record_t *)service_record_get_log_consumer(consumed)
                                         != rval)
                                ? "consumer-of target is already read by another service"
                                : "consumer-of target does not provide an output pipe";
                        load_log(DLOG_ERROR, "%s: error loading: %s", name, why);
                        if (load_first_error == nullptr) {
                            load_first_error = strdup(why);
                        }
                        load_description_errors++;
                        load_error_external = false;
                    }
                    load_service_undo_consumer_link(rval, consumer_of_svc);
                    service_record_prepare_for_unload(rval);
                    service_set_remove_service(&sset->base, rval);
                    service_record_destroy_record(rval);
                    daemon_settings_free(&settings);
                    free(argval);
                    return nullptr;
                }
            }

            if (absorb_ph != nullptr) {
                /* A placeholder exists only because another service was consuming this
                 * service's output. Refuse a reload whose result cannot carry that pipe --
                 * in particular a change of service type -- instead of casting the new
                 * record to a process service and writing pipe fields into it. */
                bool ph_has_consumer = service_record_get_log_consumer(absorb_ph) != nullptr;
                bool replacement_can_own_pipe =
                        (rval->record_type == ST_PROCESS
                         || rval->record_type == ST_BGPROCESS
                         || rval->record_type == ST_SCRIPTED)
                        && settings.log_type == LT_PIPE;

                if (ph_has_consumer && !replacement_can_own_pipe) {
                    load_log(DLOG_ERROR,
                            "%s: cannot reload: service type or log type changed while it has "
                            "a log consumer", name);
                    load_service_undo_consumer_link(rval, consumer_of_svc);
                    service_record_prepare_for_unload(rval);
                    service_set_remove_service(&sset->base, rval);
                    service_record_destroy_record(rval);
                    load_description_errors++;
                    load_error_external = false;
                    if (load_first_error == nullptr) {
                        load_first_error = strdup("service type changed while it has a log consumer");
                    }
                    daemon_settings_free(&settings);
                    free(argval);
                    return nullptr;
                }
                if (!service_record_absorb_placeholder(absorb_ph, rval)) {
                    /* Nothing was moved out of the placeholder and it still owns the pipe, so
                     * it is kept in place rather than destroyed under the links it holds. */
                    load_log(DLOG_ERROR,
                            "%s: out of memory absorbing the unloaded record", name);
                    load_service_undo_consumer_link(rval, consumer_of_svc);
                    service_record_prepare_for_unload(rval);
                    service_set_remove_service(&sset->base, rval);
                    service_record_destroy_record(rval);
                    load_description_errors++;
                    load_error_external = false;
                    if (load_first_error == nullptr) {
                        load_first_error = strdup("out of memory");
                    }
                    daemon_settings_free(&settings);
                    free(argval);
                    return nullptr;
                }
                service_set_remove_service(&sset->base, absorb_ph);
                /* Through the vtable: the placeholder is a heap record whose destructor closes
                 * any pipe it still holds and frees the record itself. */
                service_record_destroy_record(absorb_ph);
                absorb_ph = nullptr;
            }
        }
        else {
            char *err = take_load_first_error();
            if (load_error_external) {
                if (load_service_exc_msg == nullptr) {
                    load_service_exc_msg = err != nullptr ? err : strdup("service description error");
                    err = nullptr;
                }
                load_service_exc_seen = true;
            }
            free(err);
        }
    }

    if (replaced != nullptr) {
        if (rval != nullptr) {
            /* What moves is not "every link": the replacement already holds the dependencies its
             * own description asked for, so only the links that belong to *other* descriptions
             * travel with the service, and the outgoing links of the old description are dropped
             * (see service_record_take_over_replaced()). */
            if (!service_record_take_over_replaced(replaced, rval)) {
                load_log(DLOG_ERROR, "%s: out of memory taking over the replaced record", name);
                service_record_prepare_for_unload(rval);
                service_set_remove_service(&sset->base, rval);
                service_record_destroy_record(rval);
                load_description_errors++;
                load_error_external = false;
                if (load_first_error == nullptr) load_first_error = strdup("out of memory");
                rval = nullptr;
                /* The old record still owns the links that could not be moved; it goes back
                 * into the set, because a refused reload must not make the service vanish. */
                if (!service_set_add_service(&sset->base, replaced)) {
                    /* The record cannot be put back, so it is abandoned in place - and abandoning
                     * it means taking it out of the graph first, in both kinds of edge it can
                     * have. prepare_for_unload() detaches the dependency links; a 'consumer-of'
                     * link is not one of those, so it goes first, while both ends are still
                     * alive. Freeing the record with either end attached leaves another record
                     * pointing at storage that is gone (issue #141). */
                    load_log(DLOG_ERROR, "%s: out of memory restoring the replaced record", name);
                    service_record_detach_consumer_links(replaced);
                    service_record_prepare_for_unload(replaced);
                    service_record_destroy_record(replaced);
                }
            }
            else {
                /* The take-over just moved every other description's edge onto `rval`, and the
                 * depths those dependents hold were computed against the record that is being
                 * dropped: rval's own depth comes from its *new* description (phase 2.5 of
                 * update_depenencies()), and a type change is exactly the case where that differs.
                 * The same-type reload path propagates the change (phase 3 of update_depenencies()
                 * walks the dependents); without this pass the type-changing path leaves a depth
                 * graph that never existed, and the next dynamic add/remove starts from a wrong
                 * baseline, so MAX_DEP_DEPTH either refuses a graph that fits or admits one that
                 * does not. Depths are a hint: a pass that cannot settle is logged and the reload
                 * (whose links are already committed) stands. */
                {
                    service_dep_t **depth_deps = nullptr;
                    size_t depth_deps_n = 0;
                    dep_depth_updater_t updater;
                    dep_depth_updater_init(&updater);
                    bool ok = service_record_get_dependents(rval, &depth_deps, &depth_deps_n);
                    for (size_t i = 0; ok && i < depth_deps_n; i++) {
                        ok = dep_depth_updater_add_potential_update(&updater, depth_deps[i]->from);
                    }
                    free(depth_deps);
                    if (ok) {
                        ok = dep_depth_updater_process_updates(&updater);
                    }
                    if (ok) {
                        dep_depth_updater_commit(&updater);
                    }
                    dep_depth_updater_destroy(&updater);
                    if (!ok) {
                        load_log(DLOG_WARN,
                                "%s: dependency depth not updated after the type change "
                                "(cycle or maximum depth exceeded)", name);
                    }
                }
                /* The record's identity is about to end. Anything holding a pointer to it -
                 * the control layer's per-connection handle maps, in particular - is moved onto
                 * the replacement first, so a client that kept a handle from before the reload
                 * keeps a usable one instead of a pointer into freed storage. */
                service_record_notify_replaced(replaced, rval);
                /* The record is destroyed *through its own vtable*: it is a heap record of a
                 * type-specific size, and its type-specific destructor is what releases the
                 * child/timer/watcher/argument state a process-backed record owns. The common
                 * destroy() only clears the base fields and leaves the allocation and everything
                 * hanging off it behind - a leak per successful type-changing reload, which is
                 * every reload that reaches this branch. */
                service_record_destroy_record(replaced);
            }
        }
        else {
            /* The new description did not load at all: put the old record back. */
            if (!service_set_add_service(&sset->base, replaced)) {
                /* Same abandonment as above: out of the graph before out of existence. */
                load_log(DLOG_ERROR, "%s: out of memory restoring the replaced record", name);
                service_record_detach_consumer_links(replaced);
                service_record_prepare_for_unload(replaced);
                service_record_destroy_record(replaced);
            }
        }
    }

    daemon_settings_free(&settings);
    free(argval);
    return rval;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

service_record_t *dirload_service_set_load_service(dirload_service_set_t *sset, const char *name,
        const service_record_t *avoid_circular, int recursion_depth)
{
    if (name == nullptr) return nullptr;

    service_record_t *existing = service_set_find_service(&sset->base, name, false);
    if (existing != nullptr) {
        if (existing == avoid_circular || existing->load_in_progress) {
            /* Two edges close a cycle here, and upstream raises both in the same place
             * (load-service.cc:363, `existing == avoid_circular || existing->check_is_loading()`):
             * the dependency is the very service being loaded, or the dependency is a service
             * that is still being loaded - which is what upstream finds, the LOADING placeholder
             * it put in the set before parsing. Detecting it here rather than by walking the
             * graph afterwards is what makes the failure reported against *this* name and then
             * re-wrapped as "could not load dependency." by each level above. */
            if (load_service_exc_msg == nullptr) {
                load_service_exc_msg = strdup("has cyclic dependency.");
            }
            load_service_exc_seen = true;
            load_error_external = true;
            if (load_first_error == nullptr) {
                load_first_error = strdup("has cyclic dependency.");
            }
            load_description_errors++;
            return nullptr;
        }
        return existing;
    }

    if (recursion_depth > 100) {
        load_log(DLOG_ERROR, "Service '%s': dependency recursion too deep", name);
        return nullptr;
    }

    return dirload_service_set_load_reload_service(sset, name, nullptr, nullptr);
}

service_record_t *dirload_service_set_reload_service(dirload_service_set_t *sset,
        service_record_t *service)
{
    if (service == nullptr) return nullptr;
    const char *name = service_record_get_name(service);
    return dirload_service_set_load_reload_service(sset, name, service, nullptr);
}


/* --------------------------------------------------------------------------
 * service_set load hooks
 * -------------------------------------------------------------------------- */

static service_record_t *dirload_load_fn(service_set_t *sset, const char *name,
        const char *service_arg)
{
    /* Mirrors dirload_service_set::load_service(): an already-known service is
     * returned as-is instead of being parsed and instantiated a second time. */
    service_record_t *existing = service_set_find_service(sset, name, false);
    if (existing != nullptr) {
        return existing;
    }
    return dirload_service_set_load_reload_service((dirload_service_set_t *)sset, name,
            nullptr, service_arg);
}

static service_record_t *dirload_reload_fn(service_set_t *sset, service_record_t *service)
{
    dirload_service_set_t *dl = (dirload_service_set_t *)sset;
    /* Propagate failure (invalid description, unsuitable state, ...) so that the control
     * protocol can answer with NAK. */
    return dirload_service_set_load_reload_service(dl, service_record_get_name(service),
            service, nullptr);
}

static void dirload_install_hooks(dirload_service_set_t *sset)
{
    sset->base.load_fn = dirload_load_fn;
    sset->base.reload_fn = dirload_reload_fn;
    sset->base.set_type = SSET_TYPE_DIRLOAD;
}

bool dirload_service_set_init_with_paths(dirload_service_set_t *sset,
        const service_dir_pathlist_t *pathlist)
{
    service_set_init(&sset->base);
    dirload_install_hooks(sset);
    sset->service_dirs.entries = nullptr;
    sset->service_dirs.count = 0;
    sset->service_dirs.capacity = 0;
    if (pathlist != nullptr) {
        for (size_t i = 0; i < pathlist->count; i++) {
            const char *dir = pathlist->entries[i].dir;
            if (!service_dir_pathlist_add(&sset->service_dirs, dir, false)) {
                /* A partial search path is worse than none: a same-named service could be
                 * resolved from a later directory, or a service would silently not be found.
                 * The set stays consistent (and must still be destroyed by the caller). */
                return false;
            }
        }
    }
    return true;
}

void dirload_service_set_destroy(dirload_service_set_t *sset)
{
    service_dir_pathlist_free(&sset->service_dirs);
    service_set_destroy(&sset->base);
}

int dirload_service_set_get_service_dir_count(dirload_service_set_t *sset)
{
    return (int)sset->service_dirs.count;
}

const char *dirload_service_set_get_service_dir(dirload_service_set_t *sset, int n)
{
    if (n < 0 || (size_t)n >= sset->service_dirs.count) return nullptr;
    return sset->service_dirs.entries[n].dir;
}

/* --------------------------------------------------------------------------
 * Service description checking (used by dinit-check)
 * -------------------------------------------------------------------------- */

static char *dup_substr(const char *start, size_t len)
{
    char *r = malloc(len + 1);
    if (r == nullptr) return nullptr;
    memcpy(r, start, len);
    r[len] = '\0';
    return r;
}

static char *dup_cstr(const char *s)
{
    return s == nullptr ? nullptr : strdup(s);
}

/* Copy the service names held in a vector of char * into a newly allocated array. Returns false
 * on an allocation failure and publishes nothing in that case: a non-zero count with a null
 * entry is what dinit-check would then strdup() (and crash on). Partially copied names are
 * released here, so the caller's free path only ever sees a complete list. */
static bool copy_name_list(const dinit_vector_t *vec, char ***out, size_t *count)
{
    *out = nullptr;
    *count = 0;
    size_t n = vec->count;
    if (n == 0) return true;
    char **arr = (char **)calloc(n, sizeof(char *));
    if (arr == nullptr) return false;
    for (size_t i = 0; i < n; i++) {
        char **pp = (char **)dvec_get(vec, i);
        arr[i] = dup_cstr(*pp);
        if (arr[i] == nullptr) {
            for (size_t j = 0; j < i; j++) free(arr[j]);
            free(arr);
            return false;
        }
    }
    *out = arr;
    *count = n;
    return true;
}

void check_service_info_free(check_service_info_t *info)
{
    if (info == nullptr) return;
    for (size_t i = 0; i < info->deps_count; i++) {
        free(info->deps[i].name);
    }
    free(info->deps);
    for (size_t i = 0; i < info->before_count; i++) free(info->before_svcs[i]);
    free(info->before_svcs);
    for (size_t i = 0; i < info->after_count; i++) free(info->after_svcs[i]);
    free(info->after_svcs);
    free(info->name);
    free(info->chain_to);
    free(info->consumer_of);
    free(info->logfile);
    free(info->command);
    free(info->stop_command);
    free(info->working_dir);
    free(info->pid_file);
    memset(info, 0, sizeof(*info));
}

/* --------------------------------------------------------------------------
 * Service description lookup for 'dinitctl enable/disable'
 * -------------------------------------------------------------------------- */

struct enable_line_ctx {
    daemon_settings_t *settings;
    enable_lookup_info_t *out;
    const char *target;           /* NULL when scanning the service being enabled */
    resolve_var_fn resolve_var;
    void *resolve_ctx;
    unsigned waits_for_d_count;
};

/* The line callback delegates to the daemon's own process_service_line(), so a description that
 * the daemon would refuse to load (bad service type, bad value, unknown setting...) is refused
 * here too - enable/disable must never take dependency information from a description that
 * cannot be loaded. On top of that it looks for the settings enable/disable acts on. */
static void enable_line_cb(void *ctx, const char *line, file_pos_ref_t position,
        const char *setting, setting_op_t op, char *i, const char *end)
{
    struct enable_line_ctx *c = (struct enable_line_ctx *)ctx;
    const setting_details_t *details = lookup_setting(setting);

    if (details != nullptr) {
        bool want_value = false;
        switch (details->setting_id) {
        case SETTING_WAITS_FOR_D:
            want_value = true;
            break;
        case SETTING_DEPENDS_ON:
        case SETTING_DEPENDS_MS:
        case SETTING_WAITS_FOR:
            want_value = (c->target != nullptr);
            break;
        default:
            break;
        }

        if (want_value) {
            /* Work on a private copy of the iterator: process_service_line() below must see the
             * value unconsumed. */
            char *j = i;
            ha_string_t val;
            ha_string_init(&val);
            setting_part_position_t *parts = nullptr;
            bool ok = read_setting_value(&val, op, position, &j, end, &parts, ' ');
            if (ok) {
                if (c->resolve_var != nullptr) {
                    value_var_subst(setting, &val, &parts, c->resolve_var, c->resolve_ctx,
                            nullptr);
                }
                if (details->setting_id == SETTING_WAITS_FOR_D) {
                    if (val.str_len != 0) c->waits_for_d_count++;
                }
                else if (c->target != nullptr && strcmp(ha_string_cstr(&val), c->target) == 0) {
                    c->out->has_fixed_dep = true;
                }
            }
            ha_string_free(&val);
            part_positions_clear(&parts);
        }
    }

    process_service_line(c->settings, line, position, setting, op, i, end);
}

/* '@meta enable-via' names the service that the dependency entry is created under. Upstream
 * reads that value with a plain config-name reader, which stops at the first character outside
 * [A-Za-z0-9._-] and then rejects any leftover as malformed - so "name@arg", "= name" and
 * "two words" are all refused there. Accepting "name@arg" would silently drop the argument:
 * the entry lands in the waits-for.d of the description file, which every instance of that
 * template shares, so it cannot be per-instance. */
static bool enable_via_name_is_valid(const char *s)
{
    if (s[0] == '\0' || s[0] == '-' || s[0] == '.' || (s[0] >= '0' && s[0] <= '9')) {
        return false;
    }
    for (const char *p = s; *p != '\0'; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                || c == '.' || c == '_' || c == '-') {
            continue;
        }
        if ((unsigned char)c >= 128) continue;
        return false;
    }
    return true;
}

/* '@meta enable-via <service>' - only meaningful in the description of the service being
 * enabled (it says which service this one is enabled under by default). */
static void enable_meta_cb(void *ctx, const char *begin, const char *end)
{
    struct enable_line_ctx *c = (struct enable_line_ctx *)ctx;
    if (c->target != nullptr) return;

    const char *p = begin;
    const char *q = end;
    while (p < q && (*p == ' ' || *p == '\t')) p++;
    while (q > p && (q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\r' || q[-1] == '\n')) q--;

    const char *name_end = p;
    while (name_end < q && *name_end != ' ' && *name_end != '\t') name_end++;
    if ((size_t)(name_end - p) != strlen("enable-via")
            || strncmp(p, "enable-via", strlen("enable-via")) != 0) {
        return;
    }

    const char *val = name_end;
    while (val < q && (*val == ' ' || *val == '\t')) val++;
    if (val == q) {
        free(c->out->meta_error);
        c->out->meta_error = strdup("invalid '@meta enable-via' setting: service name expected");
        return;
    }

    char *svc = strndup(val, (size_t)(q - val));
    if (svc == nullptr) {
        /* enable_via_name_is_valid() starts at s[0]; handing it the result of a failed
         * allocation crashed 'dinitctl enable' instead of reporting the failure. The
         * diagnostic itself is best-effort: there is no memory for it either way. */
        free(c->out->meta_error);
        c->out->meta_error = strdup("out of memory reading '@meta enable-via'");
        return;
    }
    if (!enable_via_name_is_valid(svc)) {
        free(svc);
        free(c->out->meta_error);
        c->out->meta_error = strdup("invalid '@meta enable-via' setting: malformed service name");
        return;
    }
    /* Repeated directives overwrite: upstream's callback assigns each parsed value in turn and
     * never compares, so the last one wins. Rejecting a difference would refuse descriptions
     * that upstream accepts (and that dinit itself loads without complaint). */
    free(c->out->enable_via);
    c->out->enable_via = svc;
}

int load_service_for_enable(const char *fullname, const char *full_path, const char *target,
        void *res_ctx, resolve_var_fn res_fn, enable_lookup_info_t *out)
{
    memset(out, 0, sizeof(*out));

    /* Service arguments ("name@arg") are not supported here: 'dinitctl enable' refuses them
     * before it gets this far, and interpreting '$1' would require the argument anyway. */
    const char *argval = nullptr;

    daemon_settings_t settings;
    if (!daemon_settings_init(&settings, fullname)) {
        /* 'false' is zero, which is ENABLE_LOOKUP_OK: reporting an initialisation failure (it
         * only fails on allocation) as a successful scan left the caller acting on zeroed
         * metadata - "this service has no waits-for.d" - instead of refusing the operation. */
        return ENABLE_LOOKUP_READ_ERROR;
    }
    settings.argval = argval;
    settings.res_ctx = res_ctx;
    settings.res_fn = res_fn;

    struct enable_line_ctx line_ctx = {
        .settings = &settings,
        .out = out,
        .target = target,
        .resolve_var = res_fn,
        .resolve_ctx = res_ctx,
        .waits_for_d_count = 0,
    };

    int svc_dir_fd = open_parent_dir_fd(full_path);
    if (dir_fd_failed(svc_dir_fd)) {
        /* No descriptor to resolve a relative env-file against; do not substitute the
         * working directory for it. */
        daemon_settings_free(&settings);
        return ENABLE_LOOKUP_READ_ERROR;
    }
    dio_istream_t stream;
    dio_istream_init(&stream);
    int fd = bp_open(full_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || !dio_istream_init_fd(&stream, fd)) {
        if (fd >= 0) bp_close(fd);
        if (svc_dir_fd >= 0) bp_close(svc_dir_fd);
        daemon_settings_free(&settings);
        return ENABLE_LOOKUP_READ_ERROR;
    }

    file_input_stack_t stack;
    file_input_stack_init(&stack);
    if (!file_input_stack_push(&stack, full_path, &stream, svc_dir_fd)) {
        /* An unpushed file means process_service_file() has nothing to read: it would return
         * without parsing, and the caller would treat the empty result as a scanned
         * description. Nothing owns the stream or the directory descriptor on this path. */
        dio_istream_close(&stream);
        if (svc_dir_fd >= 0) bp_close(svc_dir_fd);
        daemon_settings_free(&settings);
        return ENABLE_LOOKUP_READ_ERROR;
    }

    process_service_file(fullname, &stack, enable_line_cb, &line_ctx, argval,
            res_fn != nullptr ? res_fn : resolve_env_var,
            res_fn != nullptr ? res_ctx : (void *)&settings.settings_envmap,
            enable_meta_cb, &line_ctx);
    file_input_stack_destroy(&stack);

    const char *waits_for_d_last = nullptr;
    for (size_t i = 0; i < settings.dep_dirs_count; i++) {
        if (settings.dep_dirs[i].kind == DEP_DIR_WAITS_FOR) {
            waits_for_d_last = settings.dep_dirs[i].path;
        }
    }
    if (waits_for_d_last != nullptr) {
        out->waits_for_d = dup_cstr(waits_for_d_last);
        if (out->waits_for_d == nullptr) {
            /* Dropping it would read as "no waits-for.d", which is what makes 'enable' create
             * the dependency elsewhere. */
            daemon_settings_free(&settings);
            return ENABLE_LOOKUP_READ_ERROR;
        }
    }
    out->multiple_waits_for_d = (line_ctx.waits_for_d_count > 1);

    daemon_settings_free(&settings);
    return ENABLE_LOOKUP_OK;
}

void enable_lookup_info_free(enable_lookup_info_t *info)
{
    if (info == nullptr) return;
    free(info->waits_for_d);
    free(info->enable_via);
    free(info->meta_error);
    info->waits_for_d = nullptr;
    info->enable_via = nullptr;
    info->meta_error = nullptr;
}

int load_service_for_check_res(const service_dir_pathlist_t *dirs, const char *fullname,
        const char *service_arg, void *res_ctx, const char *(*res_fn)(void *, const char *),
        check_service_info_t *out)
{
    memset(out, 0, sizeof(*out));

    const char *base = fullname;
    char base_buf[PATH_MAX];
    _cleanup_free_ char *argval = nullptr;

    const char *argsep = strchr(fullname, '@');
    if (argsep != nullptr) {
        size_t nlen = (size_t)(argsep - fullname);
        if (nlen >= sizeof(base_buf)) return CHECK_LOAD_READ_ERROR;
        memcpy(base_buf, fullname, nlen);
        base_buf[nlen] = '\0';
        base = base_buf;
        argval = strdup(argsep + 1);
    }
    else if (service_arg != nullptr) {
        argval = strdup(service_arg);
    }
    if (argsep != nullptr || service_arg != nullptr) {
        if (argval == nullptr) {
            /* Without it '$1' would silently expand to nothing: the description would be
             * parsed as a different service. */
            return CHECK_LOAD_OUT_OF_MEMORY;
        }
    }

    char full_path[PATH_MAX];
    int file_fd = -1;
    int parent_dir_fd = -1;
    int found = find_service_file(dirs, base, full_path, sizeof(full_path),
            &file_fd, &parent_dir_fd);
    if (found != 0) {
        return CHECK_LOAD_NOT_FOUND;
    }

    _cleanup_daemon_settings_ daemon_settings_t settings = {0};
    if (!daemon_settings_init(&settings, fullname)) {
        bp_close(file_fd);
        bp_close(parent_dir_fd);
        return CHECK_LOAD_NOT_FOUND;
    }
    settings.argval = argval;
    settings.res_ctx = res_ctx;
    settings.res_fn = res_fn;

    /* parent_dir_fd is the description's real parent directory (the symlink target's parent
     * when the description is a symlink), so relative includes and env-files are audited
     * against the same directory the daemon uses. Passing it to file_input_stack_push()
     * transfers ownership. */
    int svc_dir_fd = parent_dir_fd;
    parent_dir_fd = -1;
    /* 'env_file_dir_fd' is not preset here: SETTING_ENV_FILE anchors a relative env-file to
     * the directory of the file the directive appears in (see current_input_dir_fd), which is
     * the same rule the daemon follows. */

    /* First pass: collect 'load-options' / 'env-file' so that variable substitution sees the
     * right environment. Problems are not reported in this pass - the second pass reports them
     * once, so that the checker prints each problem a single time. When the description can set
     * neither (and pulls in no '@include' that could), the pre-pass would parse the identical
     * file with an environment it cannot change; one pass over the opened stream is then the
     * whole parse, with diagnostics active from the start. */
    load_report_fn saved_hook = report_hook;
    void *saved_ctx = report_hook_ctx;

    dio_istream_t stream;
    dio_istream_init(&stream);
    bool needs_env_prepass = false;
    if (!dio_istream_init_fd(&stream, file_fd)) {
        bp_close(file_fd);
        bp_close(svc_dir_fd);
        return CHECK_LOAD_READ_ERROR;
    }
    needs_env_prepass = service_file_has_subst_env_settings(file_fd);
    /* Duplicate the description before the pre-pass consumes and closes it, so the real pass
     * reads the same file the pre-pass read rather than whatever the path names later (same
     * reasoning as the loader; see replay_description_fd()). */
    int replay_fd = -1;
    int replay_dir_fd = -1;
    input_cache_t *input_cache = nullptr;
    if (needs_env_prepass) {
        replay_fd = replay_description_fd(file_fd);
        if (replay_fd >= 0 && svc_dir_fd >= 0) {
            replay_dir_fd = bp_dup(svc_dir_fd);
            if (replay_dir_fd < 0) {
                bp_close(replay_fd);
                replay_fd = -1;
            }
        }
        /* Same snapshot of the '@include' graph as the loader takes (issue #171). */
        input_cache = calloc(1, sizeof(*input_cache));
        if (input_cache == nullptr) {
            if (replay_fd >= 0) bp_close(replay_fd);
            if (replay_dir_fd >= 0) bp_close(replay_dir_fd);
            dio_istream_close(&stream);
            bp_close(svc_dir_fd);
            return CHECK_LOAD_OUT_OF_MEMORY;
        }
        current_input_cache = input_cache;
    }
    {
        file_input_stack_t stack;
        file_input_stack_init(&stack);
        if (!file_input_stack_push(&stack, full_path, &stream, svc_dir_fd)) {
            /* Nothing would be read, so the environment the second pass substitutes from
             * would be the parent's instead of the one the description sets up. */
            dio_istream_close(&stream);
            bp_close(svc_dir_fd);
            file_input_stack_destroy(&stack);
            if (replay_fd >= 0) bp_close(replay_fd);
            if (replay_dir_fd >= 0) bp_close(replay_dir_fd);
            current_input_cache = nullptr;
            input_cache_destroy(input_cache);
            return CHECK_LOAD_OUT_OF_MEMORY;
        }
        svc_dir_fd = -1;   /* owned by the stack from here on */
        if (needs_env_prepass) {
            report_hook = nullptr;
            report_hook_ctx = nullptr;
            settings.env_only_pass = true;
            process_service_file(fullname, &stack, process_service_line, &settings, argval,
                    res_fn ? res_fn : resolve_var_service,
                    res_fn ? res_ctx : (void *)&settings, null_process_meta,
                    nullptr);
            settings.env_only_pass = false;
            report_hook = saved_hook;
            report_hook_ctx = saved_ctx;
        }
        else {
            /* No setting in the description can alter the substitution environment: this
             * single pass is the real parse, so diagnostics are reported here. */
            process_service_file(fullname, &stack, process_service_line, &settings, argval,
                    res_fn ? res_fn : resolve_var_service,
                    res_fn ? res_ctx : (void *)&settings, null_process_meta,
                    nullptr);
        }
        file_input_stack_destroy(&stack);
    }

    if (needs_env_prepass) {
        /* Same environment and same ordering as the loader, or the checker audits values the
         * daemon would never use. */
        if (!build_subst_environment(&settings, fullname)) {
            /* build_subst_environment() already reported the exact cause (missing env-file
             * or an allocation failure); returning OUT_OF_MEMORY here made dinit-check print
             * a second, misleading "out of memory loading service" line. The duplicated
             * description and directory belong to this frame when the real pass never runs
             * (issue #185). */
            if (replay_fd >= 0) bp_close(replay_fd);
            if (replay_dir_fd >= 0) bp_close(replay_dir_fd);
            current_input_cache = nullptr;
            input_cache_destroy(input_cache);
            return CHECK_LOAD_REPORTED;
        }
        input_cache->replay = true;

        /* Second pass: the real parse, reporting every problem as it is found. */
        int fd2 = replay_fd;
        int svc_dir_fd2 = replay_dir_fd;
        int found2 = 0;
        if (fd2 >= 0 && !rewind_description(fd2)) {
            bp_close(fd2);
            if (svc_dir_fd2 >= 0) bp_close(svc_dir_fd2);
            fd2 = -1;
            svc_dir_fd2 = -1;
        }
        if (fd2 < 0) {
            /* Unseekable source (or no descriptor to duplicate): reopen it by path. */
            found2 = find_service_file(dirs, base, full_path, sizeof(full_path),
                    &fd2, &svc_dir_fd2);
            if (found2 != 0) {
                current_input_cache = nullptr;
                input_cache_destroy(input_cache);
                return CHECK_LOAD_READ_ERROR;
            }
        }
        replay_fd = -1;
        replay_dir_fd = -1;
        dio_istream_t stream2;
        dio_istream_init(&stream2);
        if (!dio_istream_init_fd(&stream2, fd2)) {
            bp_close(fd2);
            bp_close(svc_dir_fd2);
            current_input_cache = nullptr;
            input_cache_destroy(input_cache);
            return CHECK_LOAD_READ_ERROR;
        }

        file_input_stack_t stack2;
        file_input_stack_init(&stack2);
        if (!file_input_stack_push(&stack2, full_path, &stream2, svc_dir_fd2)) {
            /* An unpushed file means the parse below sees an empty description, and the export then
             * hands back the defaults as if they were the service's settings: a service with no
             * command, no dependencies and no diagnostic. Report the failure instead. */
            dio_istream_close(&stream2);
            bp_close(svc_dir_fd2);
            file_input_stack_destroy(&stack2);
            current_input_cache = nullptr;
            input_cache_destroy(input_cache);
            return CHECK_LOAD_OUT_OF_MEMORY;
        }

        /* The second pass is the real parse and must substitute against the environment the
         * daemon will actually use - the one build_subst_environment() just built, which carries
         * the passwd variables, DINIT_SERVICE and the selected env-file. The caller's resolver
         * describes the daemon's environment only (upstream's menv), which is right for the
         * pre-pass but would hide '$DINIT_SERVICE' and every env-file variable from values like
         * 'working-dir' and 'command'. Upstream reaches the same state by rebuilding renvmap
         * before finalise() and having resolve_var look through it. */
        process_service_file(fullname, &stack2, process_service_line, &settings, argval,
                resolve_var_service, (void *)&settings, null_process_meta, nullptr);
        file_input_stack_destroy(&stack2);

        current_input_cache = nullptr;
        input_cache_destroy(input_cache);
    }

    /* The env-file failure, reported where upstream reports it: after the description's own
     * diagnostics and before the finalise checks, which still run - upstream records the failure
     * and carries on with the rest of finalise (a broken env-file does not stop it from reporting
     * "'command' setting not specified" or a working directory it cannot open), and the load fails
     * because the failure is counted. Abandoning the load here dropped exactly those messages, and
     * abandoning the parse (see build_subst_environment()) dropped the ones above. */
    if (settings.env_file_error != 0) {
        report_service_error(fullname, "could not load environment file: %s",
                strerror(settings.env_file_error));
        load_description_errors++;
        load_error_external = false;
    }

    if (load_service_exc_seen) {
        /* The description could not be read as a whole (an '@include' that failed to open).
         * Upstream throws out of the parse at that point, so no record exists at all; do not
         * export the half-parsed settings as if they described a service. Testing the flag
         * rather than the message also keeps an out-of-memory description from being
         * exported as a successfully loaded (but empty) service. */
        return CHECK_LOAD_EXC;
    }

    /* Export what the checker needs. */
    out->name = strdup(fullname);
    out->service_type = settings.service_type;
    out->chain_to = dup_cstr(settings.chain_to_name);
    out->consumer_of = dup_cstr(settings.consumer_of_name);
    out->log_type = settings.log_type;
    out->log_type_set = settings.log_type_set;
    out->logfile = dup_cstr(settings.logfile);
    out->working_dir = dup_cstr(settings.working_dir);
    out->has_working_dir = settings.working_dir != nullptr;
    out->has_run_as = settings.run_as_uid != (uid_t)-1 || settings.run_as_gid != (gid_t)-1;
    out->has_socket_listen = settings.socket_path != nullptr;
    /* Settings that only affect process-type services. The checker reports them when they are
     * set on an internal/triggered service, as upstream's finalise() does; each one is
     * exported under the same guard that makes it parseable at all. */
#if SUPPORT_CGROUPS
    out->has_run_in_cgroup = settings.run_in_cgroup != nullptr;
#endif
#if SUPPORT_CAPABILITIES
    out->has_capabilities = settings.capabilities.iab != nullptr;
    out->has_securebits = settings.secbits != 0;
    out->has_no_new_privs = settings.onstart_flags.no_new_privs;
#endif
#if USE_UTMPX
    out->has_inittab = (settings.inittab_id != nullptr && settings.inittab_id[0] != '\0')
            || (settings.inittab_line != nullptr && settings.inittab_line[0] != '\0');
#endif
#if SUPPORT_IOPRIO
    out->has_ioprio = settings.ioprio_is_set;
#endif
#if SUPPORT_OOM_ADJ
    out->has_oom_score_adj = settings.oom_adj_is_set;
#endif
    out->has_signal_options = settings.onstart_flags.signal_process_only
            || settings.onstart_flags.start_interruptible;
    out->has_pass_cs_fd = settings.onstart_flags.pass_cs_fd;
    out->has_skippable = settings.onstart_flags.skippable;
    out->has_nice = settings.nice_is_set;
    out->pid_file = dup_cstr(settings.pid_file);
    out->has_pid_file = settings.pid_file != nullptr;
    out->has_ready_notification = settings.readiness_fd != -1
            || (settings.readiness_var != nullptr && settings.readiness_var[0] != '\0');
    out->kill_all_on_stop = settings.onstart_flags.kill_all_on_stop;
    out->smooth_recovery = settings.smooth_recovery;

    size_t ncmd = settings.command.str_len;
    out->has_command = ncmd > 0;
    if (ncmd > 0) {
        if (settings.command_offsets != nullptr) {
            unsigned s0 = settings.command_offsets->start;
            unsigned e0 = settings.command_offsets->end;
            out->command = dup_substr(settings.command.str_data + s0, e0 - s0);
        }
        else {
            out->command = dup_substr(settings.command.str_data, strcspn(settings.command.str_data, " "));
        }
    }
    size_t nstop = settings.stop_command.str_len;
    out->has_stop_command = nstop > 0;
    if (nstop > 0 && settings.stop_command_offsets != nullptr) {
        unsigned s0 = settings.stop_command_offsets->start;
        unsigned e0 = settings.stop_command_offsets->end;
        out->stop_command = dup_substr(settings.stop_command.str_data + s0, e0 - s0);
    }

    /* Expand `X.d` directory settings into dependency names before exporting them. The
     * checker does not load those services (upstream's checker lists the names and leaves
     * resolution to the daemon), but leaving the directories unread made a misspelt path
     * look like a clean service description. */
    if (settings.dep_dirs_count != 0) {
        size_t inline_depends = settings.depends.count;
        size_t inline_waits = settings.waits_for.count;
        dep_dir_block_t *blocks = calloc(settings.dep_dirs_count, sizeof(*blocks));
        dep_dir_block_t *dep_blocks = calloc(settings.dep_dirs_count, sizeof(*dep_blocks));
        dep_dir_block_t *wait_blocks = calloc(settings.dep_dirs_count, sizeof(*wait_blocks));
        if (blocks == nullptr || dep_blocks == nullptr || wait_blocks == nullptr) {
            free(blocks);
            free(dep_blocks);
            free(wait_blocks);
            daemon_settings_free(&settings);
            return CHECK_LOAD_OUT_OF_MEMORY;
        }
        size_t ndep = 0, nwait = 0;
        for (size_t i = 0; i < settings.dep_dirs_count; i++) {
            const dep_dir_named_t *dd = &settings.dep_dirs[i];
            dinit_vector_t *list = dd->kind == DEP_DIR_WAITS_FOR
                    ? &settings.waits_for : &settings.depends;
            dependency_type_t type = dd->kind == DEP_DIR_WAITS_FOR ? DT_WAITS_FOR
                    : dd->kind == DEP_DIR_DEPENDS_MS ? DT_MILESTONE : DT_REGULAR;
            dvec_init(&blocks[i].deps, list->elem_size);
            blocks[i].at = dd->insert_at;
            check_expand_dep_dir(fullname, dd->dir_fd, full_path, dd->path, &blocks[i].deps, type,
                    dd->order);
            if (dd->kind == DEP_DIR_WAITS_FOR) {
                wait_blocks[nwait++] = blocks[i];
            }
            else {
                dep_blocks[ndep++] = blocks[i];
            }
        }
        bool merged = dvec_merge_dep_blocks(&settings.depends, inline_depends, dep_blocks, ndep)
                && dvec_merge_dep_blocks(&settings.waits_for, inline_waits, wait_blocks, nwait);
        free(dep_blocks);
        free(wait_blocks);
        free(blocks);
        if (!merged) {
            daemon_settings_free(&settings);
            return CHECK_LOAD_OUT_OF_MEMORY;
        }
    }

    size_t ndeps = settings.depends.count + settings.waits_for.count;
    out->deps = ndeps ? calloc(ndeps, sizeof(check_dep_info_t)) : nullptr;
    size_t k = 0;
    /* In description order, so the checker walks the dependencies in the sequence upstream walks
     * them (see dep_cursor_t). */
    dep_cursor_t cur = { .s = &settings, .i = 0, .j = 0 };
    for (prelim_dep_t *pd = (ndeps != 0 && out->deps != nullptr) ? dep_next_in_order(&cur) : nullptr;
            pd != nullptr; pd = dep_next_in_order(&cur)) {
        const char *dep_name = (const char *)pd->to;
        if (dep_name == nullptr) continue;
        out->deps[k].name = strdup(dep_name);
        if (out->deps[k].name == nullptr) {
            /* Leave the entry unnamed and stop: the caller frees what is there and the
             * load is reported as out of memory rather than as a good description. */
            out->deps[k].dep_type = pd->dep_type;
            out->deps_count = k + 1;
            return CHECK_LOAD_OUT_OF_MEMORY;
        }
        out->deps[k].dep_type = pd->dep_type;
        k++;
    }
    out->deps_count = k;

    bool before_ok = copy_name_list(&settings.before_svcs, &out->before_svcs, &out->before_count);
    bool after_ok = copy_name_list(&settings.after_svcs, &out->after_svcs, &out->after_count);

    /* Every exported field has to be there when the setting it came from was: a silently missing
     * string (or a presence flag without its string) turns into a clean report for a description
     * the checker never actually saw. Anything missing means the export failed, not that the
     * service is fine. */
    bool complete = out->name != nullptr
            && (settings.chain_to_name == nullptr || out->chain_to != nullptr)
            && (settings.consumer_of_name == nullptr || out->consumer_of != nullptr)
            && (settings.logfile == nullptr || out->logfile != nullptr)
            && (settings.working_dir == nullptr || out->working_dir != nullptr)
            && (settings.pid_file == nullptr || out->pid_file != nullptr)
            && (ncmd == 0 || out->command != nullptr)
            && (nstop == 0 || settings.stop_command_offsets == nullptr
                    || out->stop_command != nullptr)
            && (ndeps == 0 || out->deps != nullptr)
            && before_ok && after_ok;
    if (!complete) {
        return CHECK_LOAD_OUT_OF_MEMORY;
    }
    return CHECK_LOAD_OK;
}
