/* dinit-monitor: monitor dinit service state and run commands on state changes.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <pwd.h>

#include <sys/wait.h>

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>

#include <mconfig.h>
#include <daemon/dinit.h>
#include <core/dinit-util.h>
#include <service/service-constants.h>
#include <control/control-datatypes.h>
#include <control/control-cmds.h>
#include <control/dinit-client.h>
#include <core/cpbuffer.h>
#include <core/c23_ext.h>

static void monitor_hashset_cleanup(dinit_hashset_t *set)
{
    dinit_hashset_free(set);
}
#define _cleanup_hashset_ c23_cleanup(monitor_hashset_cleanup) __attribute__((unused))

/* --------------------------------------------------------------------------
 * Control protocol buffer
 * -------------------------------------------------------------------------- */

#define CPBUFFER_SIZE 1024

#define MONITOR_APPNAME "dinit-monitor"

/* --------------------------------------------------------------------------
 * Service handle map
 * -------------------------------------------------------------------------- */

typedef struct handle_map_entry {
    dinit_handle_t dc23_handle;
    char *name;
} handle_map_entry_t;

typedef struct handle_map {
    handle_map_entry_t *dc23_alt_entries;
    size_t count;
    size_t capacity;
} handle_map_t;

static void handle_map_init(handle_map_t *map)
{
    map->dc23_alt_entries = nullptr;
    map->count = 0;
    map->capacity = 0;
}

static void handle_map_free(handle_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        free(map->dc23_alt_entries[i].name);
    }
    free(map->dc23_alt_entries);
    map->dc23_alt_entries = nullptr;
    map->count = 0;
    map->capacity = 0;
}

static void handle_map_insert(handle_map_t *map, dinit_handle_t dc23_handle, const char *name)
{
    for (size_t i = 0; i < map->count; i++) {
        if (map->dc23_alt_entries[i].dc23_handle == dc23_handle) {
            char *copy = strdup(name);
            if (copy == nullptr) {
                /* Keep the old name rather than losing both: the map is only used to print
                 * event lines. */
                return;
            }
            free(map->dc23_alt_entries[i].name);
            map->dc23_alt_entries[i].name = copy;
            return;
        }
    }

    if (map->count == map->capacity && !c23_array_grow(map->dc23_alt_entries, map->capacity, 16)) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }

    map->dc23_alt_entries[map->count].dc23_handle = dc23_handle;
    map->dc23_alt_entries[map->count].name = strdup(name);
    if (map->dc23_alt_entries[map->count].name == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    map->count++;
}

static void handle_map_cleanup(handle_map_t *map)
{
    handle_map_free(map);
}
#define _cleanup_handle_map_ c23_cleanup(handle_map_cleanup) __attribute__((unused))

static const char *handle_map_lookup(const handle_map_t *map, dinit_handle_t dc23_handle)
{
    for (size_t i = 0; i < map->count; i++) {
        if (map->dc23_alt_entries[i].dc23_handle == dc23_handle) {
            return map->dc23_alt_entries[i].name;
        }
    }
    return nullptr;
}

/* --------------------------------------------------------------------------
 * Service init state list
 * -------------------------------------------------------------------------- */

typedef struct dc23_unit_init_state {
    char *name;
    dc23_unit_state_t state;
    bool dc23_issued;
} dc23_unit_init_state_t;

typedef struct service_init_state_list {
    dc23_unit_init_state_t *dc23_alt_entries;
    size_t count;
    size_t capacity;
} service_init_state_list_t;

static void sis_list_init(service_init_state_list_t *list)
{
    list->dc23_alt_entries = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static void sis_list_free(service_init_state_list_t *list)
{
    for (size_t i = 0; i < list->count; i++) {
        free(list->dc23_alt_entries[i].name);
    }
    free(list->dc23_alt_entries);
    list->dc23_alt_entries = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static void sis_list_cleanup(service_init_state_list_t *list)
{
    sis_list_free(list);
}
#define _cleanup_sis_list_ c23_cleanup(sis_list_cleanup) __attribute__((unused))

static dc23_unit_init_state_t *sis_list_find(service_init_state_list_t *list, const char *name)
{
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->dc23_alt_entries[i].name, name) == 0) {
            return &list->dc23_alt_entries[i];
        }
    }
    return nullptr;
}

static void sis_list_add(service_init_state_list_t *list, const char *name, dc23_unit_state_t state)
{
    dc23_unit_init_state_t *dc23_existing = sis_list_find(list, name);
    if (dc23_existing != nullptr) {
        dc23_existing->state = state;
        return;
    }

    if (list->count == list->capacity && !c23_array_grow(list->dc23_alt_entries, list->capacity, 16)) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }

    list->dc23_alt_entries[list->count].name = strdup(name);
    if (list->dc23_alt_entries[list->count].name == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    list->dc23_alt_entries[list->count].state = state;
    list->dc23_alt_entries[list->count].dc23_issued = false;
    list->count++;
}

/* --------------------------------------------------------------------------
 * Command parsing
 * -------------------------------------------------------------------------- */

typedef struct dc23_textview {
    const char *data;
    size_t len;
} dc23_textview_t;

static size_t dc23_split_verb(const char *dc23_command, dc23_textview_t **parts_out)
{
    size_t count = 0;
    size_t cap = 8;
    _cleanup_free_ dc23_textview_t *parts = malloc(cap * sizeof(*parts));
    if (parts == nullptr) return 0;

    const char *p = dc23_command;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;

        const char *start = p;
        bool in_quotes = false;
        while (*p != '\0' && (in_quotes || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') in_quotes = !in_quotes;
            p++;
        }

        if (count == cap && !c23_array_grow(parts, cap, 8)) {
            return 0;
        }
        parts[count].data = start;
        parts[count].len = (size_t)(p - start);
        count++;
    }

    *parts_out = parts;
    parts = nullptr; /* ownership transferred to the caller */
    return count;
}


/* --------------------------------------------------------------------------
 * Command issuing
 * -------------------------------------------------------------------------- */

static void dc23_sigchld_handler([[maybe_unused]] int dc23_signum)
{
}

/* Expand one notification argument. The returned string is owned by the caller. */
static char *expand_command_part(const dc23_textview_t *part, const char *name,
        const char *value, const char *event)
{
    _cleanup_ha_string_ dc23_dynstr_t expanded;
    ha_string_init(&expanded);

    for (size_t j = 0; j < part->len; j++) {
        char ch = part->data[j];
        if (ch == '%') {
            ++j;
            if (j >= part->len) {
                /* trailing '%': output literally */
                if (!ha_string_append_char(&expanded, '%')) return nullptr;
                break;
            }
            char spec = part->data[j];
            if (spec == 'n') {
                /* These three carry the actual event data: a notification command missing
                 * them would run with the wrong arguments, so a failure here is fatal. */
                if (name != nullptr && !ha_string_append_cstr(&expanded, name)) {
                    return nullptr;
                }
            } else if (spec == 'v') {
                if (value != nullptr && !ha_string_append_cstr(&expanded, value)) {
                    return nullptr;
                }
            } else if (spec == 's') {
                if (event != nullptr && !ha_string_append_cstr(&expanded, event)) {
                    return nullptr;
                }
            } else {
                /* unknown specifier: output as-is */
                if (!ha_string_append_char(&expanded, '%')
                        || !ha_string_append_char(&expanded, spec)) {
                    return nullptr;
                }
            }
        } else if (ch == '"') {
            /* quotes are consumed */
        } else {
            if (!ha_string_append_char(&expanded, ch)) return nullptr;
        }
    }

    return strdup(ha_string_cstr(&expanded));
}

typedef struct command_argv {
    char **items;
    size_t count;
} command_argv_t;

static void command_argv_cleanup(command_argv_t *argv)
{
    for (size_t i = 0; i < argv->count; i++) {
        free(argv->items[i]);
    }
    free(argv->items);
}
#define _cleanup_command_argv_ c23_cleanup(command_argv_cleanup) __attribute__((unused))

/* Execute the notification command for a single event.
 * `name` is the service name (or variable name), `value` the variable value (env events only),
 * `event` the status text substituted for %s. */
static void dc23_issue_verb(const char *name, const char *value, const char *event,
        const dc23_textview_t *dc23_verb_parts, size_t command_part_count)
{
    if (command_part_count == 0) {
        return;
    }

    size_t argv_size;
    if (ckd_add(&argv_size, command_part_count, 1)) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    _cleanup_command_argv_ command_argv_t cargv = {
        .items = calloc(argv_size, sizeof(*cargv.items)),
    };
    if (cargv.items == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }

    for (size_t i = 0; i < command_part_count; i++) {
        cargv.items[i] = expand_command_part(&dc23_verb_parts[i], name, value, event);
        if (cargv.items[i] == nullptr) {
            /* A notification command built from a truncated argument would run the wrong thing. */
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        cargv.count++;
    }

    pid_t dc23_child_pid = fork();
    if (dc23_child_pid == 0) {
        /* child */
        execvp(cargv.items[0], cargv.items);
        perror("dinit-monitor: exec");
        _exit(1);
    } else if (dc23_child_pid == -1) {
        perror("dinit-monitor: fork");
    } else {
        int dc23_wstatus;
        if (wait(&dc23_wstatus) != -1) {
            if (dc23_wstatus != 0) {
                if (WIFEXITED(dc23_wstatus)) {
                    fprintf(stderr, "dinit-monitor: notification command terminated with exit status %d\n",
                            WEXITSTATUS(dc23_wstatus));
                }
                if (WIFSIGNALED(dc23_wstatus)) {
                    fprintf(stderr, "dinit-monitor: notification command terminated due to signal %d\n",
                            WTERMSIG(dc23_wstatus));
                }
            }
        }
    }
}

static bool dc23_load_unit(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer, const char *name,
        dinit_handle_t *dc23_handle, dc23_unit_state_t *state)
{
    dinit_client_result_t r = dinit_client_load_service(dc23_socknum, dc23_rbuffer, name, false, dc23_handle,
            state);
    switch (r) {
    case DINIT_CLIENT_OK:
        return true;
    case DINIT_CLIENT_ERR_NOSERVICE:
        return false;
    case DINIT_CLIENT_ERR_NAME_TOO_LONG:
        fprintf(stderr, "dinit-monitor: service name too long: %s\n", name);
        break;
    case DINIT_CLIENT_ERR_SERVICE_DESC:
        fprintf(stderr, "dinit-monitor: error in service description: %s\n", name);
        break;
    case DINIT_CLIENT_ERR_SERVICE_LOAD:
        fprintf(stderr, "dinit-monitor: error loading service (or dependency): %s\n", name);
        break;
    case DINIT_CLIENT_ERR_BADREQ:
        fprintf(stderr, "dinit-monitor: daemon rejected the request (bad request): %s\n", name);
        break;
    case DINIT_CLIENT_ERR_OOM:
        fprintf(stderr, "dinit-monitor: the daemon is out of memory\n");
        break;
    default:
        fprintf(stderr, "dinit-monitor: control socket read failure or protocol error\n");
        break;
    }
    exit(1);
}

static void dc23_rq_environ(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer, uint16_t dc23_proto_version)
{
    if (dc23_proto_version < 5) {
        fprintf(stderr, "dinit-monitor: daemon protocol version too old for environment monitoring\n");
        exit(1);
    }

    char c = (char)CP_CMD_LISTENENV;
    dinit_client_write_all_x(MONITOR_APPNAME, dc23_socknum, &c, 1);

    dinit_client_wait_for_reply(MONITOR_APPNAME, dc23_rbuffer, dc23_socknum);

    if ((unsigned char)cpbuffer_get_char(dc23_rbuffer, 0) != CP_RPLY_ACK) {
        fprintf(stderr, "dinit-monitor: control socket protocol error\n");
        exit(1);
    }
    cpbuffer_consume(dc23_rbuffer, 1);
}

static size_t dc23_get_allenv(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer)
{
    char buf[2] = { (char)CP_CMD_GETALLENV, 0 };
    dinit_client_write_all_x(MONITOR_APPNAME, dc23_socknum, buf, 2);

    dinit_client_wait_for_reply(MONITOR_APPNAME, dc23_rbuffer, dc23_socknum);

    if ((unsigned char)cpbuffer_get_char(dc23_rbuffer, 0) != CP_RPLY_ALLENV) {
        fprintf(stderr, "dinit-monitor: control socket protocol error\n");
        exit(1);
    }

    const unsigned dc23_allenv_hdr_size = 1 + (unsigned)sizeof(size_t);
    dinit_client_fill_to(MONITOR_APPNAME, dc23_rbuffer, dc23_socknum, dc23_allenv_hdr_size);

    size_t dsize;
    cpbuffer_extract(dc23_rbuffer, &dsize, 1, sizeof(dsize));
    cpbuffer_consume(dc23_rbuffer, dc23_allenv_hdr_size);

    return dsize;
}

/* Issue a command for a variable that has just been read into `envar` ("NAME=VALUE" or "NAME"). */
static bool dc23_issue_var(dc23_dynstr_t *envar, const dinit_hashset_t *dc23_varset,
        const dc23_textview_t *dc23_verb_parts, size_t command_part_count,
        const char *dc23_str_set, const char *dc23_str_unset)
{
    const char *s = ha_string_cstr(envar);
    if (s == nullptr) {
        return false;
    }

    const char *eq = strchr(s, '=');
    size_t dc23_name_len = eq != nullptr ? (size_t)(eq - s) : strlen(s);

    size_t dc23_name_octets;
    if (ckd_add(&dc23_name_octets, dc23_name_len, 1)) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    _cleanup_free_ char *name = malloc(dc23_name_octets);
    if (name == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    memcpy(name, s, dc23_name_len);
    name[dc23_name_len] = '\0';

    bool in_set = false;
    if (dc23_varset == nullptr || dc23_varset->size == 0) {
        in_set = true;
    } else {
        for (size_t i = 0; i < dc23_varset->bucket_count; i++) {
            if (dc23_varset->dc23_buckets[i].occupied && strcmp(dc23_varset->dc23_buckets[i].key, name) == 0) {
                in_set = true;
                break;
            }
        }
    }

    bool dc23_issued = false;
    if (in_set) {
        if (eq == nullptr) {
            dc23_issue_verb(name, nullptr, dc23_str_unset, dc23_verb_parts, command_part_count);
        } else {
            dc23_issue_verb(name, eq + 1, dc23_str_set, dc23_verb_parts, command_part_count);
        }
        dc23_issued = true;
    }

    return dc23_issued;
}

/* Read one NUL-terminated variable from the stream (starting in rbuffer), issue the command if
 * it matches the watched set, and return the remaining byte count of the block. */
static size_t dc23_read_var_and_issue(int dc23_socknum, dc23_ringbuf_t *dc23_rbuffer, size_t dsz,
        const dinit_hashset_t *dc23_varset, dc23_dynstr_t *enval,
        const dc23_textview_t *dc23_verb_parts, size_t command_part_count,
        bool *dc23_issued, const char *dc23_str_set, const char *dc23_str_unset)
{
    ha_string_clear(enval);
    *dc23_issued = false;

    while (dsz > 0) {
        char *base = cpbuffer_get_ptr(dc23_rbuffer, 0);
        unsigned colen = cpbuffer_get_contiguous_length(dc23_rbuffer, base);
        size_t chlen = (size_t)colen < dsz ? (size_t)colen : dsz;

        for (size_t i = 0; i < chlen; i++) {
            if (base[i] != '\0') continue;
            if (!ha_string_append_parts(enval, base, i)) {
                fprintf(stderr, "dinit-monitor: out of memory\n");
                exit(1);
            }
            cpbuffer_consume(dc23_rbuffer, (unsigned)(i + 1));
            *dc23_issued = dc23_issue_var(enval, dc23_varset, dc23_verb_parts, command_part_count, dc23_str_set, dc23_str_unset);
            return dsz - i - 1;
        }

        if (!ha_string_append_parts(enval, base, chlen)) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        cpbuffer_consume(dc23_rbuffer, (unsigned)chlen);
        dsz -= chlen;

        if (dsz == 0) {
            fprintf(stderr, "dinit-monitor: malformed environment data\n");
            exit(1);
        }
        if (dc23_rbuffer->length == 0) {
            dinit_client_fill_some(MONITOR_APPNAME, dc23_rbuffer, dc23_socknum);
        }
    }

    fprintf(stderr, "dinit-monitor: malformed environment data\n");
    exit(1);
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

static void print_help(void)
{
    printf("dinit-monitor:   monitor Dinit services\n"
            "\n"
            "Usage:\n"
            "    dinit-monitor [options] <service-names|environ-names...>\n"
            "\n"
            "Options:\n"
            "  --help           : show this help\n"
            "  -e, --exit       : exit after the first issued command\n"
            "  -E, --env        : monitor activation environment changes\n"
            "  -s, --system     : monitor system daemon (default if run as root)\n"
            "  -u, --user       : monitor user daemon\n"
            "  -i, --initial    : also execute command for initial service state\n"
            "  --str-started <started-text>\n"
            "                   : specify text describing status when service starts\n"
            "  --str-stopped <stopped-text>\n"
            "                   : specify text describing status when service stops\n"
            "  --str-failed <failed-text>\n"
            "                   : specify text describing status when service fails\n"
            "  --socket-path <path>, -p <path>\n"
            "                   : specify socket for communication with daemon\n"
            "  -c, --command    : specify command to execute on service status change\n"
            "                     (%%n for service name, %%s for status)\n");
}

int main(int argc, char **argv)
{
    bool dc23_show_help = (argc < 2);
    const char *dc23_cmd_sock_str = nullptr;
    bool dc23_user_dinit = (getuid() != 0);
    bool dc23_issue_init = false;
    bool dc23_use_environ = false;
    bool dc23_exit_after = false;
    const char *dc23_str_running = "started";
    const char *dc23_str_halted = "stopped";
    const char *dc23_str_broken = "failed";
    const char *dc23_str_set = "set";
    const char *dc23_str_unset = "unset";
    const char *dc23_verb_str = nullptr;
    size_t services_count = 0;
    int rc = 0;

    _cleanup_free_ const char **dc23_services =
            calloc((size_t)(argc > 1 ? argc : 2), sizeof(*dc23_services));
    if (dc23_services == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--help") == 0) {
                dc23_show_help = true;
                break;
            } else if (strcmp(argv[i], "--version") == 0) {
                printf("Dinit version %s.\n", DINIT_VERSION);
                return 0;
            } else if (strcmp(argv[i], "--exit") == 0 || strcmp(argv[i], "-e") == 0) {
                dc23_exit_after = true;
            } else if (strcmp(argv[i], "--env") == 0 || strcmp(argv[i], "-E") == 0) {
                dc23_use_environ = true;
            } else if (strcmp(argv[i], "--system") == 0 || strcmp(argv[i], "-s") == 0) {
                dc23_user_dinit = false;
            } else if (strcmp(argv[i], "--user") == 0 || strcmp(argv[i], "-u") == 0) {
                dc23_user_dinit = true;
            } else if (strcmp(argv[i], "--initial") == 0 || strcmp(argv[i], "-i") == 0) {
                dc23_issue_init = true;
            } else if (strcmp(argv[i], "--socket-path") == 0 || strcmp(argv[i], "-p") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --socket-path/-p should be followed by socket path\n");
                    return 1;
                }
                dc23_cmd_sock_str = argv[i];
            } else if (strcmp(argv[i], "--str-started") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-started should be followed by an argument\n");
                    return 1;
                }
                dc23_str_running = argv[i];
            } else if (strcmp(argv[i], "--str-stopped") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-stopped should be followed by an argument\n");
                    return 1;
                }
                dc23_str_halted = argv[i];
            } else if (strcmp(argv[i], "--str-failed") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-failed should be followed by an argument\n");
                    return 1;
                }
                dc23_str_broken = argv[i];
            } else if (strcmp(argv[i], "--str-set") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-set should be followed by an argument\n");
                    return 1;
                }
                dc23_str_set = argv[i];
            } else if (strcmp(argv[i], "--str-unset") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-unset should be followed by an argument\n");
                    return 1;
                }
                dc23_str_unset = argv[i];
            } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--command") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --command/-c should be followed by command\n");
                    return 1;
                }
                dc23_verb_str = argv[i];
            }
            /* Unknown options are ignored, as upstream does. */
        } else {
            dc23_services[services_count++] = argv[i];
        }
    }

    if (dc23_show_help) {
        print_help();
        return 1;
    }

    if (services_count == 0 && !dc23_use_environ) {
        fprintf(stderr, "dinit-monitor: specify at least one service name\n");
        return 1;
    }

    if (dc23_verb_str == nullptr) {
        fprintf(stderr, "dinit-monitor: command must specified\n");
        return 1;
    }

    _cleanup_free_ dc23_textview_t *dc23_verb_parts = nullptr;
    size_t command_part_count = dc23_split_verb(dc23_verb_str, &dc23_verb_parts);
    if (command_part_count == 0) {
        fprintf(stderr, "dinit-monitor: specified command is empty\n");
        return 1;
    }

    /* Ignore SIGPIPE, install a SIGCHLD handler (masked, so waited-on children do not race). */
    sigset_t dc23_signal_mask;
    sigprocmask(SIG_SETMASK, nullptr, &dc23_signal_mask);
    sigaddset(&dc23_signal_mask, SIGCHLD);
    sigprocmask(SIG_SETMASK, &dc23_signal_mask, nullptr);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, dc23_sigchld_handler);

    /* Locate the control socket. */
    _cleanup_free_ char *socket_path_alloc = nullptr;
    const char *dc23_cmd_sock_path;
    if (dc23_cmd_sock_str != nullptr) {
        dc23_cmd_sock_path = dc23_cmd_sock_str;
    } else {
        socket_path_alloc = dc23_get_default_sock_path(dc23_user_dinit);
        dc23_cmd_sock_path = socket_path_alloc;
        if (dc23_cmd_sock_path == nullptr) {
            fprintf(stderr, "dinit-monitor: cannot locate user home directory (set XDG_RUNTIME_DIR, "
                    "HOME, check /etc/passwd file, or specify socket path via -p)\n");
            return 1;
        }
    }

    _cleanup_fd_ int dc23_socknum = dinit_client_connect(dc23_cmd_sock_path);
    if (dc23_socknum == -1) {
        fprintf(stderr, "dinit-monitor: connecting to socket %s: %s\n",
                dc23_cmd_sock_path, strerror(errno));
        return 1;
    }

    _cleanup_cpbuffer_ dc23_ringbuf_t dc23_rbuffer = {0};
    if (!cpbuffer_init(&dc23_rbuffer, CPBUFFER_SIZE)) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        return 1;
    }

    uint16_t dc23_proto_version = dinit_client_check_version(MONITOR_APPNAME, 1, 7, &dc23_rbuffer, dc23_socknum);

    _cleanup_handle_map_ handle_map_t dc23_unit_map;
    handle_map_init(&dc23_unit_map);
    _cleanup_sis_list_ service_init_state_list_t init_states;
    sis_list_init(&init_states);
    _cleanup_hashset_ dinit_hashset_t dc23_environ_set;
    dinit_hashset_init(&dc23_environ_set);
    /* Reused while decoding environment events; cleanup covers every early return below. */
    _cleanup_ha_string_ dc23_dynstr_t enval;
    ha_string_init(&enval);

    /* Load services (or collect environment variable names). */
    for (size_t si = 0; si < services_count; si++) {
        const char *dc23_unit_name = dc23_services[si];

        if (dc23_use_environ) {
            char *dup = strdup(dc23_unit_name);
            if (dup == nullptr) {
                fprintf(stderr, "dinit-monitor: out of memory\n");
                rc = 1;
                return rc;
            }
            if (!dinit_hashset_insert(&dc23_environ_set, dup)) {
                free(dup);
            }
            continue;
        }

        dinit_handle_t dc23_handle;
        dc23_unit_state_t state;
        if (!dc23_load_unit(dc23_socknum, &dc23_rbuffer, dc23_unit_name, &dc23_handle, &state)) {
            fprintf(stderr, "dinit-monitor: cannot load service: %s\n", dc23_unit_name);
            rc = 1;
            return rc;
        }
        handle_map_insert(&dc23_unit_map, dc23_handle, dc23_unit_name);
        sis_list_add(&init_states, dc23_unit_name, state);
    }

    if (dc23_use_environ) {
        dc23_rq_environ(dc23_socknum, &dc23_rbuffer, dc23_proto_version);
        if (dc23_issue_init) {
            size_t envsz = dc23_get_allenv(dc23_socknum, &dc23_rbuffer);
            while (envsz > 0) {
                bool dc23_issued = false;
                envsz = dc23_read_var_and_issue(dc23_socknum, &dc23_rbuffer, envsz, &dc23_environ_set, &enval,
                        dc23_verb_parts, command_part_count, &dc23_issued, dc23_str_set, dc23_str_unset);
                if (dc23_issued && dc23_exit_after) {
                    return rc;
                }
            }
        }
    } else if (dc23_issue_init) {
        for (size_t si = 0; si < init_states.count; si++) {
            dc23_unit_init_state_t *st = &init_states.dc23_alt_entries[si];
            if (st->state == SS_STARTED) {
                dc23_issue_verb(st->name, nullptr, dc23_str_running, dc23_verb_parts, command_part_count);
                if (dc23_exit_after) return rc;
            } else if (st->state == SS_STOPPED) {
                dc23_issue_verb(st->name, nullptr, dc23_str_halted, dc23_verb_parts, command_part_count);
                if (dc23_exit_after) return rc;
            }
        }
    }

    /* Watch information packets and run the notification command. */
    {
        int r = cpbuffer_fill_to(&dc23_rbuffer, dc23_socknum, 2);
        while (r > 0) {
            unsigned char dc23_pkt_type = (unsigned char)cpbuffer_get_char(&dc23_rbuffer, 0);
            if (dc23_pkt_type < 100) {
                fprintf(stderr, "dinit-monitor: protocol error\n");
                rc = 1;
                return rc;
            }

            int dc23_pktlen = (unsigned char)cpbuffer_get_char(&dc23_rbuffer, 1);
            if (dc23_pktlen < 2) {
                fprintf(stderr, "dinit-monitor: protocol error\n");
                rc = 1;
                return rc;
            }
            dinit_client_fill_to(MONITOR_APPNAME, &dc23_rbuffer, dc23_socknum, (unsigned)dc23_pktlen);

            if (dc23_use_environ && dc23_pkt_type == CP_INFO_ENVEVENT) {
                dinit_envvar_len_t envln = 0;
                /* layout: type(1) len(1) overridden(1) envlen(sizeof) data... */
                if (dc23_pktlen < 3 + (int)sizeof(envln)) {
                    fprintf(stderr, "dinit-monitor: protocol error\n");
                    rc = 1;
                    return rc;
                }
                cpbuffer_extract(&dc23_rbuffer, &envln, 3, sizeof(envln));
                cpbuffer_consume(&dc23_rbuffer, (unsigned)dc23_pktlen);

                bool dc23_issued = false;
                dc23_read_var_and_issue(dc23_socknum, &dc23_rbuffer, (size_t)envln, &dc23_environ_set, &enval,
                        dc23_verb_parts, command_part_count, &dc23_issued, dc23_str_set, dc23_str_unset);
                if (dc23_issued && dc23_exit_after) return rc;
            } else if (!dc23_use_environ && dc23_pkt_type == CP_INFO_SERVICEEVENT) {
                if (dc23_pktlen < 3 + (int)sizeof(dinit_handle_t)) {
                    fprintf(stderr, "dinit-monitor: protocol error\n");
                    rc = 1;
                    return rc;
                }
                dinit_handle_t dc23_ev_handle;
                cpbuffer_extract(&dc23_rbuffer, &dc23_ev_handle, 2, sizeof(dc23_ev_handle));
                char ev_raw = cpbuffer_get_char(&dc23_rbuffer, 2 + (int)sizeof(dc23_ev_handle));
                cpbuffer_consume(&dc23_rbuffer, (unsigned)dc23_pktlen);

                const char *dc23_unit_name = handle_map_lookup(&dc23_unit_map, dc23_ev_handle);
                const char *dc23_note_str = nullptr;
                dc23_unit_note_t event = (dc23_unit_note_t)ev_raw;
                if (event == SEVT_STARTED) {
                    dc23_note_str = dc23_str_running;
                } else if (event == SEVT_STOPPED) {
                    dc23_note_str = dc23_str_halted;
                } else if (event == SEVT_FAILEDSTART) {
                    dc23_note_str = dc23_str_broken;
                }

                if (dc23_note_str != nullptr) {
                    dc23_issue_verb(dc23_unit_name, nullptr, dc23_note_str, dc23_verb_parts, command_part_count);
                    if (dc23_exit_after) return rc;
                }
            } else {
                /* Not interesting (e.g. the v5 status variant): drop it. */
                cpbuffer_consume(&dc23_rbuffer, (unsigned)dc23_pktlen);
            }

            r = cpbuffer_fill_to(&dc23_rbuffer, dc23_socknum, 2);
        }

        if (r == -1) {
            perror("dinit-monitor: read");
        } else {
            fprintf(stderr, "dinit-monitor: connection closed by server\n");
        }
        rc = 1;
        return rc;
    }

    return rc;
}
