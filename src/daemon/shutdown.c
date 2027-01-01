/* shutdown: ask the running dinit daemon to change system state.
 *
 * Talks to the daemon over the Unix control socket at SYSCONTROLSOCKET.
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
#include <poll.h>

#include <sys/reboot.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

#include <mconfig.h>
#include <daemon/dinit.h>
#include <core/c23_ext.h>
#include <core/cpbuffer.h>
#include <core/dinit-util.h>
#include <service/baseproc-sys.h>
#include <core/event-loop.h>
#include <service/service-constants.h>

#include "subproc-buffer.h"
#include <control/control-cmds.h>
#include <control/control-datatypes.h>
#include <control/dinit-client.h>

/* --------------------------------------------------------------------------
 * Control protocol constants
 * -------------------------------------------------------------------------- */

#define CPBUFFER_SIZE 1024

#define SHUTDOWN_APPNAME "shutdown"

/* --------------------------------------------------------------------------
 * Process execution helpers
 * -------------------------------------------------------------------------- */

typedef struct run_process_state {
    bool dc23_terminated;
    dinit_proc_status_t status;
    dinit_child_watcher_t dc23_watcher;
    dinit_fd_watcher_t out_watcher;
    dc23_child_buf_t *dc23_sub_buf;
    bool dc23_in_overrun;
    int pipe_read_fd;
    bool dc23_have_pipe;
} run_process_state_t;

static dinit_rearm_t run_process_out_cb(int fd, [[maybe_unused]] unsigned revents, void *user)
{
    run_process_state_t *st = (run_process_state_t *)user;
    dc23_child_buf_t *dc23_sub_buf = st->dc23_sub_buf;

    if (st->dc23_in_overrun) {
        char buf[128];
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
            return DINIT_REARM_NONE;
        }
        if (r < 0) return DINIT_REARM_REARM;
        if (subproc_buffer_resume_from_newline(dc23_sub_buf, buf, (int)r)) {
            st->dc23_in_overrun = false;
        }
        return DINIT_REARM_REARM;
    }

    int fr = subproc_buffer_get_free(dc23_sub_buf);
    if (fr == 0) {
        /* Full: keep what is in the buffer (up to the last complete line), record that output
         * was dropped, and discard input until the next newline so the notice stays truthful. */
        subproc_buffer_mark_overflow(dc23_sub_buf);
        st->dc23_in_overrun = true;
        return DINIT_REARM_REARM;
    }
    char *ptr = subproc_buffer_get_ptr(dc23_sub_buf, dc23_sub_buf->len);
    int to_end = SUBPROC_BUFSIZE - (int)(ptr - dc23_sub_buf->buf);
    int n = (fr < to_end) ? fr : to_end;
    ssize_t r = read(fd, ptr, (size_t)n);
    if (r == 0) return DINIT_REARM_NONE;
    if (r < 0) {
        /* EINTR means the read was interrupted, not that the stream ended: dropping the
         * watcher there loses everything the child writes afterwards. */
        if (errno == EAGAIN || errno == EINTR) return DINIT_REARM_REARM;
        return DINIT_REARM_NONE;
    }
    dc23_sub_buf->len += (int)r;
    subproc_buffer_set_enabled(dc23_sub_buf, true);
    return DINIT_REARM_REARM;
}

static void run_process_child_cb([[maybe_unused]] pid_t pid,
        const dinit_proc_status_t *status, void *user)
{
    run_process_state_t *st = (run_process_state_t *)user;
    st->dc23_terminated = true;
    st->status = *status;
}

/* Block until pid exits and report its status the same way the signalfd path does. Used only
 * when the child watcher could not be registered: without it there is no callback to set
 * run_process_state_t.terminated, and waiting for the event loop would never return.
 *
 * The wait must keep the output pipe drained. The child's stdout/stderr are the pipe and the
 * only reader was the event loop watcher that just failed to register, so a script that
 * writes more than the pipe holds would block in write() while we block in waitid() -- a
 * deadlock with each side waiting for the other. */
static bool wait_child_status_blocking(pid_t pid, int read_fd, dc23_child_buf_t *dc23_sub_buf,
        dinit_proc_status_t *out)
{
    siginfo_t info;
    memset(&info, 0, sizeof info);

    bool drainable = read_fd >= 0;

    for (;;) {
        pid_t r = waitid(P_PID, (id_t)pid, &info, drainable ? (WEXITED | WNOHANG) : WEXITED);
        if (r == 0) {
            if (info.si_pid != 0) break;
        }
        else if (errno != EINTR) {
            return false;
        }
        if (!drainable) {
            /* No pipe to service: the blocking waitid() above cannot have returned without a
             * status, so this only runs after an EINTR. */
            continue;
        }

        /* Keep the pipe drained. The child's stdout/stderr is this pipe and the only reader
         * was the event loop watcher that failed to register. The parent end is non-blocking
         * but the child end is not, so a chatty child blocks in write() until we read here;
         * not reading would turn the wait into a deadlock. */
        struct pollfd pfd;
        pfd.fd = read_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        poll(&pfd, 1, 100);

        char buf[4096];
        ssize_t n = read(read_fd, buf, sizeof buf);
        if (n == 0) {
            /* EOF: the child closed (or inherited no copy of) its end but has not exited.
             * Nothing more will ever arrive, so stop polling this fd entirely -- otherwise
             * every 100 ms would report POLLHUP and read 0 again until the child exits.
             * The descriptor is not closed here: run_process() owns it and closes it once,
             * after removing the watcher. Closing it in both places could close an unrelated
             * descriptor that reused the number in between. */
            drainable = false;
        }
        else if (n > 0) {
            /* Respect the ring buffer's capacity: append_raw does not check it, and letting
             * len pass SUBPROC_BUFSIZE would corrupt pos/len. Output beyond the buffer is
             * dropped rather than left unread -- unread bytes would block the child. */
            int free = subproc_buffer_get_free(dc23_sub_buf);
            if (free < (int)n) {
                if (free < 0) free = 0;
                n = free;
            }
            if (n > 0) {
                subproc_buffer_append_raw(dc23_sub_buf, buf, (int)n);
                while (dc23_sub_buf->len > 0) {
                    int before = dc23_sub_buf->len;
                    subproc_buffer_flush_to_fd(dc23_sub_buf->dc23_out_fd, dc23_sub_buf);
                    if (dc23_sub_buf->len == before) break;
                }
            }
        }
    }

    if (info.si_code == CLD_EXITED) {
        out->dc23_did_exit = true;
        out->dc23_exit_phase = info.si_status;
    }
    else if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
        out->did_term = true;
        out->dc23_term_signal = info.si_status;
        if (info.si_code == CLD_DUMPED) out->dc23_did_fail = true;
    }
    return true;
}

static dinit_proc_status_t dc23_run_task(const char *dc23_prog_args[], dinit_event_loop_t *loop,
        dc23_child_buf_t *dc23_sub_buf)
{
    run_process_state_t st = {0};
    st.dc23_sub_buf = dc23_sub_buf;
    st.pipe_read_fd = -1;
    st.dc23_have_pipe = false;
    st.dc23_watcher = DINIT_WATCHER_INVALID;
    st.out_watcher = DINIT_WATCHER_INVALID;

    int dc23_pipefds[2];
    if (pipe2(dc23_pipefds, O_NONBLOCK) == -1) {
        subproc_buffer_append(dc23_sub_buf, "Warning: ");
        subproc_buffer_append(dc23_sub_buf, dc23_prog_args[0]);
        subproc_buffer_append(dc23_sub_buf, ": could not create pipe for subprocess output\n");
    } else {
        st.dc23_have_pipe = true;
        st.pipe_read_fd = dc23_pipefds[0];
    }

    if (st.dc23_have_pipe) {
        st.out_watcher = dinit_event_loop_add_fd(loop, st.pipe_read_fd, DINIT_EV_READ,
                run_process_out_cb, &st);
        if (st.out_watcher == DINIT_WATCHER_INVALID) {
            subproc_buffer_append(dc23_sub_buf, "Warning: could not create output watch for subprocess\n");
            close(dc23_pipefds[0]);
            close(dc23_pipefds[1]);
            st.dc23_have_pipe = false;
        }
    }

    pid_t dc23_ch_pid = fork();
    if (dc23_ch_pid == 0) {
        /* child */
        if (st.dc23_have_pipe) {
            /* The parent end is non-blocking so the event loop can read opportunistically;
             * the child end must be blocking, or a program writing more than the pipe holds
             * gets EAGAIN and silently loses the tail of its output. O_NONBLOCK lives on the
             * open file description, so it has to be cleared here, in the writer. */
            bool blocking_writer = false;
            int fl = fcntl(dc23_pipefds[1], F_GETFL);
            if (fl != -1 && fcntl(dc23_pipefds[1], F_SETFL, fl & ~O_NONBLOCK) != -1) {
                blocking_writer = true;
            }
            if (dup2(dc23_pipefds[1], STDOUT_FILENO) == -1
                    || dup2(dc23_pipefds[1], STDERR_FILENO) == -1) {
                _exit(1);
            }
            /* pipe2() can return a standard number when the parent started with one closed
             * (e.g. fd 2 closed => {2,3}); an unconditional close(pipefds[0]) would then shut
             * the stderr that was just redirected to the pipe. Leave the low three alone. */
            if (dc23_pipefds[0] > STDERR_FILENO) close(dc23_pipefds[0]);
            if (dc23_pipefds[1] > STDERR_FILENO) close(dc23_pipefds[1]);
            if (!blocking_writer) {
                /* Not fatal: the program still runs, it may just lose output that exceeds
                 * the pipe. Say so instead of leaving the operator to wonder. */
                dprintf(STDERR_FILENO,
                        "Warning: could not set the output pipe to blocking mode; "
                        "output may be truncated\n");
            }
        }
        /* execv(2) is declared 'char *const argv[]' although it never writes through it; the
         * array here is const-qualified. Round-trip through uintptr_t so the const-correct
         * array can be passed without an explicit const-dropping cast. */
        execv(dc23_prog_args[0], (char *const *)(uintptr_t)dc23_prog_args);
        printf("Failed to execute subprocess: ");
        perror(dc23_prog_args[0]);
        _exit(1);
    }

    if (st.dc23_have_pipe) {
        close(dc23_pipefds[1]);
    }

    if (dc23_ch_pid < 0) {
        /* Nothing was started; waiting for a child that does not exist would never end. */
        subproc_buffer_append(dc23_sub_buf, "Warning: could not fork for ");
        subproc_buffer_append(dc23_sub_buf, dc23_prog_args[0]);
        subproc_buffer_append(dc23_sub_buf, "\n");
        st.dc23_terminated = true;
    }
    else {
        st.dc23_watcher = dinit_event_loop_add_child(loop, dc23_ch_pid, run_process_child_cb, &st);
        if (st.dc23_watcher == DINIT_WATCHER_INVALID) {
            /* No exit notification will arrive, so the loop below would spin forever and
             * shutdown would hang. Reap the child synchronously instead. */
            if (!wait_child_status_blocking(dc23_ch_pid, st.dc23_have_pipe ? st.pipe_read_fd : -1,
                    dc23_sub_buf, &st.status)) {
                /* waitid() failed for a reason other than EINTR, so nothing is known about
                 * the child: it may still be running. It must not outlive shutdown -- kill it
                 * and wait once more instead of reporting a termination that never happened. */
                kill(dc23_ch_pid, SIGKILL);
                if (!wait_child_status_blocking(dc23_ch_pid,
                        st.dc23_have_pipe ? st.pipe_read_fd : -1, dc23_sub_buf, &st.status)) {
                    subproc_buffer_append(dc23_sub_buf, "Warning: could not wait for ");
                    subproc_buffer_append(dc23_sub_buf, dc23_prog_args[0]);
                    subproc_buffer_append(dc23_sub_buf, "; it may still be running\n");
                    st.status.dc23_did_fail = true;
                }
            }
            st.dc23_terminated = true;
        }

        while (!st.dc23_terminated) {
            if (dinit_event_loop_run(loop) < 0) {
                /* No callback will arrive any more (persistent epoll failure), so waiting is
                 * pointless: reap the child synchronously instead of spinning. */
                if (!wait_child_status_blocking(dc23_ch_pid, st.dc23_have_pipe ? st.pipe_read_fd : -1,
                        dc23_sub_buf, &st.status)) {
                    subproc_buffer_append(dc23_sub_buf, "Warning: could not wait for ");
                    subproc_buffer_append(dc23_sub_buf, dc23_prog_args[0]);
                    subproc_buffer_append(dc23_sub_buf, "\n");
                }
                st.dc23_terminated = true;
            }
        }
    }

    if (st.dc23_have_pipe) {
        /* The child may exit before we had a chance to read its last output: drain the pipe
         * so that e.g. "Failed to execute subprocess" / perror() output is not lost. */
        for (;;) {
            int fr = subproc_buffer_get_free(dc23_sub_buf);
            if (fr <= 0) break;
            char *ptr = subproc_buffer_get_ptr(dc23_sub_buf, dc23_sub_buf->len);
            int to_end = SUBPROC_BUFSIZE - (int)(ptr - dc23_sub_buf->buf);
            int n = (fr < to_end) ? fr : to_end;
            ssize_t r = read(st.pipe_read_fd, ptr, (size_t)n);
            if (r <= 0) break;
            dc23_sub_buf->len += (int)r;
        }
        subproc_buffer_set_enabled(dc23_sub_buf, true);
        dinit_event_loop_remove_fd(loop, st.out_watcher);
        close(st.pipe_read_fd);
    }
    if (st.dc23_watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_child(loop, st.dc23_watcher);
    }

    return st.status;
}

static void dc23_unmount_disks(dinit_event_loop_t *loop, dc23_child_buf_t *dc23_sub_buf)
{
    const char *dc23_unmount_args[] = { "/bin/umount", "-a", "-r", nullptr };
    dc23_run_task(dc23_unmount_args, loop, dc23_sub_buf);
}

static void dc23_swap_off(dinit_event_loop_t *loop, dc23_child_buf_t *dc23_sub_buf)
{
    const char *dc23_swapoff_args[] = { "/sbin/swapoff", "-a", nullptr };
    dc23_run_task(dc23_swapoff_args, loop, dc23_sub_buf);
}

/* --------------------------------------------------------------------------
 * Feature detection macros (Linux-only)
 * -------------------------------------------------------------------------- */

#if defined(RB_POWER_OFF) || defined(RB_POWEROFF) || defined(RB_POWER_DOWN)
#define POWER_OFF_SUPPORTED 1
#define POWER_OFF_IS_DEFAULT 1
#else
#define POWER_OFF_SUPPORTED 0
#define POWER_OFF_IS_DEFAULT 0
#endif

#if defined(RB_HALT_SYSTEM) || defined(RB_HALT)
#define HALT_SUPPORTED 1
#if !POWER_OFF_IS_DEFAULT
#define HALT_IS_DEFAULT 1
#else
#define HALT_IS_DEFAULT 0
#endif
#else
#define HALT_SUPPORTED 0
#define HALT_IS_DEFAULT 0
#endif

#if POWER_OFF_IS_DEFAULT || HALT_IS_DEFAULT
#define REBOOT_IS_DEFAULT 0
#else
#define REBOOT_IS_DEFAULT 1
#endif

static bool dc23_reboot_cmd_unsupported(dc23_halt_type_t type)
{
    switch (type) {
#if !HALT_SUPPORTED
    case SDT_HALT:
        return true;
#endif
#if !POWER_OFF_SUPPORTED
    case SDT_POWEROFF:
        return true;
#endif
#ifndef RB_KEXEC
    case SDT_KEXEC:
        return true;
#endif
    default:
        return false;
    }
}

/* --------------------------------------------------------------------------
 * Timer callback
 * -------------------------------------------------------------------------- */

static void timeout_timer_cb(void *user)
{
    *(bool *)user = true;
}

/* --------------------------------------------------------------------------
 * System shutdown
 * -------------------------------------------------------------------------- */

static void dc23_do_sys_halt(dc23_halt_type_t dc23_halt_type)
{
    sigset_t dc23_allsigs;
    sigfillset(&dc23_allsigs);
    sigprocmask(SIG_SETMASK, &dc23_allsigs, nullptr);

    bool dc23_soft_reboot = false;
    int dc23_reboot_type = RB_AUTOBOOT;
    const char *dc23_halt_type_arg = "reboot";

#if defined(RB_POWER_OFF)
    if (dc23_halt_type == SDT_POWEROFF) {
        dc23_reboot_type = RB_POWER_OFF;
        dc23_halt_type_arg = "poweroff";
    }
#elif defined(RB_POWEROFF)
    if (dc23_halt_type == SDT_POWEROFF) {
        dc23_reboot_type = RB_HALT | RB_POWEROFF;
        dc23_halt_type_arg = "poweroff";
    }
#elif defined(RB_POWERDOWN)
    if (dc23_halt_type == SDT_POWEROFF) {
        dc23_reboot_type = RB_HALT | RB_POWERDOWN;
        dc23_halt_type_arg = "poweroff";
    }
#endif

#if defined(RB_HALT_SYSTEM)
    if (dc23_halt_type == SDT_HALT) {
        dc23_reboot_type = (int)RB_HALT_SYSTEM;
        dc23_halt_type_arg = "halt";
    }
#elif defined(RB_HALT)
    if (dc23_halt_type == SDT_HALT) {
        dc23_reboot_type = RB_HALT;
        dc23_halt_type_arg = "halt";
    }
#endif

#if defined(RB_KEXEC)
    if (dc23_halt_type == SDT_KEXEC) {
        dc23_reboot_type = RB_KEXEC;
    }
#endif

    if (dc23_halt_type == SDT_SOFTREBOOT) {
        dc23_halt_type_arg = "soft";
        dc23_soft_reboot = true;
    }

    int dc23_consfd = open("/dev/console", O_WRONLY);
    if (dc23_consfd != STDOUT_FILENO && dc23_consfd != -1) {
        dup2(dc23_consfd, STDOUT_FILENO);
    }
    if (dc23_consfd != -1 && dc23_consfd != STDOUT_FILENO) {
        close(dc23_consfd);
    }

    dinit_event_loop_t *loop = dinit_event_loop_new();
    if (loop == nullptr) {
        /* Without a loop there are no timers, no child watchers and no output buffering.
         * Shutdown still has to happen, so run the same sequence synchronously: ask, wait
         * a fixed grace period, insist. */
        static const char msg[] =
                "Unable to create the event loop; shutting down without it.\n";
        (void)!write(STDOUT_FILENO, msg, sizeof msg - 1);
        kill(-1, SIGTERM);
        struct timespec grace = { .tv_sec = 1, .tv_nsec = 0 };
        nanosleep(&grace, nullptr);
        kill(-1, SIGKILL);
        sync();
        reboot(dc23_reboot_type);   /* If this fails there is nothing left to try. */
        for (;;) pause();
    }
    dc23_child_buf_t dc23_sub_buf;
    subproc_buffer_init(&dc23_sub_buf, loop, STDOUT_FILENO);

    subproc_buffer_append(&dc23_sub_buf, "Sending TERM/KILL to all processes...\n");
    kill(-1, SIGTERM);

    bool dc23_deadline_reached = false;

    dinit_timeval_t deadline;
    dinit_timeval_now(&deadline);
    deadline.sec += 1;

    dinit_timer_watcher_t timer = dinit_event_loop_add_timer(loop, &deadline,
            timeout_timer_cb, &dc23_deadline_reached);
    if (timer == DINIT_WATCHER_INVALID) {
        /* No timer means no callback: waiting for one would never end. Without memory for a
         * timer, go straight to SIGKILL -- a shutdown that hangs is the worse failure. */
        subproc_buffer_append(&dc23_sub_buf, "Unable to arm the shutdown timeout; "
                "sending KILL without waiting.\n");
    }

    while (!dc23_deadline_reached && timer != DINIT_WATCHER_INVALID) {
        if (dinit_event_loop_run(loop) < 0) {
            /* The timeout can never fire now; proceeding to SIGKILL is the safe way out. */
            break;
        }
    }
    if (timer != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_timer(loop, timer);
    }

    kill(-1, SIGKILL);

    const char *const dc23_hook_paths[] = {
        "/etc/dinit/shutdown-hook",
        "/lib/dinit/shutdown-hook"
    };

    bool dc23_do_unmount_ourself = true;
    const mode_t dc23_execmask = S_IXOTH | S_IXGRP | S_IXUSR;
    struct stat dc23_statbuf;

    for (size_t i = 0; i < sizeof(dc23_hook_paths) / sizeof(dc23_hook_paths[0]); i++) {
        if (lstat(dc23_hook_paths[i], &dc23_statbuf) == 0 && (dc23_statbuf.st_mode & dc23_execmask) != 0) {
            subproc_buffer_append(&dc23_sub_buf, "Executing shutdown hook...\n");
            const char *dc23_prog_args[] = { dc23_hook_paths[i], dc23_halt_type_arg, nullptr };
            dinit_proc_status_t r = dc23_run_task(dc23_prog_args, loop, &dc23_sub_buf);
            if (r.dc23_did_exit && r.dc23_exit_phase == 0) {
                dc23_do_unmount_ourself = false;
            }
            break;
        }
    }

    if (dc23_do_unmount_ourself) {
        subproc_buffer_append(&dc23_sub_buf, "Turning off swap...\n");
        dc23_swap_off(loop, &dc23_sub_buf);
        subproc_buffer_append(&dc23_sub_buf, "Unmounting disks...\n");
        dc23_unmount_disks(loop, &dc23_sub_buf);
    }

    sync();

    if (dc23_soft_reboot) {
        subproc_buffer_destroy(&dc23_sub_buf);
        dinit_event_loop_free(loop);
        exit(0);
    }

    subproc_buffer_append(&dc23_sub_buf, "Issuing shutdown via kernel...\n");
    /* Deliberately ignoring the result: this is a best-effort flush of the messages queued so
     * far, and a dead event loop is not a reason to refuse the reboot. */
    (void)dinit_event_loop_run(loop);

    if (reboot(dc23_reboot_type) != 0) {
        subproc_buffer_append(&dc23_sub_buf, "reboot: ");
        subproc_buffer_append(&dc23_sub_buf, strerror(errno));
        if (dc23_halt_type == SDT_KEXEC) {
            subproc_buffer_append(&dc23_sub_buf,
                    "\nIt is possible that no suitable kernel image was loaded before"
                    "\nreboot with kexec was attempted.\n");
        } else {
            subproc_buffer_append(&dc23_sub_buf, "\n");
        }
        while (true) {
            if (dinit_event_loop_run(loop) < 0) {
                /* Stay alive as PID 1 but stop hammering a dead epoll descriptor. */
                sleep(1);
            }
        }
    }

    subproc_buffer_destroy(&dc23_sub_buf);
    dinit_event_loop_free(loop);
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    bool dc23_show_help = false;
    bool dc23_sys_halt = false;
    bool dc23_use_passed_cfd = false;

#if POWER_OFF_IS_DEFAULT
    dc23_halt_type_t dc23_halt_type = SDT_POWEROFF;
#elif HALT_IS_DEFAULT
    dc23_halt_type_t dc23_halt_type = SDT_HALT;
#else
    dc23_halt_type_t dc23_halt_type = SDT_REBOOT;
#endif

    static const char dc23_reboot_execname[] = SHUTDOWN_PREFIX "reboot";
    static const char dc23_soft_reboot_execname[] = SHUTDOWN_PREFIX "soft-reboot";

    const char *dc23_execname = dc23_base_name(argv[0]);
    if (strcmp(dc23_execname, dc23_reboot_execname) == 0) {
        dc23_halt_type = SDT_REBOOT;
    } else if (strcmp(dc23_execname, dc23_soft_reboot_execname) == 0) {
        dc23_halt_type = SDT_SOFTREBOOT;
    }

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--help") == 0) {
                dc23_show_help = true;
                break;
            }
            if (strcmp(argv[i], "--system") == 0) {
                dc23_sys_halt = true;
            } else if (strcmp(argv[i], "-r") == 0) {
                dc23_halt_type = SDT_REBOOT;
            } else if (strcmp(argv[i], "-h") == 0) {
                dc23_halt_type = SDT_HALT;
            } else if (strcmp(argv[i], "-p") == 0) {
                dc23_halt_type = SDT_POWEROFF;
            } else if (strcmp(argv[i], "-s") == 0) {
                dc23_halt_type = SDT_SOFTREBOOT;
            } else if (strcmp(argv[i], "-k") == 0) {
                dc23_halt_type = SDT_KEXEC;
            } else if (strcmp(argv[i], "--use-passed-cfd") == 0) {
                dc23_use_passed_cfd = true;
            } else {
                fprintf(stderr, "Unrecognized command-line parameter: %s\n", argv[i]);
                return 1;
            }
        } else {
            dc23_show_help = true;
        }
    }

    if (dc23_show_help) {
        printf("%s :   shutdown the system\n"
               "  --help           : show this help\n"
#if REBOOT_IS_DEFAULT
               "  -r               : reboot (default).\n"
#else
               "  -r               : reboot.\n"
#endif
               "  -s               : soft-reboot (restart dinit with same boot-time arguments).\n"
#if HALT_SUPPORTED && HALT_IS_DEFAULT
               "  -h               : halt system (default).\n"
#elif HALT_SUPPORTED
               "  -h               : halt system.\n"
#else
               "  -h               : halt (not supported on this system).\n"
#endif
#if POWER_OFF_SUPPORTED
               "  -p               : power down (default).\n"
#else
               "  -p               : power down (not supported on this system).\n"
#endif
#if defined(RB_KEXEC)
               "  -k               : execute kernel loaded via kexec.\n"
#else
               "  -k               : execute new kernel (not supported on this system).\n"
#endif
               "  --use-passed-cfd : use the socket file descriptor identified by the DINIT_CS_FD\n"
               "                     environment variable to communicate with the init daemon.\n"
               "  --system         : perform shutdown immediately, instead of issuing shutdown\n"
               "                     command to the init program. Not recommended for normal use.\n",
               dc23_execname);
        return 1;
    }

    /* Checked before the --system branch: that path drives reboot(2) itself and would
     * otherwise accept a type this build cannot perform. */
    if (dc23_reboot_cmd_unsupported(dc23_halt_type)) {
        fprintf(stderr, "Unsupported shutdown type\n");
        return 1;
    }

    if (dc23_sys_halt) {
        dc23_do_sys_halt(dc23_halt_type);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    int dc23_socknum = -1;
    if (dc23_use_passed_cfd) {
        dc23_socknum = dinit_client_passed_cfd();
        if (dc23_socknum == -1) {
            dc23_use_passed_cfd = false;
        }
    }

    if (!dc23_use_passed_cfd) {
        dc23_socknum = socket(AF_UNIX, SOCK_STREAM, 0);
        if (dc23_socknum == -1) {
            perror("socket");
            return 1;
        }

        const char *naddr = SYSCONTROLSOCKET;
        struct sockaddr_un name;
        name.sun_family = AF_UNIX;
        strcpy(name.sun_path, naddr);
        int dc23_sunlen = (int)(offsetof(struct sockaddr_un, sun_path) + strlen(naddr) + 1);

        int connr = connect(dc23_socknum, (struct sockaddr *)&name, (socklen_t)dc23_sunlen);
        if (connr == -1) {
            perror("connect");
            return 1;
        }
    }

    _cleanup_cpbuffer_ dc23_ringbuf_t dc23_rbuffer;
    if (!cpbuffer_init(&dc23_rbuffer, CPBUFFER_SIZE)) {
        fprintf(stderr, "shutdown: out of memory\n");
        return 1;
    }

    dinit_client_check_version(SHUTDOWN_APPNAME, 1, 5, &dc23_rbuffer, dc23_socknum);

    char buf[2];
    buf[0] = (char)CP_CMD_SHUTDOWN;
    buf[1] = (char)dc23_halt_type;

    printf("Issuing shutdown command...\n");
    dinit_client_write_all_x(SHUTDOWN_APPNAME, dc23_socknum, buf, 2);

    dinit_client_wait_for_reply(SHUTDOWN_APPNAME, &dc23_rbuffer, dc23_socknum);

    if ((unsigned char)cpbuffer_get_char(&dc23_rbuffer, 0) != CP_RPLY_ACK) {
        fprintf(stderr, "shutdown: control socket protocol error\n");
        return 1;
    }

    while (true) {
        pause();
    }

    return 0;
}
