/* dinit-monitor: monitor dinit service state and run commands on state changes.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 * Converted from C++ to C23 for the dinit-c23 project.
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
#include <core/cpbuffer.h>

/* --------------------------------------------------------------------------
 * Control protocol buffer
 * -------------------------------------------------------------------------- */

#define CPBUFFER_SIZE 1024

/* --------------------------------------------------------------------------
 * Control socket helpers
 * -------------------------------------------------------------------------- */

static int write_all(int fd, const void *buf, int count)
{
    const char *cbuf = (const char *)buf;
    int w = 0;
    while (count > 0) {
        ssize_t r = write(fd, cbuf, (size_t)count);
        if (r < 0) {
            if (errno == EINTR) continue;
            return (w > 0) ? w : -1;
        }
        w += (int)r;
        cbuf += r;
        count -= (int)r;
    }
    return w;
}

static void write_all_x(int fd, const void *buf, int count)
{
    if (write_all(fd, buf, count) < 0) {
        fprintf(stderr, "dinit-monitor: control socket write error: %s\n", strerror(errno));
        exit(1);
    }
}

static void fill_buffer_to(cpbuffer_t *b, int fd, unsigned rlength)
{
    int r = cpbuffer_fill_to(b, fd, rlength);
    if (r <= 0) {
        if (r == 0) {
            fprintf(stderr, "dinit-monitor: control socket read failure or protocol error\n");
        } else {
            fprintf(stderr, "dinit-monitor: control socket read failure: %s\n", strerror(errno));
        }
        exit(1);
    }
}

static void fill_some(cpbuffer_t *b, int fd)
{
    int r = cpbuffer_fill(b, fd);
    if (r <= 0) {
        if (r == 0) {
            fprintf(stderr, "dinit-monitor: control socket read failure or protocol error\n");
        } else {
            fprintf(stderr, "dinit-monitor: control socket read failure: %s\n", strerror(errno));
        }
        exit(1);
    }
}

static void wait_for_reply(cpbuffer_t *rbuffer, int fd)
{
    fill_buffer_to(rbuffer, fd, 1);
    while ((unsigned char)cpbuffer_get_char(rbuffer, 0) >= 100) {
        fill_buffer_to(rbuffer, fd, 2);
        unsigned pktlen = (unsigned char)cpbuffer_get_char(rbuffer, 1);
        cpbuffer_consume(rbuffer, 1);
        fill_buffer_to(rbuffer, fd, pktlen);
        cpbuffer_consume(rbuffer, pktlen - 1);
    }
}

static uint16_t check_protocol_version(int minversion, int maxversion, cpbuffer_t *rbuffer, int fd)
{
    char buf[1] = { (char)CP_CMD_QUERYVERSION };
    write_all_x(fd, buf, 1);

    wait_for_reply(rbuffer, fd);
    if ((unsigned char)cpbuffer_get_char(rbuffer, 0) != CP_RPLY_CPVERSION) {
        fprintf(stderr, "dinit-monitor: control socket protocol error\n");
        exit(1);
    }

    const unsigned rbufsize = 1 + 2 * (unsigned)sizeof(uint16_t);
    fill_buffer_to(rbuffer, fd, rbufsize);

    uint16_t rminversion;
    uint16_t cpversion;
    cpbuffer_extract(rbuffer, &rminversion, 1, sizeof(uint16_t));
    cpbuffer_extract(rbuffer, &cpversion, 1 + sizeof(uint16_t), sizeof(uint16_t));
    cpbuffer_consume(rbuffer, rbufsize);

    if (rminversion > (uint16_t)maxversion) {
        fprintf(stderr, "dinit-monitor: too old (daemon reports newer protocol version)\n");
        exit(1);
    }
    if (cpversion < (uint16_t)minversion) {
        fprintf(stderr, "dinit-monitor: daemon too old or protocol error\n");
        exit(1);
    }
    return cpversion;
}

/* --------------------------------------------------------------------------
 * Service handle map
 * -------------------------------------------------------------------------- */

typedef struct handle_map_entry {
    dinit_handle_t handle;
    char *name;
} handle_map_entry_t;

typedef struct handle_map {
    handle_map_entry_t *entries;
    size_t count;
    size_t capacity;
} handle_map_t;

static void handle_map_init(handle_map_t *map)
{
    map->entries = nullptr;
    map->count = 0;
    map->capacity = 0;
}

static void handle_map_free(handle_map_t *map)
{
    for (size_t i = 0; i < map->count; i++) {
        free(map->entries[i].name);
    }
    free(map->entries);
    map->entries = nullptr;
    map->count = 0;
    map->capacity = 0;
}

static void handle_map_insert(handle_map_t *map, dinit_handle_t handle, const char *name)
{
    for (size_t i = 0; i < map->count; i++) {
        if (map->entries[i].handle == handle) {
            char *copy = strdup(name);
            if (copy == nullptr) {
                /* Keep the old name rather than losing both: the map is only used to print
                 * event lines. */
                return;
            }
            free(map->entries[i].name);
            map->entries[i].name = copy;
            return;
        }
    }

    if (map->count == map->capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(map->capacity, 16, sizeof(handle_map_entry_t), &new_cap)) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        handle_map_entry_t *new_entries = realloc(map->entries, new_cap * sizeof(*new_entries));
        if (new_entries == nullptr) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        map->entries = new_entries;
        map->capacity = new_cap;
    }

    map->entries[map->count].handle = handle;
    map->entries[map->count].name = strdup(name);
    if (map->entries[map->count].name == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    map->count++;
}

static const char *handle_map_lookup(const handle_map_t *map, dinit_handle_t handle)
{
    for (size_t i = 0; i < map->count; i++) {
        if (map->entries[i].handle == handle) {
            return map->entries[i].name;
        }
    }
    return nullptr;
}

/* --------------------------------------------------------------------------
 * Service init state list
 * -------------------------------------------------------------------------- */

typedef struct service_init_state {
    char *name;
    service_state_t state;
    bool issued;
} service_init_state_t;

typedef struct service_init_state_list {
    service_init_state_t *entries;
    size_t count;
    size_t capacity;
} service_init_state_list_t;

static void sis_list_init(service_init_state_list_t *list)
{
    list->entries = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static void sis_list_free(service_init_state_list_t *list)
{
    for (size_t i = 0; i < list->count; i++) {
        free(list->entries[i].name);
    }
    free(list->entries);
    list->entries = nullptr;
    list->count = 0;
    list->capacity = 0;
}

static service_init_state_t *sis_list_find(service_init_state_list_t *list, const char *name)
{
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->entries[i].name, name) == 0) {
            return &list->entries[i];
        }
    }
    return nullptr;
}

static void sis_list_add(service_init_state_list_t *list, const char *name, service_state_t state)
{
    service_init_state_t *existing = sis_list_find(list, name);
    if (existing != nullptr) {
        existing->state = state;
        return;
    }

    if (list->count == list->capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(list->capacity, 16, sizeof(service_init_state_t), &new_cap)) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        service_init_state_t *new_entries = realloc(list->entries, new_cap * sizeof(*new_entries));
        if (new_entries == nullptr) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        list->entries = new_entries;
        list->capacity = new_cap;
    }

    list->entries[list->count].name = strdup(name);
    if (list->entries[list->count].name == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    list->entries[list->count].state = state;
    list->entries[list->count].issued = false;
    list->count++;
}

/* --------------------------------------------------------------------------
 * Command parsing
 * -------------------------------------------------------------------------- */

typedef struct stringview {
    const char *data;
    size_t len;
} stringview_t;

static size_t split_command(const char *command, stringview_t **parts_out)
{
    size_t count = 0;
    size_t cap = 8;
    stringview_t *parts = malloc(cap * sizeof(*parts));
    if (parts == nullptr) return 0;

    const char *p = command;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;

        const char *start = p;
        bool in_quotes = false;
        while (*p != '\0' && (in_quotes || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') in_quotes = !in_quotes;
            p++;
        }

        if (count == cap) {
            size_t new_cap;
            if (!dinit_grow_capacity(cap, 8, sizeof(*parts), &new_cap)) {
                free(parts);
                return 0;
            }
            cap = new_cap;
            stringview_t *new_parts = realloc(parts, cap * sizeof(*parts));
            if (new_parts == nullptr) {
                free(parts);
                return 0;
            }
            parts = new_parts;
        }
        parts[count].data = start;
        parts[count].len = (size_t)(p - start);
        count++;
    }

    *parts_out = parts;
    return count;
}


/* --------------------------------------------------------------------------
 * Environment variable set
 * -------------------------------------------------------------------------- */

__attribute__((unused)) static void free_string(void *s)
{
    free(s);
}

/* --------------------------------------------------------------------------
 * Command issuing
 * -------------------------------------------------------------------------- */

static void sigchld_handler(int signum)
{
    (void)signum;
}

/* Execute the notification command for a single event.
 * `name` is the service name (or variable name), `value` the variable value (env events only),
 * `event` the status text substituted for %s. */
static void issue_command(const char *name, const char *value, const char *event,
        const stringview_t *command_parts, size_t command_part_count)
{
    if (command_part_count == 0) {
        return;
    }

    char **cargv = calloc(command_part_count + 1, sizeof(char *));
    if (cargv == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }

    for (size_t i = 0; i < command_part_count; i++) {
        const stringview_t *part = &command_parts[i];
        ha_string_t expanded;
        ha_string_init(&expanded);

        for (size_t j = 0; j < part->len; j++) {
            char ch = part->data[j];
            if (ch == '%') {
                ++j;
                if (j >= part->len) {
                    /* trailing '%': output literally */
                    if (!ha_string_append_char(&expanded, '%')) goto expanded_oom;
                    break;
                }
                char spec = part->data[j];
                if (spec == 'n') {
                    /* These three carry the actual event data: a notification command missing
                     * them would run with the wrong arguments, so a failure here is fatal. */
                    if (name != nullptr && !ha_string_append_cstr(&expanded, name)) {
                        goto expanded_oom;
                    }
                } else if (spec == 'v') {
                    if (value != nullptr && !ha_string_append_cstr(&expanded, value)) {
                        goto expanded_oom;
                    }
                } else if (spec == 's') {
                    if (event != nullptr && !ha_string_append_cstr(&expanded, event)) {
                        goto expanded_oom;
                    }
                } else {
                    /* unknown specifier: output as-is */
                    if (!ha_string_append_char(&expanded, '%')
                            || !ha_string_append_char(&expanded, spec)) {
                        goto expanded_oom;
                    }
                }
            } else if (ch == '"') {
                /* quotes are consumed */
            } else {
                if (!ha_string_append_char(&expanded, ch)) goto expanded_oom;
            }
        }

        const char *expanded_str = ha_string_cstr(&expanded);
        cargv[i] = strdup(expanded_str != nullptr ? expanded_str : "");
        ha_string_free(&expanded);
        if (cargv[i] == nullptr) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        continue;
expanded_oom:
        /* A notification command built from a truncated argument would run the wrong thing. */
        ha_string_free(&expanded);
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    cargv[command_part_count] = nullptr;

    pid_t child_pid = fork();
    if (child_pid == 0) {
        /* child */
        execvp(cargv[0], cargv);
        perror("dinit-monitor: exec");
        _exit(1);
    } else if (child_pid == -1) {
        perror("dinit-monitor: fork");
    } else {
        int wstatus;
        if (wait(&wstatus) != -1) {
            if (wstatus != 0) {
                if (WIFEXITED(wstatus)) {
                    fprintf(stderr, "dinit-monitor: notification command terminated with exit status %d\n",
                            WEXITSTATUS(wstatus));
                }
                if (WIFSIGNALED(wstatus)) {
                    fprintf(stderr, "dinit-monitor: notification command terminated due to signal %d\n",
                            WTERMSIG(wstatus));
                }
            }
        }
    }

    for (size_t i = 0; i < command_part_count; i++) {
        free(cargv[i]);
    }
    free(cargv);
}

static int issue_load_service(int socknum, const char *name)
{
    size_t namelen = strlen(name);
    if (namelen > UINT16_MAX) {
        fprintf(stderr, "dinit-monitor: service name too long\n");
        return 1;
    }

    dinit_srvname_len_t len = (dinit_srvname_len_t)namelen;
    char buf[1 + sizeof(len)];
    buf[0] = (char)CP_CMD_LOADSERVICE;
    memcpy(buf + 1, &len, sizeof(len));
    write_all_x(socknum, buf, sizeof(buf));
    write_all_x(socknum, name, (int)namelen);
    return 0;
}

static int check_load_reply(int socknum, cpbuffer_t *rbuffer, dinit_handle_t *handle_p,
        service_state_t *state_p)
{
    unsigned char reply_pkt_h = (unsigned char)cpbuffer_get_char(rbuffer, 0);
    if (reply_pkt_h == CP_RPLY_SERVICERECORD) {
        /* type(1) + state(1) + handle + target_state(1) */
        const unsigned pktlen = 2 + (unsigned)sizeof(*handle_p) + 1;
        fill_buffer_to(rbuffer, socknum, pktlen);
        if (state_p != nullptr) {
            /* The wire carries the state in a single byte, but service_state_t is an enum
             * (4 bytes here). Extracting straight into *state_p sets only the low byte and
             * leaves the remaining bytes holding whatever was on the stack, so the result is
             * neither SS_STARTED nor SS_STOPPED and -i silently drops the service. Go through
             * a byte, as upstream does (it casts a char rvalue). */
            unsigned char state_byte = 0;
            cpbuffer_extract(rbuffer, &state_byte, 1, 1);
            *state_p = (service_state_t)state_byte;
        }
        cpbuffer_extract(rbuffer, handle_p, 2, sizeof(*handle_p));
        cpbuffer_consume(rbuffer, pktlen);
        return 0;
    }
    if (reply_pkt_h == CP_RPLY_NOSERVICE) {
        return 1;
    }
    fprintf(stderr, "dinit-monitor: control socket protocol error\n");
    exit(1);
}

static bool load_service(int socknum, cpbuffer_t *rbuffer, const char *name,
        dinit_handle_t *handle, service_state_t *state)
{
    if (issue_load_service(socknum, name) != 0) {
        return false;
    }
    wait_for_reply(rbuffer, socknum);
    if (check_load_reply(socknum, rbuffer, handle, state) != 0) {
        return false;
    }
    return true;
}

static void request_environ(int socknum, cpbuffer_t *rbuffer, uint16_t proto_version)
{
    if (proto_version < 5) {
        fprintf(stderr, "dinit-monitor: daemon protocol version too old for environment monitoring\n");
        exit(1);
    }

    char c = (char)CP_CMD_LISTENENV;
    write_all_x(socknum, &c, 1);

    wait_for_reply(rbuffer, socknum);

    if ((unsigned char)cpbuffer_get_char(rbuffer, 0) != CP_RPLY_ACK) {
        fprintf(stderr, "dinit-monitor: control socket protocol error\n");
        exit(1);
    }
    cpbuffer_consume(rbuffer, 1);
}

static size_t get_allenv(int socknum, cpbuffer_t *rbuffer)
{
    char buf[2] = { (char)CP_CMD_GETALLENV, 0 };
    write_all_x(socknum, buf, 2);

    wait_for_reply(rbuffer, socknum);

    if ((unsigned char)cpbuffer_get_char(rbuffer, 0) != CP_RPLY_ALLENV) {
        fprintf(stderr, "dinit-monitor: control socket protocol error\n");
        exit(1);
    }

    const unsigned allenv_hdr_size = 1 + (unsigned)sizeof(size_t);
    fill_buffer_to(rbuffer, socknum, allenv_hdr_size);

    size_t dsize;
    cpbuffer_extract(rbuffer, &dsize, 1, sizeof(dsize));
    cpbuffer_consume(rbuffer, allenv_hdr_size);

    return dsize;
}

/* Issue a command for a variable that has just been read into `envar` ("NAME=VALUE" or "NAME"). */
static bool issue_var(ha_string_t *envar, const dinit_hashset_t *varset,
        const stringview_t *command_parts, size_t command_part_count,
        const char *str_set, const char *str_unset)
{
    const char *s = ha_string_cstr(envar);
    if (s == nullptr) {
        return false;
    }

    const char *eq = strchr(s, '=');
    size_t name_len = eq != nullptr ? (size_t)(eq - s) : strlen(s);

    char *name = malloc(name_len + 1);
    if (name == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        exit(1);
    }
    memcpy(name, s, name_len);
    name[name_len] = '\0';

    bool in_set = false;
    if (varset == nullptr || varset->size == 0) {
        in_set = true;
    } else {
        for (size_t i = 0; i < varset->bucket_count; i++) {
            if (varset->buckets[i].occupied && strcmp(varset->buckets[i].key, name) == 0) {
                in_set = true;
                break;
            }
        }
    }

    bool issued = false;
    if (in_set) {
        if (eq == nullptr) {
            issue_command(name, nullptr, str_unset, command_parts, command_part_count);
        } else {
            issue_command(name, eq + 1, str_set, command_parts, command_part_count);
        }
        issued = true;
    }

    free(name);
    return issued;
}

/* Read one NUL-terminated variable from the stream (starting in rbuffer), issue the command if
 * it matches the watched set, and return the remaining byte count of the block. */
static size_t read_var_and_issue(int socknum, cpbuffer_t *rbuffer, size_t dsz,
        const dinit_hashset_t *varset, ha_string_t *enval,
        const stringview_t *command_parts, size_t command_part_count,
        bool *issued, const char *str_set, const char *str_unset)
{
    ha_string_clear(enval);
    *issued = false;

    while (dsz > 0) {
        char *base = cpbuffer_get_ptr(rbuffer, 0);
        unsigned colen = cpbuffer_get_contiguous_length(rbuffer, base);
        size_t chlen = (size_t)colen < dsz ? (size_t)colen : dsz;

        for (size_t i = 0; i < chlen; i++) {
            if (base[i] != '\0') continue;
            if (!ha_string_append_parts(enval, base, i)) {
                fprintf(stderr, "dinit-monitor: out of memory\n");
                exit(1);
            }
            cpbuffer_consume(rbuffer, (unsigned)(i + 1));
            *issued = issue_var(enval, varset, command_parts, command_part_count, str_set, str_unset);
            return dsz - i - 1;
        }

        if (!ha_string_append_parts(enval, base, chlen)) {
            fprintf(stderr, "dinit-monitor: out of memory\n");
            exit(1);
        }
        cpbuffer_consume(rbuffer, (unsigned)chlen);
        dsz -= chlen;

        if (dsz == 0) {
            fprintf(stderr, "dinit-monitor: malformed environment data\n");
            exit(1);
        }
        if (cpbuffer_get_length(rbuffer) == 0) {
            fill_some(rbuffer, socknum);
        }
    }

    fprintf(stderr, "dinit-monitor: malformed environment data\n");
    exit(1);
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

static char *get_default_socket_path(bool user_dinit)
{
    const char *sockpath = getenv("DINIT_SOCKET_PATH");
    if (sockpath != nullptr) return strdup(sockpath);

    if (user_dinit) {
        const char *rundir = getenv("XDG_RUNTIME_DIR");
        const char *sockname = "dinitctl";
        if (rundir == nullptr) {
            sockname = ".dinitctl";
            rundir = getenv("HOME");
            if (rundir == nullptr) {
                struct passwd *pwuid_p = getpwuid(getuid());
                if (pwuid_p != nullptr) rundir = pwuid_p->pw_dir;
            }
        }
        if (rundir == nullptr) return nullptr;
        size_t len = strlen(rundir) + 1 + strlen(sockname) + 1;
        char *r = malloc(len);
        if (r == nullptr) return nullptr;
        snprintf(r, len, "%s/%s", rundir, sockname);
        return r;
    }

    return strdup(SYSCONTROLSOCKET);
}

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
    bool show_help = (argc < 2);
    const char *control_socket_str = nullptr;
    bool user_dinit = (getuid() != 0);
    bool issue_init = false;
    bool use_environ = false;
    bool exit_after = false;
    const char *str_started = "started";
    const char *str_stopped = "stopped";
    const char *str_failed = "failed";
    const char *str_set = "set";
    const char *str_unset = "unset";
    const char *command_str = nullptr;
    const char **services = nullptr;
    size_t services_count = 0;
    int rc = 0;

    services = calloc((size_t)(argc > 1 ? argc : 2), sizeof(char *));
    if (services == nullptr) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--help") == 0) {
                show_help = true;
                break;
            } else if (strcmp(argv[i], "--version") == 0) {
                printf("Dinit version %s.\n", DINIT_VERSION);
                free(services);
                return 0;
            } else if (strcmp(argv[i], "--exit") == 0 || strcmp(argv[i], "-e") == 0) {
                exit_after = true;
            } else if (strcmp(argv[i], "--env") == 0 || strcmp(argv[i], "-E") == 0) {
                use_environ = true;
            } else if (strcmp(argv[i], "--system") == 0 || strcmp(argv[i], "-s") == 0) {
                user_dinit = false;
            } else if (strcmp(argv[i], "--user") == 0 || strcmp(argv[i], "-u") == 0) {
                user_dinit = true;
            } else if (strcmp(argv[i], "--initial") == 0 || strcmp(argv[i], "-i") == 0) {
                issue_init = true;
            } else if (strcmp(argv[i], "--socket-path") == 0 || strcmp(argv[i], "-p") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --socket-path/-p should be followed by socket path\n");
                    free(services);
                    return 1;
                }
                control_socket_str = argv[i];
            } else if (strcmp(argv[i], "--str-started") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-started should be followed by an argument\n");
                    free(services);
                    return 1;
                }
                str_started = argv[i];
            } else if (strcmp(argv[i], "--str-stopped") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-stopped should be followed by an argument\n");
                    free(services);
                    return 1;
                }
                str_stopped = argv[i];
            } else if (strcmp(argv[i], "--str-failed") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-failed should be followed by an argument\n");
                    free(services);
                    return 1;
                }
                str_failed = argv[i];
            } else if (strcmp(argv[i], "--str-set") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-set should be followed by an argument\n");
                    free(services);
                    return 1;
                }
                str_set = argv[i];
            } else if (strcmp(argv[i], "--str-unset") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --str-unset should be followed by an argument\n");
                    free(services);
                    return 1;
                }
                str_unset = argv[i];
            } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--command") == 0) {
                ++i;
                if (i == argc) {
                    fprintf(stderr, "dinit-monitor: --command/-c should be followed by command\n");
                    free(services);
                    return 1;
                }
                command_str = argv[i];
            }
            /* Unknown options are ignored, as upstream does. */
        } else {
            services[services_count++] = argv[i];
        }
    }

    if (show_help) {
        print_help();
        free(services);
        return 1;
    }

    if (services_count == 0 && !use_environ) {
        fprintf(stderr, "dinit-monitor: specify at least one service name\n");
        free(services);
        return 1;
    }

    if (command_str == nullptr) {
        fprintf(stderr, "dinit-monitor: command must specified\n");
        free(services);
        return 1;
    }

    stringview_t *command_parts = nullptr;
    size_t command_part_count = split_command(command_str, &command_parts);
    if (command_part_count == 0) {
        fprintf(stderr, "dinit-monitor: specified command is empty\n");
        free(command_parts);
        free(services);
        return 1;
    }

    /* Ignore SIGPIPE, install a SIGCHLD handler (masked, so waited-on children do not race). */
    sigset_t signal_mask;
    sigprocmask(SIG_SETMASK, nullptr, &signal_mask);
    sigaddset(&signal_mask, SIGCHLD);
    sigprocmask(SIG_SETMASK, &signal_mask, nullptr);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, sigchld_handler);

    /* Locate the control socket. */
    char *socket_path_alloc = nullptr;
    const char *control_socket_path;
    if (control_socket_str != nullptr) {
        control_socket_path = control_socket_str;
    } else {
        socket_path_alloc = get_default_socket_path(user_dinit);
        control_socket_path = socket_path_alloc;
        if (control_socket_path == nullptr) {
            fprintf(stderr, "dinit-monitor: cannot locate user home directory (set XDG_RUNTIME_DIR, "
                    "HOME, check /etc/passwd file, or specify socket path via -p)\n");
            free(command_parts);
            free(services);
            return 1;
        }
    }

    int socknum = socket(AF_UNIX, SOCK_STREAM, 0);
    if (socknum == -1) {
        fprintf(stderr, "dinit-monitor: opening socket: %s\n", strerror(errno));
        free(socket_path_alloc);
        free(command_parts);
        free(services);
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(control_socket_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "dinit-monitor: socket path too long\n");
        close(socknum);
        free(socket_path_alloc);
        free(command_parts);
        free(services);
        return 1;
    }
    strcpy(addr.sun_path, control_socket_path);

    if (connect(socknum, (struct sockaddr *)&addr,
            (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(control_socket_path) + 1)) == -1) {
        fprintf(stderr, "dinit-monitor: connecting to socket %s: %s\n",
                control_socket_path, strerror(errno));
        close(socknum);
        free(socket_path_alloc);
        free(command_parts);
        free(services);
        return 1;
    }

    cpbuffer_t rbuffer;
    if (!cpbuffer_init(&rbuffer, CPBUFFER_SIZE)) {
        fprintf(stderr, "dinit-monitor: out of memory\n");
        close(socknum);
        free(socket_path_alloc);
        free(command_parts);
        free(services);
        return 1;
    }

    uint16_t proto_version = check_protocol_version(1, 7, &rbuffer, socknum);

    handle_map_t service_map;
    handle_map_init(&service_map);
    service_init_state_list_t init_states;
    sis_list_init(&init_states);
    dinit_hashset_t environ_set;
    dinit_hashset_init(&environ_set);
    /* Declared up here so every early exit below can go through `finished`, which frees it. */
    ha_string_t enval;
    ha_string_init(&enval);

    /* Load services (or collect environment variable names). */
    for (size_t si = 0; si < services_count; si++) {
        const char *service_name = services[si];

        if (use_environ) {
            char *dup = strdup(service_name);
            if (dup == nullptr) {
                fprintf(stderr, "dinit-monitor: out of memory\n");
                rc = 1;
                goto finished;
            }
            if (!dinit_hashset_insert(&environ_set, dup)) {
                free(dup);
            }
            continue;
        }

        dinit_handle_t handle;
        service_state_t state;
        if (!load_service(socknum, &rbuffer, service_name, &handle, &state)) {
            fprintf(stderr, "dinit-monitor: cannot load service: %s\n", service_name);
            rc = 1;
            goto finished;
        }
        handle_map_insert(&service_map, handle, service_name);
        sis_list_add(&init_states, service_name, state);
    }

    if (use_environ) {
        request_environ(socknum, &rbuffer, proto_version);
        if (issue_init) {
            size_t envsz = get_allenv(socknum, &rbuffer);
            while (envsz > 0) {
                bool issued = false;
                envsz = read_var_and_issue(socknum, &rbuffer, envsz, &environ_set, &enval,
                        command_parts, command_part_count, &issued, str_set, str_unset);
                if (issued && exit_after) {
                    goto finished;
                }
            }
        }
    } else if (issue_init) {
        for (size_t si = 0; si < init_states.count; si++) {
            service_init_state_t *st = &init_states.entries[si];
            if (st->state == SS_STARTED) {
                issue_command(st->name, nullptr, str_started, command_parts, command_part_count);
                if (exit_after) goto finished;
            } else if (st->state == SS_STOPPED) {
                issue_command(st->name, nullptr, str_stopped, command_parts, command_part_count);
                if (exit_after) goto finished;
            }
        }
    }

    /* Watch information packets and run the notification command. */
    {
        int r = cpbuffer_fill_to(&rbuffer, socknum, 2);
        while (r > 0) {
            unsigned char pkt_type = (unsigned char)cpbuffer_get_char(&rbuffer, 0);
            if (pkt_type < 100) {
                fprintf(stderr, "dinit-monitor: protocol error\n");
                rc = 1;
                goto finished;
            }

            int pktlen = (unsigned char)cpbuffer_get_char(&rbuffer, 1);
            if (pktlen < 2) {
                fprintf(stderr, "dinit-monitor: protocol error\n");
                rc = 1;
                goto finished;
            }
            fill_buffer_to(&rbuffer, socknum, (unsigned)pktlen);

            if (use_environ && pkt_type == CP_INFO_ENVEVENT) {
                dinit_envvar_len_t envln = 0;
                /* layout: type(1) len(1) overridden(1) envlen(sizeof) data... */
                if (pktlen < 3 + (int)sizeof(envln)) {
                    fprintf(stderr, "dinit-monitor: protocol error\n");
                    rc = 1;
                    goto finished;
                }
                cpbuffer_extract(&rbuffer, &envln, 3, sizeof(envln));
                cpbuffer_consume(&rbuffer, (unsigned)pktlen);

                bool issued = false;
                read_var_and_issue(socknum, &rbuffer, (size_t)envln, &environ_set, &enval,
                        command_parts, command_part_count, &issued, str_set, str_unset);
                if (issued && exit_after) goto finished;
            } else if (!use_environ && pkt_type == CP_INFO_SERVICEEVENT) {
                if (pktlen < 3 + (int)sizeof(dinit_handle_t)) {
                    fprintf(stderr, "dinit-monitor: protocol error\n");
                    rc = 1;
                    goto finished;
                }
                dinit_handle_t ev_handle;
                cpbuffer_extract(&rbuffer, &ev_handle, 2, sizeof(ev_handle));
                char ev_raw = cpbuffer_get_char(&rbuffer, 2 + (int)sizeof(ev_handle));
                cpbuffer_consume(&rbuffer, (unsigned)pktlen);

                const char *service_name = handle_map_lookup(&service_map, ev_handle);
                const char *event_str = nullptr;
                service_event_t event = (service_event_t)ev_raw;
                if (event == SEVT_STARTED) {
                    event_str = str_started;
                } else if (event == SEVT_STOPPED) {
                    event_str = str_stopped;
                } else if (event == SEVT_FAILEDSTART) {
                    event_str = str_failed;
                }

                if (event_str != nullptr) {
                    issue_command(service_name, nullptr, event_str, command_parts, command_part_count);
                    if (exit_after) goto finished;
                }
            } else {
                /* Not interesting (e.g. the v5 status variant): drop it. */
                cpbuffer_consume(&rbuffer, (unsigned)pktlen);
            }

            r = cpbuffer_fill_to(&rbuffer, socknum, 2);
        }

        if (r == -1) {
            perror("dinit-monitor: read");
        } else {
            fprintf(stderr, "dinit-monitor: connection closed by server\n");
        }
        rc = 1;
        goto finished;
    }

finished:
    ha_string_free(&enval);
    handle_map_free(&service_map);
    sis_list_free(&init_states);
    dinit_hashset_free(&environ_set);
    cpbuffer_free(&rbuffer);
    close(socknum);
    free(socket_path_alloc);
    free(command_parts);
    free(services);
    return rc;
}