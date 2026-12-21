/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted to C23 for the dinit-c23 project.
 *
 * load-service.c - Service loading implementation.
 *
 * This file contains the C23 conversions of the loading logic from the
 * original dinit src/load-service.cc and the inline helpers from
 * includes/load-service.h.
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <libgen.h>

#include "service/load-service.h"

#include "core/dinit-log.h"
#include "core/dinit-util.h"
#include "service/baseproc-sys.h"
#include "service/service.h"
#include "service/service-dir.h"
#include "service/proc-service.h"
#include "env/dinit-env.h"
#include "core/dinit-iostream.h"
#include "core/file-input-stack.h"
#include "core/dinit-ll.h"
#include "daemon/options-processing.h"

/* When set, service-loading diagnostics are suppressed (see load_service_set_quiet()). */
static bool load_quiet = false;

void load_service_set_quiet(bool quiet)
{
    load_quiet = quiet;
}

/* Guard every diagnostic in this file. The self-reference below is not re-expanded (C
 * preprocessor rule), so the real function is still called when not quiet. */
#define log_fmt_unknown(...) do { if (!load_quiet) log_fmt_unknown(__VA_ARGS__); } while (0)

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

/* Whether the error being reported is caused by a dependency failing to load (as opposed
 * to a problem in the description itself). dinitctl reports the two cases differently. */
static bool load_error_was_dep;

/* Number of service-description errors reported so far (monotonic). Lets callers
 * distinguish "no such service" from "the description failed to load". */
unsigned load_service_description_errors(void)
{
    return load_description_errors;
}

/* Optional hook used by dinit-check to print each problem as it is found. */
static const char *current_service_name;

static load_report_fn report_hook;
static void *report_hook_ctx;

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
    load_error_was_dep = false;
}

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
        report_hook(service_name, input_pos.file_name, input_pos.line_num, msg, false,
                report_hook_ctx);
    }

    load_error_was_dep = false;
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

/* Take (and clear) the first error message recorded for the description just loaded. */
static char *take_load_first_error(void)
{
    char *r = load_first_error;
    load_first_error = nullptr;
    return r;
}

bool load_service_last_error_was_dependency(void)
{
    return load_error_was_dep;
}

/* --------------------------------------------------------------------------
 * File position references
 * -------------------------------------------------------------------------- */

void file_pos_ref_init_from_stack(file_pos_ref_t *fpr, struct file_input_stack *stack)
{
    fpr->file_name = file_input_stack_current_file_name(stack);
    fpr->line_num = file_input_stack_current_line(stack);
    fpr->resolve_dir_fd = file_input_stack_current_resolve_dir(stack);
}

void file_pos_ref_init_from_stack_line(file_pos_ref_t *fpr, struct file_input_stack *stack,
        unsigned line_num)
{
    fpr->file_name = file_input_stack_current_file_name(stack);
    fpr->line_num = line_num;
    fpr->resolve_dir_fd = file_input_stack_current_resolve_dir(stack);
}

void file_pos_ref_init(file_pos_ref_t *fpr, const char *file_name, unsigned line_num)
{
    fpr->file_name = file_name;
    fpr->line_num = line_num;
    fpr->resolve_dir_fd = -1;
}

void file_pos_init_from_ref(file_pos_t *fp, const file_pos_ref_t *fpr)
{
    fp->line_num = fpr->line_num;
    fp->file_name = fpr->file_name ? strdup(fpr->file_name) : nullptr;
}

void file_pos_init(file_pos_t *fp, const char *file_name, unsigned line_num)
{
    fp->line_num = line_num;
    fp->file_name = file_name ? strdup(file_name) : nullptr;
}

void file_pos_free(file_pos_t *fp)
{
    free(fp->file_name);
    fp->file_name = nullptr;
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

void service_load_error_copy(service_load_error_t *dest, const service_load_error_t *src)
{
    dest->service_name = src->service_name ? strdup(src->service_name) : nullptr;
    dest->source = src->source;
    dest->line = src->line;
    dest->type = src->type;
}

const char *service_load_error_what(const service_load_error_t *err)
{
    switch (err->type) {
        case SERVICE_LOAD_ERROR_NOT_FOUND:
            return "service not found";
        case SERVICE_LOAD_ERROR_CYCLIC:
            return "cyclic dependency";
        case SERVICE_LOAD_ERROR_DESCRIPTION:
            return "service description error";
        case SERVICE_LOAD_ERROR_GENERIC:
        default:
            return "service load error";
    }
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

/* --------------------------------------------------------------------------
 * read_config_name
 * -------------------------------------------------------------------------- */

char *read_config_name(char **i, const char *end, bool env_name, bool *num)
{
    char *start = *i;
    *num = false;

    if (env_name) {
        if (*i != end && isdigit((unsigned char)**i)) {
            while (*i != end && isdigit((unsigned char)**i)) (*i)++;
            *num = true;
            return strndup(start, (size_t)(*i - start));
        }
        if (*i == end || !(isalpha((unsigned char)**i) || **i == '_')) {
            return nullptr;
        }
        (*i)++;
        while (*i != end && (isalnum((unsigned char)**i) || **i == '_')) (*i)++;
        return strndup(start, (size_t)(*i - start));
    }

    if (*i == end) return nullptr;
    char c = **i;
    if (isdigit((unsigned char)c)) {
        *num = true;
        (*i)++;
        while (*i != end && isdigit((unsigned char)**i)) (*i)++;
        return strndup(start, (size_t)(*i - start));
    }
    if (!(isalpha((unsigned char)c) || c == '_')) {
        return nullptr;
    }
    (*i)++;
    while (*i != end) {
        char d = **i;
        if (isalnum((unsigned char)d) || d == '_' || d == '-' || d == '.' || d == '\\') {
            (*i)++;
        }
        else {
            break;
        }
    }
    return strndup(start, (size_t)(*i - start));
}

/* --------------------------------------------------------------------------
 * read_setting_value
 * -------------------------------------------------------------------------- */

/* Append a [start,end) part range to the tail of the list, preserving order. */
static void part_positions_append(setting_part_position_t **head, unsigned start, unsigned end)
{
    setting_part_position_t *p = part_position_new(start, end);
    if (p == nullptr) return;
    if (*head == nullptr) {
        *head = p;
        return;
    }
    setting_part_position_t *tail = *head;
    while (tail->next != nullptr) tail = tail->next;
    tail->next = p;
}

/*
 * Read a setting value.
 *
 * Mirrors the C++ original: the whole value (which may span continuation lines and
 * contain comments) is consumed into setting_val with whitespace collapsed to single
 * spaces, quoting and backslash escapes are resolved, and part_positions (when given)
 * receives the [start,end) range of every whitespace-separated part.
 *
 * `delimiter` is only used to separate values on plus-assignment ("next = ..." appends).
 */
bool read_setting_value(ha_string_t *setting_val, setting_op_t operation, file_pos_ref_t input_pos,
        char **i, const char *end, setting_part_position_t **part_positions, char delimiter)
{
    unsigned line_num = input_pos.line_num;

    *i = skip_ws_ln(*i, end, &line_num);

    if (operation == SO_PLUSASSIGN) {
        /* Keep appended values separated; for comma-separated settings it matters. */
        if (ha_string_length(setting_val) != 0) {
            ha_string_append_char(setting_val, delimiter);
        }
    }
    else {
        ha_string_clear(setting_val);
        part_positions_clear(part_positions);
    }

    bool new_part = true;
    unsigned part_start = 0;

    while (*i != end) {
        char c = **i;

        if (c == '\'') {
            /* Single quotes: everything up to the closing quote is taken verbatim. */
            if (new_part) {
                part_start = (unsigned)ha_string_length(setting_val);
                new_part = false;
            }
            (*i)++;
            while (*i != end && **i != '\'') {
                ha_string_append_char(setting_val, **i);
                (*i)++;
            }
            if (*i == end) {
                report_parse_error(input_pos, nullptr, "unterminated quoted string");
                input_pos.line_num = line_num;
                return false;
            }
        }
        else if (c == '"') {
            if (new_part) {
                part_start = (unsigned)ha_string_length(setting_val);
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
                ha_string_append_char(setting_val, c);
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
                part_start = (unsigned)ha_string_length(setting_val);
                new_part = false;
            }
            (*i)++;
            if (*i == end) break;
            ha_string_append_char(setting_val, **i);
        }
        else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            if (!new_part && part_positions != nullptr) {
                part_positions_append(part_positions, part_start,
                        (unsigned)ha_string_length(setting_val));
                new_part = true;
            }
            *i = skip_comment(*i, end, &line_num);
            if (*i == end) break;
            ha_string_append_char(setting_val, ' ');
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
                part_start = (unsigned)ha_string_length(setting_val);
                new_part = false;
            }
            ha_string_append_char(setting_val, c);
        }
        (*i)++;
    }

    if (!new_part && part_positions != nullptr) {
        part_positions_append(part_positions, part_start, (unsigned)ha_string_length(setting_val));
    }

    input_pos.line_num = line_num;
    return true;
}

ha_string_t read_setting_value_direct(file_pos_ref_t input_pos, char **i, const char *end,
        setting_part_position_t **part_positions, bool *ok)
{
    ha_string_t val;
    ha_string_init(&val);
    bool result = read_setting_value(&val, SO_ASSIGN, input_pos, i, end, part_positions, ' ');
    if (ok != nullptr) *ok = result;
    return val;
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

void fill_environment_userinfo(uid_t uid, const char *service_name, environment_t *env)
{
    if (uid == (uid_t)-1) {
        uid = geteuid();
    }

    errno = 0;
    struct passwd *pw = getpwuid(uid);
    if (pw == nullptr) {
        log_fmt_unknown(DLOG_ERROR, "Service '%s': could not get password information for uid %u",
                service_name, (unsigned)uid);
        load_description_errors++;
        return;
    }

    char buf[512];
    snprintf(buf, sizeof(buf), "USER=%s", pw->pw_name);
    environment_set_var(env, buf, false);
    snprintf(buf, sizeof(buf), "LOGNAME=%s", pw->pw_name);
    environment_set_var(env, buf, false);
    snprintf(buf, sizeof(buf), "HOME=%s", pw->pw_dir);
    environment_set_var(env, buf, false);
    snprintf(buf, sizeof(buf), "SHELL=%s", pw->pw_shell);
    environment_set_var(env, buf, false);
    /* UID/GID are non-standard but useful, and are exported by upstream. */
    snprintf(buf, sizeof(buf), "UID=%lu", (unsigned long)pw->pw_uid);
    environment_set_var(env, buf, false);
    snprintf(buf, sizeof(buf), "GID=%lu", (unsigned long)pw->pw_gid);
    environment_set_var(env, buf, false);
}

/* --------------------------------------------------------------------------
 * Numeric / permission / timespec parsing
 * -------------------------------------------------------------------------- */

static unsigned long long parse_uint_internal(const char *s, const char *end, bool *ok)
{
    *ok = false;
    if (s == end) return 0;
    unsigned long long v = 0;
    while (s != end && isspace((unsigned char)*s)) s++;
    if (s == end) return 0;
    while (s != end && isdigit((unsigned char)*s)) {
        int d = *s - '0';
        if (v > (ULLONG_MAX - d) / 10) return 0;
        v = v * 10 + d;
        s++;
    }
    while (s != end && isspace((unsigned char)*s)) s++;
    if (s != end) return 0;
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
    if (*p == '\0') {
        report_parse_error(input_pos, service_name,
                "%s: specified user id contains invalid numeric characters or is outside allowed range.",
                setting_name);
        return (uid_t)-1;
    }

    /* Upstream tries the numeric form first, so that a user who happens to have a numeric
     * name does not shadow the plain id. A value that merely STARTS with a digit but has
     * trailing junk ("9notanumber") is a malformed id, not a user name - upstream's
     * std::stoull() consumes the 9 and then rejects the leftover characters. Only a value
     * with no numeric prefix at all is looked up in the user database. */
    bool looks_numeric = isdigit((unsigned char)*p)
            || ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1]));
    if (looks_numeric) {
        bool ok = false;
        unsigned long long v = parse_uint_internal(p, p + strlen(p), &ok);
        if (!ok || v > (unsigned long long)UID_MAX) {
            report_parse_error(input_pos, service_name,
                    "%s: specified user id contains invalid numeric characters or is outside allowed range.",
                    setting_name);
            return (uid_t)-1;
        }
        return (uid_t)v;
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
    if (*p == '\0') {
        report_parse_error(input_pos, service_name,
                "%s: specified group id contains invalid numeric characters or is outside allowed range.",
                setting_name);
        return (gid_t)-1;
    }

    bool looks_numeric = isdigit((unsigned char)*p)
            || ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1]));
    if (looks_numeric) {
        bool ok = false;
        unsigned long long v = parse_uint_internal(p, p + strlen(p), &ok);
        if (!ok || v > (unsigned long long)GID_MAX) {
            report_parse_error(input_pos, service_name,
                    "%s: specified group id contains invalid numeric characters or is outside allowed range.",
                    setting_name);
            return (gid_t)-1;
        }
        return (gid_t)v;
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

int parse_perms(file_pos_ref_t input_pos, const char *paramval, const char *service_name,
        const char *setting_name)
{
    (void)setting_name;
    const char *p = paramval;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {
        report_parse_error(input_pos, service_name, "permissions parameter is empty");
        return -1;
    }

    char *endptr;
    errno = 0;
    unsigned long v = strtoul(p, &endptr, 8);
    if (errno != 0 || *endptr != '\0' || v > 07777) {
        report_parse_error(input_pos, service_name, "invalid permissions: %s", p);
        return -1;
    }
    return (int)v;
}

void parse_timespec(file_pos_ref_t input_pos, const char *paramval, const char *servicename,
        const char *paramname, struct timespec *ts)
{
    ts->tv_sec = 0;
    ts->tv_nsec = 0;

    const char *p = paramval;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {
        report_parse_error(input_pos, servicename, "%s: empty value", paramname);
        return;
    }

    char *endptr;
    errno = 0;
    unsigned long long secs = strtoull(p, &endptr, 10);
    if (errno != 0) {
        report_parse_error(input_pos, servicename, "%s: invalid value", paramname);
        return;
    }

    if (*endptr == '.') {
        const char *dp = endptr + 1;
        unsigned long long frac = 0;
        unsigned digits = 0;
        while (isdigit((unsigned char)*dp) && digits < 9) {
            frac = frac * 10 + (unsigned)(*dp - '0');
            dp++;
            digits++;
        }
        while (digits < 9) {
            frac *= 10;
            digits++;
        }
        while (isdigit((unsigned char)*dp)) dp++;
        if (*dp != '\0') {
            report_parse_error(input_pos, servicename, "%s: invalid value", paramname);
            return;
        }
        ts->tv_nsec = (long)frac;
    }
    else if (*endptr != '\0') {
        report_parse_error(input_pos, servicename, "%s: invalid value", paramname);
        return;
    }

    ts->tv_sec = (time_t)secs;
}

unsigned long long parse_unum_param(file_pos_ref_t input_pos, const char *param,
        const char *service_name, unsigned long long max)
{
    bool ok = false;
    unsigned long long v = parse_uint_internal(param, param + strlen(param), &ok);
    if (!ok) {
        report_parse_error(input_pos, service_name, "invalid unsigned number: %s", param);
        return 0;
    }
    if (max != 0 && v > max) {
        report_parse_error(input_pos, service_name, "numeric value out of range: %s", param);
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
    }
    bool ok = false;
    unsigned long long uv = parse_uint_internal(s, s + strlen(s), &ok);
    if (!ok) {
        report_parse_error(input_pos, service_name, "invalid signed number: %s", param);
        return 0;
    }
    long long v = (long long)uv;
    if (neg) v = -v;
    if (v < min || v > max) {
        report_parse_error(input_pos, service_name, "signed numeric value out of range: %s", param);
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
            if (errno == ERANGE || limit > (unsigned long long)RLIM_INFINITY) {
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
        if (errno == ERANGE || limit > (unsigned long long)RLIM_INFINITY) {
            report_parse_error(input_pos, service_name, "%s: too-large value.", param_name);
            return;
        }
        if (nindex == hard_start) {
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
        const char *argval, resolve_var_fn resolve_var, void *resolve_var_ctx)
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
        report_parse_error(input_pos, nullptr, "'@include' requires a single argument");
        ha_string_free(&rval);
        part_positions_clear(&parts);
        return nullptr;
    }

    setting_part_position_t *offsets = part_position_new(0, (unsigned)ha_string_length(&rval));
    value_var_subst("include", &rval, &offsets, resolve_var, resolve_var_ctx, argval);

    char *result = strdup(ha_string_cstr(&rval));
    part_positions_clear(&offsets);
    ha_string_free(&rval);
    part_positions_clear(&parts);
    return result;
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

        char *c_line = ha_string_cstr(&line);
        if (c_line[0] == '\0') {
            ha_string_clear(&line);
            continue;
        }

        size_t linelen = strlen(c_line);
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
            ha_string_append_char(&line, '\n');
            c_line = ha_string_cstr(&line);
            linelen = strlen(c_line);

            ha_string_t nextline;
            ha_string_init(&nextline);
            if (!file_input_stack_getline_same_file(service_input, &nextline)) {
                file_pos_ref_t fpr;
                file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input),
                        file_input_stack_current_line(service_input));
                report_parse_error(fpr, name,
                        "end-of-file follows backslash escape character (`\\')");
                ha_string_free(&nextline);
                break;
            }
            char *j = ha_string_cstr(&nextline);
            const char *endnext = j + strlen(j);
            unsigned dummy = 0;
            j = skip_ws_ln(j, endnext, &dummy);
            if (j == ha_string_cstr(&nextline)) {
                file_pos_ref_t fpr;
                file_pos_ref_init(&fpr, file_input_stack_current_file_name(service_input),
                        file_input_stack_current_line(service_input));
                report_parse_error(fpr, name,
                        "line following line-continuation backslash (`\\') does not begin with whitespace character");
                ha_string_free(&nextline);
                break;
            }
            ha_string_append_cstr(&line, ha_string_cstr(&nextline));
            ha_string_free(&nextline);
            c_line = ha_string_cstr(&line);
            linelen = strlen(c_line);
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
                char *include_name = read_include_path(input_pos, &i, end, argval,
                        resolve_var, resolve_var_ctx);
                if (include_name != nullptr) {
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

                    open_with_dir_result_t fds = open_with_dir(include_name_dir, include_name_base,
                            file_input_stack_current_resolve_dir(service_input));

                    if (nul_pos != (size_t)-1) {
                        include_name[nul_pos] = '/';
                    }

                    if (fds.file_fd < 0) {
                        int err = -fds.file_fd;
                        if (!is_include_opt || err != ENOENT) {
                            log_fmt_unknown(DLOG_ERROR, "Service '%s': %s: cannot open: %s",
                                    name, include_name, strerror(err));
                        }
                    }
                    else {
                        dio_istream_t stream;
                        dio_istream_init(&stream);
                        if (dio_istream_init_fd(&stream, fds.file_fd)) {
                            file_input_stack_push(service_input, include_name, &stream, fds.parent_fd);
                        }
                        else {
                            bp_close(fds.file_fd);
                            bp_close(fds.parent_fd);
                        }
                    }
                }
                free(meta_cmd);
                free(include_name);
            }
            else if (meta_cmd != nullptr && strcmp(meta_cmd, "meta") == 0) {
                if (process_meta != nullptr) {
                    process_meta(process_meta_ctx, i, (char *)end);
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
    for (size_t i = start; i < end; i++) {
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

void value_var_subst(const char *setting_name, ha_string_t *line,
        setting_part_position_t **offsets, resolve_var_fn var_resolve, void *var_resolve_ctx,
        const char *argval)
{
    const char *orig = ha_string_cstr(line);
    size_t orig_len = ha_string_length(line);
    if (find_dollar(orig, 0, orig_len) == (size_t)-1) return;

    if (orig_len > INT_MAX) {
        report_parse_error(current_value_pos, nullptr,
                "%s: value too long", setting_name);
        return;
    }

    setting_part_position_t *offs = offsets_clone(*offsets);
    if (offs == nullptr) return;

    ha_string_t r_line;
    ha_string_init(&r_line);
    size_t src_pos = 0;

    setting_part_position_t *cur = offs;
    while (cur != nullptr) {
        if (cur->start > src_pos) {
            ha_string_append_parts(&r_line, orig + src_pos, cur->start - src_pos);
            src_pos = cur->start;
        }

        size_t new_start = ha_string_length(&r_line);
        size_t tok_orig_end = cur->end;
        bool inhibit_collapse = false;
        bool do_collapse = false;

        while (src_pos < tok_orig_end) {
            size_t dindx = find_dollar(orig, src_pos, tok_orig_end);
            if (dindx == (size_t)-1) {
                ha_string_append_parts(&r_line, orig + src_pos, tok_orig_end - src_pos);
                src_pos = tok_orig_end;
                break;
            }

            ha_string_append_parts(&r_line, orig + src_pos, dindx - src_pos);

            size_t vpos = dindx + 1;
            if (vpos < tok_orig_end && orig[vpos] == '$') {
                ha_string_append_char(&r_line, '$');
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

            char *name_i = (char *)orig + vpos;
            const char *name_end = orig + tok_orig_end;
            bool is_arg = false;
            char *name = read_config_name(&name_i, name_end, true, &is_arg);
            if (name == nullptr || name[0] == '\0') {
                free(name);
                report_parse_error(current_value_pos, nullptr,
                        "%s: invalid/missing variable name after '$'", setting_name);
                goto subst_cleanup;
            }
            if (is_arg && strcmp(name, "1") != 0) {
                free(name);
                report_parse_error(current_value_pos, nullptr,
                        "%s: only one service argument may be present", setting_name);
                goto subst_cleanup;
            }

            char altmode = '\0';
            bool colon = false;
            const char *altbeg = name_i;
            const char *altend = name_i;
            if (brace) {
                if (name_i != name_end && *name_i == ':') {
                    colon = true;
                    name_i++;
                }
                if (name_i != name_end && (*name_i == '+' || *name_i == '-')) {
                    altmode = *name_i;
                    altbeg = ++name_i;
                    while (name_i != name_end && *name_i != '}') name_i++;
                    altend = name_i;
                }
                if (name_i == name_end || *name_i != '}') {
                    free(name);
                    report_parse_error(current_value_pos, nullptr,
                            "%s: unmatched '{' in variable substitution", setting_name);
                    goto subst_cleanup;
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
                free(name);
                report_parse_error(current_value_pos, nullptr,
                        "%s: missing value in argument substitution", setting_name);
                goto subst_cleanup;
            }

            if (!wsplit) {
                inhibit_collapse = true;
                do_collapse = false;
                if (resolved_vw.len > 0) {
                    ha_string_append_parts(&r_line, resolved_vw.s, resolved_vw.len);
                }
            }
            else {
                const char *r_vw_beg = resolved_vw.s;
                const char *r_vw_end = resolved_vw.s + resolved_vw.len;
                const char *wsp = find_ws_local(r_vw_beg, r_vw_end);
                while (wsp != r_vw_end) {
                    if (wsp != r_vw_beg) {
                        ha_string_append_parts(&r_line, r_vw_beg, (size_t)(wsp - r_vw_beg));
                    }

                    size_t line_len_after = ha_string_length(&r_line);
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
                    ha_string_append_char(&r_line, ' ');
                    line_len_after++;
                    if (line_len_after > INT_MAX) {
                        free(name);
                        report_parse_error(current_value_pos, nullptr,
                                "%s: value too long (after substitution)", setting_name);
                        goto subst_cleanup;
                    }

                    setting_part_position_t *new_node = part_position_new(
                            (unsigned)line_len_after, (unsigned)tok_orig_end);
                    new_node->next = cur->next;
                    cur->next = new_node;
                    cur = new_node;
                    new_start = line_len_after;
                    inhibit_collapse = false;
                    r_vw_beg = skip_ws_local(wsp, r_vw_end);
                    wsp = find_ws_local(r_vw_beg, r_vw_end);
                }

                if (r_vw_beg != r_vw_end) {
                    ha_string_append_parts(&r_line, r_vw_beg, (size_t)(r_vw_end - r_vw_beg));
                }
                do_collapse = !inhibit_collapse;
            }

            src_pos = xpos;
            free(name);
        }

        cur->start = (unsigned)new_start;
        cur->end = (unsigned)ha_string_length(&r_line);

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
        ha_string_append_parts(&r_line, orig + src_pos, orig_len - src_pos);
    }

    free(line->str_data);
    line->str_data = r_line.str_data;
    line->str_len = r_line.str_len;

    part_positions_clear(offsets);
    *offsets = offs;
    return;

subst_cleanup:
    ha_string_free(&r_line);
    part_positions_clear(&offs);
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
    bool run_once;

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
#endif
#if SUPPORT_OOM_ADJ
    short oom_adj;
    bool oom_adj_is_set;
#endif

    /* Dependency directories named in the service description (upstream: waits-for.d,
     * depends-on.d, depends-ms.d). Paths are already variable-substituted. */
    char *waits_for_d;
    char *depends_on_d;
    char *depends_ms_d;

    environment_t settings_env;  /* per-service environment from 'env-file' */
    env_map_t settings_envmap;   /* settings_env layered over the main environment */
    const char *argval;          /* service argument (for '$1' substitution) */
    service_set_t *get_service_set;
    bool env_only_pass;          /* pre-pass: only collect load-options / env-file */
    /* Optional caller-supplied variable resolver (used by dinit-check, which must resolve
     * against the daemon's environment rather than the service's own). NULL = default. */
    void *res_ctx;
    check_resolve_env_fn res_fn;

#if USE_UTMPX
    char *inittab_id;
    char *inittab_line;
#endif
} daemon_settings_t;

static void daemon_settings_init(daemon_settings_t *s, const char *name)
{
    memset(s, 0, sizeof(*s));
    s->name = name ? strdup(name) : nullptr;
    s->service_type = ST_INTERNAL;
    s->term_signal = SIGTERM;
    s->auto_restart = ARM_NEVER;
    /* Upstream defaults to PROCESS_ERR: a non-zero exit or an unexpected signal
     * counts as failure, which is what `restart = on-failure` reacts to. */
    s->failure_conditions = FC_PROCESS_ERR;
    service_flags_init(&s->onstart_flags);
    s->run_as_uid = (uid_t)-1;
    s->run_as_uid_gid = (gid_t)-1;
    s->run_as_gid = (gid_t)-1;
    s->logfile_perms = 0600;   /* upstream default: -rw------- (settings, not proc-service) */
    s->logfile_uid = (uid_t)-1;
    s->logfile_uid_gid = (gid_t)-1;
    s->logfile_gid = (gid_t)-1;
    s->socket_perms = 0666;    /* upstream default: world-connectable listening socket */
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
    ha_string_init(&s->command);
    ha_string_init(&s->stop_command);
    dvec_init(&s->depends, sizeof(prelim_dep_t));
    dvec_init(&s->waits_for, sizeof(prelim_dep_t));
    dvec_init(&s->before_svcs, sizeof(char *));
    dvec_init(&s->after_svcs, sizeof(char *));
    dvec_init(&s->rlimits, sizeof(service_rlimits_t));
    environment_init(&s->settings_env);
    s->settings_envmap = environment_build(&main_env);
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
    free(s->waits_for_d);
    free(s->depends_on_d);
    free(s->depends_ms_d);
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
}

static bool add_prelim_dep(dinit_vector_t *vec, char *name, dependency_type_t type)
{
    prelim_dep_t dep;
    dep.to = (service_record_t *)name; /* initially holds the name string */
    dep.dep_type = type;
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
    if (type == DT_WAITS_FOR) {
        return add_prelim_dep(&s->waits_for, name, type);
    }
    return add_prelim_dep(&s->depends, name, type);
}

/* --------------------------------------------------------------------------
 * process_service_line - parses one line of a service description.
 * -------------------------------------------------------------------------- */

static void handle_log_type(daemon_settings_t *s, const char *val)
{
    s->log_type_set = true;
    if (strcmp(val, "none") == 0) s->log_type = LT_NONE;
    else if (strcmp(val, "buffer") == 0) s->log_type = LT_BUFFER;
    else if (strcmp(val, "file") == 0) s->log_type = LT_LOGFILE;
    else if (strcmp(val, "pipe") == 0) s->log_type = LT_PIPE;
    else log_fmt_unknown(DLOG_WARN, "Service '%s': unknown log type '%s'", s->name, val);
}

static void handle_service_type(daemon_settings_t *s, const char *val)
{
    if (strcmp(val, "process") == 0) s->service_type = ST_PROCESS;
    else if (strcmp(val, "bgprocess") == 0) s->service_type = ST_BGPROCESS;
    else if (strcmp(val, "scripted") == 0) s->service_type = ST_SCRIPTED;
    else if (strcmp(val, "internal") == 0) s->service_type = ST_INTERNAL;
    else if (strcmp(val, "triggered") == 0) s->service_type = ST_TRIGGERED;
    else log_fmt_unknown(DLOG_WARN, "Service '%s': unknown service type '%s'", s->name, val);
}

static void handle_onstart_flags(daemon_settings_t *s, const char *val, setting_op_t op)
{
    service_flags_t flags;
    service_flags_init(&flags);
    if (strstr(val, "starts-on-console")) flags.starts_on_console = true;
    if (strstr(val, "shares-console")) flags.shares_console = true;
    if (strstr(val, "pass-cs-fd")) flags.pass_cs_fd = true;
    if (strstr(val, "rw-ready")) flags.rw_ready = true;
    if (strstr(val, "log-ready")) flags.log_ready = true;
    if (strstr(val, "unmask-intr")) flags.unmask_intr = true;
    if (strstr(val, "start-interruptible")) flags.start_interruptible = true;
    if (strstr(val, "skippable")) flags.skippable = true;
    if (strstr(val, "signal-process-only")) flags.signal_process_only = true;
    if (strstr(val, "always-chain")) flags.always_chain = true;
    if (strstr(val, "kill-all-on-stop")) flags.kill_all_on_stop = true;
    if (strstr(val, "no-new-privs")) flags.no_new_privs = true;

    if (op == SO_PLUSASSIGN) {
        s->onstart_flags.rw_ready |= flags.rw_ready;
        s->onstart_flags.log_ready |= flags.log_ready;
        s->onstart_flags.runs_on_console |= flags.runs_on_console;
        s->onstart_flags.starts_on_console |= flags.starts_on_console;
        s->onstart_flags.shares_console |= flags.shares_console;
        s->onstart_flags.unmask_intr |= flags.unmask_intr;
        s->onstart_flags.pass_cs_fd |= flags.pass_cs_fd;
        s->onstart_flags.start_interruptible |= flags.start_interruptible;
        s->onstart_flags.skippable |= flags.skippable;
        s->onstart_flags.signal_process_only |= flags.signal_process_only;
        s->onstart_flags.always_chain |= flags.always_chain;
        s->onstart_flags.kill_all_on_stop |= flags.kill_all_on_stop;
        s->onstart_flags.no_new_privs |= flags.no_new_privs;
    }
    else {
        s->onstart_flags = flags;
    }
}

/* Settings that accept '+=' (upstream: setting_details::supp_plus_assign). */
static bool setting_supports_plus_assign(const char *setting)
{
    static const char *const plus_ok[] = {
        "command", "stop-command", "capabilities", "securebits",
        nullptr
    };
    for (int i = 0; plus_ok[i] != nullptr; i++) {
        if (strcmp(setting, plus_ok[i]) == 0) return true;
    }
    return false;
}

/* Every setting name this parser recognises (including the historical spellings the port
 * still accepts). Used to distinguish "known setting without '+=' support" from
 * "unknown setting", which upstream reports differently and in that order. */
static bool setting_is_known(const char *setting)
{
    static const char *const known[] = {
        "type", "command", "working-dir", "env-file", "socket-listen", "socket-permissions",
        "socket-uid", "socket-gid", "stop-command", "pid-file", "depends-on", "depends-ms",
        "waits-for", "waits-for.d", "depends-on.d", "depends-ms.d", "after", "before",
        "prepared-by", "logfile", "logfile-permissions", "logfile-uid", "logfile-gid",
        "log-type", "log-buffer-size", "consumer-of", "restart", "failure-conditions",
        "smooth-recovery", "options", "load-options", "term-signal", "termsignal",
        "restart-limit-interval", "restart-delay", "restart-limit-count", "stop-timeout",
        "start-timeout", "run-as", "chain-to", "ready-notification", "inittab-id",
        "inittab-line", "rlimit-nofile", "rlimit-core", "rlimit-data", "rlimit-addrspace",
        "nice", "run-in-cgroup", "capabilities", "securebits", "ioprio", "oom-score-adj",
        /* historical spellings kept for compatibility */
        "restart-interval", "max-restarts", "run-as-group", "ready-notification-fd",
        "ready-notification-var",
        nullptr
    };
    for (int i = 0; known[i] != nullptr; i++) {
        if (strcmp(setting, known[i]) == 0) return true;
    }
    return false;
}

static void process_service_line(void *ctx, const char *line, file_pos_ref_t position,
        const char *setting, setting_op_t op, char *i, const char *end)
{
    (void)line;
    daemon_settings_t *s = (daemon_settings_t *)ctx;
    const char *service_name = s->name;

    ha_string_t val;
    ha_string_init(&val);
    setting_part_position_t *parts = nullptr;
    if (!read_setting_value(&val, op, position, &i, end, &parts, ' ')) {
        /* The value was malformed (reported already); upstream abandons the line, so the
         * setting must not take effect: a dependency must not be registered from a value
         * that failed to parse. */
        ha_string_free(&val);
        part_positions_clear(&parts);
        return;
    }

    /* '+=' is only defined for the accumulating settings; upstream rejects it everywhere
     * else before the value is even looked at. Unknown settings are reported by the dispatch
     * chain below, not here. */
    if (op == SO_PLUSASSIGN && setting_is_known(setting) && !setting_supports_plus_assign(setting)) {
        report_parse_error(position, service_name, "cannot use '+=' with setting '%s'", setting);
        ha_string_free(&val);
        part_positions_clear(&parts);
        return;
    }

    if (s->env_only_pass && strcmp(setting, "load-options") != 0
            && strcmp(setting, "env-file") != 0) {
        /* Pre-pass: only the settings which define the substitution environment matter
         * here; the value has been consumed so that parsing continues in step. */
        ha_string_free(&val);
        part_positions_clear(&parts);
        return;
    }

    /* Resolve $VAR / ${VAR...} / $/word-split / $$ references. Upstream does this
     * inside read_setting_value(); here it is a separate pass over the finished
     * value so that the part list stays in sync with the substituted text. */
    load_set_value_pos(position);
    if (s->res_fn != nullptr) {
        value_var_subst(setting, &val, &parts, s->res_fn, s->res_ctx, s->argval);
    }
    else {
        value_var_subst(setting, &val, &parts, resolve_env_var, &s->settings_envmap, s->argval);
    }

    if (strcmp(setting, "type") == 0) {
        handle_service_type(s, ha_string_cstr(&val));
    }
    else if (strcmp(setting, "command") == 0) {
        if (op != SO_PLUSASSIGN) {
            ha_string_clear(&s->command);
            part_positions_clear(&s->command_offsets);
        }
        s->command = val;
        val.str_data = nullptr;
        val.str_len = 0;
        s->command_offsets = parts;
        parts = nullptr;
    }
    else if (strcmp(setting, "stop-command") == 0) {
        if (op != SO_PLUSASSIGN) {
            ha_string_clear(&s->stop_command);
            part_positions_clear(&s->stop_command_offsets);
        }
        s->stop_command = val;
        val.str_data = nullptr;
        val.str_len = 0;
        s->stop_command_offsets = parts;
        parts = nullptr;
    }
    else if (strcmp(setting, "working-dir") == 0) {
        free(s->working_dir);
        s->working_dir = strdup(ha_string_cstr(&val));
    }
    else if (strcmp(setting, "pid-file") == 0) {
        free(s->pid_file);
        s->pid_file = strdup(ha_string_cstr(&val));
    }
    else if (strcmp(setting, "load-options") == 0) {
        for (setting_part_position_t *p = parts; p != nullptr; p = p->next) {
            size_t len = p->end - p->start;
            const char *opt = ha_string_cstr(&val) + p->start;
            if (len == 18 && strncmp(opt, "export-passwd-vars", 18) == 0) {
                s->export_passwd_vars = true;
            }
            else if (len == 19 && strncmp(opt, "export-service-name", 19) == 0) {
                s->export_service_name = true;
                /* Make the name visible to '$DINIT_SERVICE' substitution in this file. */
                size_t nlen = strlen(service_name);
                char *envname = (char *)malloc(sizeof("DINIT_SERVICE=") + nlen);
                if (envname != nullptr) {
                    memcpy(envname, "DINIT_SERVICE=", sizeof("DINIT_SERVICE=") - 1);
                    memcpy(envname + sizeof("DINIT_SERVICE=") - 1, service_name, nlen + 1);
                    environment_set_var(&s->settings_env, envname, false);
                    free(envname);
                }
            }
            else if (len == 8 && strncmp(opt, "sub-vars", 8) == 0) {
                /* no-op: accepted for backwards compatibility (upstream does the same) */
            }
            else {
                char optbuf[64];
                size_t n = len < sizeof(optbuf) - 1 ? len : sizeof(optbuf) - 1;
                memcpy(optbuf, opt, n);
                optbuf[n] = '\0';
                report_parse_error(position, service_name, "unknown load option: %s", optbuf);
                goto cleanup;
            }
        }
    }
    else if (strcmp(setting, "env-file") == 0) {
        free(s->env_file);
        s->env_file = strdup(ha_string_cstr(&val));
        /* Variables from the env file take part in substitution of settings that
         * follow it, layered over the daemon environment. */
        if (read_env_file(ha_string_cstr(&val), s->env_file_dir_fd, true, &s->settings_env,
                true)) {
            if (!s->env_only_pass) {
                env_map_free(&s->settings_envmap);
                s->settings_envmap = environment_build_from_parent(&s->settings_env, &main_env);
            }
        }
        else {
            /* Upstream throws service_load_exc here, which the daemon reports as
             *   <service>: error loading: could not load environment file: <path>: <error> */
            int env_errno = errno;
            load_description_errors++;
            load_error_was_dep = false;
            if (load_first_error == nullptr) {
                char env_msg[512];
                snprintf(env_msg, sizeof(env_msg), "could not load environment file: %s: %s",
                        ha_string_cstr(&val), strerror(env_errno != 0 ? env_errno : ENOENT));
                load_first_error = strdup(env_msg);
            }
        }
    }
    else if (strcmp(setting, "socket-listen") == 0) {
        free(s->socket_path);
        s->socket_path = strdup(ha_string_cstr(&val));
    }
    else if (strcmp(setting, "socket-permissions") == 0) {
        const char *v = ha_string_cstr(&val);
        char *endp = nullptr;
        long mode = strtol(v, &endp, 8);
        if (endp == v || *endp != '\0' || mode < 0 || mode > 0777) {
            report_parse_error(position, service_name, "invalid socket permissions: %s", v);
        }
        else {
            s->socket_perms = (int)mode;
        }
    }
    else if (strcmp(setting, "socket-uid") == 0) {
        s->socket_uid = parse_uid_param(position, ha_string_cstr(&val), service_name,
                "socket-uid", &s->socket_uid_gid);
    }
    else if (strcmp(setting, "socket-gid") == 0) {
        s->socket_gid = parse_gid_param(position, ha_string_cstr(&val), service_name,
                "socket-gid");
    }
    else if (strcmp(setting, "depends-on") == 0) {
        /* One dependency per setting. Upstream does not split the value on
         * whitespace: a list written on one line is a single (invalid) name. */
        char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr) goto cleanup;
        if (!dep_name_is_valid(dn)) {
            report_parse_error(position, dn[0] != '\0' ? dn : service_name,
                    "invalid dependency name '%s'", dn);
            free(dn);
        }
        else if (!daemon_settings_add_dep(s, dn, DT_REGULAR)) {
            goto cleanup;
        }
    }
    else if (strcmp(setting, "depends-ms") == 0) {
        /* One dependency per setting. Upstream does not split the value on
         * whitespace: a list written on one line is a single (invalid) name. */
        char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr) goto cleanup;
        if (!dep_name_is_valid(dn)) {
            report_parse_error(position, dn[0] != '\0' ? dn : service_name,
                    "invalid dependency name '%s'", dn);
            free(dn);
        }
        else if (!daemon_settings_add_dep(s, dn, DT_MILESTONE)) {
            goto cleanup;
        }
    }
    else if (strcmp(setting, "waits-for") == 0) {
        /* One dependency per setting. Upstream does not split the value on
         * whitespace: a list written on one line is a single (invalid) name. */
        char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr) goto cleanup;
        if (!dep_name_is_valid(dn)) {
            report_parse_error(position, dn[0] != '\0' ? dn : service_name,
                    "invalid dependency name '%s'", dn);
            free(dn);
        }
        else if (!daemon_settings_add_dep(s, dn, DT_WAITS_FOR)) {
            goto cleanup;
        }
    }
    else if (strcmp(setting, "waits-for.d") == 0 || strcmp(setting, "depends-on.d") == 0
            || strcmp(setting, "depends-ms.d") == 0) {
        char **slot = strcmp(setting, "waits-for.d") == 0 ? &s->waits_for_d
                : strcmp(setting, "depends-on.d") == 0 ? &s->depends_on_d : &s->depends_ms_d;
        free(*slot);
        *slot = strdup(ha_string_cstr(&val));
    }
    else if (strcmp(setting, "before") == 0) {
        /* Same rule as the dependency settings: the whole value is one name. */
        char *dn = strdup(ha_string_cstr(&val));
        char **slot = (char **)dvec_push_back(&s->before_svcs);
        if (slot == nullptr) { free(dn); goto cleanup; }
        *slot = dn;
    }
    else if (strcmp(setting, "after") == 0) {
        /* Same rule as the dependency settings: the whole value is one name. */
        char *dn = strdup(ha_string_cstr(&val));
        char **slot = (char **)dvec_push_back(&s->after_svcs);
        if (slot == nullptr) { free(dn); goto cleanup; }
        *slot = dn;
    }
    else if (strcmp(setting, "prepared-by") == 0) {
        char *dn = strdup(ha_string_cstr(&val));
        if (dn == nullptr || !daemon_settings_add_dep(s, dn, DT_PREPARED_BY)) {
            free(dn);
            goto cleanup;
        }
    }
    else if (strcmp(setting, "chain-to") == 0) {
        free(s->chain_to_name);
        s->chain_to_name = strdup(ha_string_cstr(&val));
    }
    else if (strcmp(setting, "consumer-of") == 0) {
        free(s->consumer_of_name);
        s->consumer_of_name = strdup(ha_string_cstr(&val));
    }
    else if (strcmp(setting, "log-type") == 0) {
        handle_log_type(s, ha_string_cstr(&val));
    }
    else if (strcmp(setting, "logfile") == 0) {
        free(s->logfile);
        s->logfile = strdup(ha_string_cstr(&val));
        /* Upstream: naming a log file implicitly selects file logging unless log-type gave
         * an explicit mode. */
        if (s->logfile[0] != '\0' && s->log_type == LT_NONE) s->log_type = LT_LOGFILE;
    }
    else if (strcmp(setting, "logfile-permissions") == 0) {
        s->logfile_perms = parse_perms(position, ha_string_cstr(&val), service_name, setting);
    }
    else if (strcmp(setting, "logfile-uid") == 0) {
        s->logfile_uid = parse_uid_param(position, ha_string_cstr(&val), service_name, setting,
                &s->logfile_uid_gid);
    }
    else if (strcmp(setting, "logfile-gid") == 0) {
        s->logfile_gid = parse_gid_param(position, ha_string_cstr(&val), service_name, setting);
    }
    else if (strcmp(setting, "log-buffer-size") == 0) {
        s->max_log_buffer_sz = (unsigned)parse_unum_param(position, ha_string_cstr(&val),
                service_name, UINT_MAX / 2);
    }
    else if (strcmp(setting, "restart") == 0) {
        const char *v = ha_string_cstr(&val);
        if (strcmp(v, "yes") == 0 || strcmp(v, "true") == 0) s->auto_restart = ARM_ALWAYS;
        else if (strcmp(v, "no") == 0 || strcmp(v, "false") == 0) s->auto_restart = ARM_NEVER;
        /* Upstream spells this "on-failure"; "failure" is accepted as a legacy alias. */
        else if (strcmp(v, "on-failure") == 0 || strcmp(v, "failure") == 0)
            s->auto_restart = ARM_ON_FAILURE;
        else
            report_parse_error(position, service_name,
                    "restart must be one of: \"yes\", \"true\", \"no\", \"false\" or \"on-failure\"");
    }
    else if (strcmp(setting, "run-once") == 0) {
        const char *v = ha_string_cstr(&val);
        s->run_once = (*v == 'y' || *v == 'Y' || *v == '1' || strcmp(v, "true") == 0);
    }
    else if (strcmp(setting, "smooth-recovery") == 0) {
        const char *v = ha_string_cstr(&val);
        s->smooth_recovery = (*v == 'y' || *v == 'Y' || *v == '1' || strcmp(v, "true") == 0);
    }
    else if (strcmp(setting, "options") == 0) {
        handle_onstart_flags(s, ha_string_cstr(&val), op);
    }
    else if (strcmp(setting, "term-signal") == 0 || strcmp(setting, "termsignal") == 0) {
        /* "termsignal" is the pre-0.16 spelling, still accepted by upstream. */
        int sn = signal_name_to_number(ha_string_cstr(&val));
        if (sn >= 0) s->term_signal = sn;
        else report_parse_error(position, service_name,
                "unknown/unsupported termination signal: %s", ha_string_cstr(&val));
    }
    else if (strcmp(setting, "failure-conditions") == 0) {
        const char *v = ha_string_cstr(&val);
        if (strcmp(v, "none") == 0) s->failure_conditions = FC_NONE;
        else if (strcmp(v, "process-fails") == 0) s->failure_conditions = FC_PROCESS_ERR;
        else if (strcmp(v, "process-stops") == 0) s->failure_conditions = FC_PROCESS_TERMINATES;
        else report_parse_error(position, service_name,
                "failure-conditions value can contain only: \"none\", \"process-fails\", and "
                "\"process-stops\"");
    }
    else if (strcmp(setting, "restart-limit-interval") == 0
            || strcmp(setting, "restart-interval") == 0) {
        parse_timespec(position, ha_string_cstr(&val), service_name, "restart-interval",
                &s->restart_interval);
    }
    else if (strcmp(setting, "restart-delay") == 0) {
        parse_timespec(position, ha_string_cstr(&val), service_name, "restart-delay",
                &s->restart_delay);
    }
    else if (strcmp(setting, "restart-limit-count") == 0
            || strcmp(setting, "max-restarts") == 0) {
        s->max_restarts = (int)parse_snum_param(position, ha_string_cstr(&val), service_name, 0,
                INT_MAX);
    }
    else if (strcmp(setting, "stop-timeout") == 0) {
        parse_timespec(position, ha_string_cstr(&val), service_name, "stop-timeout",
                &s->stop_timeout);
    }
    else if (strcmp(setting, "start-timeout") == 0) {
        parse_timespec(position, ha_string_cstr(&val), service_name, "start-timeout",
                &s->start_timeout);
    }
    else if (strcmp(setting, "run-as") == 0) {
        s->run_as_uid = parse_uid_param(position, ha_string_cstr(&val), service_name, "run-as",
                &s->run_as_uid_gid);
    }
    else if (strcmp(setting, "run-as-group") == 0) {
        s->run_as_gid = parse_gid_param(position, ha_string_cstr(&val), service_name,
                "run-as-group");
    }
    else if (strcmp(setting, "nice") == 0) {
        s->nice = (int)parse_snum_param(position, ha_string_cstr(&val), service_name, -20, 19);
        s->nice_is_set = true;
    }
    else if (strcmp(setting, "ready-notification") == 0) {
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
            }
        }
        else {
            report_parse_error(position, service_name, "unrecognised setting: %s", v);
        }
    }
    else if (strcmp(setting, "ready-notification-fd") == 0) {
        s->readiness_fd = (int)parse_snum_param(position, ha_string_cstr(&val), service_name, 0,
                INT_MAX);
    }
    else if (strcmp(setting, "ready-notification-var") == 0) {
        free(s->readiness_var);
        s->readiness_var = strdup(ha_string_cstr(&val));
    }
#if SUPPORT_CGROUPS
    else if (strcmp(setting, "run-in-cgroup") == 0) {
        free(s->run_in_cgroup);
        s->run_in_cgroup = strdup(ha_string_cstr(&val));
    }
#endif
#if SUPPORT_CAPABILITIES
    else if (strcmp(setting, "capabilities") == 0) {
        /* libcap's text format is comma-separated ("cap_chown,cap_net_bind_service") and
         * rejects blanks, so the value is handed over verbatim - exactly what upstream does
         * with its comma-separated read_setting_value() result. */
        const char *list = ha_string_cstr(&val);
        cap_iab_wrapper_free(&s->capabilities);
        if (!cap_iab_wrapper_parse(&s->capabilities, list)) {
            report_parse_error(position, service_name, "invalid capabilities: %s", list);
        }
    }
    else if (strcmp(setting, "securebits") == 0) {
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
                char *tmp = strndup(ptxt, plen);
                report_parse_error(position, service_name, "unknown securebits flag: %s",
                        tmp != nullptr ? tmp : "?");
                free(tmp);
                bit = 0;
            }
            s->secbits |= bit;
        }
    }
#endif
#if SUPPORT_IOPRIO
    else if (strcmp(setting, "ioprio") == 0) {
        const char *v = ha_string_cstr(&val);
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
            report_parse_error(position, service_name, "invalid value for ioprio: %s", v);
        }
    }
#endif
#if SUPPORT_OOM_ADJ
    else if (strcmp(setting, "oom-score-adj") == 0) {
        s->oom_adj_is_set = true;
        s->oom_adj = (short)parse_snum_param(position, ha_string_cstr(&val), service_name,
                -1000, 1000);
    }
#endif
    else if (strcmp(setting, DINIT_SETTING_RLIMIT_NOFILE) == 0) {
        service_rlimits_t *rl = find_rlimits(&s->rlimits, RLIMIT_NOFILE);
        if (rl != nullptr) parse_rlimit(ha_string_cstr(&val), position, service_name, setting, rl);
    }
    else if (strcmp(setting, DINIT_SETTING_RLIMIT_CORE) == 0) {
        service_rlimits_t *rl = find_rlimits(&s->rlimits, RLIMIT_CORE);
        if (rl != nullptr) parse_rlimit(ha_string_cstr(&val), position, service_name, setting, rl);
    }
    else if (strcmp(setting, DINIT_SETTING_RLIMIT_DATA) == 0) {
        service_rlimits_t *rl = find_rlimits(&s->rlimits, RLIMIT_DATA);
        if (rl != nullptr) parse_rlimit(ha_string_cstr(&val), position, service_name, setting, rl);
    }
    else if (strcmp(setting, DINIT_SETTING_RLIMIT_ADDRSPACE) == 0) {
        service_rlimits_t *rl = find_rlimits(&s->rlimits, RLIMIT_AS);
        if (rl != nullptr) parse_rlimit(ha_string_cstr(&val), position, service_name, setting, rl);
    }
    else if (strcmp(setting, "inittab-id") == 0) {
#if USE_UTMPX
        free(s->inittab_id);
        s->inittab_id = strdup(ha_string_cstr(&val));
#endif
    }
    else if (strcmp(setting, "inittab-line") == 0) {
#if USE_UTMPX
        free(s->inittab_line);
        s->inittab_line = strdup(ha_string_cstr(&val));
#endif
    }
    else {
        report_parse_error(position, service_name, "unknown setting: '%s'.", setting);
    }

cleanup:
    ha_string_free(&val);
    part_positions_clear(&parts);
}

/* --------------------------------------------------------------------------
 * find_service_file
 * -------------------------------------------------------------------------- */

/* Open the directory containing `path`, for resolving relative includes. Returns
 * AT_FDCWD on failure (resolution then falls back to the process working dir). */
static int open_parent_dir_fd(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == nullptr) return AT_FDCWD;

    char dir[PATH_MAX];
    size_t len = (slash == path) ? 1 : (size_t)(slash - path);
    if (len >= sizeof(dir)) return AT_FDCWD;
    memcpy(dir, path, len);
    dir[len] = '\0';

    int fd = bp_open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return fd >= 0 ? fd : AT_FDCWD;
}

static int find_service_file(dirload_service_set_t *sset, const char *name, char *full_path,
        size_t full_path_len)
{
    if (strchr(name, '/') != nullptr) {
        if (strlen(name) >= full_path_len) return -ENAMETOOLONG;
        strcpy(full_path, name);
        int fd = bp_open(full_path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            bp_close(fd);
            return 0;
        }
        return -errno;
    }

    const char *ext_dirs[2] = { ".d", "" };
    for (size_t d = 0; d < sset->service_dirs.count; d++) {
        const char *dir = sset->service_dirs.entries[d].dir;
        for (size_t e = 0; e < 2; e++) {
            int n = snprintf(full_path, full_path_len, "%s/%s%s", dir, name, ext_dirs[e]);
            if ((size_t)n >= full_path_len) return -ENAMETOOLONG;
            int fd = bp_open(full_path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                bp_close(fd);
                return 0;
            }
        }
    }
    return -ENOENT;
}

/* --------------------------------------------------------------------------
 * create_service_from_settings
 * -------------------------------------------------------------------------- */

static void apply_common_proc_settings(base_process_service_t *bps, daemon_settings_t *settings)
{
    /* 'stop-command' was previously only applied on the reload path (via
     * update_command_and_dependencies()), so a freshly loaded service silently lost its
     * stop command and was stopped with the plain termination signal. */
    if (ha_string_length(&settings->stop_command) > 0) {
        base_process_service_set_stop_command(bps, &settings->stop_command,
                settings->stop_command_offsets);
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
        /* A user given by name leaves run_as_gid unset on purpose: the child then calls
         * initgroups() and picks up the supplementary groups from /etc/group. A user given by
         * number has no group information, so suppress the supplementary groups the same way
         * upstream does (run_as_gid = the daemon's own group). */
        if (settings->run_as_gid == (gid_t)-1 && settings->run_as_uid_gid == (gid_t)-1) {
            bps->run_as_gid = getgid();
        }
#else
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
    if (settings->readiness_fd >= 0) {
        base_process_service_set_notification_fd(bps, settings->readiness_fd);
    }
    if (settings->readiness_var != nullptr) {
        base_process_service_set_notification_var(bps, settings->readiness_var);
        settings->readiness_var = nullptr;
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
    if (cap_iab_wrapper_get(&settings->capabilities) != nullptr || settings->secbits != 0) {
        /* Hand ownership of the IAB to the service: moving it out (instead of copying the
         * pointer and then freeing the source) is what keeps bps->cap_iab from ending up as
         * a dangling pointer that cap_iab_set_proc() would later read as garbage (EINVAL). */
        cap_iab_wrapper_t moved;
        cap_iab_wrapper_init(&moved);
        cap_iab_wrapper_move(&moved, &settings->capabilities);
        base_process_service_set_cap(bps, cap_iab_wrapper_get(&moved),
                (unsigned int)settings->secbits);
    }
#endif
#if SUPPORT_IOPRIO
    if (settings->ioprio > 0) {
        base_process_service_set_ioprio(bps, settings->ioprio);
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
    base_process_service_set_log_buf_max(bps, settings->max_log_buffer_sz);
    base_process_service_set_restart_interval(bps, &settings->restart_interval,
            settings->max_restarts);
    base_process_service_set_restart_delay(bps, &settings->restart_delay);
    base_process_service_set_stop_timeout(bps, &settings->stop_timeout);
    base_process_service_set_start_timeout(bps, &settings->start_timeout);
    base_process_service_set_extra_termination_signal(bps, settings->term_signal);
}

static service_record_t *create_service_from_settings(dirload_service_set_t *sset,
        daemon_settings_t *settings, const char *service_arg)
{
    (void)service_arg;
    service_record_t *rval = nullptr;

    if (settings->service_type == ST_PROCESS || settings->service_type == ST_BGPROCESS
            || settings->service_type == ST_SCRIPTED) {
        if (ha_string_empty(&settings->command)) {
            if (load_first_error == nullptr) {
                load_first_error = strdup("'command' setting not specified.");
            }
            load_description_errors++;
            return nullptr;
        }
        if (settings->service_type == ST_BGPROCESS) {
            bgproc_service_t *bs = (bgproc_service_t *)malloc(sizeof(bgproc_service_t));
            if (bs == nullptr) return nullptr;
            bgproc_service_init(bs, &sset->base, settings->name, &settings->command,
                    settings->command_offsets,
                    nullptr, 0);
            if (settings->pid_file != nullptr) {
                bgproc_service_set_pid_file(bs, settings->pid_file);
                settings->pid_file = nullptr;
            }
            apply_common_proc_settings(&bs->base.base, settings);
            rval = &bs->base.base.base;
        }
        else if (settings->service_type == ST_SCRIPTED) {
            scripted_service_t *ss = (scripted_service_t *)malloc(sizeof(scripted_service_t));
            if (ss == nullptr) return nullptr;
            scripted_service_init(ss, &sset->base, settings->name, &settings->command,
                    settings->command_offsets,
                    nullptr, 0);
            apply_common_proc_settings(&ss->base, settings);
            rval = &ss->base.base;
        }
        else {
            process_service_t *ps = (process_service_t *)malloc(sizeof(process_service_t));
            if (ps == nullptr) return nullptr;
            process_service_init_default(ps, &sset->base, settings->name, &settings->command,
                    settings->command_offsets,
                    nullptr, 0);
            apply_common_proc_settings(&ps->base, settings);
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
        triggered_service_t *ts = (triggered_service_t *)malloc(sizeof(triggered_service_t));
        if (ts == nullptr) return nullptr;
        /* Dependencies are added by update_depenencies() once the names in
         * settings->depends have been resolved to service records; at this point
         * they still hold the dependency name strings. */
        triggered_service_init(ts, &sset->base, settings->name);
        rval = &ts->base;
    }
    else {
        service_record_t *svc = (service_record_t *)malloc(sizeof(service_record_t));
        if (svc == nullptr) return nullptr;
        service_record_init(svc, &sset->base, settings->name);
        svc->record_type = settings->service_type;
        rval = svc;
    }

    /* 'load-options': publish passwd-derived variables and/or the service name into the
     * service environment. Upstream does this in load_service_record *before* reading the
     * env file, so a value given in the env file wins (e.g. a service may override SHELL). */
    if (settings->export_passwd_vars) {
        fill_environment_userinfo(settings->run_as_uid, settings->name, &rval->service_env);
    }
    if (settings->export_service_name) {
        size_t nlen = strlen(settings->name);
        char *envname = (char *)malloc(sizeof("DINIT_SERVICE=") + nlen);
        if (envname != nullptr) {
            memcpy(envname, "DINIT_SERVICE=", sizeof("DINIT_SERVICE=") - 1);
            memcpy(envname + sizeof("DINIT_SERVICE=") - 1, settings->name, nlen + 1);
            environment_set_var(&rval->service_env, envname, false);
            free(envname);
        }
    }

    /* The per-service environment (env-file, 'load-options') must reach the process that
     * dinit eventually execs, not only the load-time substitutions. It is applied last, after
     * the passwd-derived variables, so that the env file takes precedence. */
    environment_merge_from(&rval->service_env, &settings->settings_env);

    rval->auto_restart = settings->auto_restart;
    rval->smooth_recovery = settings->smooth_recovery;
    rval->run_once = settings->run_once;
    rval->onstart_flags = settings->onstart_flags;
    rval->term_signal = settings->term_signal;
    rval->failure_conditions = settings->failure_conditions;

    if (settings->socket_path != nullptr) {
        service_record_set_socket_details(rval, settings->socket_path, settings->socket_perms,
                settings->socket_uid, settings->socket_gid);
    }

    if (settings->chain_to_name != nullptr) {
        service_record_set_chain_to(rval, settings->chain_to_name);
        free(settings->chain_to_name);
        settings->chain_to_name = nullptr;
    }

    return rval;
}

/* --------------------------------------------------------------------------
 * process_dep_dir
 * -------------------------------------------------------------------------- */

static void process_dep_dir(dirload_service_set_t *sset, const char *service_name,
        const char *service_filename, dinit_vector_t *deplist, dependency_type_t dep_type,
        bool soft)
{
    (void)soft;
    if (service_filename == nullptr) return;
    const char *b = base_name(service_filename);
    size_t base_len = strlen(b);
    if (base_len < 3 || strcmp(b + base_len - 3, ".d") != 0) return;

    char depdir_path[PATH_MAX];
    if (snprintf(depdir_path, sizeof(depdir_path), "%s.d", service_filename) >= (int)sizeof(depdir_path)) {
        log_fmt_unknown(DLOG_ERROR, "Service '%s': dependency directory path too long", service_name);
        return;
    }

    DIR *dir = opendir(depdir_path);
    if (dir == nullptr) {
        if (errno != ENOENT) {
            log_fmt_unknown(DLOG_ERROR, "Service '%s': cannot open dependency directory '%s': %s",
                    service_name, depdir_path, strerror(errno));
        }
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        const char *dn = ent->d_name;
        if (dn[0] == '.') continue;
        size_t len = strlen(dn);
        if (len >= 3 && strcmp(dn + len - 3, ".d") == 0) continue;

        /* An entry that does not name a loadable service is ignored with a warning, as
         * upstream does; it must not make the depending service unloadable. */
        unsigned errs_before = load_description_errors;
        service_record_t *loaded = dirload_service_set_load_service(sset, dn, nullptr, 0);
        if (loaded == nullptr || load_description_errors != errs_before) {
            log_fmt_unknown(DLOG_WARN, "Service '%s': ignoring unresolved dependency '%s' in"
                    " dependency directory", service_name, dn);
            continue;
        }

        char *dep_name = strdup(dn);
        if (dep_name == nullptr) continue;
        prelim_dep_t *pd = (prelim_dep_t *)dvec_push_back(deplist);
        if (pd == nullptr) {
            free(dep_name);
            continue;
        }
        /* Keep the name; resolve_prelim_dep() loads it again from the (now warm) cache. */
        pd->to = (service_record_t *)dep_name;
        pd->dep_type = dep_type;
    }
    closedir(dir);
}

/* Scan a dependency directory named explicitly in the service description
 * ("waits-for.d", "depends-on.d", "depends-ms.d"). A relative path is interpreted relative to
 * the directory holding the service description, as upstream does. */
static void process_named_dep_dir(dirload_service_set_t *sset, const char *service_name,
        const char *service_filename, const char *dirpath, dinit_vector_t *deplist,
        dependency_type_t dep_type)
{
    if (dirpath == nullptr || dirpath[0] == '\0') return;

    char depdir_path[PATH_MAX];
    if (dirpath[0] == '/') {
        if (snprintf(depdir_path, sizeof(depdir_path), "%s", dirpath) >= (int)sizeof(depdir_path)) {
            log_fmt_unknown(DLOG_ERROR, "Service '%s': dependency directory path too long",
                    service_name);
            return;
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
                log_fmt_unknown(DLOG_ERROR, "Service '%s': dependency directory path too long",
                        service_name);
                return;
            }
            memcpy(dir_buf, service_filename, dlen);
            dir_buf[dlen] = '\0';
        }
        if (snprintf(depdir_path, sizeof(depdir_path), "%s%s", dir_buf, dirpath)
                >= (int)sizeof(depdir_path)) {
            log_fmt_unknown(DLOG_ERROR, "Service '%s': dependency directory path too long",
                    service_name);
            return;
        }
    }

    DIR *dir = opendir(depdir_path);
    if (dir == nullptr) {
        if (errno != ENOENT) {
            log_fmt_unknown(DLOG_ERROR, "Service '%s': cannot open dependency directory '%s': %s",
                    service_name, depdir_path, strerror(errno));
        }
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        const char *dn = ent->d_name;
        if (dn[0] == '.') continue;
        size_t len = strlen(dn);
        if (len >= 3 && strcmp(dn + len - 3, ".d") == 0) continue;

        /* Same policy as the default "<service>.d" directory: a name that does not resolve
         * is ignored with a warning rather than failing the whole description. */
        unsigned errs_before = load_description_errors;
        service_record_t *loaded = dirload_service_set_load_service(sset, dn, nullptr, 0);
        if (loaded == nullptr || load_description_errors != errs_before) {
            log_fmt_unknown(DLOG_WARN, "Service '%s': ignoring unresolved dependency '%s' in"
                    " dependency directory '%s'", service_name, dn, depdir_path);
            continue;
        }

        char *dep_name = strdup(dn);
        if (dep_name == nullptr) continue;
        prelim_dep_t *pd = (prelim_dep_t *)dvec_push_back(deplist);
        if (pd == nullptr) {
            free(dep_name);
            continue;
        }
        pd->to = (service_record_t *)dep_name;
        pd->dep_type = dep_type;
    }
    closedir(dir);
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
static bool dep_graph_reaches_self(service_record_t *node, service_record_t *target,
        unsigned depth)
{
    if (depth > 200 || node == nullptr) {
        return false;
    }

    for (size_t i = 0; i < node->depends_on_count; i++) {
        service_record_t *dep = node->depends_on[i]->to;
        if (dep == target) {
            return true;
        }
        if (dep != nullptr && dep_graph_reaches_self(dep, target, depth + 1)) {
            return true;
        }
    }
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

    /* Resolve depends-on / waits-for. */
    for (size_t i = 0; i < settings->depends.count; i++) {
        prelim_dep_t *pd = (prelim_dep_t *)dvec_get(&settings->depends, i);
        if (pd->to == nullptr) continue;
        if (!resolve_prelim_dep(sset, pd, service)) {
            /* A missing dependency makes the whole description unloadable (upstream throws);
             * clear the entry so that it can't be mistaken for a resolved dependency. */
            if (load_first_error == nullptr) {
                char msg[300];
                snprintf(msg, sizeof(msg), "couldn't load dependency '%s'", (const char *)pd->to);
                load_first_error = strdup(msg);
                load_error_was_dep = true;
            }
            load_description_errors++;
            pd->to = nullptr;
        }
    }
    for (size_t i = 0; i < settings->waits_for.count; i++) {
        prelim_dep_t *pd = (prelim_dep_t *)dvec_get(&settings->waits_for, i);
        if (pd->to == nullptr) continue;
        if (!resolve_prelim_dep(sset, pd, service)) {
            /* A missing dependency makes the whole description unloadable (upstream throws);
             * clear the entry so that it can't be mistaken for a resolved dependency. */
            if (load_first_error == nullptr) {
                char msg[300];
                snprintf(msg, sizeof(msg), "couldn't load dependency '%s'", (const char *)pd->to);
                load_first_error = strdup(msg);
                load_error_was_dep = true;
            }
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
            service_record_t *bs = dirload_service_set_load_service(sset, *pp, nullptr, 0);
            if (bs == nullptr) {
                /* An ordering target that cannot be loaded is not fatal: the reference logs
                 * it and starts the service all the same. */
                log_fmt_unknown(DLOG_ERROR, "Service '%s': could not load 'before' service '%s'",
                        svc_name, *pp);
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
            service_record_t *as = dirload_service_set_load_service(sset, *pp, nullptr, 0);
            if (as == nullptr) {
                log_fmt_unknown(DLOG_ERROR, "Service '%s': could not load 'after' service '%s'",
                        svc_name, *pp);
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
            log_fmt_unknown(DLOG_ERROR, "%s: out of memory updating dependencies", svc_name);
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
    if (service->dependents_count > 0) {
        service_record_get_dependents(service, &dependents, &dependents_n);
        if (dependents == nullptr) {
            log_fmt_unknown(DLOG_ERROR, "%s: out of memory updating dependencies", svc_name);
            free(old_deps);
            free(after_list);
            free(before_list);
            return false;
        }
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
            log_fmt_unknown(DLOG_ERROR, "%s: out of memory updating dependencies", svc_name);
            return false;
        }
    }
    size_t added_n = 0;
    bool add_ok = true;

    for (size_t i = 0; add_ok && i < settings->depends.count; i++) {
        prelim_dep_t *pd = (prelim_dep_t *)dvec_get(&settings->depends, i);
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
    for (size_t i = 0; add_ok && i < settings->waits_for.count; i++) {
        prelim_dep_t *pd = (prelim_dep_t *)dvec_get(&settings->waits_for, i);
        if (pd->to == nullptr) continue;
        if (service_has_dependency(service, pd->to, DT_WAITS_FOR)) continue;
        service_dep_t *nd = service_record_add_dep(service, pd->to, DT_WAITS_FOR);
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
        log_fmt_unknown(DLOG_ERROR, "%s: out of memory adding dependency", svc_name);
        return false;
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
        if (od->dep_type != DT_REGULAR && od->dep_type != DT_MILESTONE
                && od->dep_type != DT_WAITS_FOR && od->dep_type != DT_SOFT
                && od->dep_type != DT_AFTER) {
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
                if (pd->to == od->to) { found = true; break; }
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
    free(dependents);
    free(old_deps);
    free(after_list);
    free(before_list);

    return true;
}

static bool update_command_and_dependencies(base_process_service_t *service,
        daemon_settings_t *settings, dinit_vector_t *before_deps)
{
    /* Dependencies first: that step allocates and can fail, and a command already written
     * into a live record cannot be put back. Doing it in this order means a failed update
     * leaves the record exactly as it was. */
    if (!update_depenencies(&service->base, settings, before_deps)) {
        return false;
    }

    if (service != nullptr) {
        if (ha_string_length(&settings->command) > 0) {
            /* set_command takes ownership of the parts array (it becomes bps->exec_arg_parts):
             * freeing it here would leave the record with a dangling argv. */
            const char **cmd_parts = separate_args(&settings->command, settings->command_offsets);
            base_process_service_set_command(service, &settings->command, cmd_parts);
            settings->command_offsets = nullptr;
        }
        if (ha_string_length(&settings->stop_command) > 0) {
            base_process_service_set_stop_command(service, &settings->stop_command,
                    settings->stop_command_offsets);
            settings->stop_command_offsets = nullptr;
            ha_string_clear(&settings->stop_command);
        }
        if (settings->working_dir != nullptr) {
            base_process_service_set_working_dir(service, settings->working_dir);
            settings->working_dir = nullptr;
        }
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

static bool check_settings_for_reload(service_record_t *service, daemon_settings_t *settings,
        service_load_error_t *err)
{
    const char *name = service_record_get_name(service);

    if (service->service_state == SS_STOPPED) {
        /* A stopped service can be reloaded in place (upstream may create a replacement
         * record when the type changes; the type is part of the record layout here, so we
         * just reject the change). */
        if (settings->service_type != service->record_type) {
            service_load_error_init(err, name, nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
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
    service_flags_t cur_flags = service_record_get_flags(service);
    if (cur_flags.starts_on_console != settings->onstart_flags.starts_on_console
            || cur_flags.shares_console != settings->onstart_flags.shares_console) {
        service_load_error_init(err, name, nullptr, 0,
                SERVICE_LOAD_ERROR_DESCRIPTION);
        return false;
    }

    if (service->record_type == ST_BGPROCESS) {
        const char *cur_pid_file = bgproc_service_get_pid_file((bgproc_service_t *)service);
        if (!nullable_str_equal(cur_pid_file, settings->pid_file)) {
            service_load_error_init(err, name, nullptr, 0,
                    SERVICE_LOAD_ERROR_DESCRIPTION);
            return false;
        }
    }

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

/* Modification time of a service description file; zero if it cannot be stat()ed. */
static struct timespec get_file_mod_time(const char *path)
{
    struct timespec result = {0, 0};
    struct stat st;
    if (stat(path, &st) == 0) {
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

static service_record_t *load_reload_inner(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg);

static service_record_t *dirload_service_set_load_reload_service(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg)
{
    for (size_t i = 0; i < loading_depth; i++) {
        if (strcmp(loading_names[i], fullname) == 0) {
            log_fmt_unknown(DLOG_ERROR, "%s: error loading: dependency cycle", fullname);
            if (load_first_error == nullptr) {
                load_first_error = strdup("dependency cycle");
            }
            load_description_errors++;
            load_error_was_dep = true;
            return nullptr;
        }
    }
    if (loading_depth >= LOAD_STACK_MAX) {
        return nullptr;
    }

    loading_names[loading_depth++] = fullname;
    service_record_t *rval = load_reload_inner(sset, fullname, reload_svc, service_arg);
    loading_depth--;
    return rval;
}

static service_record_t *load_reload_inner(dirload_service_set_t *sset,
        const char *fullname, service_record_t *reload_svc, const char *service_arg)
{
    const char *name = fullname;
    char name_buf[PATH_MAX];
    char *argval = nullptr;

    /* Each load is a self-contained attempt: a message left over from a previous (failed)
     * load must not be reported as this service's error. */
    free(load_first_error);
    load_first_error = nullptr;
    load_error_was_dep = false;

    /* A service name given as "name@arg" carries a service argument (used for '$1' in the
     * description); "name=arg" is accepted as an equivalent spelling. */
    const char *argsep = strchr(fullname, '@');
    if (argsep == nullptr) argsep = strchr(fullname, '=');
    if (argsep != nullptr) {
        size_t nlen = (size_t)(argsep - fullname);
        if (nlen >= sizeof(name_buf)) return nullptr;
        memcpy(name_buf, fullname, nlen);
        name_buf[nlen] = '\0';
        name = name_buf;
        argval = strdup(argsep + 1);
        if (argval == nullptr) return nullptr;
    }
    else if (service_arg != nullptr) {
        argval = strdup(service_arg);
        if (argval == nullptr) return nullptr;
    }

    /* If the previous instance of this service was unloaded, a placeholder record may
     * remain, holding the "before" links that other services still reference. Loading the
     * service again has to adopt those links (upstream turns the placeholder into a
     * reload). */
    service_record_t *absorb_ph = nullptr;
    if (reload_svc == nullptr) {
        service_record_t *ex = service_set_find_service(&sset->base, name, true);
        if (ex != nullptr && service_record_get_type(ex) == ST_PLACEHOLDER) {
            absorb_ph = ex;
        }
    }

    char full_path[PATH_MAX];
    int found = find_service_file(sset, name, full_path, sizeof(full_path));
    if (found != 0) {
        log_fmt_unknown(DLOG_ERROR, "Service '%s': could not find service file: %s",
                fullname, strerror(-found));
        free(argval);
        return nullptr;
    }

    daemon_settings_t settings;
    /* The record keeps the full name (including any "@arg" part), exactly as upstream does;
     * only the description file lookup uses the base name. */
    daemon_settings_init(&settings, fullname);
    settings.get_service_set = &sset->base;

    dio_istream_t stream;
    dio_istream_init(&stream);
    int fd = bp_open(full_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        log_fmt_unknown(DLOG_ERROR, "Service '%s': cannot open '%s': %s",
                name, full_path, strerror(errno));
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    if (!dio_istream_init_fd(&stream, fd)) {
        bp_close(fd);
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }

    file_input_stack_t input_stack;
    file_input_stack_init(&input_stack);
    /* Push with the service directory as the resolve fd, so that relative
     * '@include' paths are resolved against the service directory rather than
     * the daemon's working directory. */
    int svc_dir_fd = open_parent_dir_fd(full_path);
    file_input_stack_push(&input_stack, full_path, &stream, svc_dir_fd);

    settings.argval = argval;
    settings.env_file_dir_fd = (svc_dir_fd >= 0) ? dup(svc_dir_fd) : -1;
    unsigned errs_before = load_description_errors;

    /* The substitution environment ('env-file' plus 'load-options') applies to the whole
     * service description, not just to the settings that follow it (upstream builds it
     * before running the finalisation pass). Collect it first ... */
    settings.env_only_pass = true;
    process_service_file(name, &input_stack, process_service_line, &settings, argval,
            resolve_env_var, &settings.settings_envmap, null_process_meta, nullptr);
    settings.env_only_pass = false;

    /* ... then rebuild the mapping and parse the file for real. */
    env_map_free(&settings.settings_envmap);
    settings.settings_envmap = environment_build_from_parent(&settings.settings_env, &main_env);

    dio_istream_t stream2;
    dio_istream_init(&stream2);
    int fd2 = bp_open(full_path, O_RDONLY | O_CLOEXEC);
    if (fd2 >= 0 && dio_istream_init_fd(&stream2, fd2)) {
        file_input_stack_t input_stack2;
        file_input_stack_init(&input_stack2);
        int svc_dir_fd2 = open_parent_dir_fd(full_path);
        file_input_stack_push(&input_stack2, full_path, &stream2, svc_dir_fd2);

        process_service_file(name, &input_stack2, process_service_line, &settings, argval,
                resolve_env_var, &settings.settings_envmap, null_process_meta, nullptr);

        file_input_stack_destroy(&input_stack2);
    }

    file_input_stack_destroy(&input_stack);

    if (load_description_errors != errs_before) {
        /* A malformed service description must not be loaded (upstream throws out of
         * the loader); otherwise a mistyped substitution would silently become a
         * literal argument. Report the error the way upstream does:
         *   dinit: <service>: error loading: <message> */
        char *err = take_load_first_error();
        if (err != nullptr && strncmp(err, "Error in service description for '", 34) == 0) {
            /* Already carries the full upstream wording (service, file, line). */
            log_fmt_unknown(DLOG_ERROR, "%s", err);
        }
        else {
            log_fmt_unknown(DLOG_ERROR, "%s: error loading: %s", name,
                    err != nullptr ? err : "service description error");
        }
        free(err);
        daemon_settings_free(&settings);
        free(argval);
        return nullptr;
    }
    free(take_load_first_error());

    /* Process dependency directories. */
    process_dep_dir(sset, name, full_path, &settings.depends, DT_REGULAR, false);
    process_dep_dir(sset, name, full_path, &settings.waits_for, DT_WAITS_FOR, true);

    /* Dependency directories named in the description itself. */
    process_named_dep_dir(sset, name, full_path, settings.depends_on_d, &settings.depends,
            DT_REGULAR);
    process_named_dep_dir(sset, name, full_path, settings.depends_ms_d, &settings.depends,
            DT_MILESTONE);
    process_named_dep_dir(sset, name, full_path, settings.waits_for_d, &settings.waits_for,
            DT_WAITS_FOR);

    /* Resolve 'after' services first so they are available. */
    for (size_t i = 0; i < settings.after_svcs.count; i++) {
        char **pp = (char **)dvec_get(&settings.after_svcs, i);
        dirload_service_set_load_service(sset, *pp, nullptr, 0);
    }

    service_record_t *rval = nullptr;
    if (reload_svc != nullptr) {
        service_load_error_t err;
        service_load_error_init(&err, nullptr, nullptr, 0, SERVICE_LOAD_ERROR_GENERIC);
        if (check_settings_for_reload(reload_svc, &settings, &err)) {
            bool updated;
            if (settings.service_type == ST_PROCESS || settings.service_type == ST_BGPROCESS
                    || settings.service_type == ST_SCRIPTED) {
                updated = update_command_and_dependencies((base_process_service_t *)reload_svc,
                        &settings, nullptr);
            }
            else {
                updated = update_depenencies(reload_svc, &settings, nullptr);
            }

            if (!updated) {
                /* The dependency update rolled itself back and the command update runs after
                 * it, so nothing has been applied: the live record is exactly as it was and
                 * the reload is simply refused. */
                daemon_settings_free(&settings);
                free(argval);
                service_load_error_free(&err);
                return nullptr;
            }
            rval = reload_svc;
        }
        service_load_error_free(&err);
    }
    else {
        rval = create_service_from_settings(sset, &settings, argval);
        if (rval != nullptr) {
            service_set_add_service(&sset->base, rval);
            if (!update_depenencies(rval, &settings, nullptr)) {
                service_set_remove_service(&sset->base, rval);
                service_record_destroy(rval);
                daemon_settings_free(&settings);
                free(argval);
                return nullptr;
            }

            /* Refuse to keep a service whose dependencies (including ordering constraints)
             * form a cycle; upstream detects this while adding dependencies. */
            /* Only the service just added can have introduced a cycle; scanning the whole
             * service set would blame an unrelated earlier cycle on this description. */
            if (load_description_errors == errs_before
                    && dep_graph_reaches_self(rval, rval, 0)) {
                if (load_first_error == nullptr) {
                    load_first_error = strdup("dependency cycle");
                }
                load_description_errors++;
                load_error_was_dep = true;
            }

            if (load_description_errors != errs_before) {
                /* The description referenced something that could not be loaded. Undo the
                 * partial load, exactly as upstream does by throwing out of the loader. */
                char *err = take_load_first_error();
                log_fmt_unknown(DLOG_ERROR, "%s: error loading: %s", name,
                        err != nullptr ? err : "service description error");
                free(err);
                service_set_remove_service(&sset->base, rval);
                service_record_destroy(rval);
                daemon_settings_free(&settings);
                free(argval);
                return nullptr;
            }
            /* Connect the "consumer-of" relationship (a process service reads its stdin from
             * the output pipe of the service it consumes). This is not a dependency: the
             * consumed service can be started and stopped independently. */
            if (settings.consumer_of_name != nullptr && rval->record_type == ST_PROCESS) {
                service_record_t *consumed = dirload_service_set_load_service(sset,
                        settings.consumer_of_name, nullptr, 0);
                if (consumed != nullptr && (consumed->record_type == ST_PROCESS
                        || consumed->record_type == ST_BGPROCESS
                        || consumed->record_type == ST_SCRIPTED)) {
                    process_service_set_consumer_for((process_service_t *)rval, consumed);
                    /* Record the back reference, so that unloading the consumed service can
                     * hand its output pipe to a placeholder. */
                    service_record_set_log_consumer(consumed, (process_service_t *)rval);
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
                    log_fmt_unknown(DLOG_ERROR,
                            "%s: cannot reload: service type or log type changed while it has "
                            "a log consumer", name);
                    service_set_remove_service(&sset->base, rval);
                    service_record_destroy(rval);
                    load_description_errors++;
                    load_error_was_dep = true;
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
                    log_fmt_unknown(DLOG_ERROR,
                            "%s: out of memory absorbing the unloaded record", name);
                    service_set_remove_service(&sset->base, rval);
                    service_record_destroy(rval);
                    load_description_errors++;
                    load_error_was_dep = true;
                    if (load_first_error == nullptr) {
                        load_first_error = strdup("out of memory");
                    }
                    daemon_settings_free(&settings);
                    free(argval);
                    return nullptr;
                }
                service_set_remove_service(&sset->base, absorb_ph);
                service_record_destroy(absorb_ph);
                absorb_ph = nullptr;
            }
            /* Record the directory from which the service description was loaded. The path is
             * stored in absolute form, as upstream does (dinitctl relies on this). */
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
            if (path_copy != nullptr) {
                char *dir = dirname(path_copy);
                service_record_set_service_dsc_dir(rval, dir);
                free(path_copy);
            }
            /* Remember the description file modification time, so that clients can
             * tell whether the on-disk description differs from the loaded one. */
            service_record_set_file_mod_time(rval, get_file_mod_time(full_path));
        }
        else {
            char *err = take_load_first_error();
            if (err != nullptr) {
                log_fmt_unknown(DLOG_ERROR, "%s: error loading: %s", name, err);
                free(err);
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
        if (existing == avoid_circular) return nullptr;
        return existing;
    }

    if (recursion_depth > 100) {
        log_fmt_unknown(DLOG_ERROR, "Service '%s': dependency recursion too deep", name);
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
 * service_set load hooks (replacement for the C++ virtual load_service())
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

static int dirload_set_type_cb(struct service_set *base)
{
    (void)base;
    return SSET_TYPE_DIRLOAD;
}

static void dirload_install_hooks(dirload_service_set_t *sset)
{
    sset->base.load_fn = dirload_load_fn;
    sset->base.reload_fn = dirload_reload_fn;
    sset->base.set_type_fn = dirload_set_type_cb;
}

void dirload_service_set_init(dirload_service_set_t *sset)
{
    service_set_init(&sset->base);
    dirload_install_hooks(sset);
    service_dir_pathlist_init(&sset->service_dirs);
}

void dirload_service_set_init_with_paths(dirload_service_set_t *sset,
        const service_dir_pathlist_t *pathlist)
{
    service_set_init(&sset->base);
    dirload_install_hooks(sset);
    sset->service_dirs.entries = nullptr;
    sset->service_dirs.count = 0;
    sset->service_dirs.capacity = 0;
    if (pathlist != nullptr) {
        for (size_t i = 0; i < pathlist->count; i++) {
            const char *dir = dir_entry_get_dir(&pathlist->entries[i]);
            service_dir_pathlist_add(&sset->service_dirs, dir, false);
        }
    }
}

void dirload_service_set_init_with_dir(dirload_service_set_t *sset, const char *path, bool dyn_alloc)
{
    service_set_init(&sset->base);
    dirload_install_hooks(sset);
    service_dir_pathlist_init(&sset->service_dirs);
    if (path != nullptr) {
        char *owned = dyn_alloc ? strdup(path) : nullptr;
        service_dir_pathlist_add(&sset->service_dirs, owned ? owned : path, owned != nullptr);
    }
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
    return dir_entry_get_dir(&sset->service_dirs.entries[n]);
}

int dirload_service_set_get_set_type_id(dirload_service_set_t *sset)
{
    (void)sset;
    return SSET_TYPE_DIRLOAD;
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

/* Copy the service names held in a vector of char * into a newly allocated array. */
static void copy_name_list(const dinit_vector_t *vec, char ***out, size_t *count)
{
    size_t n = vec->count;
    char **arr = n ? calloc(n, sizeof(char *)) : nullptr;
    for (size_t i = 0; i < n; i++) {
        char **pp = (char **)dvec_get(vec, i);
        arr[i] = dup_cstr(*pp);
    }
    *out = arr;
    *count = n;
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
    memset(info, 0, sizeof(*info));
}

int load_service_for_check_res(const service_dir_pathlist_t *dirs, const char *fullname,
        const char *service_arg, void *res_ctx, const char *(*res_fn)(void *, const char *),
        check_service_info_t *out)
{
    memset(out, 0, sizeof(*out));

    const char *base = fullname;
    char base_buf[PATH_MAX];
    char *argval = nullptr;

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

    char full_path[PATH_MAX];
    bool found = false;
    for (size_t d = 0; d < dirs->count && !found; d++) {
        const char *dir = dirs->entries[d].dir;
        int n = snprintf(full_path, sizeof(full_path), "%s/%s", dir, base);
        if (n < 0 || (size_t)n >= sizeof(full_path)) continue;
        int fd = bp_open(full_path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            bp_close(fd);
            found = true;
        }
    }

    if (!found) {
        free(argval);
        return CHECK_LOAD_NOT_FOUND;
    }

    daemon_settings_t settings;
    daemon_settings_init(&settings, fullname);
    settings.argval = argval;
    settings.res_ctx = res_ctx;
    settings.res_fn = res_fn;

    int svc_dir_fd = open_parent_dir_fd(full_path);
    settings.env_file_dir_fd = (svc_dir_fd >= 0) ? dup(svc_dir_fd) : -1;

    /* First pass: collect 'load-options' / 'env-file' so that variable substitution sees the
     * right environment. Problems are not reported in this pass - the second pass reports them
     * once, so that the checker prints each problem a single time. */
    load_report_fn saved_hook = report_hook;
    void *saved_ctx = report_hook_ctx;
    report_hook = nullptr;
    report_hook_ctx = nullptr;

    dio_istream_t stream;
    dio_istream_init(&stream);
    int fd = bp_open(full_path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && dio_istream_init_fd(&stream, fd)) {
        file_input_stack_t stack;
        file_input_stack_init(&stack);
        file_input_stack_push(&stack, full_path, &stream, svc_dir_fd);
        settings.env_only_pass = true;
        process_service_file(fullname, &stack, process_service_line, &settings, argval,
                res_fn ? res_fn : resolve_env_var,
                res_fn ? res_ctx : (void *)&settings.settings_envmap, null_process_meta, nullptr);
        settings.env_only_pass = false;
        file_input_stack_destroy(&stack);
    }
    else if (fd >= 0) {
        bp_close(fd);
    }

    report_hook = saved_hook;
    report_hook_ctx = saved_ctx;

    env_map_free(&settings.settings_envmap);
    settings.settings_envmap = environment_build_from_parent(&settings.settings_env, &main_env);

    /* Second pass: the real parse, reporting every problem as it is found. */
    dio_istream_t stream2;
    dio_istream_init(&stream2);
    int fd2 = bp_open(full_path, O_RDONLY | O_CLOEXEC);
    if (fd2 < 0 || !dio_istream_init_fd(&stream2, fd2)) {
        if (fd2 >= 0) bp_close(fd2);
        daemon_settings_free(&settings);
        free(argval);
        return CHECK_LOAD_READ_ERROR;
    }

    file_input_stack_t stack2;
    file_input_stack_init(&stack2);
    int svc_dir_fd2 = open_parent_dir_fd(full_path);
    file_input_stack_push(&stack2, full_path, &stream2, svc_dir_fd2);

    process_service_file(fullname, &stack2, process_service_line, &settings, argval,
            res_fn ? res_fn : resolve_env_var,
            res_fn ? res_ctx : (void *)&settings.settings_envmap, null_process_meta, nullptr);
    file_input_stack_destroy(&stack2);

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

    size_t ncmd = ha_string_length(&settings.command);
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
    size_t nstop = ha_string_length(&settings.stop_command);
    out->has_stop_command = nstop > 0;
    if (nstop > 0 && settings.stop_command_offsets != nullptr) {
        unsigned s0 = settings.stop_command_offsets->start;
        unsigned e0 = settings.stop_command_offsets->end;
        out->stop_command = dup_substr(settings.stop_command.str_data + s0, e0 - s0);
    }

    size_t ndeps = settings.depends.count + settings.waits_for.count;
    out->deps = ndeps ? calloc(ndeps, sizeof(check_dep_info_t)) : nullptr;
    size_t k = 0;
    for (int pass = 0; pass < 2; pass++) {
        dinit_vector_t *vec = pass == 0 ? &settings.depends : &settings.waits_for;
        for (size_t i = 0; i < vec->count; i++) {
            prelim_dep_t *pd = (prelim_dep_t *)dvec_get(vec, i);
            const char *dep_name = (const char *)pd->to;
            if (dep_name == nullptr) continue;
            out->deps[k].name = strdup(dep_name);
            out->deps[k].dep_type = pd->dep_type;
            k++;
        }
    }
    out->deps_count = k;

    copy_name_list(&settings.before_svcs, &out->before_svcs, &out->before_count);
    copy_name_list(&settings.after_svcs, &out->after_svcs, &out->after_count);

    daemon_settings_free(&settings);
    if (svc_dir_fd >= 0) bp_close(svc_dir_fd);


int load_service_for_check(const service_dir_pathlist_t *dirs, const char *fullname,
        const char *service_arg, check_service_info_t *out)
{
    /* Default variable resolution: the service's own environment (including inherited values). */
    return load_service_for_check_res(dirs, fullname, service_arg, NULL, NULL, out);
}
    free(argval);
    return CHECK_LOAD_OK;
}
