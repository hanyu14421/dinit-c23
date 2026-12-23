#ifndef LOAD_SERVICE_H_INCLUDED
#define LOAD_SERVICE_H_INCLUDED 1

/* Functions and definitions related to loading services.
 *
 * The C++ template-based loader is replaced by C23 types and function declarations. The inline
 * helpers that do not depend on templates are converted here; larger functions are declared as
 * extern and implemented in load-service.c.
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

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MAX_DEP_DEPTH = 32
};

/* Service flags as a bit-field struct. */
typedef struct service_flags {
    bool rw_ready : 1;
    bool log_ready : 1;
    bool runs_on_console : 1;
    bool starts_on_console : 1;
    bool shares_console : 1;
    bool unmask_intr : 1;
    bool pass_cs_fd : 1;
    bool start_interruptible : 1;
    bool skippable : 1;
    bool signal_process_only : 1;
    bool always_chain : 1;
    bool kill_all_on_stop : 1;
    bool no_new_privs : 1;
} service_flags_t;

static inline void service_flags_init(service_flags_t *flags)
{
    memset(flags, 0, sizeof(*flags));
}

#if SUPPORT_CAPABILITIES
typedef struct securebits {
    unsigned long value;
} securebits_t;

static inline void securebits_init(securebits_t *sb)
{
    sb->value = 0;
}

static inline void securebits_set(securebits_t *sb, unsigned long bits)
{
    sb->value |= bits;
}

static inline void securebits_clear(securebits_t *sb)
{
    sb->value = 0;
}

static inline unsigned long securebits_get(const securebits_t *sb)
{
    return sb->value;
}
#endif

/* Resource limits for a particular service & resource. */
typedef struct service_rlimits {
    int resource_id;
    bool soft_set : 1;
    bool hard_set : 1;
    struct rlimit limits;
} service_rlimits_t;

static inline void service_rlimits_init(service_rlimits_t *rl, int id)
{
    rl->resource_id = id;
    rl->soft_set = false;
    rl->hard_set = false;
    rl->limits.rlim_cur = 0;
    rl->limits.rlim_max = 0;
}

/* File position reference (non-owning). */
typedef struct file_pos_ref {
    unsigned line_num;
    const char *file_name;
    int resolve_dir_fd;
} file_pos_ref_t;

void file_pos_ref_init_from_stack(file_pos_ref_t *fpr, struct file_input_stack *stack);
void file_pos_ref_init_from_stack_line(file_pos_ref_t *fpr, struct file_input_stack *stack,
        unsigned line_num);
void file_pos_ref_init(file_pos_ref_t *fpr, const char *file_name, unsigned line_num);

static inline unsigned file_pos_ref_get_line_num(const file_pos_ref_t *fpr)
{
    return fpr->line_num;
}

static inline const char *file_pos_ref_get_file_name(const file_pos_ref_t *fpr)
{
    return fpr->file_name;
}

static inline unsigned *file_pos_ref_get_line_num_ref(file_pos_ref_t *fpr)
{
    return &fpr->line_num;
}

static inline int file_pos_ref_get_resolve_fd(const file_pos_ref_t *fpr)
{
    return fpr->resolve_dir_fd;
}

/* Owning file position. */
typedef struct file_pos {
    unsigned line_num;
    char *file_name;
} file_pos_t;

void file_pos_init_from_ref(file_pos_t *fp, const file_pos_ref_t *fpr);
void file_pos_init(file_pos_t *fp, const char *file_name, unsigned line_num);
void file_pos_free(file_pos_t *fp);

static inline unsigned file_pos_get_line_num(const file_pos_t *fp)
{
    return fp->line_num;
}

static inline const char *file_pos_get_file_name(const file_pos_t *fp)
{
    return fp->file_name;
}

/* Service load error information.
 * The C++ exception hierarchy is replaced by an error code plus position info. */
typedef enum service_load_error_type {
    SERVICE_LOAD_ERROR_GENERIC = 0,
    SERVICE_LOAD_ERROR_NOT_FOUND,
    SERVICE_LOAD_ERROR_CYCLIC,
    SERVICE_LOAD_ERROR_DESCRIPTION
} service_load_error_type_t;

typedef struct service_load_error {
    char *service_name;
    const char *source;
    int line;
    service_load_error_type_t type;
} service_load_error_t;

void service_load_error_init(service_load_error_t *err, const char *service_name,
        const char *source, int line, service_load_error_type_t type);
void service_load_error_free(service_load_error_t *err);
void service_load_error_copy(service_load_error_t *dest, const service_load_error_t *src);
const char *service_load_error_what(const service_load_error_t *err);

/* Setting-line operators. */
typedef enum setting_op {
    SO_ASSIGN,      /* = */
    SO_COLON,       /* : */
    SO_PLUSASSIGN   /* += */
} setting_op_t;

/* Skip whitespace and embedded comments.
 * i and end are pointers into the current line; count is incremented for each newline. */
static inline char *skip_comment(char *i, const char *end, unsigned *count)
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

static inline char *skip_ws(char *i, const char *end)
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

static inline char *skip_ws_ln(char *i, const char *end, unsigned *count)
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

static inline const char *find_ws(const char *i, const char *end)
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
static inline bool validate_service_name(const dinit_string_view_t *name_str)
{
    if (dsv_is_empty(name_str)) return false;
    if (dsv_char_at(name_str, 0) == '.') return false;
    if (dsv_char_at(name_str, 0) == '@') return false;
    return true;
}

/* Read a setting/variable name. The returned string is heap-allocated; caller frees.
 * Returns nullptr on failure. */
char *read_config_name(char **i, const char *end, bool env, bool *num);

/* Read a setting value.
 * setting_val is an in/out ha_string; it is modified by the call.
 * part_positions is a list of [start,end) pairs for each setting value part, or nullptr.
 * TODO: full implementation in load-service.c. */
typedef struct setting_part_position {
    unsigned start;
    unsigned end;
    struct setting_part_position *next;
} setting_part_position_t;

/* Returns false when the value could not be read (unterminated quoted string, or an
 * unseparated '#' comment). The error has already been reported in that case and the
 * caller must discard the setting: upstream raises service_description_exc, which
 * abandons the whole line, so the setting never takes effect. */
bool read_setting_value(ha_string_t *setting_val, setting_op_t operation, file_pos_ref_t input_pos,
        char **i, const char *end, setting_part_position_t **part_positions, char delimiter);

ha_string_t read_setting_value_direct(file_pos_ref_t input_pos, char **i, const char *end,
        setting_part_position_t **part_positions, bool *ok);

/* Fill environment block with user-specific variables. */
/* Export USER/LOGNAME/HOME/SHELL/UID/GID for `uid` into `env`. Returns false (and counts a
 * load error) if the passwd entry is unavailable or the variables cannot all be recorded. */
bool fill_environment_userinfo(uid_t uid, const char *service_name, environment_t *env);

/* Parse user, group, permissions, times and numeric parameters. */
uid_t parse_uid_param(file_pos_ref_t input_pos, const char *param, const char *service_name,
        const char *setting_name, gid_t *group_p);
gid_t parse_gid_param(file_pos_ref_t input_pos, const char *param, const char *service_name,
        const char *setting_name);
int parse_perms(file_pos_ref_t input_pos, const char *paramval, const char *service_name,
        const char *setting_name);
void parse_timespec(file_pos_ref_t input_pos, const char *paramval, const char *servicename,
        const char *paramname, struct timespec *ts);
unsigned long long parse_unum_param(file_pos_ref_t input_pos, const char *param,
        const char *service_name, unsigned long long max);
long long parse_snum_param(file_pos_ref_t input_pos, const char *param, const char *service_name,
        long long min, long long max);

/* Find or create rlimits entry for a resource. */
service_rlimits_t *find_rlimits(dinit_vector_t *all_rlimits, int resource_id);

/* Parse a resource limit setting. */
void parse_rlimit(const char *line, file_pos_ref_t input_pos, const char *service_name,
        const char *param_name, service_rlimits_t *rlimit);

/* Variable resolution callback type for process_service_file. */
typedef const char *(*resolve_var_fn)(void *ctx, const char *name);
typedef void (*process_meta_fn)(void *ctx, const char *begin, const char *end);
typedef void (*process_line_fn)(void *ctx, const char *line, file_pos_ref_t position,
        const char *setting, setting_op_t op, char *i, const char *end);

/* Process a service file line by line.
 * TODO: move the full implementation to load-service.c; this header provides the declaration. */
void process_service_file(const char *name, struct file_input_stack *service_input,
        process_line_fn process_line_func, void *process_line_ctx, const char *argval,
        resolve_var_fn resolve_var, void *resolve_var_ctx,
        process_meta_fn process_meta, void *process_meta_ctx);

/* Dummy callbacks. */
static inline void null_process_meta(void *ctx, const char *begin, const char *end)
{
    (void)ctx; (void)begin; (void)end;
}

static inline const char *null_resolve_env_var(void *ctx, const char *name)
{
    (void)ctx; (void)name;
    return nullptr;
}

static inline const char *resolve_env_var(void *ctx, const char *name)
{
    const env_map_t *envmap = (const env_map_t *)ctx;
    dinit_string_view_t sv = dsv_from_cstr(name);
    return env_map_lookup(envmap, &sv);
}

/* Substitute variable references in a value.
 * TODO: full implementation in load-service.c. */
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
typedef void (*load_report_fn)(const char *service_name, const char *file, unsigned line,
        const char *msg, bool warning, void *ctx);

void load_set_report_hook(load_report_fn fn, void *ctx);

/* Forget any recorded load error (dinit-check inspects one description at a time). */
void load_reset_report_state(void);

typedef struct check_dep_info {
    char *name;
    dependency_type_t dep_type;
} check_dep_info_t;

/* Everything dinit-check needs to know about one service description. */
typedef struct check_service_info {
    char *name;
    service_type_t service_type;
    char *chain_to;
    char *consumer_of;
    check_dep_info_t *deps;
    size_t deps_count;
    char **before_svcs;
    size_t before_count;
    char **after_svcs;
    size_t after_count;
    log_type_id_t log_type;
    bool log_type_set;
    char *logfile;
    char *command;
    char *stop_command;
    char *working_dir;
    bool has_command;
    bool has_stop_command;
    bool has_working_dir;
    bool has_run_as;
    bool has_socket_listen;
    char *pid_file;
    bool has_pid_file;
    bool has_ready_notification;
    bool kill_all_on_stop;
    bool smooth_recovery;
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
typedef const char *(*check_resolve_env_fn)(void *ctx, const char *var_name);

/* As load_service_for_check(), but with a caller-supplied variable resolver (pass NULL/NULL to
 * resolve against the service's own environment, which is what the dinit daemon would see). */
int load_service_for_check_res(const service_dir_pathlist_t *dirs, const char *name,
        const char *service_arg, void *res_ctx, check_resolve_env_fn res_fn,
        check_service_info_t *out);

void check_service_info_free(check_service_info_t *info);

/* --------------------------------------------------------------------------
 * Service description lookup for 'dinitctl enable/disable'
 * -------------------------------------------------------------------------- */

/* What enable/disable needs from a description: where its dependency links live, whether it
 * already depends on the target in a fixed way, and (from the target's description) which
 * service it should be enabled under by default. */
typedef struct enable_lookup_info {
    char *waits_for_d;          /* first 'waits-for.d' value, or NULL */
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
int load_service_for_enable(const char *fullname, const char *full_path, const char *target,
        void *res_ctx, resolve_var_fn res_fn, enable_lookup_info_t *out);

void enable_lookup_info_free(enable_lookup_info_t *info);

/* Set the file/line used to report substitution errors found by value_var_subst(). */
void load_set_value_pos(file_pos_ref_t pos);

void value_var_subst(const char *setting_name, ha_string_t *line,
        setting_part_position_t **offsets, resolve_var_fn var_resolve, void *var_resolve_ctx,
        const char *argval);

#ifdef __cplusplus
}
#endif

#endif
