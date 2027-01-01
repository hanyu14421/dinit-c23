#ifndef LOAD_SERVICE_H_INCLUDED
#define LOAD_SERVICE_H_INCLUDED 1

/* Functions and definitions related to loading services.
 *
 * Small helpers are inline here; larger functions are declared extern and implemented in
 * load-service.c.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <grp.h>
#include <pwd.h>

#include <env/dinit-env.h>
#include <service/dinit-settings.h>
#include <daemon/dinit-utmp.h>
#include <core/dinit-util.h>
#include <core/dinit-iostream.h>
#include <core/file-input-stack.h>
#include <service/service-constants.h>
#include <mconfig.h>

#if SUPPORT_CAPABILITIES
#include <sys/capability.h>
#include <linux/securebits.h>
#endif

#if SUPPORT_IOPRIO
#include <linux/ioprio.h>
#endif

enum {
    MAX_DEP_DEPTH = 32
};

/* Service flags as a bit-field struct. */
typedef struct service_flags {
    bool dc23_rw_ready : 1;
    bool dc23_log_ready : 1;
    bool dc23_runs_on_term : 1;
    bool dc23_starts_on_term : 1;
    bool dc23_shares_term : 1;
    bool dc23_unmask_intr : 1;
    bool dc23_pass_cs_fd : 1;
    bool dc23_start_interruptible : 1;
    bool dc23_skippable : 1;
    bool dc23_signal_task_only : 1;
    bool dc23_always_chain : 1;
    bool dc23_kill_all_on_stop : 1;
    bool dc23_no_new_privs : 1;
} dc23_unit_flags_t;

static inline void service_flags_init(dc23_unit_flags_t *flags)
{
    memset(flags, 0, sizeof(*flags));
}

#if SUPPORT_CAPABILITIES
typedef struct dc23_securebits {
    unsigned long value;
} dc23_securebits_t;

static inline void securebits_init(dc23_securebits_t *sb)
{
    sb->value = 0;
}

static inline void securebits_set(dc23_securebits_t *sb, unsigned long bits)
{
    sb->value |= bits;
}

static inline void securebits_clear(dc23_securebits_t *sb)
{
    sb->value = 0;
}

#endif

/* Resource limits for a particular service & resource. */
typedef struct dc23_unit_limits {
    int dc23_resource_id;
    bool dc23_soft_set : 1;
    bool dc23_hard_set : 1;
    struct rlimit limits;
} service_rlimits_t;

static inline void service_rlimits_init(service_rlimits_t *rl, int id)
{
    rl->dc23_resource_id = id;
    rl->dc23_soft_set = false;
    rl->dc23_hard_set = false;
    rl->limits.rlim_cur = 0;
    rl->limits.rlim_max = 0;
}

/* File position reference (non-owning). */
typedef struct dc23_src_pos_ref {
    unsigned dc23_line_num;
    const char *dc23_file_name;
    int dc23_find_dir_fd;
} file_pos_ref_t;

void file_pos_ref_init(file_pos_ref_t *fpr, const char *dc23_file_name, unsigned dc23_line_num);

static inline unsigned *file_pos_ref_get_line_num_ref(file_pos_ref_t *fpr)
{
    return &fpr->dc23_line_num;
}

/* Owning file position. */
typedef struct dc23_src_pos {
    unsigned dc23_line_num;
    char *dc23_file_name;
} file_pos_t;


/* Service load error information.
 * An error code plus position info. */
typedef enum service_load_error_type {
    SERVICE_LOAD_ERROR_GENERIC = 0,
    SERVICE_LOAD_ERROR_NOT_FOUND,
    SERVICE_LOAD_ERROR_CYCLIC,
    SERVICE_LOAD_ERROR_DESCRIPTION
} service_load_error_type_t;

typedef struct dc23_load_fault {
    char *dc23_unit_name;
    const char *source;
    int line;
    service_load_error_type_t type;
} service_load_error_t;

void service_load_error_init(service_load_error_t *err, const char *dc23_unit_name,
        const char *source, int line, service_load_error_type_t type);
void service_load_error_free(service_load_error_t *err);

/* Setting-line operators. */
typedef enum dc23_opt_op {
    SO_ASSIGN,      /* = */
    SO_COLON,       /* : */
    SO_PLUSASSIGN   /* += */
} dc23_opt_op_t;

/* Skip whitespace and embedded comments.
 * i and end are pointers into the current line; count is incremented for each newline. */
static inline char *dc23_skip_comment(char *i, const char *end, unsigned *count)
{
    bool comment = false;
    while (i != end) {
        if (*i == '#') {
            comment = true;
        }
        else if (*i == '\n') {
            (*count)++;
            comment = false;
        }
        if (!comment && !(*i == ' ' || *i == '\t' || *i == '\n' || *i == '\r' || *i == '\f'
                || *i == '\v')) {
            break;
        }
        ++i;
    }
    return i;
}

static inline char *dc23_skip_ws(char *i, const char *end)
{
    while (i != end) {
        char c = *i;
        if (!(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')) {
            break;
        }
        ++i;
    }
    return i;
}

static inline const char *skip_ws_cstr(const char *i, const char *end)
{
    while (i != end) {
        char c = *i;
        if (!(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')) {
            break;
        }
        ++i;
    }
    return i;
}

static inline char *dc23_skip_ws_ln(char *i, const char *end, unsigned *count)
{
    while (i != end) {
        if (*i == '\n') (*count)++;
        char c = *i;
        if (!(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')) {
            break;
        }
        ++i;
    }
    return i;
}

static inline const char *dc23_find_ws(const char *i, const char *end)
{
    while (i != end) {
        char c = *i;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            break;
        }
        ++i;
    }
    return i;
}

#include "core/signal-map.h"

/* Validate a service name. */
static inline bool dc23_verify_unit_name(const dinit_string_view_t *dc23_name_str)
{
    if (dc23_name_str->len == 0) return false;
    if (dsv_char_at(dc23_name_str, 0) == '.') return false;
    if (dsv_char_at(dc23_name_str, 0) == '@') return false;
    return true;
}

/* Read a setting/variable name. The returned string is heap-allocated; caller frees.
 * Returns nullptr on failure. */
char *dc23_read_config_name(char **i, const char *end, bool env, bool *num);

/* Read a setting value.
 * setting_val is an in/out ha_string; it is modified by the call.
 * part_positions is a list of [start,end) pairs for each setting value part, or nullptr. */
typedef struct setting_part_position {
    unsigned start;
    unsigned end;
    struct setting_part_position *next;
} setting_part_position_t;

/* Returns false when the value could not be read (unterminated quoted string, or an
 * unseparated '#' comment). The error has already been reported in that case and the
 * caller must discard the setting: upstream raises service_description_exc, which
 * abandons the whole line, so the setting never takes effect. */
bool dc23_read_opt_value(ha_string_t *dc23_opt_val, dc23_opt_op_t dc23_operation, file_pos_ref_t dc23_input_pos,
        char **i, const char *end, setting_part_position_t **dc23_part_positions, char delimiter);


/* Fill environment block with user-specific variables. */
/* Export USER/LOGNAME/HOME/SHELL/UID/GID for `uid` into `env`. Returns false (and counts a
 * load error) if the passwd entry is unavailable or the variables cannot all be recorded. */
bool dc23_fill_envctx_userinfo(uid_t uid, const char *dc23_unit_name, environment_t *env);

/* The reason text for a failed passwd lookup: a zero lookup_errno means the id is not in the
 * database, anything else is a database access failure (issue #146). */
const char *passwd_lookup_error_reason(int lookup_errno);

/* Parse user, group, permissions, times and numeric parameters. */
uid_t dc23_parse_uid_param(file_pos_ref_t dc23_input_pos, const char *param, const char *dc23_unit_name,
        const char *dc23_opt_name, gid_t *dc23_group_p);
gid_t dc23_parse_gid_param(file_pos_ref_t dc23_input_pos, const char *param, const char *dc23_unit_name,
        const char *dc23_opt_name);
int dc23_parse_perms(file_pos_ref_t dc23_input_pos, const char *dc23_paramval, const char *dc23_unit_name,
        const char *dc23_opt_name);
void dc23_parse_timespec(file_pos_ref_t dc23_input_pos, const char *dc23_paramval, const char *dc23_servicename,
        const char *dc23_paramname, struct timespec *ts);
unsigned long long dc23_parse_unum_param(file_pos_ref_t dc23_input_pos, const char *param,
        const char *dc23_unit_name, unsigned long long max);
long long dc23_parse_snum_param(file_pos_ref_t dc23_input_pos, const char *param, const char *dc23_unit_name,
        long long min, long long max);

/* Find or create rlimits entry for a resource. */
service_rlimits_t *dc23_find_rlimits(dinit_vector_t *dc23_all_rlimits, int dc23_resource_id);

/* Parse a resource limit setting. */
void dc23_parse_rlimit(const char *line, file_pos_ref_t dc23_input_pos, const char *dc23_unit_name,
        const char *dc23_param_name, service_rlimits_t *rlimit);

/* Variable resolution callback type for process_service_file. */
typedef const char *(*resolve_var_fn)(void *ctx, const char *name);
typedef void (*process_meta_fn)(void *ctx, const char *begin, const char *end);
typedef void (*process_line_fn)(void *ctx, const char *line, file_pos_ref_t position,
        const char *dc23_setting, dc23_opt_op_t op, char *i, const char *end);

/* Process a service file line by line. */
void dc23_task_unit_file(const char *name, struct dc23_inputstack *dc23_unit_input,
        process_line_fn dc23_task_line_func, void *process_line_ctx, const char *dc23_argval,
        resolve_var_fn dc23_find_var, void *resolve_var_ctx,
        process_meta_fn dc23_task_meta, void *process_meta_ctx);

/* Dummy callbacks. */
static inline void dc23_null_task_meta([[maybe_unused]] void *ctx,
        [[maybe_unused]] const char *begin, [[maybe_unused]] const char *end)
{
}

static inline const char *dc23_null_find_env_var([[maybe_unused]] void *ctx,
        [[maybe_unused]] const char *name)
{
    return nullptr;
}

static inline const char *dc23_find_env_var(void *ctx, const char *name)
{
    const env_map_t *dc23_envmap = (const env_map_t *)ctx;
    dinit_string_view_t sv = dsv_from_cstr(name);
    return env_map_lookup(dc23_envmap, &sv);
}

/* Count of service-description errors reported by the loader so far. */
unsigned load_service_description_errors(void);

/* Whether the most recent load error was caused by a dependency (as opposed to the
 * service description itself). */
bool load_service_last_error_was_dependency(void);

/* --------------------------------------------------------------------------
 * Service description checking (used by dinit-check)
 * -------------------------------------------------------------------------- */

#include <service/service-dir.h>

/* Callback receiving each problem found while parsing a service description. */
typedef void (*load_report_fn)(const char *dc23_unit_name, const char *file, unsigned line,
        const char *msg, bool warning, void *ctx);

void load_set_report_hook(load_report_fn fn, void *ctx);

/* Forget any recorded load error (dinit-check inspects one description at a time). */
void load_reset_report_state(void);

typedef struct check_dep_info {
    char *name;
    dependency_type_t dc23_prereq_type;
} check_dep_info_t;

/* Everything dinit-check needs to know about one service description. */
typedef struct check_service_info {
    char *name;
    dc23_unit_type_t dc23_unit_type;
    char *dc23_chain_to;
    char *dc23_consumer_of;
    check_dep_info_t *deps;
    size_t deps_count;
    char **dc23_before_svcs;
    size_t before_count;
    char **dc23_after_svcs;
    size_t after_count;
    log_type_id_t dc23_log_type;
    bool log_type_set;
    char *dc23_logfile;
    char *dc23_command;
    char *dc23_stop_verb;
    char *dc23_working_dir;
    bool has_command;
    bool has_stop_command;
    bool has_working_dir;
    bool has_run_as;
    bool has_socket_listen;
    /* Present-but-ignored settings for the service type: upstream's finalise() lints them for
     * internal/triggered services. A setting that cannot be parsed in this build stays false. */
    bool has_run_in_cgroup;
    bool has_capabilities;
    bool has_securebits;
    bool has_inittab;
    bool has_ioprio;
    bool has_oom_score_adj;
    bool has_signal_options;
    bool has_pass_cs_fd;
    bool has_skippable;
    bool has_no_new_privs;
    bool has_nice;
    char *dc23_pid_file;
    bool has_pid_file;
    bool has_ready_notification;
    bool dc23_kill_all_on_stop;
    bool dc23_smooth_recovery;
} check_service_info_t;

/* Result codes for load_service_for_check(). */
#define CHECK_LOAD_OK 0
#define CHECK_LOAD_NOT_FOUND 1
#define CHECK_LOAD_READ_ERROR 2
#define CHECK_LOAD_OUT_OF_MEMORY 3
/* The description was found and read, but could not be loaded as a whole -- the C
 * equivalent of upstream's service_load_exc (e.g. an '@include' file that cannot be
 * opened). Callers must report it as "Unable to load service '<name>': <msg>" rather
 * than as a setting-level diagnostic, and must call load_service_take_exc_msg() to
 * obtain <msg> and release it. */
#define CHECK_LOAD_EXC 4

/* Ownership of the returned string transfers to the caller, who must free() it.
 * Returns NULL when the last load did not fail at the service level, or when it did but
 * the message could not be stored (out of memory). */
char *load_service_take_exc_msg(void);

/* Whether the last load failed at the service level, whether or not the message could be
 * stored. Use this (not the returned message) to decide that the description did not load;
 * an out-of-memory failure has no message but is still a load failure. Cleared by
 * load_reset_report_state() and by the start of each load. */
bool load_service_exc_was_seen(void);

/* Parse a service description for checking purposes. Problems inside the description are
 * delivered to the report hook; a non-OK return value means the description as a whole could
 * not be read. */
/* Variable-resolution callback used while parsing a service description for checking. */
typedef const char *(*check_resolve_env_fn)(void *ctx, const char *dc23_var_name);

/* As load_service_for_check(), but with a caller-supplied variable resolver (pass NULL/NULL to
 * resolve against the service's own environment, which is what the dinit daemon would see). */
int load_service_for_check_res(const service_dir_pathlist_t *dirs, const char *name,
        const char *dc23_unit_arg, void *res_ctx, check_resolve_env_fn res_fn,
        check_service_info_t *out);

void check_service_info_free(check_service_info_t *info);

/* --------------------------------------------------------------------------
 * Service description lookup for 'dinitctl enable/disable'
 * -------------------------------------------------------------------------- */

/* What enable/disable needs from a description: where its dependency links live, whether it
 * already depends on the target in a fixed way, and (from the target's description) which
 * service it should be enabled under by default. */
typedef struct enable_lookup_info {
    char *dc23_waits_for_d;          /* first 'waits-for.d' value, or NULL */
    bool multiple_waits_for_d;  /* a second 'waits-for.d' appeared */
    bool has_fixed_dep;         /* depends-on / depends-ms / waits-for naming `target` */
    char *enable_via;           /* '@meta enable-via <service>' value, or NULL */
    char *meta_error;           /* why '@meta enable-via' was rejected, or NULL */
} enable_lookup_info_t;

/* Result codes for load_service_for_enable(). */
#define ENABLE_LOOKUP_OK 0
#define ENABLE_LOOKUP_READ_ERROR 2

/* Parse a description for enable/disable.
 *
 * This runs the real loader: '@include' is followed, variables are resolved with res_fn/res_ctx
 * (the daemon's environment when dinitctl is online, the environment file when it is offline),
 * and every problem in the description is reported through the report hook as dinit would
 * report it - so a description that cannot load is a description enable/disable refuses to
 * touch. `target` is the service name being enabled (pass NULL when scanning the target
 * itself); `service_arg` is not supported: enable/disable refuses "name@arg" holders.
 *
 * out->waits_for_d / out->enable_via / out->meta_error are heap strings owned by the caller. */
int load_service_for_enable(const char *dc23_fullname, const char *dc23_full_path, const char *target,
        void *res_ctx, resolve_var_fn res_fn, enable_lookup_info_t *out);

void enable_lookup_info_free(enable_lookup_info_t *info);

struct dc23_unit_entry;

/* Whether `svc` can reach itself through its dependencies (including the before/after ordering
 * links), i.e. whether keeping it would build a cycle. Advances the set's search generation, so
 * a record is walked at most once per call. Exposed because the generation wrap cannot be
 * reached by running the loader: the unit test drives the counter to it. */
bool dirload_cycle_check(struct dc23_unit_entry *svc, bool *unchecked);

/* Set the file/line used to report substitution errors found by value_var_subst(). */
void load_set_value_pos(file_pos_ref_t pos);

void dc23_value_var_subst(const char *dc23_opt_name, ha_string_t *line,
        setting_part_position_t **dc23_offsets, resolve_var_fn dc23_var_find, void *var_resolve_ctx,
        const char *dc23_argval);

#endif
