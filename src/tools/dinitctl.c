#define CPBUFFER_SIZE 4096
/* dinitctl.c: utility to control the Dinit daemon.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 *
 * Errors are reported as error codes, and the dynamic containers are the dinit_vector,
 * ha_string and cpbuffer helpers defined below.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <pwd.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>

#include <mconfig.h>
#include <control/control-cmds.h>
#include <control/control.h>
#include <control/control-datatypes.h>
#include <control/dinit-client.h>
#include <core/c23_ext.h>
#include <core/cpbuffer.h>
#include <core/dinit-util.h>
#include <core/dinit-iostream.h>
#include <core/file-input-stack.h>
#include <service/load-service.h>
#include <service/service-constants.h>
#include <env/dinit-env.h>
#include <daemon/options-processing.h>

/* Entry point of this tool (defined far below; nothing includes a header for it). */
int dinitctl_main(int argc, char **argv);


#define DINIT_CHECK_APPNAME "dinit-check"
#define DINITCTL_APPNAME "dinitctl"

typedef dinit_handle_t handle_t;
typedef dinit_envvar_len_t envvar_len_t;
typedef dinit_sig_num_t sig_num_t;

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))


typedef struct observed_states {
    bool started, stopped, failed_start;
    stopped_reason_t stop_reason;
    uint16_t launch_stage;
    int exit_status, exit_si_code, exit_si_status;
} observed_states_t;
static inline void observed_states_init(observed_states_t *o)
{
    o->started = o->stopped = o->failed_start = false;
    o->stop_reason = SRD_NORMAL;
    o->launch_stage = 0;
    o->exit_status = o->exit_si_code = o->exit_si_status = 0;
}

/* The requests built here are a command byte, sometimes a flags or type byte, and at most two
 * handles: six bytes. The buffer has room for more than twice that, so appending cannot fail,
 * and the assertion (compiled out under NDEBUG, like the other invariant checks in this file)
 * says so instead of handing every caller a bool nobody can use. */
typedef struct membuf { char data[16]; size_t len; } membuf_t;
static inline void mb_init(membuf_t *m) { m->len = 0; }
static inline void mb_append_data(membuf_t *m, const void *src, size_t n)
{
    assert(m->len + n <= sizeof(m->data));
    memcpy(m->data + m->len, src, n);
    m->len += n;
}
static inline void mb_append_char(membuf_t *m, char c) { mb_append_data(m, &c, 1); }
static inline void mb_append_handle(membuf_t *m, handle_t v) { mb_append_data(m, &v, sizeof(v)); }


/* The status buffer sizes are protocol constants shared with the daemon; they are defined once
 * in control/control.h (which this file includes) so the two sides cannot drift apart. */

static inline void stream_ha_string(FILE *s, ha_string_t *hs)
{
    if (hs->str_len != 0) fwrite(hs->str_data, 1, hs->str_len, s);
}



typedef enum ctl_cmd {
    CTL_CMD_NONE,
    CTL_CMD_START_SERVICE,
    CTL_CMD_WAKE_SERVICE,
    CTL_CMD_STOP_SERVICE,
    CTL_CMD_RESTART_SERVICE,
    CTL_CMD_RELEASE_SERVICE,
    CTL_CMD_UNPIN_SERVICE,
    CTL_CMD_UNLOAD_SERVICE,
    CTL_CMD_RELOAD_SERVICE,
    CTL_CMD_LIST_SERVICES,
    CTL_CMD_SERVICE_STATUS,
    CTL_CMD_SHUTDOWN,
    CTL_CMD_ADD_DEPENDENCY,
    CTL_CMD_RM_DEPENDENCY,
    CTL_CMD_ENABLE_SERVICE,
    CTL_CMD_DISABLE_SERVICE,
    CTL_CMD_SETENV,
    CTL_CMD_UNSETENV,
    CTL_CMD_SET_TRIGGER,
    CTL_CMD_UNSET_TRIGGER,
    CTL_CMD_CAT_LOG,
    CTL_CMD_SIG_SEND,
    CTL_CMD_SIG_LIST,
    CTL_CMD_IS_STARTED,
    CTL_CMD_IS_FAILED,
} ctl_cmd;

struct dinit_conn { int fd; cpbuffer_t buffer; uint16_t protocol_version; };
typedef struct dinit_conn dinit_conn_t;

/* The connection lives for the whole of dinitctl_main and every command path leaves through a
 * plain `return`, so the buffer is released by scope cleanup rather than by a free before each
 * of the ~30 returns. Without this, every invocation of the tool reports a 4 KiB leak, which
 * also poisons the output comparisons of the shell test suites that run it. */
c23_always_inline void dinit_conn_cleanup(void *p)
{
    cpbuffer_free(&((dinit_conn_t *)p)->buffer);
}
#define _cleanup_dinit_conn_ c23_cleanup(dinit_conn_cleanup) c23_unused

static bool write_all_x(int fd, const void *buf, size_t count);

/* cpbuffer's offset/length parameters are 'unsigned' while most lengths computed here are
 * 'size_t'. Convert at these two choke points, with the bound made explicit, instead of
 * casting at every one of the ~20 call sites. Control-protocol packets are bounded by the
 * 16-bit length field, so the assertion cannot fire for well-formed traffic. */
static inline void rbuf_consume(cpbuffer_t *rbuf, size_t amount)
{
    assert(amount <= UINT_MAX);
    cpbuffer_consume(rbuf, (unsigned)amount);
}

static inline char rbuf_char(const cpbuffer_t *rbuf, size_t idx)
{
    assert(idx <= (size_t)INT_MAX);
    return cpbuffer_get_char(rbuf, (int)idx);
}
static bool fill_buffer_to(cpbuffer_t *buf, int fd, size_t rlength);
static bool fill_some(cpbuffer_t *buf, int fd);
static bool wait_for_reply(cpbuffer_t *rbuffer, int fd);
static bool wait_for_reply_with_states(cpbuffer_t *rbuffer, int fd, handle_t handle, observed_states_t *seen);
static void require_reply(cpbuffer_t *rbuffer, int fd);
static void require_reply_with_states(cpbuffer_t *rbuffer, int fd, handle_t handle, observed_states_t *seen);
static bool wait_for_info(cpbuffer_t *rbuffer, int fd);
static uint16_t check_protocol_version(int minversion, int maxversion, cpbuffer_t *rbuffer, int fd);
static char *get_daemon_cwd(int socknum, cpbuffer_t *rbuffer);
static char *get_service_description_dir(int socknum, cpbuffer_t *rbuffer, handle_t service_handle);
static bool get_remote_env(int csfd, cpbuffer_t *rbuffer, environment_t *menv);

/* Protocol versions this client accepts from the daemon. */
#define MIN_CP_VERSION 1
#define MAX_CP_VERSION 7

static int start_stop_service(dinit_conn_t *, const char *service_name, ctl_cmd command,
        bool do_pin, bool do_force, bool wait_for_service, bool ignore_unstarted, bool verbose);
static int unpin_service(dinit_conn_t *, const char *service_name, bool verbose);
static int unload_service(dinit_conn_t *, const char *service_name, bool verbose);
static int reload_service(dinit_conn_t *, const char *service_name, bool verbose);
static int list_services(dinit_conn_t *, uint16_t proto_version);
static int service_status(dinit_conn_t *, const char *service_name, ctl_cmd command,
        uint16_t proto_version, bool verbose);
static int shutdown_dinit(dinit_conn_t *, bool verbose);
static int add_remove_dependency(dinit_conn_t *, bool add, const char *service_from,
        const char *service_to, dependency_type_t dep_type, bool verbose);
static int enable_disable_service(dinit_conn_t *, service_dir_opt_t *service_dir_opts,
        const char *from, const char *to, bool enable, const char *environment_file, bool verbose);
static int do_setenv(dinit_conn_t *, dinit_vector_t *env_names, bool unset);
static int trigger_service(dinit_conn_t *, const char *service_name, bool trigger_value);
static int cat_service_log(dinit_conn_t *, const char *service_name, bool do_clear);
static int signal_send(dinit_conn_t *, const char *service_name, sig_num_t sig_num);
static int signal_list(void);

/* helpers: */
static const char *strip_service_arg(const char *service_name);


static void dvec_free_cleanup(dinit_vector_t *v)
{
    dvec_free(v);
}
#define _cleanup_dvec_ c23_cleanup(dvec_free_cleanup) __attribute__((unused))

int dinitctl_main(int argc, char **argv)
{
    /* general options */
    bool cmdline_error = false;
    bool show_help = argc < 2;   /* no arguments: show help */
    /* Points straight at the argv string: argv outlives every use, so a heap copy only
     * created exit paths that forgot to free it. */
    const char *control_socket_arg = nullptr;
    const char *control_socket_path = nullptr;
    _cleanup_free_ char *owned_socket_path = nullptr;
    bool verbose = true;
    bool user_dinit = (getuid() != 0);   /* talk to the user daemon */
    _cleanup_service_dir_opt_ service_dir_opt_t service_dir_opts;
    service_dir_opt_init(&service_dir_opts);
    bool offline = false;
    const char *env_file = nullptr;

    /* general command options */
    ctl_cmd command = CTL_CMD_NONE;
    _cleanup_dvec_ dinit_vector_t cmd_args;
    /* etype=const char * */
    dvec_init(&cmd_args, sizeof(const char *));

    /* specific command options */
    const char *service_name = nullptr;
    const char *to_service_name = nullptr;
    dependency_type_t dep_type = DT_AFTER;   /* set on every path that uses it */
    bool dep_type_set = false;
    bool catlog_clear = false;
    bool wait_for_service = true;
    bool do_pin = false;
    bool do_force = false;
    bool ignore_unstarted = false;
    bool use_passed_cfd = false;
    bool show_siglist = false;
    /* The signal name is only ever remembered from argv and never modified, and argv outlives
     * this function, so a borrowed pointer avoids owning (and leaking, across the early
     * returns) a copy. */
    const char *sigstr = nullptr;
    sig_num_t sig_num = -1;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--help") == 0) {
                show_help = true;
                break;
            }
            else if (strcmp(argv[i], "--version") == 0) {
                fputs("Dinit version ", stdout);
                fputs(DINIT_VERSION, stdout);
                fputs(".\n", stdout);

                return 0;
            }
            else if (strcmp(argv[i], "--no-wait") == 0) {
                wait_for_service = false;
            }
            else if (strcmp(argv[i], "--ignore-unstarted") == 0) {
                ignore_unstarted = true;
            }
            else if (strcmp(argv[i], "--quiet") == 0) {
                verbose = false;
            }
            else if (strcmp(argv[i], "--system") == 0 || strcmp(argv[i], "-s") == 0) {
                user_dinit = false;
            }
            else if (strcmp(argv[i], "--user") == 0 || strcmp(argv[i], "-u") == 0) {
                user_dinit = true;
            }
            else if (strcmp(argv[i], "--pin") == 0) {
                do_pin = true;
            }
            else if (strcmp(argv[i], "--socket-path") == 0 || strcmp(argv[i], "-p") == 0) {
                ++i;
                if (i == argc || argv[i][0] == '\0') {
                    fputs(DINITCTL_APPNAME ": --socket-path/-p should be followed by socket path\n", stderr);

                    return 1;
                }
                control_socket_arg = argv[i];
            }
            else if (strcmp(argv[i], "--use-passed-cfd") == 0) {
                use_passed_cfd = true;
            }
            else if (strcmp(argv[i], "--from") == 0) {
                if (command == CTL_CMD_ENABLE_SERVICE || command == CTL_CMD_DISABLE_SERVICE) {
                    ++i;
                    if (i == argc || argv[i][0] == '\0') {
                        fputs(DINITCTL_APPNAME ": --from should be followed by a service name\n", stderr);

                        return 1;
                    }
                    service_name = argv[i];
                }
                else {
                    cmdline_error = true;
                    break;
                }
            }
            else if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) {
                if (command == CTL_CMD_STOP_SERVICE || command == CTL_CMD_RESTART_SERVICE) {
                    do_force = true;
                }
                else {
                    cmdline_error = true;
                    break;
                }
            }
            else if (strcmp(argv[i], "--clear") == 0) {
                if (command == CTL_CMD_CAT_LOG) {
                    catlog_clear = true;
                }
                else {
                    cmdline_error = true;
                    break;
                }
            }
            else if (strcmp(argv[i], "--list") == 0 || strcmp(argv[i], "-l") == 0) {
                if (command == CTL_CMD_SIG_SEND) {
                    show_siglist = true;
                }
                else {
                    cmdline_error = true;
                    break;
                }
            }
            else if (strcmp(argv[i], "--services-dir") == 0 || strcmp(argv[i], "-d") == 0) {
                if (++i < argc && argv[i][0] != '\0') {
                    service_dir_opt_add_specified_service_dir(&service_dir_opts, argv[i]);
                }
                else {
                    fputs(DINITCTL_APPNAME ": '--services-dir' (-d) requires an argument\n", stderr);

                    return 1;
                }
            }
            else if (strcmp(argv[i], "--offline") == 0 || strcmp(argv[i], "-o") == 0) {
                offline = true;
            }
            else {
                fputs(DINITCTL_APPNAME ": unrecognized/invalid option: ", stderr);
                fputs(argv[i], stderr);
                fputs(" (use --help for help)\n", stderr);

                return 1;
            }
        }
        else if (command == CTL_CMD_NONE) {
            if (strcmp(argv[i], "start") == 0) {
                command = CTL_CMD_START_SERVICE; 
            }
            else if (strcmp(argv[i], "wake") == 0) {
                command = CTL_CMD_WAKE_SERVICE;
            }
            else if (strcmp(argv[i], "stop") == 0) {
                command = CTL_CMD_STOP_SERVICE;
            }
            else if (strcmp(argv[i], "restart") == 0) {
                command = CTL_CMD_RESTART_SERVICE;
            }
            else if (strcmp(argv[i], "release") == 0) {
                command = CTL_CMD_RELEASE_SERVICE;
            }
            else if (strcmp(argv[i], "unpin") == 0) {
                command = CTL_CMD_UNPIN_SERVICE;
            }
            else if (strcmp(argv[i], "unload") == 0) {
                command = CTL_CMD_UNLOAD_SERVICE;
            }
            else if (strcmp(argv[i], "reload") == 0) {
                command = CTL_CMD_RELOAD_SERVICE;
            }
            else if (strcmp(argv[i], "list") == 0) {
                command = CTL_CMD_LIST_SERVICES;
            }
            else if (strcmp(argv[i], "status") == 0) {
                command = CTL_CMD_SERVICE_STATUS;
            }
            else if (strcmp(argv[i], "is-started") == 0) {
                command = CTL_CMD_IS_STARTED;
            }
            else if (strcmp(argv[i], "is-failed") == 0) {
                command = CTL_CMD_IS_FAILED;
            }
            else if (strcmp(argv[i], "shutdown") == 0) {
                command = CTL_CMD_SHUTDOWN;
            }
            else if (strcmp(argv[i], "add-dep") == 0) {
                command = CTL_CMD_ADD_DEPENDENCY;
            }
            else if (strcmp(argv[i], "rm-dep") == 0) {
                command = CTL_CMD_RM_DEPENDENCY;
            }
            else if (strcmp(argv[i], "enable") == 0) {
                command = CTL_CMD_ENABLE_SERVICE;
            }
            else if (strcmp(argv[i], "disable") == 0) {
                command = CTL_CMD_DISABLE_SERVICE;
            }
            else if (strcmp(argv[i], "setenv") == 0) {
                command = CTL_CMD_SETENV;
            }
            else if (strcmp(argv[i], "unsetenv") == 0) {
                command = CTL_CMD_UNSETENV;
            }
            else if (strcmp(argv[i], "trigger") == 0) {
                command = CTL_CMD_SET_TRIGGER;
            }
            else if (strcmp(argv[i], "untrigger") == 0) {
                command = CTL_CMD_UNSET_TRIGGER;
            }
            else if (strcmp(argv[i], "catlog") == 0) {
                command = CTL_CMD_CAT_LOG;
            }
            else if (strcmp(argv[i], "signal") == 0) {
                command = CTL_CMD_SIG_SEND;
            }
            else {
                fputs(DINITCTL_APPNAME ": unrecognized command: ", stderr);
                fputs(argv[i], stderr);
                fputs(" (use --help for help)\n", stderr);

                return 1;
            }
        }
        else {
            /* service name / other non-option */
            if (argv[i][0] == '\0') {
                fputs(DINITCTL_APPNAME ": Invalid empty argument\n", stderr);

                return 1;
            }
            if (command == CTL_CMD_ADD_DEPENDENCY || command == CTL_CMD_RM_DEPENDENCY) {
                if (!dep_type_set) {
                    if (strcmp(argv[i], "need") == 0 || strcmp(argv[i], "regular") == 0) {
                        dep_type = DT_REGULAR;
                    }
                    else if (strcmp(argv[i], "milestone") == 0) {
                        dep_type = DT_MILESTONE;
                    }
                    else if (strcmp(argv[i], "waits-for") == 0) {
                        dep_type = DT_WAITS_FOR;
                    }
                    else {
                        cmdline_error = true;
                        break;
                    }
                    dep_type_set = true;
                }
                else if (service_name == nullptr) {
                    service_name = argv[i];
                }
                else if (to_service_name == nullptr) {
                    to_service_name = argv[i];
                }
                else {
                    cmdline_error = true;
                    break;
                }
            }
            else if (command == CTL_CMD_ENABLE_SERVICE || command == CTL_CMD_DISABLE_SERVICE) {
                if (to_service_name != nullptr) {
                    cmdline_error = true;
                    break;
                }
                to_service_name = argv[i];
            }
            else if (command == CTL_CMD_SIG_SEND) {
                if (!show_siglist) {
                    if (sigstr == nullptr) {
                        sigstr = argv[i];
                    }
                    else if (service_name == nullptr) {
                        service_name = argv[i];
                    }
                    else {
                        cmdline_error = true;
                    }
                }
                else {
                    cmdline_error = true;
                }
            }
            else {
                void **slot = (void **)dvec_push_back(&cmd_args);
                if (slot == nullptr) {
                    fputs(DINITCTL_APPNAME ": out of memory\n", stderr);
                    return 1;
                }
                *slot = argv[i];
            }
        }
    }
    
    /* Command-specific validation follows. */

    if (command == CTL_CMD_NONE && !show_help) {
        cmdline_error = true;
    }
    else if (command == CTL_CMD_ENABLE_SERVICE || command == CTL_CMD_DISABLE_SERVICE) {
        cmdline_error |= (to_service_name == nullptr);
    }
    else if (command == CTL_CMD_SETENV || command == CTL_CMD_UNSETENV) {
        if (cmd_args.count == 0) {
            cmdline_error = true;
        }
    }
    else if (command == CTL_CMD_SIG_SEND) {
        if (show_siglist) {
            if (sigstr == nullptr) {
                command = CTL_CMD_SIG_LIST;
            }
            else {
                cmdline_error = true;
            }
        }
        else {
            if (sigstr == nullptr) {
                fputs(DINITCTL_APPNAME ": signal number/name must be specified\n", stderr);

                return 1;
            }
            if (service_name == nullptr) {
                fputs(DINITCTL_APPNAME ": service name must be specified\n", stderr);

                return 1;
            }
            sig_num = signal_name_to_number(sigstr);
            if (sig_num <= 0) {
                char *pos;
                sig_num = (int)strtol(sigstr, &pos, 10);
                if (strlen(sigstr) != (size_t)(pos - sigstr)) {
                    fputs(DINITCTL_APPNAME ": '", stderr);
                    fputs(sigstr, stderr);
                    fputs("' is not a valid signal name/number", stderr);
                    fputc('\n', stderr); fflush(stderr);
                    return 1;
                }
            }
        }
    }
    else {
        bool no_service_cmd = (command == CTL_CMD_LIST_SERVICES
                              || command == CTL_CMD_SHUTDOWN
                              || command == CTL_CMD_SIG_LIST);
        if (no_service_cmd) {
            if (!(cmd_args.count == 0)) {
                cmdline_error = true;
            }
        }
        else {
            if (command == CTL_CMD_ADD_DEPENDENCY || command == CTL_CMD_RM_DEPENDENCY) {
                if (!dep_type_set || service_name == nullptr || to_service_name == nullptr) {
                    cmdline_error = true;
                }
            }
            else if (cmd_args.count == 0) {
                cmdline_error = true;
            }
            else {
                if (cmd_args.count > 1) {
                    cmdline_error = true;
                }
                service_name = (*(void * *)dvec_get(&cmd_args, 0));
            }
        }
    }

    if (show_help) {
        fputs(DINITCTL_APPNAME ":   control Dinit services\n"
          "\n"
          "Usage:\n"
          "    " DINITCTL_APPNAME " [options] status <service-name>\n"
          "    " DINITCTL_APPNAME " [options] is-started <service-name>\n"
          "    " DINITCTL_APPNAME " [options] is-failed <service-name>\n"
          "    " DINITCTL_APPNAME " [options] start [options] <service-name>\n"
          "    " DINITCTL_APPNAME " [options] stop [options] <service-name>\n"
          "    " DINITCTL_APPNAME " [options] restart [options] <service-name>\n"
          "    " DINITCTL_APPNAME " [options] wake [options] <service-name>\n"
          "    " DINITCTL_APPNAME " [options] release [options] <service-name>\n"
          "    " DINITCTL_APPNAME " [options] unpin <service-name>\n"
          "    " DINITCTL_APPNAME " [options] unload <service-name>\n"
          "    " DINITCTL_APPNAME " [options] reload <service-name>\n"
          "    " DINITCTL_APPNAME " [options] list\n"
          "    " DINITCTL_APPNAME " [options] shutdown\n"
          "    " DINITCTL_APPNAME " [options] add-dep <type> <from-service> <to-service>\n"
          "    " DINITCTL_APPNAME " [options] rm-dep <type> <from-service> <to-service>\n"
          "    " DINITCTL_APPNAME " [options] enable [--from <from-service>] <to-service>\n"
          "    " DINITCTL_APPNAME " [options] disable [--from <from-service>] <to-service>\n"
          "    " DINITCTL_APPNAME " [options] trigger <service-name>\n"
          "    " DINITCTL_APPNAME " [options] untrigger <service-name>\n"
          "    " DINITCTL_APPNAME " [options] setenv [name[=value] ...]\n"
          "    " DINITCTL_APPNAME " [options] unsetenv [name ...]\n"
          "    " DINITCTL_APPNAME " [options] catlog <service-name>\n"
          "    " DINITCTL_APPNAME " [options] signal <signal> <service-name>\n"
          "\n"
          "Note: An activated service continues running when its dependents stop.\n"
          "\n"
          "General options:\n"
          "  --help           : show this help\n"
          "  -s, --system     : control system daemon (default if run as root)\n"
          "  -u, --user       : control user daemon\n"
          "  --quiet          : suppress output (except errors)\n"
          "  --socket-path <path>, -p <path>\n"
          "                   : specify socket for communication with daemon\n"
          "  --use-passed-cfd : use the socket file descriptor identified by the DINIT_CS_FD\n"
          "                     environment variable to communicate with the dinit daemon\n"
          "  -o, --offline    : do not contact running dinit daemon\n"
          "  -d, --services-dir <dir>\n"
          "                   : specify directory for service definitions (offline mode)\n"
          "\n"
          "Command options:\n"
          "  --no-wait        : don't wait for service startup/shutdown to complete\n"
          "  --pin            : pin the service in the requested state\n"
          "  --force          : force stop even if dependents will be affected\n"
          "  -l, --list       : (signal) list supported signals\n", stdout);

        return 0;
    }

    if (cmdline_error) {
        fputs(DINITCTL_APPNAME ": Invalid command line.\n"
                "Try '" DINITCTL_APPNAME " --help' for more information.\n", stderr);

        return 1;
    }
    
    if (command == CTL_CMD_SIG_LIST) {
        return signal_list();
    }

    _cleanup_dinit_conn_ dinit_conn_t dinit_conn_storage = {0};
    dinit_conn_t *dinit_conn = &dinit_conn_storage;

    /* Service directories: the explicit '--services-dir' list when given, otherwise the
     * built-in user (or system) search path. enable/disable needs them in both modes: online
     * it reads the description file from disk even though it also talks to the daemon. */
    if (!service_dir_opt_build_paths(&service_dir_opts, !user_dinit)) {
        fputs(DINITCTL_APPNAME ": out of memory\n", stderr);
        return 1;
    }

    if (offline) {
        if (command != CTL_CMD_ENABLE_SERVICE && command != CTL_CMD_DISABLE_SERVICE) {
            fputs(DINITCTL_APPNAME ": offline mode (--offline/-o) not supported for this command\n", stderr);

            return 1;
        }

        if (env_file == nullptr && !user_dinit) {
            env_file = "/etc/dinit/environment";
        }

        if (command == CTL_CMD_ENABLE_SERVICE || command == CTL_CMD_DISABLE_SERVICE) {
            /* No connection: --offline only edits the waits-for.d directory. */
            return enable_disable_service(nullptr, &service_dir_opts, service_name, to_service_name,
                    command == CTL_CMD_ENABLE_SERVICE, env_file, verbose);
        }
    }

    /* Now establish the control connection and run the request. */

    signal(SIGPIPE, SIG_IGN);
    
    int socknum = -1;

    if (use_passed_cfd) {
        socknum = dinit_client_passed_cfd();
        if (socknum == -1) {
            use_passed_cfd = false;
        }
    }

    bool user_specified_cs_path = false;

    if (!use_passed_cfd) {
        /* Locate control socket */
        if (control_socket_arg != nullptr) {
            control_socket_path = control_socket_arg;
            user_specified_cs_path = true;
        }
        else {
            owned_socket_path = get_default_socket_path(user_dinit);
            control_socket_path = owned_socket_path;
            if (control_socket_path == nullptr) {
                fputs(DINITCTL_APPNAME ": cannot determine control socket directory (set "
                        "XDG_RUNTIME_DIR or HOME, check /etc/passwd file, or specify socket path "
                        "via -p)\n", stderr);

                return 1;
            }
        }
    }
    
    if (!use_passed_cfd) {
        socknum = dinit_client_connect(control_socket_path);
        if (socknum < 0) {
            int conn_errno = errno;
            fputs(DINITCTL_APPNAME ": connecting to socket: ", stderr);
            fputs(control_socket_path, stderr);
            fputs(": ", stderr);
            fputs(strerror(conn_errno), stderr);
            fputs("\n", stderr);
            if (user_dinit && conn_errno == ENOENT && !user_specified_cs_path) {
                /* Common enough that users don't realise they need a user instance
                 * running in order to control it, so elaborate a little. */
                fputs(DINITCTL_APPNAME ": perhaps no user instance is running?\n", stderr);
            }
            return 1;
        }
        /* The path is no longer needed once connected; releasing it here keeps every later
         * exit out of the picture instead of adding a free to each one. */
        if (!user_specified_cs_path) {
            free(owned_socket_path);
            owned_socket_path = nullptr;
            control_socket_path = nullptr;
        }
    }

    if (socknum < 0) {
        fputs(DINITCTL_APPNAME ": no control socket descriptor (DINIT_CS_FD)\n", stderr);
        return 1;
    }

    dinit_conn->fd = socknum;
    if (!cpbuffer_init(&dinit_conn->buffer, CPBUFFER_SIZE)) {
        fputs(DINITCTL_APPNAME ": out of memory\n", stderr);
        return 1;
    }

    /* Start by querying protocol version. DINITCTL_CP_VERSION_MAX lowers our ceiling so the
     * daemon negotiates an older protocol; it exists so the tests can exercise the pre-v7
     * code paths against a current daemon (they are otherwise unreachable). */
    int max_cp_version = MAX_CP_VERSION;
    const char *forced_max = getenv("DINITCTL_CP_VERSION_MAX");
    if (forced_max != nullptr) {
        char *endp = nullptr;
        long v = strtol(forced_max, &endp, 10);
        if (endp != forced_max && *endp == '\0' && v >= MIN_CP_VERSION && v <= MAX_CP_VERSION) {
            max_cp_version = (int)v;
        }
    }
    uint16_t daemon_protocol_ver = check_protocol_version(MIN_CP_VERSION, max_cp_version,
            &dinit_conn->buffer, dinit_conn->fd);
    if (daemon_protocol_ver > max_cp_version) {
        /* The client cannot negotiate *down* (the protocol only reports the daemon's
         * version), so this is a pretence: talk to the daemon with older commands. Our
         * daemon still accepts them; this is only how the pre-v7 branches get tested. */
        daemon_protocol_ver = (uint16_t)max_cp_version;
    }
    dinit_conn->protocol_version = daemon_protocol_ver;

    if (command == CTL_CMD_UNPIN_SERVICE) {
        return unpin_service(dinit_conn, service_name, verbose);
    }
    else if (command == CTL_CMD_UNLOAD_SERVICE) {
        return unload_service(dinit_conn, service_name, verbose);
    }
    else if (command == CTL_CMD_RELOAD_SERVICE) {
        return reload_service(dinit_conn, service_name, verbose);
    }
    else if (command == CTL_CMD_LIST_SERVICES) {
        return list_services(dinit_conn, daemon_protocol_ver);
    }
    else if (command == CTL_CMD_SERVICE_STATUS || command == CTL_CMD_IS_STARTED
            || command == CTL_CMD_IS_FAILED) {
        return service_status(dinit_conn, service_name, command, daemon_protocol_ver, verbose);
    }
    else if (command == CTL_CMD_SHUTDOWN) {
        return shutdown_dinit(dinit_conn, verbose);
    }
    else if (command == CTL_CMD_ADD_DEPENDENCY || command == CTL_CMD_RM_DEPENDENCY) {
        return add_remove_dependency(dinit_conn, command == CTL_CMD_ADD_DEPENDENCY,
                service_name, to_service_name, dep_type, verbose);
    }
    else if (command == CTL_CMD_ENABLE_SERVICE || command == CTL_CMD_DISABLE_SERVICE) {
        if (daemon_protocol_ver < 3) {
            /* We need QUERYSERVICEDSCDIR */
            fputs(DINITCTL_APPNAME ": daemon too old or protocol error\n", stderr);
            return 1;
        }
        return enable_disable_service(dinit_conn, &service_dir_opts, service_name, to_service_name,
                command == CTL_CMD_ENABLE_SERVICE, env_file, verbose);
    }
    else if (command == CTL_CMD_SETENV || command == CTL_CMD_UNSETENV) {
        return do_setenv(dinit_conn, &cmd_args, command == CTL_CMD_UNSETENV);
    }
    else if (command == CTL_CMD_SET_TRIGGER || command == CTL_CMD_UNSET_TRIGGER) {
        if (daemon_protocol_ver < 2) {
            fputs(DINITCTL_APPNAME ": daemon too old or protocol error\n", stderr);
            return 1;
        }
        return trigger_service(dinit_conn, service_name, (command == CTL_CMD_SET_TRIGGER));
    }
    else if (command == CTL_CMD_CAT_LOG) {
        if (daemon_protocol_ver < 2) {
            fputs(DINITCTL_APPNAME ": daemon too old or protocol error\n", stderr);
            return 1;
        }
        return cat_service_log(dinit_conn, service_name, catlog_clear);
    }
    else if (command == CTL_CMD_SIG_SEND) {
        if (daemon_protocol_ver < 2) {
            fputs(DINITCTL_APPNAME ": daemon too old or protocol error\n", stderr);
            return 1;
        }
        return signal_send(dinit_conn, service_name, sig_num);
    }
    else {
        return start_stop_service(dinit_conn, service_name, command, do_pin, do_force,
                wait_for_service, ignore_unstarted, verbose);
    }
    
    return 1;
}

int main(int argc, char **argv)
{
    return dinitctl_main(argc, argv);
}

static const char *describe_state(bool stopped)
{
    return stopped ? "stopped" : "started";
}

static const char *describe_verb(bool stop)
{
    return stop ? "stop" : "start";
}

static const char *get_exec_stage_descr(unsigned launch_stage)
{
    if (launch_stage >= ARRAY_SIZE(exec_stage_descriptions)
        || exec_stage_descriptions[launch_stage] == nullptr) {
    return "Unknown";
    }
    else {
        return exec_stage_descriptions[launch_stage];
    }

}

/* Report why a FIND/LOAD exchange failed, except for "no such service": that one is worded by
 * the caller, because a missing description and an unloaded service are different complaints.
 * Returns 1 so callers can `return report_load_error(...)`. `write_error` stays quiet for the
 * errors that a probing caller expects to see. */
static int report_load_error(dinit_client_result_t r, bool write_error)
{
    switch (r) {
    case DINIT_CLIENT_OK:
    case DINIT_CLIENT_ERR_NOSERVICE:
        return 0;
    case DINIT_CLIENT_ERR_NAME_TOO_LONG:
        fputs(DINITCTL_APPNAME ": service name too long.\n", stderr);
        return 1;
    case DINIT_CLIENT_ERR_SERVICE_DESC:
        if (write_error) {
            fputs(DINITCTL_APPNAME ": error in service description.\n", stderr);
            fputs(DINITCTL_APPNAME ": try '" DINIT_CHECK_APPNAME " <service-name>' or check log"
                    " for more information.\n", stderr);
        }
        return 1;
    case DINIT_CLIENT_ERR_SERVICE_LOAD:
        if (write_error) {
            fputs(DINITCTL_APPNAME ": error loading service (or dependency of service).\n", stderr);
            fputs(DINITCTL_APPNAME ": try '" DINIT_CHECK_APPNAME " <service-name>' or check log"
                    " for more information.\n", stderr);
        }
        return 1;
    case DINIT_CLIENT_ERR_BADREQ:
        /* Silence here is what once hid the missing '@' support in the daemon's name check. */
        fputs(DINITCTL_APPNAME ": daemon rejected the request (bad request)\n", stderr);
        return 1;
    case DINIT_CLIENT_ERR_OOM:
        fputs(DINITCTL_APPNAME ": the daemon is out of memory\n", stderr);
        return 1;
    case DINIT_CLIENT_ERR_READ:
        fputs(DINITCTL_APPNAME ": control socket read failure or protocol error\n", stderr);
        return 1;
    case DINIT_CLIENT_ERR_WRITE:
        fputs(DINITCTL_APPNAME ": control socket write failure\n", stderr);
        return 1;
    default:
        fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);
        return 1;
    }
}

static bool load_service(dinit_conn_t *dinit_conn, const char *name, handle_t *handle,
        service_state_t *state, bool write_error)
{
    /* Load 'to' service: */
    dinit_client_result_t r = dinit_client_load_service(dinit_conn->fd, &dinit_conn->buffer,
            name, false, handle, state);
    if (r == DINIT_CLIENT_ERR_NOSERVICE) {
        if (write_error) {
            fputs(DINITCTL_APPNAME ": failed to find service description.\n", stderr);
            fputs(DINITCTL_APPNAME ": check service description file exists / service name"
                    " spelling.\n", stderr);
        }
        return false;
    }

    return report_load_error(r, write_error) == 0;
}

static char * get_service_name(dinit_conn_t *dinit_conn, handle_t handle)
{
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char) CP_CMD_QUERYSERVICENAME);
    mb_append_char(&m, (char) 0);
    mb_append_handle(&m, handle);

    write_all_x(socknum, m.data, m.len);

    require_reply(rbuffer, socknum);

    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_SERVICENAME) {
        return nullptr;
    }

    /* Byte 0 unused; bytes 1-2 hold a 16-bit name length. */
    fill_buffer_to(rbuffer, socknum, 2 + sizeof(uint16_t));
    uint16_t namesize;
    cpbuffer_extract(rbuffer, &namesize, 2, sizeof(uint16_t));
    rbuf_consume(rbuffer, 2 + sizeof(uint16_t));

    ha_string_t name;
    ha_string_init(&name);

    size_t remaining = namesize;
    while (remaining > 0) {
        if (rbuffer->length == 0) {
            if (!fill_some(rbuffer, socknum)) {
                ha_string_free(&name);
                return nullptr;
            }
        }
        size_t to_use = rbuffer->length < remaining ? rbuffer->length : remaining;
        if (!ha_string_append_parts(&name, cpbuffer_get_ptr(rbuffer, 0), to_use)) {
            ha_string_free(&name);
            return nullptr;
        }
        rbuf_consume(rbuffer, to_use);
        remaining -= to_use;
    }

    /* ha_string_cstr() hands back the literal "" when the string is empty, and every caller
     * frees what we return -- freeing a string literal aborts. Copy out unconditionally so
     * the result is always ours (or nullptr on OOM), and release the local buffer. */
    char *result = strdup(ha_string_cstr(&name));
    ha_string_free(&name);
    return result;
}

static void print_termination_details_status(int exit_status)
{
    
    if (WIFSIGNALED(exit_status)) {
        fputs("signalled - signal ", stdout);

        fprintf(stdout, "%ld", (long)(WTERMSIG(exit_status)));

    }
    else if (WIFEXITED(exit_status)) {
        fputs("exited - status ", stdout);

        fprintf(stdout, "%ld", (long)(WEXITSTATUS(exit_status)));

    }
    else {
        fputs("unknown reason", stdout);

    }
}

static void print_termination_details_siginfo(int exit_si_code, int exit_si_status)
{
    
    if (exit_si_code == CLD_KILLED) {
        fputs("signalled - signal ", stdout);

        fprintf(stdout, "%ld", (long)(exit_si_status));

    }
    else if (exit_si_code == CLD_EXITED) {
        fputs("exited - status ", stdout);

        fprintf(stdout, "%ld", (long)(exit_si_status));

    }
    else {
        fputs("unknown reason", stdout);

    }
}

/* Print reason for start failure. */
static void print_failure_details(stopped_reason_t stop_reason, uint16_t launch_stage,
        int exit_status, int exit_si_code, int exit_si_status)
{
    
    switch (stop_reason) {
        case SRD_DEPFAILED:
            fputs("Reason: a dependency of the service failed to start. "
                    "Check dinit log.\n", stdout);

            break;
        case SRD_TIMEDOUT:
            fputs("Reason: start timed out.\n", stdout);

            break;
        case SRD_EXECFAILED:
            fputs("Reason: execution of service process failed:\n", stdout);

            fputs("        Stage: ", stdout);
            fputs(get_exec_stage_descr(launch_stage), stdout);
            fputs("\n", stdout);

            fputs("        Error: ", stdout);
            fputs(strerror(exit_status), stdout);
            fputs("\n", stdout);

            break;
        case SRD_FAILED:
            fputs("Reason: service process terminated before ready: ", stdout);

            if (exit_si_code != 0 || exit_si_status != 0) {
                print_termination_details_siginfo(exit_si_code, exit_si_status);
            }
            else {
                print_termination_details_status(exit_status);
            }
            fputs("\n", stdout);

            break;
        default:
            fputs("Reason unknown/unrecognised. Check dinit log.\n", stdout);

    }
}

/* The reply packet for the event is expected to be pktlen bytes long. */
static int process_service_event(cpbuffer_t *rbuffer, unsigned pktlen, handle_t handle,
        const char *service_name, bool do_stop, bool verbose)
{
    
    /* base_pkt_size: */
    const unsigned base_pkt_size = 2 + sizeof(handle_t) + 1;
    if (pktlen < base_pkt_size) {
        return 1;
    }

    /* version 5 packets include extended status info: */
    if (rbuf_char(rbuffer, 0) == (char)CP_INFO_SERVICEEVENT5 && pktlen < (base_pkt_size + STATUS_BUFFER5_SIZE)) {
        return 1;
    }

    service_event_t completion_event;
    service_event_t cancelled_event;
    if (do_stop) {
        completion_event = SEVT_STOPPED;
        cancelled_event = SEVT_STOPCANCELLED;
    }
    else {
        completion_event = SEVT_STARTED;
        cancelled_event = SEVT_STARTCANCELLED;
    }

    handle_t ev_handle;
    cpbuffer_extract(rbuffer, (char *)&ev_handle, 2, sizeof(ev_handle));
    service_event_t event = (service_event_t)(rbuf_char(rbuffer, 2 + sizeof(ev_handle)));
    if (ev_handle == handle) {
        if (event == completion_event) {
            if (verbose) {
                fputs("Service '", stdout);
                fputs(service_name, stdout);
                fputs("' ", stdout);
                fputs(describe_state(do_stop), stdout);
                fputs(".\n", stdout);

            }
            rbuf_consume(rbuffer, pktlen);
            return 0;
        }
        else if (event == cancelled_event) {
            if (verbose) {
                fputs("Service '", stdout);
                fputs(service_name, stdout);
                fputs("' ", stdout);
                fputs(describe_verb(do_stop), stdout);
                fputs(" cancelled.\n", stdout);

            }
            rbuf_consume(rbuffer, pktlen);
            return 1;
        }
        else if (!do_stop && event == SEVT_FAILEDSTART) {
            if (verbose) {
                fputs("Service '", stdout);
                fputs(service_name, stdout);
                fputs("' failed to start.\n", stdout);

                if (pktlen >= base_pkt_size + STATUS_BUFFER_SIZE) {
                    uint16_t launch_stage;
                    cpbuffer_extract(rbuffer, (char *)&launch_stage, base_pkt_size + 4,
                                    sizeof(uint16_t));

                    stopped_reason_t stop_reason = (stopped_reason_t)(rbuf_char(rbuffer, base_pkt_size + 3));
                    int exit_status;
                    int exit_si_code = 0;
                    int exit_si_status = 0;
                    cpbuffer_extract(rbuffer, (char *)&exit_status, base_pkt_size + 6, sizeof(exit_status));
                    if (rbuf_char(rbuffer, 0) == (char)CP_INFO_SERVICEEVENT5) {
                        exit_si_code = exit_status;
                        cpbuffer_extract(rbuffer, (char *)&exit_si_status,
                                base_pkt_size + 6 + sizeof(exit_si_code), sizeof(exit_si_status));
                    }

                    print_failure_details(stop_reason, launch_stage, exit_status, exit_si_code, exit_si_status);
                }
            }
            rbuf_consume(rbuffer, pktlen);
            return 1;
        }
    }
    rbuf_consume(rbuffer, pktlen);
    return -1;
}

static int wait_service_state(dinit_conn_t *dinit_conn, handle_t handle,
        const char *service_name, bool do_stop, bool verbose)
{
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    /* Wait until service started: */
    int r = cpbuffer_fill_to(rbuffer, socknum, 2);
    while (r > 0) {
        if (rbuf_char(rbuffer, 0) >= 100) {
            unsigned pktlen = (unsigned char) rbuf_char(rbuffer, 1);
            fill_buffer_to(rbuffer, socknum, pktlen);

            if ((CP_INFO_SERVICEEVENT == (cp_info_t)rbuf_char(rbuffer, 0) || CP_INFO_SERVICEEVENT5 == (cp_info_t)rbuf_char(rbuffer, 0))) {
                int ret = process_service_event(rbuffer, pktlen, handle, service_name, do_stop, verbose);
                if (ret >= 0) {
                    return ret;
                }
            }
            else {
                rbuf_consume(rbuffer, pktlen);
            }

            r = cpbuffer_fill_to(rbuffer, socknum, 2);
        }
        else {
            /* Not an information packet? */
            return 1;
        }
    }

    if (r == -1) {
        perror(DINITCTL_APPNAME ": read");
    }
    else {
        return 1;
    }

    return 1;
}

/* Start/stop/restart a service */
static int start_stop_service(dinit_conn_t *dinit_conn, const char *service_name, ctl_cmd command,
        bool do_pin, bool do_force, bool wait_for_service, bool ignore_unstarted, bool verbose)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    bool do_stop = (command == CTL_CMD_STOP_SERVICE || command == CTL_CMD_RELEASE_SERVICE);

    service_state_t state;
    handle_t handle;
    
    if (command != CTL_CMD_RESTART_SERVICE && command != CTL_CMD_STOP_SERVICE
            && command != CTL_CMD_RELEASE_SERVICE) {
        ignore_unstarted = false;
    }

    if (!load_service(dinit_conn, service_name, &handle, &state, !ignore_unstarted)) {
        return ignore_unstarted ? 0 : 1;
    }

    service_state_t wanted_state = do_stop ? SS_STOPPED : SS_STARTED;
    cp_cmd_t pcommand;
    switch (command) {
        case CTL_CMD_STOP_SERVICE:
        case CTL_CMD_RESTART_SERVICE:   /* stop, and then start */
            pcommand = CP_CMD_STOPSERVICE;
            break;
        case CTL_CMD_RELEASE_SERVICE:
            pcommand = CP_CMD_RELEASESERVICE;
            break;
        case CTL_CMD_START_SERVICE:
            pcommand = CP_CMD_STARTSERVICE;
            break;
        case CTL_CMD_WAKE_SERVICE:
            pcommand = CP_CMD_WAKESERVICE;
            break;
        default:
            /* can't get here (hopefully) */
            pcommand = CP_CMD_STOPSERVICE;
    }

    if (dinit_conn->protocol_version >= 6 && !do_stop) {
        /* according to dinit. */

        struct stat sdf_statbuf;

        _cleanup_ha_string_ ha_string_t sd_dir;
        ha_string_init(&sd_dir);
        _cleanup_free_ char *desc_dir = get_service_description_dir(socknum, rbuffer, handle);
        const char *end_name_ptr = strip_service_arg(service_name);
        /* The directory is optional information here (it only decides whether the description
         * file's mtime is queried), but a nullptr reply used to be handed to strlen(). */
        bool have_desc = desc_dir != nullptr
                && ha_string_assign_cstr(&sd_dir, desc_dir)
                && ha_string_append_char(&sd_dir, '/')
                && ha_string_append_parts(&sd_dir, service_name,
                        (size_t)((end_name_ptr) - (service_name)));
        if (have_desc && stat(ha_string_cstr(&sd_dir), &sdf_statbuf) == 0) {

            /* Query the description's mtime with a SERVICESTATUS6 packet. */
            char status_req_id = (char)CP_CMD_SERVICESTATUS6;
            unsigned status_buf_size = STATUS_BUFFER6_SIZE;

            membuf_t m;
    mb_init(&m);
        mb_append_char(&m, status_req_id);
    mb_append_handle(&m, handle);

            write_all_x(socknum, m.data, m.len);

            require_reply(rbuffer, socknum);
            if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_SERVICESTATUS) {
                fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

                return 1;
            }
            rbuf_consume(rbuffer, 1);

            fill_buffer_to(rbuffer, socknum, status_buf_size + 1 /* reserved */);
            rbuf_consume(rbuffer, 1);   /* reserved byte */

            struct timespec dinit_sdf_time;
            cpbuffer_extract(rbuffer, &dinit_sdf_time, STATUS_BUFFER5_SIZE, sizeof(dinit_sdf_time));

            const struct timespec *file_time = get_timespec(&sdf_statbuf);

            if (dinit_sdf_time.tv_sec != file_time->tv_sec
                    || dinit_sdf_time.tv_nsec != file_time->tv_nsec) {
                fputs(DINITCTL_APPNAME, stderr);
                fputs(": warning: service description may have changed;"
                        " use '" DINITCTL_APPNAME " reload ", stderr);
                fputs(service_name, stderr);
                fputs("' to apply changes.\n", stderr);

            }

            rbuf_consume(rbuffer, STATUS_BUFFER6_SIZE);
        }
    }

    observed_states_t seen_states;
    observed_states_init(&seen_states);

    /* Need to issue command (eg STOPSERVICE/STARTSERVICE)
     * that optimisation). */
    {
        /* The wire byte is 8 bits; bit 7 is a flag bit, so the value can exceed CHAR_MAX.
         * The explicit cast says "this is a byte, the signedness of char does not matter",
         * which is exactly what the protocol means and what the byte-appending helpers do. */
        char flags = (char)((do_pin ? 1 : 0) | ((pcommand == CP_CMD_STOPSERVICE && !do_force) ? 2 : 0));
        if (command == CTL_CMD_RESTART_SERVICE) {
            flags = (char)(flags | 4 | 128);   /* restart, pre-ack (bit 7 is a flag) */
        }

        membuf_t m;
        mb_init(&m);
        mb_append_char(&m, (char) pcommand);
        mb_append_char(&m, flags);
        mb_append_handle(&m, handle);

        write_all_x(socknum, m.data, m.len);

        require_reply_with_states(rbuffer, socknum, handle, &seen_states);
        cp_rply_t reply_pkt_h = (cp_rply_t)rbuf_char(rbuffer, 0);
        rbuf_consume(rbuffer, 1);   /* consume the header */

        if (reply_pkt_h == CP_RPLY_PREACK) {
            /* PREACK and the main reply): */
            seen_states.started = false;
            seen_states.stopped = false;
            seen_states.failed_start = false;

            require_reply_with_states(rbuffer, socknum, handle, &seen_states);
            reply_pkt_h = (cp_rply_t)rbuf_char(rbuffer, 0);
            rbuf_consume(rbuffer, 1);
        }

        if (reply_pkt_h == CP_RPLY_ALREADYSS) {
            bool already = (state == wanted_state);
            if (verbose) {
                if (command == CTL_CMD_RESTART_SERVICE) {
                    fputs("Service restarted.\n", stdout);

                }
                else {
                    fputs("Service ", stdout);
                    fputs((already ? "(already) " : ""), stdout);
                    fputs(describe_state(do_stop), stdout);
                    fputs(".\n", stdout);

                }
            }
            return 0;   /* success */
        }
        if (reply_pkt_h == CP_RPLY_PINNEDSTARTED) {
            fputs(DINITCTL_APPNAME ": cannot stop service '", stderr);
            fputs(service_name, stderr);
            fputs("' as it is pinned started\n", stderr);

            return 1;
        }
        if (reply_pkt_h == CP_RPLY_PINNEDSTOPPED) {
            fputs(DINITCTL_APPNAME ": cannot start service '", stderr);
            fputs(service_name, stderr);
            fputs("' as it is pinned stopped\n", stderr);

            return 1;
        }
        if (reply_pkt_h == CP_RPLY_DEPENDENTS && pcommand == CP_CMD_STOPSERVICE) {
            fputs(DINITCTL_APPNAME ": cannot stop service '", stderr);
            fputs(service_name, stderr);
            fputs("' due to the following dependents:\n", stderr);

            if (command != CTL_CMD_RESTART_SERVICE) {
                fputs("(only direct dependents are listed. Exercise caution before using '--force' !!)\n", stderr);

            }
            /* Wire format: a size_t count followed by count handle_t entries. */
            size_t number;
            cpbuffer_fill_to(rbuffer, socknum, sizeof(number));
            cpbuffer_extract(rbuffer, &number, 0, sizeof(number));
            rbuf_consume(rbuffer, sizeof(number));
            dinit_vector_t handles;
    /* etype=handle_t */
    dvec_init(&handles, sizeof(handle_t));
            if (!dvec_reserve(&handles, number)) {
                dvec_free(&handles);
                fputs(DINITCTL_APPNAME ": out of memory\n", stderr);
                return 1;
            }
            for (size_t i = 0; i < number; i++) {
                handle_t hd;
                cpbuffer_fill_to(rbuffer, socknum, sizeof(handle_t));
                cpbuffer_extract(rbuffer, &hd, 0, sizeof(hd));
                handle_t *slot = (handle_t *)dvec_push_back(&handles);
                if (slot == nullptr) {
                    dvec_free(&handles);
                    fputs(DINITCTL_APPNAME ": out of memory\n", stderr);
                    return 1;
                }
                *slot = hd;
                rbuf_consume(rbuffer, sizeof(hd));
            }
            /* Print the directly affected dependents: */
            fputs(" ", stderr);

            for (size_t i = 0; i < handles.count; i++) {
                handle_t hd = *(handle_t *)dvec_get(&handles, i);
                fputs(" ", stderr);
                { char *sn = get_service_name(dinit_conn, hd); if (sn) { fputs(sn, stderr); free(sn); } }
            }
            fputs("\n", stderr);

            dvec_free(&handles);
            return 1;
        }
        if (reply_pkt_h == CP_RPLY_NAK && command == CTL_CMD_RESTART_SERVICE) {
            if (ignore_unstarted) {
                if (verbose) {
                    fputs("Service '", stdout);
                    fputs(service_name, stdout);
                    fputs("' is not currently started.\n", stdout);

                }
                return 0;
            }
            fputs(DINITCTL_APPNAME ": cannot restart service; service not started.\n", stderr);

            return 1;
        }
        if (reply_pkt_h == CP_RPLY_NAK && command == CTL_CMD_WAKE_SERVICE) {
            fputs(DINITCTL_APPNAME ": service has no active dependents, cannot wake.\n", stderr);

            return 1;
        }
        if (reply_pkt_h == CP_RPLY_SHUTTINGDOWN) {
            fputs(DINITCTL_APPNAME ": cannot start/restart/wake service, shutdown is in progress.\n", stderr);

            return 1;
        }
        if (reply_pkt_h != CP_RPLY_ACK) {
            fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

            return 1;
        }
    }

    if (!wait_for_service) {
        if (verbose) {
            fputs("Issued ", stdout);
            fputs(describe_verb(do_stop), stdout);
            fputs(" command successfully for service '", stdout);
            fputs(service_name, stdout);
            fputs("'.\n", stdout);

        }
        return 0;
    }

    if (command == CTL_CMD_RESTART_SERVICE) {
        if (seen_states.stopped) {
            if (verbose) {
                fputs("Service '", stdout);
                fputs(service_name, stdout);
                fputs("' stopped.\n", stdout);

            }
        }
        else if (wait_service_state(dinit_conn, handle, service_name, true, verbose) != 0) {
            return EXIT_FAILURE;
        }
    }

    if (seen_states.started) {
        if (verbose) {
            fputs("Service '", stdout);
            fputs(service_name, stdout);
            fputs("' started.\n", stdout);

        }
    }
    else if (seen_states.failed_start) {
        if (verbose) {
            fputs("Service '", stdout);
            fputs(service_name, stdout);
            fputs("' failed to start.\n", stdout);

            print_failure_details(seen_states.stop_reason, seen_states.launch_stage,
                    seen_states.exit_status, seen_states.exit_si_code, seen_states.exit_si_status);
        }
    }
    return wait_service_state(dinit_conn, handle, service_name, do_stop, verbose);
}

static int unpin_service(dinit_conn_t *dinit_conn, const char *service_name, bool verbose)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t handle;
    
    if (!load_service(dinit_conn, service_name, &handle, nullptr, true)) {
        return 1;
    }
    
    /* Issue UNPIN command. */
    {
        membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_UNPINSERVICE);
    mb_append_handle(&m, handle);

        write_all_x(socknum, m.data, m.len);
        
        require_reply(rbuffer, socknum);
        if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
            fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

            return 1;
        }
        rbuf_consume(rbuffer, 1);
    }

    if (verbose) {
        fputs("Service '", stdout);
        fputs(service_name, stdout);
        fputs("' unpinned.\n", stdout);

    }
    return 0;
}

static int unload_service(dinit_conn_t *dinit_conn, const char *service_name, bool verbose)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t handle;

    dinit_client_result_t r = dinit_client_load_service(socknum, rbuffer, service_name, true,
            &handle, nullptr);
    if (r == DINIT_CLIENT_ERR_NOSERVICE) {
        fputs(DINITCTL_APPNAME ": service not loaded.\n", stderr);

        return 1;
    }

    if (report_load_error(r, true) != 0) {
        return 1;
    }

    /* Issue UNLOAD command. */
    {
        membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_UNLOADSERVICE);
    mb_append_handle(&m, handle);

        write_all_x(socknum, m.data, m.len);

        require_reply(rbuffer, socknum);
        if (rbuf_char(rbuffer, 0) == (char)CP_RPLY_NAK) {
            fputs(DINITCTL_APPNAME ": could not unload service; service not stopped, or is a"
                    " dependency of another service.\n", stderr);

            return 1;
        }
        if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
            fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

            return 1;
        }
        rbuf_consume(rbuffer, 1);
    }

    if (verbose) {
        fputs("Service '", stdout);
        fputs(service_name, stdout);
        fputs("' unloaded.\n", stdout);

    }
    return 0;
}

static int reload_service(dinit_conn_t *dinit_conn, const char *service_name, bool verbose)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t handle;

    dinit_client_result_t r = dinit_client_load_service(socknum, rbuffer, service_name, true,
            &handle, nullptr);
    if (r == DINIT_CLIENT_ERR_NOSERVICE) {
        /* Not loaded: load the description instead of reloading a record. */
        if (!load_service(dinit_conn, service_name, &handle, nullptr, true)) {
            return 1;
        }

        if (verbose) {
            fputs("Service '", stdout);
            fputs(service_name, stdout);
            fputs("' reloaded.\n", stdout);

        }
        return 0;
    }

    if (report_load_error(r, true) != 0) {
        return 1;
    }

    /* Issue RELOAD command. */
    {
        membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_RELOADSERVICE);
    mb_append_handle(&m, handle);

        write_all_x(socknum, m.data, m.len);

        require_reply(rbuffer, socknum);
        if (rbuf_char(rbuffer, 0) == (char)CP_RPLY_NAK) {
            fputs(DINITCTL_APPNAME ": could not reload service; service in wrong state,"
                    " incompatible change, or bad service description.\n", stderr);

            return 1;
        }
        if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
            fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

            return 1;
        }
        rbuf_consume(rbuffer, 1);
    }

    if (verbose) {
        fputs("Service '", stdout);
        fputs(service_name, stdout);
        fputs("' reloaded.\n", stdout);

    }
    return 0;
}

static int list_services(dinit_conn_t *dinit_conn, uint16_t proto_version)
{
            
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    char cmdbuf[] = { (char)CP_CMD_LISTSERVICES };
    if (proto_version >= 5) {
        cmdbuf[0] = (char)CP_CMD_LISTSERVICES5;
    }
    write_all_x(socknum, cmdbuf, 1);

    unsigned status_buffer_size = proto_version < 5 ? STATUS_BUFFER_SIZE : STATUS_BUFFER5_SIZE;

    require_reply(rbuffer, socknum);
    while (rbuf_char(rbuffer, 0) == (char)CP_RPLY_SVCINFO) {
        unsigned hdrsize = 2 + status_buffer_size;
        fill_buffer_to(rbuffer, socknum, hdrsize);
        unsigned name_len = (unsigned char)rbuf_char(rbuffer, 1);
        service_state_t current = (service_state_t)(rbuf_char(rbuffer, 2));
        service_state_t target = (service_state_t)(rbuf_char(rbuffer, 3));

        /* rbuf_char() hands back a char; if plain char is signed, a byte with the top bit
         * set would arrive negative and the masks below would be working on a negative value.
         * The field on the wire is an 8-bit flag byte, so widen it as unsigned. */
        int console_flags = (unsigned char)rbuf_char(rbuffer, 4);
        bool has_console = (console_flags & 2) != 0;
        bool waiting_console = (console_flags & 1) != 0;
        bool was_skipped = (console_flags & 4) != 0;
        bool marked_active = (console_flags & 8) != 0;
        bool has_pid = (console_flags & 16) != 0;

        stopped_reason_t stop_reason = (stopped_reason_t)(rbuf_char(rbuffer, 5));

        pid_t service_pid;
        int exit_status;
        int exit_si_code;
        int exit_si_status;
        if (has_pid) {
            /* 8 bytes precede the pid: SVCINFO tag, name length, current/target state,
             * flags and stop reason (one each) plus a two-byte exec-stage code. */
            cpbuffer_extract(rbuffer, (char *)&service_pid, 8, sizeof(service_pid));
        }
        else {
            if (proto_version < 5) {
                cpbuffer_extract(rbuffer, (char *)&exit_status, 8, sizeof(exit_status));
            }
            else {
                cpbuffer_extract(rbuffer, (char *)&exit_si_code, 8, sizeof(exit_si_code));
                cpbuffer_extract(rbuffer, (char *)&exit_si_status, 8 + sizeof(exit_si_code), sizeof(exit_si_status));
            }
        }

        fill_buffer_to(rbuffer, socknum, name_len + hdrsize);

        char *name_ptr = cpbuffer_get_ptr(rbuffer, (int)hdrsize);
        unsigned clength = ((cpbuffer_get_contiguous_length(rbuffer, name_ptr)) < (name_len) ? (cpbuffer_get_contiguous_length(rbuffer, name_ptr)) : (name_len));

        ha_string_t name;
        ha_string_init(&name);
        if (!ha_string_assign_parts(&name, name_ptr, clength)
                || !ha_string_append_parts(&name, rbuffer->buf,
                        name_len - clength)) {
            fprintf(stderr, "dinitctl: out of memory\n");
            ha_string_free(&name);
            return EXIT_FAILURE;
        }

        fputs("[", stdout);


        /* '+' for active entries, 's' for skipped ones, blank otherwise */
        char lbracket = target == SS_STARTED ? '{' : ' ';
        char rbracket = target == SS_STARTED ? '}' : ' ';
        fputc((char)((marked_active ? '[' : lbracket)), stdout);

        if (current == SS_STARTED) {
            fputc((char)((was_skipped ? 's' : '+')), stdout);

        }
        else {
            fputc((char)(' '), stdout);

        }
        fputc((char)((marked_active ? ']' : rbracket)), stdout);

        
        if (current == SS_STARTING) {
            fputs("<<", stdout);

        }
        else if (current == SS_STOPPING) {
            fputs(">>", stdout);

        }
        else {
            fputs("  ", stdout);

        }
        
        fputc((char)((target == SS_STOPPED ? '{' : ' ')), stdout);

        if (current == SS_STOPPED) {
            bool did_fail = false;
            if (stop_reason == SRD_TERMINATED) {
                if (proto_version < 5) {
                    if (!WIFEXITED(exit_status) || WEXITSTATUS(exit_status) != 0) {
                        did_fail = true;
                    }
                }
                else {
                    did_fail = (exit_si_code != CLD_EXITED) || (exit_si_status != 0);
                }
            }
            else {
                did_fail = (stop_reason != SRD_NORMAL);
            }

            fputc((char)((did_fail ? 'X' : '-')), stdout);

        }
        else {
            fputc((char)(' '), stdout);

        }
        fputc((char)((target == SS_STOPPED ? '}' : ' ')), stdout);


        fputs("] ", stdout);
        stream_ha_string(stdout, &name);
        ha_string_free(&name);


        if (current != SS_STOPPED && has_pid) {
            fputs(" (pid: ", stdout);
            fprintf(stdout, "%ld", (long)(service_pid));
            fputs(")", stdout);

        }
        
        if (current == SS_STOPPED && stop_reason == SRD_TERMINATED) {
            if (proto_version < 5) {
                if (WIFEXITED(exit_status)) {
                    fputs(" (exit status: ", stdout);
                    fprintf(stdout, "%ld", (long)(WEXITSTATUS(exit_status)));
                    fputs(")", stdout);

                }
                else if (WIFSIGNALED(exit_status)) {
                    fputs(" (signal: ", stdout);
                    fprintf(stdout, "%ld", (long)(WTERMSIG(exit_status)));
                    fputs(")", stdout);

                }
            }
            else {
                if (exit_si_code == CLD_EXITED) {
                    fputs(" (exit status: ", stdout);
                    fprintf(stdout, "%ld", (long)(exit_si_status));
                    fputs(")", stdout);

                }
                else if (exit_si_code == CLD_KILLED) {
                    fputs(" (signal: ", stdout);
                    fprintf(stdout, "%ld", (long)(exit_si_status));
                    fputs(")", stdout);

                }
            }
        }

        if (has_console) {
            fputs(" (has console)", stdout);

        }
        else if (waiting_console) {
            fputs(" (waiting for console)", stdout);

        }

        fputs("\n", stdout);


        rbuf_consume(rbuffer, hdrsize + name_len);
        require_reply(rbuffer, socknum);
    }

    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_LISTDONE) {
        fputs(DINITCTL_APPNAME ": control socket protocol error\n", stderr);

        return 1;
    }

    return 0;
}

static int service_status(dinit_conn_t *dinit_conn, const char *service_name, ctl_cmd command,
        uint16_t proto_version, bool verbose)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    bool is_status = command == CTL_CMD_SERVICE_STATUS;

    handle_t handle;

    dinit_client_result_t r = dinit_client_load_service(socknum, rbuffer, service_name, true,
            &handle, nullptr);
    if (r == DINIT_CLIENT_ERR_NOSERVICE) {
        if (is_status) {
            fputs(DINITCTL_APPNAME ": service not loaded.\n", stderr);

        }
        return 1;
    }

    if (report_load_error(r, is_status) != 0) {
        return 1;
    }

    {
        /* Determine the service description path */
        _cleanup_ha_string_ ha_string_t sdf_path;
        ha_string_init(&sdf_path);
        _cleanup_free_ char *desc_dir2 = get_service_description_dir(socknum, rbuffer, handle);
        if (desc_dir2 == nullptr
                || !ha_string_assign_cstr(&sdf_path, desc_dir2)
                || !ha_string_append_char(&sdf_path, '/')
                || !ha_string_append_parts(&sdf_path, service_name,
                        (size_t)((strip_service_arg(service_name) - (service_name))))) {
            /* Without the description path the file-change check cannot run; say so instead of
             * stat()ing a truncated path. */
            fputs(DINITCTL_APPNAME ": cannot determine the service description path\n", stderr);
            return 1;
        }

        /* Issue STATUS request */
        char status_req_id = (char)(proto_version >= 6 ? (char)CP_CMD_SERVICESTATUS6
                : (proto_version == 5 ? (char)CP_CMD_SERVICESTATUS5
                : (char)CP_CMD_SERVICESTATUS));
        unsigned status_buf_size = proto_version >= 6 ? STATUS_BUFFER6_SIZE
                : (proto_version == 5 ? STATUS_BUFFER5_SIZE : STATUS_BUFFER_SIZE);

        membuf_t m;
    mb_init(&m);
        mb_append_char(&m, status_req_id);
    mb_append_handle(&m, handle);

        write_all_x(socknum, m.data, m.len);

        require_reply(rbuffer, socknum);
        if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_SERVICESTATUS) {
            fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

            return 1;
        }
        rbuf_consume(rbuffer, 1);

        fill_buffer_to(rbuffer, socknum, status_buf_size + 1 /* reserved */);
        rbuf_consume(rbuffer, 1);

        /* to dinit. */
        bool sdf_has_changed = false;
        if (proto_version >= 6) {
            struct stat sdf_statbuf;
            if (stat(ha_string_cstr(&sdf_path), &sdf_statbuf) == 0) {
                struct timespec dinit_sdf_time;
                cpbuffer_extract(rbuffer, &dinit_sdf_time, STATUS_BUFFER5_SIZE, sizeof(dinit_sdf_time));

                const struct timespec *file_time = get_timespec(&sdf_statbuf);

                sdf_has_changed = (dinit_sdf_time.tv_sec != file_time->tv_sec
                        || dinit_sdf_time.tv_nsec != file_time->tv_nsec);
            }
        }

        service_state_t current = (service_state_t)(rbuf_char(rbuffer, 0));
        service_state_t target = (service_state_t)(rbuf_char(rbuffer, 1));

        /* Same reason as the console_flags read in the status loop: the byte on the wire is
         * an unsigned 8-bit flag field, not a signed char. */
        int console_flags = (unsigned char)rbuf_char(rbuffer, 2);
        bool has_console = (console_flags & 2) != 0;
        bool waiting_console = (console_flags & 1) != 0;
        bool was_skipped = (console_flags & 4) != 0;
        bool marked_active = (console_flags & 8) != 0;
        bool has_pid = (console_flags & 16) != 0;

        stopped_reason_t stop_reason = (stopped_reason_t)(rbuf_char(rbuffer, 3));

        pid_t service_pid = -1;
        int exit_status = 0;
        int exit_si_code = 0;
        int exit_si_status = 0;
        if (has_pid) {
            /* 6 bytes precede the pid: current/target state, flags and stop reason
             * (one each), followed by a two-byte exec-stage code. */
            cpbuffer_extract(rbuffer, (char *)&service_pid, 6, sizeof(service_pid));
        }
        else {
            if (proto_version < 5) {
                cpbuffer_extract(rbuffer, (char *)&exit_status, 6, sizeof(exit_status));
            }
            else {
                cpbuffer_extract(rbuffer, (char *)&exit_si_code, 6, sizeof(exit_si_code));
                cpbuffer_extract(rbuffer, (char *)&exit_si_status, 6 + sizeof(int), sizeof(exit_si_status));
            }
        }

        switch (command) {
        case CTL_CMD_IS_STARTED:
        case CTL_CMD_IS_FAILED:
            if (verbose) {
                switch (current) {
                case SS_STOPPED:
                    fputs("STOPPED\n", stdout);

                    break;
                case SS_STARTING:
                    fputs("STARTING\n", stdout);

                    break;
                case SS_STARTED:
                    fputs("STARTED\n", stdout);

                    break;
                case SS_STOPPING:
                    fputs("STOPPING\n", stdout);

                }
            }
            if (command == CTL_CMD_IS_STARTED) {
                /* return 0 (success) for started */
                return current != SS_STARTED;
            }
            /* IS_FAILED: selected stop reasons count as a successful query result. */
            if (current == SS_STOPPED) {
                switch (stop_reason) {
                case SRD_DEPFAILED:
                case SRD_FAILED:
                case SRD_EXECFAILED:
                case SRD_TIMEDOUT:
                    return 0;
                default:
                    break;
                }
            }
            return 1;
        default:
            /* status */
            break;
        }

        fputs("Service: ", stdout);
        fputs(service_name, stdout);
        fputs("\n"
                "    File: ", stdout);
        stream_ha_string(stdout, &sdf_path);

        if (sdf_has_changed) fputs(" (modified since loaded)", stdout);
        fputs("\n    State: ", stdout);


        switch (current) {
        case SS_STOPPED:
            fputs("STOPPED", stdout);

            switch (stop_reason) {
            case SRD_DEPRESTART:
                fputs(" (dependency restarted)", stdout);

                break;
            case SRD_DEPFAILED:
                fputs(" (dependency failed/terminated)", stdout);

                break;
            case SRD_FAILED:
                fputs(" (failed to start", stdout);

                if (proto_version < 5) {
                    if (exit_status != 0) {
                        fputs("; ", stdout);

                        print_termination_details_status(exit_status);
                    }
                }
                else {
                    if (exit_si_status != 0) {
                        fputs("; ", stdout);

                        print_termination_details_siginfo(exit_si_code, exit_si_status);
                    }
                }
                fputs(")", stdout);

                break;
            case SRD_EXECFAILED:
                /* A label may only precede a statement in C18; the declaration below is not one. */
                ;
                uint16_t launch_stage;
                cpbuffer_extract(rbuffer, (char *)&launch_stage, 4, 2);
                if (exit_status == 0) {
                    /* (Protocol version 5+) */
                    exit_status = exit_si_code;
                }
                fputs(" (could not be launched)\n", stdout);

                fputs("        Stage: ", stdout);
                fputs(get_exec_stage_descr(launch_stage), stdout);
                fputs("\n", stdout);

                fputs("        Error: ", stdout);
                fputs(strerror(exit_status), stdout);

                break;
            case SRD_TERMINATED:
                fputs(" (terminated", stdout);

                if (proto_version < 5) {
                    if (exit_status != 0) {
                        fputs("; ", stdout);

                        print_termination_details_status(exit_status);
                    }
                }
                else {
                    if (exit_si_status != 0) {
                        fputs("; ", stdout);

                        print_termination_details_siginfo(exit_si_code, exit_si_status);
                    }
                }
                fputs(")", stdout);

                break;
            case SRD_TIMEDOUT:
                fputs(" (start timed out)", stdout);

                break;
            case SRD_NORMAL:
                break;
            default:
                break;
            }
            break;
        case SS_STARTING:
            fputs("STARTING", stdout);

            if (target == SS_STOPPED) {
                fputs(" (target state: STOPPED)", stdout);

            }
            break;
        case SS_STARTED:
            fputs("STARTED", stdout);

            if (was_skipped) {
                fputs(" (startup skipped)", stdout);

            }
            break;
        case SS_STOPPING:
            fputs("STOPPING", stdout);

            if (target == SS_STARTED) {
                fputs(" (target state: STARTED)", stdout);

            }
            if (proto_version < 5) {
                if (exit_status != 0) {
                    fputs("(terminated ;", stdout);

                    print_termination_details_status(exit_status);
                    fputs(")", stdout);

                }
            }
            else {
                if (exit_si_status != 0) {
                    fputs("(terminated ;", stdout);

                    print_termination_details_siginfo(exit_si_code, exit_si_status);
                    fputs(")", stdout);

                }
            }
        }
        if (has_console) {
            fputs(" (holding console)", stdout);

        }
        if (waiting_console) {
            fputs(" (waiting for console)", stdout);

        }
        fputs("\n", stdout);


        if (target == SS_STARTED) {
            fputs("    Activation: ", stdout);

            if (marked_active) {
                fputs("explicitly started\n", stdout);

            }
            else {
                fputs("start due to dependent(s)\n", stdout);

            }
        }

        if (service_pid != -1) {
            fputs("    Process ID: ", stdout);
            fprintf(stdout, "%ld", (long)(service_pid));
            fputs("\n", stdout);

        }
    }

    return 0;
}

static int add_remove_dependency(dinit_conn_t *dinit_conn, bool add,
        const char *service_from, const char *service_to, dependency_type_t dep_type, bool verbose)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t from_handle;
    handle_t to_handle;

    if (!load_service(dinit_conn, service_from, &from_handle, nullptr, true)
            || !load_service(dinit_conn, service_to, &to_handle, nullptr, true)) {
        return 1;
    }

    if (from_handle == to_handle) {
        fputs(DINITCTL_APPNAME ": can not add/remove a dependency from a service to itself\n", stderr);

        return 1;
    }

    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, add ? (char)CP_CMD_ADD_DEP : (char)CP_CMD_REM_DEP);
    mb_append_char(&m, (char)(dep_type));
    mb_append_handle(&m, from_handle);
    mb_append_handle(&m, to_handle);

    write_all_x(socknum, m.data, m.len);

    require_reply(rbuffer, socknum);

    /* check reply */
    if (rbuf_char(rbuffer, 0) == (char)CP_RPLY_NAK) {
        if (add) {
            fputs(DINITCTL_APPNAME ": could not add dependency: circular dependency or wrong state\n", stderr);

        }
        else {
            fputs(DINITCTL_APPNAME ": no such dependency to remove\n", stderr);

        }
        return 1;
    }
    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
        fputs(DINITCTL_APPNAME ": control socket protocol error\n", stderr);

        return 1;
    }

    if (verbose) {
        fputs("Service '", stdout);
        fputs(service_from, stdout);
        fputs("': dependency '", stdout);
        fputs(service_to, stdout);
        fputs("' ", stdout);
        fputs((add ? "added" : "removed"), stdout);
        fputs("\n", stdout);

    }

    return 0;
}

static int shutdown_dinit(dinit_conn_t *dinit_conn, bool verbose)
{
    /* TODO support no-wait option. */
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_SHUTDOWN);
    mb_append_char(&m, (char)(SDT_HALT));

    write_all_x(socknum, m.data, m.len);

    require_reply(rbuffer, socknum);

    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
        fputs(DINITCTL_APPNAME ": control socket protocol error\n", stderr);

        return 1;
    }

    if (verbose) {
        fputs("Shutting down dinit...\n", stdout);

    }

    while (wait_for_info(rbuffer, socknum)) {
        rbuf_consume(rbuffer, (size_t)(unsigned char)rbuf_char(rbuffer, 1));
    }

    if (verbose) {
        fputs("Connection closed.", stdout);
        fputc('\n', stdout); fflush(stdout);

    }

    return 0;
}

/* Strip any service argument ('@xxx') from the end of a service name, and return a pointer to
 * the end of the name part: the '@', or the terminating NUL when there is no argument. */
static const char *strip_service_arg(const char *service_name)
{
    const char *at_ptr = service_name;
    while (*at_ptr != '\0' && *at_ptr != '@') ++at_ptr;
    return at_ptr;
}

/* Two functions that existed here as stubs have been removed rather than left disabled:
 * find_service_desc() (always returned ENOENT, superseded by locate_service_desc() below) and
 * get_enable_via() (always returned nullptr; '@meta enable-via' is read by the real loader through
 * enable_meta_cb()). They were compiled but unreachable, and the "TODO: full service-loader
 * integration not yet converted; stubbed" comment that sat above this point had been true only
 * before load_service_for_enable() existed -- it now reads the description with
 * process_service_file(), follows @include, expands variables and reports errors through the
 * loader's own hooks. Leaving a stub and a stale comment next to the real implementation is how
 * a reader (or a reviewer) concludes the feature is half-done when it is not.
 */

/* Reading a service description for enable/disable.
 *
 * enable/disable has to know two things from the description of the service that will hold the
 * dependency: 'waits-for.d' (which directory the link goes in) and whether that service already
 * depends on the target in a fixed way (in which case enabling is meaningless). It also needs
 * '@meta enable-via' from the target's description to pick the default holder.
 *
 * Both are read with the real loader (process_service_file): '@include' is followed, variable
 * references are expanded against the same environment the daemon would use, and malformed
 * descriptions are reported exactly as dinit would report them. A line scanner cannot do any of
 * that - an included file can set or override waits-for.d, so a scan silently builds the link in
 * a directory the daemon never reads.
 */

/* Diagnostics for a bad environment file: same wording as dinit-check, dinitctl prefix. */
static void enable_env_invalid_setting(const void *ctx, int line_num)
{
    fputs(DINITCTL_APPNAME ": warning: invalid environment variable setting in environment "
            "file ", stderr);
    fputs((const char *)ctx, stderr);
    { char buf[32]; snprintf(buf, sizeof(buf), " (line %d)\n", line_num); fputs(buf, stderr); }
}

static void enable_env_bad_command(const void *ctx, int line_num)
{
    fputs(DINITCTL_APPNAME ": warning: bad command in environment file ", stderr);
    fputs((const char *)ctx, stderr);
    { char buf[32]; snprintf(buf, sizeof(buf), " (line %d)\n", line_num); fputs(buf, stderr); }
}

/* Problems found while parsing are printed here, in dinitctl's own voice. */
static void enable_report(const char *service_name, const char *file, unsigned line,
        const char *msg, bool warning, [[maybe_unused]] void *ctx)
{
    fputs(warning ? DINITCTL_APPNAME ": warning: " : DINITCTL_APPNAME ": ", stderr);
    fputs("error in service description for '", stderr);
    fputs(service_name, stderr);
    fputs("'", stderr);
    if (file != nullptr && file[0] != '\0') {
        fputs(" (file ", stderr);
        fputs(file, stderr);
        if (line > 0) {
            char buf[24];
            snprintf(buf, sizeof(buf), ", line %u", line);
            fputs(buf, stderr);
        }
        fputs(")", stderr);
    }
    fputs(": ", stderr);
    fputs(msg, stderr);
    fputs("\n", stderr);
}

/* Parse one description through the real loader (load_service_for_enable()): '@include' is
 * followed, variables are resolved with the daemon's environment, and anything the daemon
 * would reject is rejected here too. Returns false (after reporting why) if the description
 * cannot be loaded - in that case the caller must not touch the file system, because the
 * settings read from it are not trustworthy.
 *
 * `target` is the service being enabled (nullptr when scanning the target's own description);
 * dinitctl always passes an environment map because it always has one. */
static bool enable_scan_file(const char *name, const char *path, const char *target,
        resolve_var_fn resolve_var, void *resolve_ctx, enable_lookup_info_t *info)
{
    load_reset_report_state();
    load_set_report_hook(enable_report, nullptr);
    int r = load_service_for_enable(name, path, target, resolve_ctx, resolve_var, info);
    load_set_report_hook(nullptr, nullptr);

    if (r == ENABLE_LOOKUP_READ_ERROR) {
        fputs(DINITCTL_APPNAME ": could not read service description file '", stderr);
        fputs(path, stderr);
        fputs("': ", stderr);
        fputs(strerror(errno), stderr);
        fputs("\n", stderr);
        return false;
    }
    return load_service_description_errors() == 0;
}

/* Locate a service description file within the configured service directories. */
/* "<dir>/<name>" for a diagnostic. Truncates instead of failing: the result is only ever
 * printed. (snprintf() with two %s arguments trips -Wformat-truncation here, and the
 * alternative of refusing to print the path is worse than printing a shortened one.) */
static void join_path_trunc(char *out, size_t out_size, const char *dir, const char *name)
{
    if (out_size == 0) return;
    size_t dl = strlen(dir);
    size_t nl = strlen(name);
    size_t copy = (dl < out_size - 1) ? dl : out_size - 1;
    memcpy(out, dir, copy);
    size_t pos = copy;
    if (pos < out_size - 1) out[pos++] = '/';
    size_t room = out_size - 1 - pos;
    size_t copy2 = (nl < room) ? nl : room;
    memcpy(out + pos, name, copy2);
    pos += copy2;
    out[pos] = '\0';
}

/* Returns 0 when the description was found in one of the configured directories, otherwise a
 * negative errno. Only -ENOENT means "no directory has it": any other error refers to a
 * directory that does contain the name but could not be opened, and continuing with the next
 * directory would silently operate on a different service of the same name. */
static int locate_service_desc(service_dir_opt_t *service_dir_opts, const char *name,
        char *out_path, size_t out_size)
{
    /* A service argument ("name@arg") is not part of the description file name. */
    char base_name[PATH_MAX];
    const char *at = strchr(name, '@');
    if (at != nullptr) {
        size_t n = (size_t)(at - name);
        if (n >= sizeof(base_name)) return -ENAMETOOLONG;
        memcpy(base_name, name, n);
        base_name[n] = '\0';
        name = base_name;
    }

    service_dir_pathlist_t *paths = service_dir_opt_get_paths(service_dir_opts);
    for (size_t i = 0; i < paths->count; i++) {
        const char *dir = paths->entries[i].dir;
        open_with_dir_result_t fds = open_with_dir(dir, name, AT_FDCWD);
        if (fds.file_fd >= 0) {
            close(fds.file_fd);
            if (fds.parent_fd >= 0) close(fds.parent_fd);
            int n = snprintf(out_path, out_size, "%s/%s", dir, name);
            if (n < 0 || (size_t)n >= out_size) return -ENAMETOOLONG;
            return 0;
        }
        /* The failure is a negative errno in file_fd. */
        int err = -fds.file_fd;
        if (err != ENOENT) {
            /* Name the path in the caller's diagnostic; truncation only affects a message. */
            join_path_trunc(out_path, out_size, dir, name);
            return -err;
        }
    }
    return -ENOENT;
}

/* Where does a loaded service's description file live? Online the daemon is authoritative:
 * dinit may have been started with a different -d than dinitctl was told, and a relative -d is
 * relative to the daemon's working directory, not dinitctl's. QUERYSERVICEDSCDIR reports the
 * directory the record was actually loaded from, so the enable/disable edit lands in the tree
 * that the next reload will read. (Upstream dinitctl asks the daemon the same question.) */
static bool locate_service_desc_online(dinit_conn_t *dinit_conn, handle_t handle, const char *name,
        char *out_path, size_t out_size)
{
    _cleanup_free_ char *dir = get_service_description_dir(dinit_conn->fd, &dinit_conn->buffer, handle);
    if (dir == nullptr) return false;

    /* The argument part of "name@arg" is not part of the file name. */
    const char *at = strchr(name, '@');
    size_t nlen = (at != nullptr) ? (size_t)(at - name) : strlen(name);
    size_t dlen = strlen(dir);
    bool have_slash = (dlen != 0 && dir[dlen - 1] == '/');
    int n = snprintf(out_path, out_size, "%s%s%.*s", dir, have_slash ? "" : "/", (int)nlen, name);
    return n > 0 && (size_t)n < out_size;
}

/* Tell the running daemon to add (or remove) a waits-for dependency between two already
 * loaded services. Protocol v7 answers with the target service's status in the same reply
 * (CP_RPLY_SERVICESTATUS: one byte "dependency existed/removed", then a v6 status buffer), so
 * the caller can decide whether to wait for the service without a separate status request -
 * which would be racy, because the service may already have moved between the two packets.
 * Older daemons answer with a bare ACK/NAK byte; *have_status stays false then. */
static int send_dependency_cmd(int socknum, cpbuffer_t *rbuffer, uint16_t proto_version,
        bool enable, handle_t from_handle, handle_t to_handle,
        bool *have_status, service_state_t *current, service_state_t *target)
{
    *have_status = false;

    membuf_t m;
    mb_init(&m);
    if (proto_version >= 7) {
        mb_append_char(&m, enable ? (char)CP_CMD_ENABLE_SERVICE_V7 : (char)CP_CMD_REM_DEP_V7);
    }
    else {
        mb_append_char(&m, enable ? (char)CP_CMD_ENABLESERVICE : (char)CP_CMD_REM_DEP);
    }
    mb_append_char(&m, (char)DT_WAITS_FOR);
    mb_append_handle(&m, from_handle);
    mb_append_handle(&m, to_handle);

    write_all_x(socknum, m.data, m.len);
    require_reply(rbuffer, socknum);

    char reply = rbuf_char(rbuffer, 0);
    if (reply == (char)CP_RPLY_NAK) {
        fputs(DINITCTL_APPNAME ": could not ", stderr);
        fputs(enable ? "enable" : "disable", stderr);
        fputs(" service: circular dependency or wrong service state\n", stderr);
        return 1;
    }
    if (reply == (char)CP_RPLY_SERVICESTATUS && proto_version >= 7) {
        fill_buffer_to(rbuffer, socknum, 2 + STATUS_BUFFER6_SIZE);
        *current = (service_state_t)rbuf_char(rbuffer, 2);
        *target = (service_state_t)rbuf_char(rbuffer, 3);
        *have_status = true;
        rbuf_consume(rbuffer, 2 + STATUS_BUFFER6_SIZE);
        return 0;
    }
    if (reply != (char)CP_RPLY_ACK) {
        fputs(DINITCTL_APPNAME ": control socket protocol error\n", stderr);
        return 1;
    }
    rbuf_consume(rbuffer, 1);
    return 0;
}

/* Ask the daemon for a loaded service's current and target state (the pre-v7 fallback for
 * enable/disable, which need the status but cannot get it piggy-backed on the command). */
static int query_service_state(int socknum, cpbuffer_t *rbuffer, uint16_t proto_version,
        handle_t handle, service_state_t *current, service_state_t *target)
{
    char cmd = (char)(proto_version >= 6 ? (char)CP_CMD_SERVICESTATUS6
            : (proto_version == 5 ? (char)CP_CMD_SERVICESTATUS5
            : (char)CP_CMD_SERVICESTATUS));
    unsigned status_buf_size = proto_version >= 6 ? STATUS_BUFFER6_SIZE
            : (proto_version == 5 ? STATUS_BUFFER5_SIZE : STATUS_BUFFER_SIZE);

    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, cmd);
    mb_append_handle(&m, handle);
    write_all_x(socknum, m.data, m.len);

    require_reply(rbuffer, socknum);
    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_SERVICESTATUS) {
        fputs(DINITCTL_APPNAME ": control socket protocol error\n", stderr);
        return 1;
    }
    /* Reply layout is the same in every protocol version: reply type, one reserved byte, then
     * the status buffer (whose first two bytes are current and target state). */
    fill_buffer_to(rbuffer, socknum, 2 + status_buf_size);
    *current = (service_state_t)rbuf_char(rbuffer, 2);
    *target = (service_state_t)rbuf_char(rbuffer, 3);
    rbuf_consume(rbuffer, 2 + status_buf_size);
    return 0;
}

static int enable_disable_service(dinit_conn_t *dinit_conn, service_dir_opt_t *service_dir_opts,
        const char *from, const char *to, bool enable, const char *environment_file, bool verbose)
{
    /* dinit_conn is nullptr in --offline mode: only the waits-for.d directory is touched and the
     * running daemon (if any) is not told about the change. */
    if (to == nullptr) {
        fputs(DINITCTL_APPNAME ": enable/disable requires a service name\n", stderr);
        return EXIT_FAILURE;
    }
    if (from != nullptr && strchr(from, '@') != nullptr) {
        fputs(DINITCTL_APPNAME ": cannot enable/disable from a service with argument "
                "(service@arg).\n", stderr);
        return EXIT_FAILURE;
    }

    /* Variable references in the descriptions are resolved against dinit's environment, not
     * against dinitctl's: online that is whatever the daemon reports, offline it is the
     * environment file (defaulted to /etc/dinit/environment in system mode by the caller). */
    environment_t ctl_env;
    environment_init(&ctl_env);
    if (dinit_conn != nullptr) {
        environment_clear_no_inherit(&ctl_env);
        if (!get_remote_env(dinit_conn->fd, &dinit_conn->buffer, &ctl_env)) {
            fputs(DINITCTL_APPNAME ": cannot read the daemon environment\n", stderr);
            environment_free(&ctl_env);
            return EXIT_FAILURE;
        }
    }
    else if (environment_file != nullptr && environment_file[0] != '\0') {
        if (!read_env_file_with_loggers(environment_file, AT_FDCWD, true, &ctl_env, false,
                environment_file, enable_env_invalid_setting, enable_env_bad_command)) {
            fputs(DINITCTL_APPNAME ": cannot read environment file '", stderr);
            fputs(environment_file, stderr);
            fputs("': ", stderr);
            fputs(strerror(errno), stderr);
            fputs("\n", stderr);
            environment_free(&ctl_env);
            return EXIT_FAILURE;
        }
    }
    env_map_t ctl_envmap = environment_build(&ctl_env);
    if (env_map_failed(&ctl_envmap)) {
        fputs("dinitctl: out of memory building the environment\n", stderr);
        return EXIT_FAILURE;
    }

    /* Online the daemon decides which record is meant and where its description file came
     * from; offline the local service directories are all there is. Loading first also means a
     * service that the daemon cannot resolve is reported by the daemon (with its own error)
     * instead of being "found" in a directory the daemon never reads. */
    int socknum = (dinit_conn != nullptr) ? dinit_conn->fd : -1;
    handle_t from_handle = 0;
    handle_t to_handle = 0;
    service_state_t from_state = SS_STARTED;

    if (socknum >= 0 && !load_service(dinit_conn, to, &to_handle, nullptr, true)) {
        env_map_free(&ctl_envmap);
        environment_free(&ctl_env);
        return EXIT_FAILURE;
    }

    char to_path[PATH_MAX];
    int to_err = (socknum >= 0)
            ? (locate_service_desc_online(dinit_conn, to_handle, to, to_path, sizeof(to_path))
                    ? 0 : -ENOENT)
            : locate_service_desc(service_dir_opts, to, to_path, sizeof(to_path));
    if (to_err != 0) {
        if (to_err == -ENOENT) {
            fputs(DINITCTL_APPNAME ": could not locate service file for target service '",
                    stderr);
            fputs(to, stderr);
            fputs("'\n", stderr);
        }
        else {
            fputs(DINITCTL_APPNAME ": could not read service description file '", stderr);
            fputs(to_path, stderr);
            fputs("': ", stderr);
            fputs(strerror(-to_err), stderr);
            fputs("\n", stderr);
        }
        env_map_free(&ctl_envmap);
        environment_free(&ctl_env);
        return EXIT_FAILURE;
    }

    /* Which service should the dependency be added to? Unless given explicitly, this is the
     * target's '@meta enable-via' (a hint dinit itself ignores), defaulting to "boot". */
    _cleanup_free_ char *from_alloc = nullptr;
    if (from == nullptr) {
        enable_lookup_info_t to_scan;
        memset(&to_scan, 0, sizeof(to_scan));
        bool ok = enable_scan_file(to, to_path, nullptr, resolve_env_var, &ctl_envmap, &to_scan);
        if (!ok || to_scan.meta_error != nullptr) {
            if (to_scan.meta_error != nullptr) {
                fputs(DINITCTL_APPNAME ": error loading ", stderr);
                fputs(to, stderr);
                fputs(": ", stderr);
                fputs(to_scan.meta_error, stderr);
                fputs("\n", stderr);
            }
            enable_lookup_info_free(&to_scan);
            env_map_free(&ctl_envmap);
            environment_free(&ctl_env);
            return EXIT_FAILURE;
        }
        from_alloc = to_scan.enable_via;   /* ownership moves to from_alloc */
        to_scan.enable_via = nullptr;
        enable_lookup_info_free(&to_scan);
        if (from_alloc == nullptr) {
            from_alloc = strdup("boot");
            if (from_alloc == nullptr) {
                /* Without a from-service there is nothing to enable the target via. */
                fprintf(stderr, "dinitctl: out of memory\n");
                env_map_free(&ctl_envmap);
                environment_free(&ctl_env);
                return EXIT_FAILURE;
            }
        }
        from = from_alloc;
    }

    if (socknum >= 0 && !load_service(dinit_conn, from, &from_handle, &from_state, true)) {
        env_map_free(&ctl_envmap);
        environment_free(&ctl_env);
        return EXIT_FAILURE;
    }
    if (socknum >= 0 && enable && from_state != SS_STARTED) {
        fputs(DINITCTL_APPNAME ": warning: enabling dependency for non-started service\n", stderr);
    }

    char from_path[PATH_MAX];
    int from_err = (socknum >= 0)
            ? (locate_service_desc_online(dinit_conn, from_handle, from, from_path,
                    sizeof(from_path)) ? 0 : -ENOENT)
            : locate_service_desc(service_dir_opts, from, from_path, sizeof(from_path));
    if (from_err != 0) {
        if (from_err == -ENOENT) {
            fputs(DINITCTL_APPNAME ": could not locate service file for service '", stderr);
            fputs(from, stderr);
            fputs("'\n", stderr);
        }
        else {
            fputs(DINITCTL_APPNAME ": could not read service description file '", stderr);
            fputs(from_path, stderr);
            fputs("': ", stderr);
            fputs(strerror(-from_err), stderr);
            fputs("\n", stderr);
        }
        env_map_free(&ctl_envmap);
        environment_free(&ctl_env);
        return EXIT_FAILURE;
    }

    enable_lookup_info_t from_scan;
    memset(&from_scan, 0, sizeof(from_scan));
    bool from_ok = enable_scan_file(from, from_path, to, resolve_env_var, &ctl_envmap,
            &from_scan);
    env_map_free(&ctl_envmap);
    environment_free(&ctl_env);

    if (!from_ok) {
        enable_lookup_info_free(&from_scan);
        return EXIT_FAILURE;
    }

    /* The link target is the service name without its argument: "name@arg" is a service
     * instance, but the description file (and therefore the dependency entry) is "name". */
    char to_base[PATH_MAX];
    {
        const char *at = strchr(to, '@');
        size_t n = (at != nullptr) ? (size_t)(at - to) : strlen(to);
        if (n >= sizeof(to_base)) {
            fputs(DINITCTL_APPNAME ": service name too long\n", stderr);
            enable_lookup_info_free(&from_scan);
            return EXIT_FAILURE;
        }
        memcpy(to_base, to, n);
        to_base[n] = '\0';
    }

    if (from_scan.has_fixed_dep) {
        fputs(DINITCTL_APPNAME ": there is a fixed dependency to service '", stderr);
        fputs(to, stderr);
        fputs("' in the service description of '", stderr);
        fputs(from, stderr);
        fputs("'.\n", stderr);
        enable_lookup_info_free(&from_scan);
        return EXIT_FAILURE;
    }

    if (from_scan.multiple_waits_for_d) {
        fputs(DINITCTL_APPNAME ": service '", stderr);
        fputs(from, stderr);
        fputs("' has multiple waits-for.d directories specified in service description\n", stderr);
        enable_lookup_info_free(&from_scan);
        return EXIT_FAILURE;
    }

    _cleanup_free_ char *waits_for_d = from_scan.waits_for_d;
    from_scan.waits_for_d = nullptr;   /* ownership moves to waits_for_d */
    enable_lookup_info_free(&from_scan);
    if (waits_for_d == nullptr || waits_for_d[0] == '\0') {
        fputs(DINITCTL_APPNAME ": service '", stderr);
        fputs(from, stderr);
        fputs("' has no waits-for.d directory specified\n", stderr);
        return EXIT_FAILURE;
    }

    char from_dir[PATH_MAX];
    snprintf(from_dir, sizeof(from_dir), "%s", from_path);
    char *slash = strrchr(from_dir, '/');
    if (slash != nullptr) {
        *slash = '\0';
    }
    else {
        snprintf(from_dir, sizeof(from_dir), ".");
    }

    char link_path[PATH_MAX];
    int lp_n = snprintf(link_path, sizeof(link_path), "%s/%s/%s", from_dir, waits_for_d, to);
    if (lp_n < 0 || (size_t)lp_n >= sizeof(link_path)) {
        fprintf(stderr, "dinitctl: path too long\n");
        return 1;
    }

    /* AT_SYMLINK_NOFOLLOW, as upstream: the question is whether the *link* is there. Only
     * ENOENT answers "not enabled"; any other failure means the entry could not be inspected,
     * which is a different statement and must not be reported as "not currently enabled". */
    struct stat st;
    int link_err = (fstatat(AT_FDCWD, link_path, &st, AT_SYMLINK_NOFOLLOW) == 0) ? 0 : errno;
    bool exists = (link_err == 0);
    int result = EXIT_SUCCESS;

    /* Online mode: the on-disk link alone only takes effect after a reload, so also update the
     * running daemon's dependency graph (upstream sends ENABLESERVICE / REM_DEP here). Both
     * services were loaded above, before their description files were located. */
    bool have_status = false;
    service_state_t to_current = SS_STOPPED;
    service_state_t to_target = SS_STOPPED;

    /* The link target is not important to dinit (the directory entry name is the dependency
     * name), but it should be correct: 'waits-for.d' is a configured path and need not be a
     * single path component below the service directory. A fixed "../<name>" only resolves
     * when it is, so the target is derived from the actual dependency directory, with the
     * description's own path as the fallback - the same "reasonable effort" as upstream (a
     * path containing symlinks or ".." may still produce a target that does not resolve, and
     * dinit is unaffected either way).
     * Link to the description file itself (the argument part "@arg" is not part of the file
     * name). */
    char target[PATH_MAX];
    target[0] = '\0';
    {
        char waits_for_d_full[PATH_MAX];
        int wf_n = snprintf(waits_for_d_full, sizeof(waits_for_d_full), "%s/%s", from_dir,
                waits_for_d);
        if (wf_n > 0 && (size_t)wf_n < sizeof(waits_for_d_full)) {
            const char *wf_slash = strrchr(waits_for_d_full, '/');
            size_t spos = (wf_slash != nullptr) ? (size_t)(wf_slash - waits_for_d_full) : 0;
            size_t to_len = strlen(to_path);
            if (wf_slash != nullptr && to_len > spos + 1
                    && strncmp(waits_for_d_full, to_path, spos) == 0
                    && to_path[spos] == '/') {
                int n = snprintf(target, sizeof(target), "../%s", to_path + spos + 1);
                if (n < 0 || (size_t)n >= sizeof(target)) target[0] = '\0';
            }
        }
        if (target[0] == '\0') {
            if (to_path[0] == '/') {
                if (strlen(to_path) >= sizeof(target)) target[0] = '\0';
                else snprintf(target, sizeof(target), "%s", to_path);
            }
            else {
                const char *atpos = strchr(to, '@');
                size_t name_len = (atpos != nullptr) ? (size_t)(atpos - to) : strlen(to);
                int n = snprintf(target, sizeof(target), "../%.*s", (int)name_len, to);
                if (n < 0 || (size_t)n >= sizeof(target)) target[0] = '\0';
            }
        }
        if (target[0] == '\0') {
            /* Refuse instead of truncating: dinit keys the dependency off the link *name*, so a
             * truncated target produces a silently broken link that nothing reports. */
            fputs(DINITCTL_APPNAME ": service name too long for a relative link target\n",
                    stderr);
            result = EXIT_FAILURE;
        }
    }

    if (link_err != 0 && link_err != ENOENT) {
        fputs(DINITCTL_APPNAME ": checking for existing dependency link: ", stderr);
        fputs(link_path, stderr);
        fputs(": ", stderr);
        fputs(strerror(link_err), stderr);
        fputs("\n", stderr);
        result = EXIT_FAILURE;
    }

    if (result == EXIT_SUCCESS && enable) {
        if (exists) {
            fputs(DINITCTL_APPNAME ": service already enabled.\n", stderr);
            result = EXIT_FAILURE;
        }
        else if (symlink(target, link_path) != 0) {
            /* Do the file system side first: if it fails nothing has been changed anywhere, and
             * no service has been started on behalf of an enable that did not happen. */
            fputs(DINITCTL_APPNAME ": could not create symlink at ", stderr);
            fputs(link_path, stderr);
            fputs(": ", stderr);
            fputs(strerror(errno), stderr);
            fputs("\n", stderr);
            result = EXIT_FAILURE;
        }
        else if (socknum >= 0
                && send_dependency_cmd(socknum, &dinit_conn->buffer,
                        dinit_conn->protocol_version, true, from_handle, to_handle,
                        &have_status, &to_current, &to_target) != 0) {
            /* The daemon refused (circular dependency / wrong state). Take the entry back:
             * leaving it would describe a dependency the daemon rejected, and it would be picked
             * up again at the next start. */
            if (unlink(link_path) != 0) {
                fputs(DINITCTL_APPNAME ": note: the dependency entry could not be removed "
                        "again; the next start will still enable this service.\n", stderr);
            }
            result = EXIT_FAILURE;
        }
        else if (verbose) {
            /* Upstream's wording, and it names only the service that was enabled: the source
             * of the dependency is visible in the link path and does not belong in the line. */
            fputs("Service '", stdout);
            fputs(to, stdout);
            fputs("' has been enabled.\n", stdout);
        }
    }
    else if (result == EXIT_SUCCESS) {
        if (!exists) {
            /* Upstream goes straight to unlink() and reports the errno, which for a missing
             * entry is ENOENT; the same words here, with the inspection's errno standing in.
             * Same verdict as before - only the wording moved to upstream's. */
            fputs(DINITCTL_APPNAME ": could not unlink dependency entry ", stderr);
            fputs(link_path, stderr);
            fputs(": ", stderr);
            fputs(strerror(link_err), stderr);
            fputs("\n", stderr);
            result = EXIT_FAILURE;
        }
        else if (unlink(link_path) != 0) {
            /* Same order as enable: the file system side first, so a failure here leaves the
             * runtime graph and the disk in agreement (nothing changed). */
            fputs(DINITCTL_APPNAME ": could not unlink dependency entry ", stderr);
            fputs(link_path, stderr);
            fputs(": ", stderr);
            fputs(strerror(errno), stderr);
            fputs("\n", stderr);
            result = EXIT_FAILURE;
        }
        else if (socknum >= 0
                && send_dependency_cmd(socknum, &dinit_conn->buffer,
                        dinit_conn->protocol_version, false, from_handle, to_handle,
                        &have_status, &to_current, &to_target) != 0) {
            /* Put the entry back, otherwise the daemon has forgotten a dependency that the next
             * start will still create. */
            if (symlink(target, link_path) != 0) {
                fputs(DINITCTL_APPNAME ": note: the service is disabled at runtime, but the "
                        "dependency entry could not be restored; the next start will still "
                        "enable it.\n", stderr);
            }
            result = EXIT_FAILURE;
        }
        else if (verbose) {
            fputs("Service '", stdout);
            fputs(to, stdout);
            fputs("' has been disabled.\n", stdout);
        }
    }

    /* enable/disable changes the target service's target state; report what actually happens
     * next, as upstream does, so "dinitctl disable foo" does not return before foo is gone (and
     * so a failed start is reported instead of looking like a successful enable).
     *
     * The status we act on must be the one from the moment the dependency changed: asking for
     * it separately could interleave with a service event and mis-read the state. v7 returns it
     * with the command reply; older daemons need the extra (racy) query. */
    if (result == EXIT_SUCCESS && socknum >= 0) {
        if (!have_status) {
            if (query_service_state(socknum, &dinit_conn->buffer,
                    dinit_conn->protocol_version, to_handle, &to_current, &to_target) != 0) {
                result = EXIT_FAILURE;
            }
        }
        if (result == EXIT_SUCCESS) {
            if (enable) {
                if (to_target == SS_STARTED && to_current != SS_STARTED
                        && wait_service_state(dinit_conn, to_handle, to, false, verbose) != 0) {
                    result = EXIT_FAILURE;
                }
            }
            else {
                if (to_target != SS_STOPPED) {
                    fputs(DINITCTL_APPNAME ": note: disabled service is not stopping; it may "
                            "have other dependents.\n", stderr);
                }
                else if (to_current != SS_STOPPED
                        && wait_service_state(dinit_conn, to_handle, to, true, verbose) != 0) {
                    result = EXIT_FAILURE;
                }
            }
        }
    }

    return result;
}

static int do_setenv(dinit_conn_t *dinit_conn, dinit_vector_t *env_names, bool unset)
{
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;
    const unsigned hdr_len = 1 + sizeof(envvar_len_t);

    for (size_t idx = 0; idx < env_names->count; idx++) {
        const char *envp = *(const char **)dvec_get(env_names, idx);
        char buf[CPBUFFER_SIZE];
        size_t elen = strlen(envp);
        size_t pos = hdr_len;

        if (pos + elen + 1 >= CPBUFFER_SIZE) {
            fputs(DINITCTL_APPNAME ": environment variable '", stderr);
            fputs(envp, stderr);
            fputs("' too long.\n", stderr);
            return 1;
        }

        buf[0] = (char)CP_CMD_SETENV;
        memset(buf + 1, 0, sizeof(envvar_len_t));
        memcpy(buf + pos, envp, elen);
        pos += elen;

        const char *eq = memchr(envp, '=', elen);
        if (!eq && !unset) {
            buf[pos++] = '=';
            const char *envv = getenv(envp);
            if (envv) {
                size_t vlen = strlen(envv);
                if (pos + vlen >= CPBUFFER_SIZE) {
                    fputs(DINITCTL_APPNAME ": environment variable '", stderr);
                    fputs(envp, stderr);
                    fputs("' too long.\n", stderr);
                    return 1;
                }
                memcpy(buf + pos, envv, vlen);
                pos += vlen;
            }
        }
        else if (eq && unset) {
            fputs(DINITCTL_APPNAME ": environment variable '", stderr);
            fputs(envp, stderr);
            fputs("' must not contain the '=' sign.\n", stderr);
            return 1;
        }

        envvar_len_t envvar_len = (envvar_len_t)(pos - hdr_len);
        memcpy(&buf[1], &envvar_len, sizeof(envvar_len));

        write_all_x(socknum, buf, pos);
        require_reply(rbuffer, socknum);
        if (rbuf_char(rbuffer, 0) == (char)CP_RPLY_BADREQ) {
            fputs(DINITCTL_APPNAME ": failed to export environment.\n", stderr);
            return 1;
        }
        else if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
            return 1;
        }
        rbuf_consume(rbuffer, 1);
    }

    return 0;
}

static int trigger_service(dinit_conn_t *dinit_conn, const char *service_name, bool trigger_value)
{
    
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t handle;
    if (!load_service(dinit_conn, service_name, &handle, nullptr, true)) {
        return 1;
    }

    /* Issue SET_TRIGGER command. */
    {
        membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_SETTRIGGER);
    mb_append_handle(&m, handle);
    mb_append_char(&m, (char)trigger_value);

        write_all_x(socknum, m.data, m.len);

        require_reply(rbuffer, socknum);
        if (rbuf_char(rbuffer, 0) == (char)CP_RPLY_NAK) {
            fputs(DINITCTL_APPNAME ": cannot trigger a service that is not of 'triggered' type.\n", stderr);

            return 1;
        }
        if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_ACK) {
            fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

            return 1;
        }
        rbuf_consume(rbuffer, 1);
    }

    return 0;
}

static int signal_send(dinit_conn_t *dinit_conn, const char *service_name, sig_num_t sig_num)
{
    
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t handle;

    if (!load_service(dinit_conn, service_name, &handle, nullptr, true)) {
        return 1;
    }

    /* Issue SIGNAL command. */
    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_SIGNAL);
    /* The protocol carries the signal as dinit_sig_num_t / sig_num_t, an int: the daemon
     * extracts sizeof(int) bytes here. A 16-bit field shifted the handle two bytes early, so
     * every 'dinitctl signal' request was malformed. Upstream appends the same int. */
    mb_append_data(&m, &sig_num, sizeof(sig_num));
    mb_append_handle(&m, handle);

    write_all_x(socknum, m.data, m.len);

    require_reply(rbuffer, socknum);
    cp_rply_t reply_pkt_h = (cp_rply_t)rbuf_char(rbuffer, 0);
    if (reply_pkt_h == CP_RPLY_SIGNAL_NOPID) {
        fputs(DINITCTL_APPNAME ": could not get valid PID of service; service is not "
                "process-based or is in wrong state.\n", stderr);

        return 1;
    }
    if (reply_pkt_h == CP_RPLY_SIGNAL_BADSIG) {
        fputs(DINITCTL_APPNAME ": provided signal was invalid.\n", stderr);

        return 1;
    }
    if (reply_pkt_h == CP_RPLY_SIGNAL_KILLERR) {
        fputs(DINITCTL_APPNAME ": failed sending signal to service.\n", stderr);

        return 1;
    }
    if (reply_pkt_h != CP_RPLY_ACK) {
        fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

        return 1;
    }
    rbuf_consume(rbuffer, 1);
    return 0;
}

static int signal_list(void)
{
    fputs(DINITCTL_APPNAME ": The following signal names are supported:", stdout);

    int skip_none = 0;
    for (size_t i = 0; i < signal_to_int_map_count; i++) {
        if (skip_none < 2) {
            skip_none += 1;
        }
        else {
            fputs("\n" DINITCTL_APPNAME ": ", stdout);

            char sigpad[16];
            snprintf(sigpad, sizeof(sigpad), "%-5s", signal_to_int_map[i].name);
            fputs(sigpad, stdout);
            fputs("-> ", stdout);
            fprintf(stdout, "%ld", (long)(signal_to_int_map[i].number));
        }
    }
    fputs("\n", stdout);

    return 0;
}

static int cat_service_log(dinit_conn_t *dinit_conn, const char *service_name, bool do_clear)
{
        
    int socknum = dinit_conn->fd;
    cpbuffer_t *rbuffer = &dinit_conn->buffer;

    handle_t handle;
    if (!load_service(dinit_conn, service_name, &handle, nullptr, true)) {
        return 1;
    }

    char flags = do_clear ? 1 : 0;

    /* Issue CATLOG */
    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_CATLOG);
    mb_append_char(&m, flags);
    mb_append_handle(&m, handle);

    write_all_x(socknum, m.data, m.len);

    require_reply(rbuffer, socknum);
    if (rbuf_char(rbuffer, 0) == (char)CP_RPLY_NAK) {
        fputs(DINITCTL_APPNAME ": cannot cat log for service not configured to buffer output.\n", stderr);

        return 1;
    }
    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_SERVICE_LOG) {
        fputs(DINITCTL_APPNAME ": protocol error.\n", stderr);

        return 1;
    }

    fill_buffer_to(rbuffer, socknum, 2 + sizeof(unsigned));
    unsigned bufsize;
    cpbuffer_extract(rbuffer, &bufsize, 2, sizeof(unsigned));
    rbuf_consume(rbuffer, 2 + sizeof(unsigned));

    /* output the log */
    if (bufsize > 0) {
        fflush(stdout);


        bool trailing_nl = false;
        char output_buf[CPBUFFER_SIZE];
        while (bufsize > 0) {
            unsigned l = rbuffer->length;
            if (l == 0) {
                fill_buffer_to(rbuffer, socknum, 1);
            }
            l = ((rbuffer->length) < (bufsize) ? (rbuffer->length) : (bufsize));
            cpbuffer_extract(rbuffer, output_buf, 0, l);
            if (write(STDOUT_FILENO, output_buf, l) < 0) {
                /* Output is going nowhere (closed stdout); nothing to report. */
            }
            rbuf_consume(rbuffer, l);
            bufsize -= l;
            trailing_nl = (output_buf[l - 1] == '\n');
        }

        if (!trailing_nl) {
            fputs("\n(last line is truncated or incomplete)\n", stdout);

        }
    }

    return 0;
}


/* -------------------------------------------------------------------------
 * Protocol / socket helper implementations
 * ------------------------------------------------------------------------- */
static bool write_all_x(int fd, const void *buf, size_t count)
{
    const char *cbuf = (const char *)buf;
    while (count > 0) {
        ssize_t r = write(fd, cbuf, count);
        if (r == -1) { if (errno == EINTR) continue; return false; }
        cbuf += r; count -= (size_t)r;
    }
    return true;
}

static bool fill_buffer_to(cpbuffer_t *buf, int fd, size_t rlength)
{
    for (;;) {
        int r = cpbuffer_fill_to(buf, fd, (unsigned)rlength);
        if (r > 0) return true;
        if (r < 0 && errno == EINTR) continue;   /* a signal is not a read failure */
        if (r == 0) errno = 0;
        return false;
    }
}

static bool fill_some(cpbuffer_t *buf, int fd)
{
    for (;;) {
        int r = cpbuffer_fill(buf, fd);
        if (r > 0) return true;
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) errno = 0;
        return false;
    }
}

static bool wait_for_reply(cpbuffer_t *rbuffer, int fd)
{
    switch (dinit_client_wait_reply(fd, rbuffer)) {
    case DINIT_CLIENT_REPLY_OK:
        return true;
    case DINIT_CLIENT_REPLY_FAILED:
        /* A read failed after the reply started; the caller decides what to do. */
        return false;
    case DINIT_CLIENT_REPLY_CLOSED:
        /* No reply at all. The daemon usually only drops a connection like this when it could
         * not allocate the request buffer, so say that rather than exiting silently. */
        fputs(DINITCTL_APPNAME ": no response from the daemon (it may be out of memory)\n", stderr);
        exit(EXIT_FAILURE);
    case DINIT_CLIENT_REPLY_OOM:
        fputs(DINITCTL_APPNAME ": the daemon is out of memory\n", stderr);
        exit(EXIT_FAILURE);
    }
    return false;
}

static bool wait_for_reply_with_states(cpbuffer_t *rbuffer, int fd, handle_t handle,
        observed_states_t *seen_states)
{
    const unsigned base_pkt_size = 2 + sizeof(handle_t);
    if (!fill_buffer_to(rbuffer, fd, 1)) return false;
    while ((unsigned char)rbuf_char(rbuffer, 0) >= 100) {
        cp_info_t pkt_type = (cp_info_t)rbuf_char(rbuffer, 0);
        if (!fill_buffer_to(rbuffer, fd, 2)) return false;
        unsigned pktlen = (unsigned char)rbuf_char(rbuffer, 1);
        rbuf_consume(rbuffer, 1);
        if (!fill_buffer_to(rbuffer, fd, pktlen)) return false;
        if ((pkt_type == CP_INFO_SERVICEEVENT || pkt_type == CP_INFO_SERVICEEVENT5) && seen_states != nullptr) {

            if (pktlen < base_pkt_size) return false;
            handle_t ev_handle;
            cpbuffer_extract(rbuffer, &ev_handle, 1, sizeof(ev_handle));
            service_event_t event = (service_event_t)rbuf_char(rbuffer, 1 + sizeof(ev_handle));
            if (ev_handle == handle) {
                if (event == SEVT_STOPPED) seen_states->stopped = true;
                if (event == SEVT_STARTED) seen_states->started = true;
                if (event == SEVT_FAILEDSTART) {
                    /* The type byte was consumed above, so rbuffer[0] is the length byte and the
                     * status buffer starts at base_pkt_size (= 2 + sizeof(handle_t)). Inside it:
                     * [2] flags, [3] stop_reason, [4..5] launch stage, [6..] pid or exit info.
                     * Same offsets as process_service_event(); the earlier +2/+5 here read the
                     * flags byte as the stop reason and shifted exit_status by a byte.
                     * pktlen includes the already-consumed type byte, hence avail = pktlen - 1. */
                    unsigned avail = (pktlen > 0) ? (pktlen - 1) : 0;
                    if (avail < base_pkt_size + STATUS_BUFFER_SIZE) return false;
                    stopped_reason_t stop_reason =
                            (stopped_reason_t)rbuf_char(rbuffer, base_pkt_size + 3);
                    uint16_t launch_stage = 0;
                    cpbuffer_extract(rbuffer, &launch_stage, base_pkt_size + 4,
                            sizeof(launch_stage));
                    int exit_status;
                    int exit_si_code = 0;
                    int exit_si_status = 0;
                    cpbuffer_extract(rbuffer, &exit_status, base_pkt_size + 6, sizeof(exit_status));
                    if (pkt_type == CP_INFO_SERVICEEVENT5) {
                        if (avail < base_pkt_size + STATUS_BUFFER5_SIZE) return false;
                        exit_si_code = exit_status;
                        cpbuffer_extract(rbuffer, &exit_si_status,
                                base_pkt_size + 6 + sizeof(exit_si_code), sizeof(exit_si_status));
                    }
                    seen_states->failed_start = true;
                    seen_states->stop_reason = stop_reason;
                    seen_states->launch_stage = launch_stage;
                    seen_states->exit_status = exit_status;
                    seen_states->exit_si_code = exit_si_code;
                    seen_states->exit_si_status = exit_si_status;
                }
            }
        }
        rbuf_consume(rbuffer, pktlen - 1);
    }
    return true;
}

/* The two wait functions above report a failed or closed reply through their return value, and
 * most commands have nothing useful to do with it: once the reply has started failing there is
 * no packet to parse, so carrying on means acting on whatever bytes happened to be in the
 * buffer - a partial status, a stale handle, or the length byte of a packet the daemon never
 * finished sending. Those commands use these instead: report the failure and stop. */
static void require_reply(cpbuffer_t *rbuffer, int fd)
{
    if (!wait_for_reply(rbuffer, fd)) {
        fputs(DINITCTL_APPNAME ": connection to the daemon failed while waiting for a reply\n",
                stderr);
        exit(EXIT_FAILURE);
    }
}

static void require_reply_with_states(cpbuffer_t *rbuffer, int fd, handle_t handle,
        observed_states_t *seen_states)
{
    if (!wait_for_reply_with_states(rbuffer, fd, handle, seen_states)) {
        fputs(DINITCTL_APPNAME ": connection to the daemon failed while waiting for a reply\n",
                stderr);
        exit(EXIT_FAILURE);
    }
}

static bool wait_for_info(cpbuffer_t *rbuffer, int fd)
{
    if (!fill_buffer_to(rbuffer, fd, 2)) return false;
    if ((unsigned char)rbuf_char(rbuffer, 0) < 100) return false;
    unsigned pktlen = (unsigned char)rbuf_char(rbuffer, 1);
    return fill_buffer_to(rbuffer, fd, pktlen);
}

static uint16_t check_protocol_version(int minversion, int maxversion, cpbuffer_t *rbuffer, int fd)
{
    /* dinit_client_check_version() reports the specific cause (write failure, read failure,
     * protocol error, client too old, server too old) and exits; flattening every failure to
     * version 0 and returning normally meant the caller dispatched the requested command
     * anyway, so a daemon that never answered the version query was still sent packets.
     * Upstream treats a failed negotiation as fatal. */
    return dinit_client_check_version(DINITCTL_APPNAME, minversion, maxversion, rbuffer, fd);
}

static char *read_string_from_buffer(int socknum, cpbuffer_t *rbuffer, uint32_t length)
{
    ha_string_t r;
    ha_string_init(&r);
    size_t rb_len = rbuffer->length;
    if (rb_len >= length) {
        if (!ha_string_append_parts(&r, cpbuffer_get_ptr(rbuffer, 0), length)) {
            ha_string_free(&r);
            return nullptr;
        }
        rbuf_consume(rbuffer, length);
        return ha_string_release(&r);
    }
    if (!ha_string_append_parts(&r, cpbuffer_get_ptr(rbuffer, 0), rb_len)) {
        ha_string_free(&r);
        return nullptr;
    }
    uint32_t rlen = length - (uint32_t)rb_len;
    uint32_t clen = 0;
    while (rlen > 0) {
        rbuf_consume(rbuffer, rbuffer->length);
        if (!fill_some(rbuffer, socknum)) { ha_string_free(&r); return nullptr; }
        char *bptr = cpbuffer_get_ptr(rbuffer, 0);
        clen = (uint32_t)rbuffer->length;
        if (clen > rlen) clen = rlen;
        if (!ha_string_append_parts(&r, bptr, clen)) {
            ha_string_free(&r);
            return nullptr;
        }
        rlen -= clen;
    }
    rbuf_consume(rbuffer, clen);
    return ha_string_release(&r);
}

static char *get_daemon_cwd(int socknum, cpbuffer_t *rbuffer)
{
    char buf[1] = { (char)CP_CMD_QUERY_LOAD_MECH };
    if (!write_all_x(socknum, buf, 1)) return nullptr;
    if (!wait_for_reply(rbuffer, socknum)) return nullptr;
    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_LOADER_MECH) return nullptr;
    if (!fill_buffer_to(rbuffer, socknum, 2 + sizeof(uint32_t))) return nullptr;
    if (rbuf_char(rbuffer, 1) != SSET_TYPE_DIRLOAD) return nullptr;
    uint32_t pktsize;
    cpbuffer_extract(rbuffer, &pktsize, 2, sizeof(uint32_t));
    if (!fill_buffer_to(rbuffer, socknum, 2 + sizeof(uint32_t) * 3)) return nullptr;
    uint32_t cwd_len;
    cpbuffer_extract(rbuffer, &cwd_len, 2 + sizeof(uint32_t) * 2, sizeof(uint32_t));
    rbuf_consume(rbuffer, 2 + sizeof(uint32_t) * 3);
    pktsize -= 2 + (uint32_t)(sizeof(uint32_t) * 3);
    if (cwd_len == 0) return nullptr;
    _cleanup_free_ char *dinit_cwd = read_string_from_buffer(socknum, rbuffer, cwd_len);
    pktsize -= cwd_len;
    while (pktsize > 0) {
        size_t avail = rbuffer->length;
        if (avail >= pktsize) { rbuf_consume(rbuffer, pktsize); pktsize = 0; }
        else {
            pktsize -= (uint32_t)avail;
            rbuf_consume(rbuffer, avail);
            if (!fill_some(rbuffer, socknum)) return nullptr;
        }
    }
    char *result = dinit_cwd;
    dinit_cwd = nullptr;
    return result;
}

static char *get_service_description_dir(int socknum, cpbuffer_t *rbuffer, handle_t service_handle)
{
    membuf_t m;
    mb_init(&m);
    mb_append_char(&m, (char)CP_CMD_QUERYSERVICEDSCDIR);
    mb_append_char(&m, 0);
    mb_append_handle(&m, service_handle);
    if (!write_all_x(socknum, m.data, m.len)) return nullptr;
    if (!wait_for_reply(rbuffer, socknum)) return nullptr;
    if (rbuf_char(rbuffer, 0) != (char)CP_RPLY_SVCDSCDIR) return nullptr;
    rbuf_consume(rbuffer, 1);
    if (!fill_buffer_to(rbuffer, socknum, sizeof(uint32_t))) return nullptr;
    uint32_t sdir_len;
    cpbuffer_extract(rbuffer, &sdir_len, 0, sizeof(uint32_t));
    rbuf_consume(rbuffer, sizeof(uint32_t));
    _cleanup_ha_string_ ha_string_t result;
    ha_string_init(&result);
    size_t needed = sdir_len;
    while (needed > 0) {
        size_t available = rbuffer->length;
        if (available == 0) {
            if (!fill_some(rbuffer, socknum)) return nullptr;
            available = rbuffer->length;
        }
        size_t to_use = available < needed ? available : needed;
        if (!ha_string_append_parts(&result, cpbuffer_get_ptr(rbuffer, 0), to_use)) {
            return nullptr;
        }
        rbuf_consume(rbuffer, to_use);
        needed -= to_use;
    }
    if (result.str_len == 0) return nullptr;
    if (result.str_data[0] != '/') {
        _cleanup_free_ char *dinit_cwd = get_daemon_cwd(socknum, rbuffer);
        if (dinit_cwd == nullptr) return nullptr;
        return combine_paths_cstr(dinit_cwd, result.str_data);
    }
    /* Return an owned copy: the previous version handed out the string's internal pointer and
     * leaked the string itself, and the callers never freed it (they cannot tell which of the
     * two return forms they got). */
    return strdup(ha_string_cstr(&result));
}

/* Reads the daemon's environment into `menv`. The daemon's copy is authoritative: dinitctl
 * resolves description variables against it exactly as the daemon would, so a partial or
 * malformed reply must fail rather than substitute wrongly -- which is what the shared
 * routine enforces. */
static bool get_remote_env(int csfd, cpbuffer_t *rbuffer, environment_t *menv)
{
    dinit_client_result_t r = dinit_client_get_remote_env(csfd, rbuffer, menv);
    if (r == DINIT_CLIENT_OK) {
        return true;
    }
    if (r == DINIT_CLIENT_ERR_NOMEM) {
        fputs(DINITCTL_APPNAME ": out of memory\n", stderr);
    }
    return false;
}

