/* shutdown: shut down the system.
 *
 * This utility communicates with the dinit daemon via a unix socket (specified
 * in SYSCONTROLSOCKET).
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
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
#include <core/dinit-util.h>
#include <service/baseproc-sys.h>
#include <core/event-loop.h>
#include <service/service-constants.h>
#include <control/control-datatypes.h>

/* --------------------------------------------------------------------------
 * Control protocol constants (TODO: share with a converted control-cmds.h)
 * -------------------------------------------------------------------------- */

enum {
    CP_QUERYVERSION = 0,
    CP_SHUTDOWN     = 10
};

enum {
    CP_ACK       = 50,
    CP_CPVERSION = 58
};

/* Information packets have type >= 100. */
enum {
    CP_SERVICEEVENT = 100
};

/* --------------------------------------------------------------------------
 * Minimal circular buffer (cpbuffer replacement for this translation unit)
 * -------------------------------------------------------------------------- */

#define CPBUFFER_SIZE 1024

typedef struct cpbuffer {
    char buf[CPBUFFER_SIZE];
    int len;
    int pos;
} cpbuffer_t;

static void cpb_init(cpbuffer_t *b)
{
    b->len = 0;
    b->pos = 0;
}

__attribute__((unused)) static int cpb_get_length(const cpbuffer_t *b)
{
    return b->len;
}

__attribute__((unused)) static int cpb_get_free(const cpbuffer_t *b)
{
    return CPBUFFER_SIZE - b->len;
}

__attribute__((unused)) static char *cpb_get_ptr(cpbuffer_t *b, int index)
{
    int p = (b->pos + index) % CPBUFFER_SIZE;
    return &b->buf[p];
}

static char cpb_get(const cpbuffer_t *b, int index)
{
    return b->buf[(b->pos + index) % CPBUFFER_SIZE];
}

__attribute__((unused)) static int cpb_get_contiguous_length(const cpbuffer_t *b, const char *ptr)
{
    int offset = (int)(ptr - b->buf);
    if (offset < 0 || offset >= CPBUFFER_SIZE) return 0;
    if (offset + b->len <= CPBUFFER_SIZE) return b->len;
    return CPBUFFER_SIZE - offset;
}

__attribute__((unused)) static void cpb_append(cpbuffer_t *b, const char *data, int n)
{
    for (int i = 0; i < n; i++) {
        int p = (b->pos + b->len) % CPBUFFER_SIZE;
        b->buf[p] = data[i];
        b->len++;
    }
}

static void cpb_extract(const cpbuffer_t *b, void *out, int index, int n)
{
    char *dst = (char *)out;
    for (int i = 0; i < n; i++) {
        dst[i] = b->buf[(b->pos + index + i) % CPBUFFER_SIZE];
    }
}

static void cpb_consume(cpbuffer_t *b, int n)
{
    if (n > b->len) n = b->len;
    b->pos = (b->pos + n) % CPBUFFER_SIZE;
    b->len -= n;
}

/* Returns: 1 on success, 0 on EOF, -1 on error (errno set). */
static int cpb_fill_to(cpbuffer_t *b, int fd, int rlength)
{
    while (b->len < rlength) {
        int p = (b->pos + b->len) % CPBUFFER_SIZE;
        int space = CPBUFFER_SIZE - b->len;
        int to_end = CPBUFFER_SIZE - p;
        int n = (space < to_end) ? space : to_end;
        if (n == 0) return -1;
        ssize_t r = read(fd, b->buf + p, (size_t)n);
        if (r == 0) return 0;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        b->len += (int)r;
    }
    return 1;
}

/* --------------------------------------------------------------------------
 * Control socket helpers (TODO: share with a converted dinit-client.h)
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
        fprintf(stderr, "shutdown: control socket write error: %s\n", strerror(errno));
        exit(1);
    }
}

static void fill_buffer_to(cpbuffer_t *b, int fd, int rlength)
{
    int r = cpb_fill_to(b, fd, rlength);
    if (r <= 0) {
        if (r == 0) {
            fprintf(stderr, "shutdown: control socket read failure or protocol error\n");
        } else {
            fprintf(stderr, "shutdown: control socket read failure: %s\n", strerror(errno));
        }
        exit(1);
    }
}

static void wait_for_reply(cpbuffer_t *rbuffer, int fd)
{
    fill_buffer_to(rbuffer, fd, 1);
    while ((unsigned char)cpb_get(rbuffer, 0) >= 100) {
        fill_buffer_to(rbuffer, fd, 2);
        int pktlen = (unsigned char)cpb_get(rbuffer, 1);
        cpb_consume(rbuffer, 1);
        fill_buffer_to(rbuffer, fd, pktlen);
        cpb_consume(rbuffer, pktlen - 1);
    }
}

static uint16_t check_protocol_version(int minversion, int maxversion, cpbuffer_t *rbuffer, int fd)
{
    char buf[1] = { (char)CP_QUERYVERSION };
    write_all_x(fd, buf, 1);

    wait_for_reply(rbuffer, fd);
    if ((unsigned char)cpb_get(rbuffer, 0) != CP_CPVERSION) {
        fprintf(stderr, "shutdown: control socket protocol error\n");
        exit(1);
    }

    const int rbufsize = 1 + 2 * sizeof(uint16_t);
    fill_buffer_to(rbuffer, fd, rbufsize);

    uint16_t rminversion;
    uint16_t cpversion;
    cpb_extract(rbuffer, &rminversion, 1, sizeof(uint16_t));
    cpb_extract(rbuffer, &cpversion, 1 + sizeof(uint16_t), sizeof(uint16_t));
    cpb_consume(rbuffer, rbufsize);

    if (rminversion > (uint16_t)maxversion) {
        fprintf(stderr, "shutdown: too old (server reports newer protocol version)\n");
        exit(1);
    }
    if (cpversion < (uint16_t)minversion) {
        fprintf(stderr, "shutdown: server too old or protocol error\n");
        exit(1);
    }
    return cpversion;
}

static int get_passed_cfd(void)
{
    int socknum = -1;
    const char *env = getenv("DINIT_CS_FD");
    if (env != nullptr) {
        char *endptr = nullptr;
        long cfdnum = strtol(env, &endptr, 10);
        if (endptr != env) {
            socknum = (int)cfdnum;
            int flags = fcntl(socknum, F_GETFL, 0);
            if (flags == -1 && errno != 0) {
                socknum = -1;
            } else {
                fcntl(socknum, F_SETFL, flags & ~O_NONBLOCK);
            }
        }
    }
    return socknum;
}

/* --------------------------------------------------------------------------
 * Subprocess output buffer
 * -------------------------------------------------------------------------- */

#define SUBPROC_BUFSIZE 4096

static const char output_lost_msg[] __attribute__((unused)) = "[Some output has not been shown due to buffer overflow]\n";

typedef struct subproc_buffer {
    char buf[SUBPROC_BUFSIZE];
    int len;
    int pos;

    int overflow_marker;
    int last_overflow;
    const char *overflow_msg_ptr;

    dinit_event_loop_t *loop;
    dinit_fd_watcher_t out_watch;
    int out_fd;       /* fd we are watching (duped if necessary) */
    bool own_out_fd;  /* true if we should close out_fd on destroy */
} subproc_buffer_t;

static void subproc_buffer_flush_to_fd(int fd, subproc_buffer_t *sub_buf);

static dinit_rearm_t subproc_buffer_fd_cb(int fd, unsigned revents, void *user)
{
    (void)revents;
    subproc_buffer_t *sub_buf = (subproc_buffer_t *)user;
    if (fd != sub_buf->out_fd) {
        /* Unreachable: the dispatcher passes the fd the watcher was registered with. If it
         * ever happened, the fd belongs to someone else and must not be closed here. */
        return DINIT_REARM_NONE;
    }
    subproc_buffer_flush_to_fd(fd, sub_buf);
    return DINIT_REARM_REARM;
}

static void subproc_buffer_init(subproc_buffer_t *sub_buf, dinit_event_loop_t *loop, int out_fd)
{
    sub_buf->len = 0;
    sub_buf->pos = 0;
    sub_buf->overflow_marker = -1;
    sub_buf->last_overflow = -1;
    sub_buf->overflow_msg_ptr = nullptr;
    sub_buf->loop = loop;
    sub_buf->out_fd = out_fd;
    sub_buf->own_out_fd = false;

    /* subproc_buffer_destroy() closes the fd it watches, so duplicate std fds. */
    if (out_fd == STDOUT_FILENO || out_fd == STDERR_FILENO) {
        int dupfd = dup(out_fd);
        if (dupfd >= 0) {
            sub_buf->out_fd = dupfd;
            sub_buf->own_out_fd = true;
        }
    }

    sub_buf->out_watch = dinit_event_loop_add_fd(loop, sub_buf->out_fd, DINIT_EV_WRITE,
            subproc_buffer_fd_cb, sub_buf);
    /* A failed registration (fd or epoll resources exhausted) leaves out_watch invalid on
     * purpose: flush_to_fd() and set_enabled() both tolerate that, output is written
     * directly, and destroy() skips the removal. Keep the result of add_fd() as-is. */
}

static void subproc_buffer_destroy(subproc_buffer_t *sub_buf)
{
    if (sub_buf->out_watch != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(sub_buf->loop, sub_buf->out_watch);
        sub_buf->out_watch = DINIT_WATCHER_INVALID;
        if (sub_buf->own_out_fd && sub_buf->out_fd >= 0) {
            close(sub_buf->out_fd);
        }
    } else if (sub_buf->own_out_fd && sub_buf->out_fd >= 0) {
        close(sub_buf->out_fd);
    }
    sub_buf->out_fd = -1;
    sub_buf->own_out_fd = false;
}

static int subproc_buffer_get_free(const subproc_buffer_t *sub_buf)
{
    return SUBPROC_BUFSIZE - sub_buf->len;
}

static char *subproc_buffer_get_ptr(subproc_buffer_t *sub_buf, int index)
{
    int p = (sub_buf->pos + index) % SUBPROC_BUFSIZE;
    return &sub_buf->buf[p];
}

__attribute__((unused)) static char subproc_buffer_get(const subproc_buffer_t *sub_buf, int index)
{
    return sub_buf->buf[(sub_buf->pos + index) % SUBPROC_BUFSIZE];
}

static int subproc_buffer_get_contiguous_length(const subproc_buffer_t *sub_buf, const char *ptr)
{
    int offset = (int)(ptr - sub_buf->buf);
    if (offset < 0 || offset >= SUBPROC_BUFSIZE) return 0;
    if (offset + sub_buf->len <= SUBPROC_BUFSIZE) return sub_buf->len;
    return SUBPROC_BUFSIZE - offset;
}

static void subproc_buffer_append_raw(subproc_buffer_t *sub_buf, const char *data, int n)
{
    dinit_event_loop_enable_fd(sub_buf->loop, sub_buf->out_watch, DINIT_EV_WRITE);
    /* Keep len within the ring: letting it pass SUBPROC_BUFSIZE would make pos and len
     * disagree about the buffer's shape. Callers that can overflow should truncate first. */
    if (n > SUBPROC_BUFSIZE - sub_buf->len) {
        n = SUBPROC_BUFSIZE - sub_buf->len;
    }
    for (int i = 0; i < n; i++) {
        int p = (sub_buf->pos + sub_buf->len) % SUBPROC_BUFSIZE;
        sub_buf->buf[p] = data[i];
        sub_buf->len++;
    }
}

static void subproc_buffer_append(subproc_buffer_t *sub_buf, const char *msg)
{
    dinit_event_loop_enable_fd(sub_buf->loop, sub_buf->out_watch, DINIT_EV_WRITE);
    int len = (int)strlen(msg);
    if (SUBPROC_BUFSIZE - sub_buf->len >= len) {
        subproc_buffer_append_raw(sub_buf, msg, len);
    } else {
        /* TODO: full mark_overflow logic from the C++ original.  Truncate for now. */
        sub_buf->len = 0;
        sub_buf->pos = 0;
    }
}

static void subproc_buffer_consume(subproc_buffer_t *sub_buf, int n)
{
    if (n > sub_buf->len) n = sub_buf->len;
    sub_buf->pos = (sub_buf->pos + n) % SUBPROC_BUFSIZE;
    sub_buf->len -= n;
}

static void subproc_buffer_flush_to_fd(int fd, subproc_buffer_t *sub_buf)
{
    if (sub_buf->len == 0) {
        dinit_event_loop_disable_fd(sub_buf->loop, sub_buf->out_watch);
        return;
    }

    int to_write = subproc_buffer_get_contiguous_length(sub_buf,
            subproc_buffer_get_ptr(sub_buf, 0));
    ssize_t r = write(fd, subproc_buffer_get_ptr(sub_buf, 0), (size_t)to_write);
    if (r > 0) {
        subproc_buffer_consume(sub_buf, (int)r);
    }

    if (sub_buf->len == 0) {
        dinit_event_loop_disable_fd(sub_buf->loop, sub_buf->out_watch);
    }
}

static void subproc_buffer_set_enabled(subproc_buffer_t *sub_buf, bool enabled)
{
    if (enabled) {
        dinit_event_loop_enable_fd(sub_buf->loop, sub_buf->out_watch, DINIT_EV_WRITE);
    } else {
        dinit_event_loop_disable_fd(sub_buf->loop, sub_buf->out_watch);
    }
}

/* --------------------------------------------------------------------------
 * Process execution helpers
 * -------------------------------------------------------------------------- */

typedef struct run_process_state {
    bool terminated;
    dinit_proc_status_t status;
    dinit_child_watcher_t watcher;
    dinit_fd_watcher_t out_watcher;
    subproc_buffer_t *sub_buf;
    bool in_overflow;
    int pipe_read_fd;
    bool have_pipe;
} run_process_state_t;

static dinit_rearm_t run_process_out_cb(int fd, unsigned revents, void *user)
{
    (void)revents;
    run_process_state_t *st = (run_process_state_t *)user;
    subproc_buffer_t *sub_buf = st->sub_buf;

    if (st->in_overflow) {
        char buf[128];
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r == 0 || (r < 0 && errno != EAGAIN)) {
            return DINIT_REARM_NONE;
        }
        if (r < 0) return DINIT_REARM_REARM;
        int fr = subproc_buffer_get_free(sub_buf);
        int discard = ((int)r < fr) ? (int)r : fr;
        for (int b = (int)r - discard; b < (int)r; b++) {
            if (buf[b] == '\n') {
                subproc_buffer_append_raw(sub_buf, buf + b, (int)r - b);
                st->in_overflow = false;
            }
        }
        return DINIT_REARM_REARM;
    }

    int fr = subproc_buffer_get_free(sub_buf);
    if (fr == 0) {
        st->in_overflow = true;
        return DINIT_REARM_REARM;
    }
    char *ptr = subproc_buffer_get_ptr(sub_buf, sub_buf->len);
    int to_end = SUBPROC_BUFSIZE - (int)(ptr - sub_buf->buf);
    int n = (fr < to_end) ? fr : to_end;
    ssize_t r = read(fd, ptr, (size_t)n);
    if (r == 0) return DINIT_REARM_NONE;
    if (r < 0) {
        if (errno == EAGAIN) return DINIT_REARM_REARM;
        return DINIT_REARM_NONE;
    }
    sub_buf->len += (int)r;
    subproc_buffer_set_enabled(sub_buf, true);
    return DINIT_REARM_REARM;
}

static void run_process_child_cb(pid_t pid, const dinit_proc_status_t *status, void *user)
{
    (void)pid;
    run_process_state_t *st = (run_process_state_t *)user;
    st->terminated = true;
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
static bool wait_child_status_blocking(pid_t pid, int read_fd, subproc_buffer_t *sub_buf,
        dinit_proc_status_t *out)
{
    siginfo_t info;
    memset(&info, 0, sizeof info);

    bool drainable = read_fd >= 0;

    for (;;) {
        pid_t r = waitid(P_PID, pid, &info, drainable ? (WEXITED | WNOHANG) : WEXITED);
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
            int free = subproc_buffer_get_free(sub_buf);
            if (free < (int)n) {
                if (free < 0) free = 0;
                n = free;
            }
            if (n > 0) {
                subproc_buffer_append_raw(sub_buf, buf, (int)n);
                while (sub_buf->len > 0) {
                    int before = sub_buf->len;
                    subproc_buffer_flush_to_fd(sub_buf->out_fd, sub_buf);
                    if (sub_buf->len == before) break;
                }
            }
        }
    }

    if (info.si_code == CLD_EXITED) {
        out->did_exit = true;
        out->exit_status = info.si_status;
    }
    else if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
        out->did_term = true;
        out->term_signal = info.si_status;
        if (info.si_code == CLD_DUMPED) out->did_fail = true;
    }
    return true;
}

static dinit_proc_status_t run_process(const char *prog_args[], dinit_event_loop_t *loop,
        subproc_buffer_t *sub_buf)
{
    run_process_state_t st = {0};
    st.sub_buf = sub_buf;
    st.pipe_read_fd = -1;
    st.have_pipe = false;
    st.watcher = DINIT_WATCHER_INVALID;
    st.out_watcher = DINIT_WATCHER_INVALID;

    int pipefds[2];
    if (pipe2(pipefds, O_NONBLOCK) == -1) {
        subproc_buffer_append(sub_buf, "Warning: ");
        subproc_buffer_append(sub_buf, prog_args[0]);
        subproc_buffer_append(sub_buf, ": could not create pipe for subprocess output\n");
    } else {
        st.have_pipe = true;
        st.pipe_read_fd = pipefds[0];
    }

    if (st.have_pipe) {
        st.out_watcher = dinit_event_loop_add_fd(loop, st.pipe_read_fd, DINIT_EV_READ,
                run_process_out_cb, &st);
        if (st.out_watcher == DINIT_WATCHER_INVALID) {
            subproc_buffer_append(sub_buf, "Warning: could not create output watch for subprocess\n");
            close(pipefds[0]);
            close(pipefds[1]);
            st.have_pipe = false;
        }
    }

    pid_t ch_pid = fork();
    if (ch_pid == 0) {
        /* child */
        if (st.have_pipe) {
            /* The parent end is non-blocking so the event loop can read opportunistically;
             * the child end must be blocking, or a program writing more than the pipe holds
             * gets EAGAIN and silently loses the tail of its output. O_NONBLOCK lives on the
             * open file description, so it has to be cleared here, in the writer. */
            bool blocking_writer = false;
            int fl = fcntl(pipefds[1], F_GETFL);
            if (fl != -1 && fcntl(pipefds[1], F_SETFL, fl & ~O_NONBLOCK) != -1) {
                blocking_writer = true;
            }
            dup2(pipefds[1], STDOUT_FILENO);
            dup2(pipefds[1], STDERR_FILENO);
            close(pipefds[0]);
            close(pipefds[1]);
            if (!blocking_writer) {
                /* Not fatal: the program still runs, it may just lose output that exceeds
                 * the pipe. Say so instead of leaving the operator to wonder. */
                dprintf(STDERR_FILENO,
                        "Warning: could not set the output pipe to blocking mode; "
                        "output may be truncated\n");
            }
        }
        execv(prog_args[0], (char *const *)prog_args);
        printf("Failed to execute subprocess: ");
        perror(prog_args[0]);
        _exit(1);
    }

    if (st.have_pipe) {
        close(pipefds[1]);
    }

    if (ch_pid < 0) {
        /* Nothing was started; waiting for a child that does not exist would never end. */
        subproc_buffer_append(sub_buf, "Warning: could not fork for ");
        subproc_buffer_append(sub_buf, prog_args[0]);
        subproc_buffer_append(sub_buf, "\n");
        st.terminated = true;
    }
    else {
        st.watcher = dinit_event_loop_add_child(loop, ch_pid, run_process_child_cb, &st);
        if (st.watcher == DINIT_WATCHER_INVALID) {
            /* No exit notification will arrive, so the loop below would spin forever and
             * shutdown would hang. Reap the child synchronously instead. */
            if (!wait_child_status_blocking(ch_pid, st.have_pipe ? st.pipe_read_fd : -1,
                    sub_buf, &st.status)) {
                subproc_buffer_append(sub_buf, "Warning: could not wait for ");
                subproc_buffer_append(sub_buf, prog_args[0]);
                subproc_buffer_append(sub_buf, "\n");
            }
            st.terminated = true;
        }

        while (!st.terminated) {
            dinit_event_loop_run(loop);
        }
    }

    if (st.have_pipe) {
        /* The child may exit before we had a chance to read its last output: drain the pipe
         * so that e.g. "Failed to execute subprocess" / perror() output is not lost. */
        for (;;) {
            int fr = subproc_buffer_get_free(sub_buf);
            if (fr <= 0) break;
            char *ptr = subproc_buffer_get_ptr(sub_buf, sub_buf->len);
            int to_end = SUBPROC_BUFSIZE - (int)(ptr - sub_buf->buf);
            int n = (fr < to_end) ? fr : to_end;
            ssize_t r = read(st.pipe_read_fd, ptr, (size_t)n);
            if (r <= 0) break;
            sub_buf->len += (int)r;
        }
        subproc_buffer_set_enabled(sub_buf, true);
        dinit_event_loop_remove_fd(loop, st.out_watcher);
        close(st.pipe_read_fd);
    }
    if (st.watcher != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_child(loop, st.watcher);
    }

    return st.status;
}

static void unmount_disks(dinit_event_loop_t *loop, subproc_buffer_t *sub_buf)
{
    const char *unmount_args[] = { "/bin/umount", "-a", "-r", nullptr };
    run_process(unmount_args, loop, sub_buf);
}

static void swap_off(dinit_event_loop_t *loop, subproc_buffer_t *sub_buf)
{
    const char *swapoff_args[] = { "/sbin/swapoff", "-a", nullptr };
    run_process(swapoff_args, loop, sub_buf);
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

static bool reboot_cmd_unsupported(shutdown_type_t type)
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

void do_system_shutdown(shutdown_type_t shutdown_type)
{
    sigset_t allsigs;
    sigfillset(&allsigs);
    sigprocmask(SIG_SETMASK, &allsigs, nullptr);

    bool soft_reboot = false;
    int reboot_type = RB_AUTOBOOT;
    const char *shutdown_type_arg = "reboot";

#if defined(RB_POWER_OFF)
    if (shutdown_type == SDT_POWEROFF) {
        reboot_type = RB_POWER_OFF;
        shutdown_type_arg = "poweroff";
    }
#elif defined(RB_POWEROFF)
    if (shutdown_type == SDT_POWEROFF) {
        reboot_type = RB_HALT | RB_POWEROFF;
        shutdown_type_arg = "poweroff";
    }
#elif defined(RB_POWERDOWN)
    if (shutdown_type == SDT_POWEROFF) {
        reboot_type = RB_HALT | RB_POWERDOWN;
        shutdown_type_arg = "poweroff";
    }
#endif

#if defined(RB_HALT_SYSTEM)
    if (shutdown_type == SDT_HALT) {
        reboot_type = RB_HALT_SYSTEM;
        shutdown_type_arg = "halt";
    }
#elif defined(RB_HALT)
    if (shutdown_type == SDT_HALT) {
        reboot_type = RB_HALT;
        shutdown_type_arg = "halt";
    }
#endif

#if defined(RB_KEXEC)
    if (shutdown_type == SDT_KEXEC) {
        reboot_type = RB_KEXEC;
    }
#endif

    if (shutdown_type == SDT_SOFTREBOOT) {
        shutdown_type_arg = "soft";
        soft_reboot = true;
    }

    int consfd = open("/dev/console", O_WRONLY);
    if (consfd != STDOUT_FILENO && consfd != -1) {
        dup2(consfd, STDOUT_FILENO);
    }
    if (consfd != -1 && consfd != STDOUT_FILENO) {
        close(consfd);
    }

    dinit_event_loop_t *loop = dinit_event_loop_new();
    subproc_buffer_t sub_buf;
    subproc_buffer_init(&sub_buf, loop, STDOUT_FILENO);

    subproc_buffer_append(&sub_buf, "Sending TERM/KILL to all processes...\n");
    kill(-1, SIGTERM);

    bool timeout_reached = false;

    dinit_timeval_t deadline;
    dinit_timeval_now(&deadline);
    deadline.sec += 1;

    dinit_timer_watcher_t timer = dinit_event_loop_add_timer(loop, &deadline,
            timeout_timer_cb, &timeout_reached);

    while (!timeout_reached) {
        dinit_event_loop_run(loop);
    }
    dinit_event_loop_remove_timer(loop, timer);

    kill(-1, SIGKILL);

    const char *const hook_paths[] = {
        "/etc/dinit/shutdown-hook",
        "/lib/dinit/shutdown-hook"
    };

    bool do_unmount_ourself = true;
    const int execmask = S_IXOTH | S_IXGRP | S_IXUSR;
    struct stat statbuf;

    for (size_t i = 0; i < sizeof(hook_paths) / sizeof(hook_paths[0]); i++) {
        if (lstat(hook_paths[i], &statbuf) == 0 && (statbuf.st_mode & execmask) != 0) {
            subproc_buffer_append(&sub_buf, "Executing shutdown hook...\n");
            const char *prog_args[] = { hook_paths[i], shutdown_type_arg, nullptr };
            dinit_proc_status_t r = run_process(prog_args, loop, &sub_buf);
            if (r.did_exit && r.exit_status == 0) {
                do_unmount_ourself = false;
            }
            break;
        }
    }

    if (do_unmount_ourself) {
        subproc_buffer_append(&sub_buf, "Turning off swap...\n");
        swap_off(loop, &sub_buf);
        subproc_buffer_append(&sub_buf, "Unmounting disks...\n");
        unmount_disks(loop, &sub_buf);
    }

    sync();

    if (soft_reboot) {
        subproc_buffer_destroy(&sub_buf);
        dinit_event_loop_free(loop);
        exit(0);
    }

    subproc_buffer_append(&sub_buf, "Issuing shutdown via kernel...\n");
    dinit_event_loop_run(loop);

    if (reboot(reboot_type) != 0) {
        subproc_buffer_append(&sub_buf, "reboot: ");
        subproc_buffer_append(&sub_buf, strerror(errno));
        if (shutdown_type == SDT_KEXEC) {
            subproc_buffer_append(&sub_buf,
                    "\nIt is possible that no suitable kernel image was loaded before"
                    "\nreboot with kexec was attempted.\n");
        } else {
            subproc_buffer_append(&sub_buf, "\n");
        }
        while (true) {
            dinit_event_loop_run(loop);
        }
    }

    subproc_buffer_destroy(&sub_buf);
    dinit_event_loop_free(loop);
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    bool show_help = false;
    bool sys_shutdown = false;
    bool use_passed_cfd = false;

#if POWER_OFF_IS_DEFAULT
    shutdown_type_t shutdown_type = SDT_POWEROFF;
#elif HALT_IS_DEFAULT
    shutdown_type_t shutdown_type = SDT_HALT;
#else
    shutdown_type_t shutdown_type = SDT_REBOOT;
#endif

    static const char reboot_execname[] = SHUTDOWN_PREFIX "reboot";
    static const char soft_reboot_execname[] = SHUTDOWN_PREFIX "soft-reboot";

    const char *execname = base_name(argv[0]);
    if (strcmp(execname, reboot_execname) == 0) {
        shutdown_type = SDT_REBOOT;
    } else if (strcmp(execname, soft_reboot_execname) == 0) {
        shutdown_type = SDT_SOFTREBOOT;
    }

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "--help") == 0) {
                show_help = true;
                break;
            }
            if (strcmp(argv[i], "--system") == 0) {
                sys_shutdown = true;
            } else if (strcmp(argv[i], "-r") == 0) {
                shutdown_type = SDT_REBOOT;
            } else if (strcmp(argv[i], "-h") == 0) {
                shutdown_type = SDT_HALT;
            } else if (strcmp(argv[i], "-p") == 0) {
                shutdown_type = SDT_POWEROFF;
            } else if (strcmp(argv[i], "-s") == 0) {
                shutdown_type = SDT_SOFTREBOOT;
            } else if (strcmp(argv[i], "-k") == 0) {
                shutdown_type = SDT_KEXEC;
            } else if (strcmp(argv[i], "--use-passed-cfd") == 0) {
                use_passed_cfd = true;
            } else {
                fprintf(stderr, "Unrecognized command-line parameter: %s\n", argv[i]);
                return 1;
            }
        } else {
            show_help = true;
        }
    }

    if (show_help) {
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
               execname);
        return 1;
    }

    if (sys_shutdown) {
        do_system_shutdown(shutdown_type);
        return 1;
    }

    if (reboot_cmd_unsupported(shutdown_type)) {
        fprintf(stderr, "Unsupported shutdown type\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    int socknum = -1;
    if (use_passed_cfd) {
        socknum = get_passed_cfd();
        if (socknum == -1) {
            use_passed_cfd = false;
        }
    }

    if (!use_passed_cfd) {
        socknum = socket(AF_UNIX, SOCK_STREAM, 0);
        if (socknum == -1) {
            perror("socket");
            return 1;
        }

        const char *naddr = SYSCONTROLSOCKET;
        struct sockaddr_un name;
        name.sun_family = AF_UNIX;
        strcpy(name.sun_path, naddr);
        int sunlen = (int)(offsetof(struct sockaddr_un, sun_path) + strlen(naddr) + 1);

        int connr = connect(socknum, (struct sockaddr *)&name, (socklen_t)sunlen);
        if (connr == -1) {
            perror("connect");
            return 1;
        }
    }

    cpbuffer_t rbuffer;
    cpb_init(&rbuffer);

    check_protocol_version(1, 5, &rbuffer, socknum);

    char buf[2];
    buf[0] = (char)CP_SHUTDOWN;
    buf[1] = (char)shutdown_type;

    printf("Issuing shutdown command...\n");
    write_all_x(socknum, buf, 2);

    wait_for_reply(&rbuffer, socknum);

    if ((unsigned char)cpb_get(&rbuffer, 0) != CP_ACK) {
        fprintf(stderr, "shutdown: control socket protocol error\n");
        return 1;
    }

    while (true) {
        pause();
    }

    return 0;
}
