/* subproc-buffer.c - see subproc-buffer.h.
 *
 * SPDX-License-Identifier: 0BSD
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>

#include "subproc-buffer.h"

static const char dc23_output_lost_msg[] = SUBPROC_OVERFLOW_NOTICE;


/* --------------------------------------------------------------------------
 * Subprocess output buffer
 * -------------------------------------------------------------------------- */


static dinit_rearm_t subproc_buffer_fd_cb(int fd, [[maybe_unused]] unsigned revents,
        void *user)
{
    subproc_buffer_t *dc23_sub_buf = (subproc_buffer_t *)user;
    if (fd != dc23_sub_buf->dc23_out_fd) {
        /* Unreachable: the dispatcher passes the fd the watcher was registered with. If it
         * ever happened, the fd belongs to someone else and must not be closed here. */
        return DINIT_REARM_NONE;
    }
    subproc_buffer_flush_to_fd(fd, dc23_sub_buf);
    return DINIT_REARM_REARM;
}

void subproc_buffer_init(subproc_buffer_t *dc23_sub_buf, dinit_event_loop_t *loop, int dc23_out_fd)
{
    dc23_sub_buf->len = 0;
    dc23_sub_buf->pos = 0;
    dc23_sub_buf->dc23_overrun_marker = -1;
    dc23_sub_buf->dc23_last_overrun = -1;
    dc23_sub_buf->dc23_overrun_msg_ptr = nullptr;
    dc23_sub_buf->loop = loop;
    dc23_sub_buf->dc23_out_fd = dc23_out_fd;
    dc23_sub_buf->own_out_fd = false;

    /* subproc_buffer_destroy() closes the fd it watches, so duplicate std fds. */
    if (dc23_out_fd == STDOUT_FILENO || dc23_out_fd == STDERR_FILENO) {
        int dupfd = dup(dc23_out_fd);
        if (dupfd >= 0) {
            dc23_sub_buf->dc23_out_fd = dupfd;
            dc23_sub_buf->own_out_fd = true;
        }
    }

    dc23_sub_buf->dc23_out_watch = dinit_event_loop_add_fd(loop, dc23_sub_buf->dc23_out_fd, DINIT_EV_WRITE,
            subproc_buffer_fd_cb, dc23_sub_buf);
    /* A failed registration (fd or epoll resources exhausted) leaves out_watch invalid on
     * purpose: flush_to_fd() and set_enabled() both tolerate that, output is written
     * directly, and destroy() skips the removal. Keep the result of add_fd() as-is. */
}

void subproc_buffer_destroy(subproc_buffer_t *dc23_sub_buf)
{
    if (dc23_sub_buf->dc23_out_watch != DINIT_WATCHER_INVALID) {
        dinit_event_loop_remove_fd(dc23_sub_buf->loop, dc23_sub_buf->dc23_out_watch);
        dc23_sub_buf->dc23_out_watch = DINIT_WATCHER_INVALID;
        if (dc23_sub_buf->own_out_fd && dc23_sub_buf->dc23_out_fd >= 0) {
            close(dc23_sub_buf->dc23_out_fd);
        }
    } else if (dc23_sub_buf->own_out_fd && dc23_sub_buf->dc23_out_fd >= 0) {
        close(dc23_sub_buf->dc23_out_fd);
    }
    dc23_sub_buf->dc23_out_fd = -1;
    dc23_sub_buf->own_out_fd = false;
}

int subproc_buffer_get_free(const subproc_buffer_t *dc23_sub_buf)
{
    return SUBPROC_BUFSIZE - dc23_sub_buf->len;
}

char *subproc_buffer_get_ptr(subproc_buffer_t *dc23_sub_buf, int index)
{
    int p = (dc23_sub_buf->pos + index) % SUBPROC_BUFSIZE;
    return &dc23_sub_buf->buf[p];
}

static int subproc_buffer_get_contiguous_length(const subproc_buffer_t *dc23_sub_buf, const char *ptr)
{
    int offset = (int)(ptr - dc23_sub_buf->buf);
    if (offset < 0 || offset >= SUBPROC_BUFSIZE) return 0;
    if (offset + dc23_sub_buf->len <= SUBPROC_BUFSIZE) return dc23_sub_buf->len;
    return SUBPROC_BUFSIZE - offset;
}

/* 16-bit marker values are stored inside the ring, so they may straddle its end. */
static void subproc_buffer_put16(subproc_buffer_t *dc23_sub_buf, int at, int16_t v)
{
    char bytes[2];
    memcpy(bytes, &v, sizeof bytes);
    *subproc_buffer_get_ptr(dc23_sub_buf, at) = bytes[0];
    *subproc_buffer_get_ptr(dc23_sub_buf, at + 1) = bytes[1];
}

static int16_t subproc_buffer_get16(subproc_buffer_t *dc23_sub_buf, int at)
{
    char bytes[2];
    bytes[0] = *subproc_buffer_get_ptr(dc23_sub_buf, at);
    bytes[1] = *subproc_buffer_get_ptr(dc23_sub_buf, at + 1);
    int16_t v;
    memcpy(&v, bytes, sizeof v);
    return v;
}

/* The buffer is full and more output is arriving. Rather than discarding everything, mark the
 * point where output was dropped: everything up to the last newline is kept, a marker records
 * how far the buffer used to run, and on output that marker is replaced by a notice. Repeated
 * overflow rewrites the last marker instead of adding another one, so a stream of noise cannot
 * consume the buffer with markers. */
void subproc_buffer_mark_overflow(subproc_buffer_t *dc23_sub_buf)
{
    if (dc23_sub_buf->len < (int)sizeof(int16_t)) {
        return;
    }

    int begin = 0;
    if (dc23_sub_buf->dc23_last_overrun != -1) {
        begin = dc23_sub_buf->dc23_last_overrun + (int)sizeof(int16_t);
    }
    int end = dc23_sub_buf->len - 1 - (int)sizeof(int16_t);

    int i;
    for (i = end; i >= begin; i--) {
        if (*subproc_buffer_get_ptr(dc23_sub_buf, i) == '\n') break;
    }

    if (dc23_sub_buf->dc23_last_overrun != -1 && i < begin) {
        /* Nothing complete after the existing marker: drop the partial tail and keep the
         * marker we already have. */
        dc23_sub_buf->len = begin;
        return;
    }

    if (i < begin) {
        /* No newline at all: keep the partial line and put the marker at the end, which beats
         * throwing the content away. */
        dc23_sub_buf->dc23_last_overrun = dc23_sub_buf->len - (int)sizeof(int16_t);
        dc23_sub_buf->dc23_overrun_marker = dc23_sub_buf->dc23_last_overrun;
        subproc_buffer_put16(dc23_sub_buf, dc23_sub_buf->dc23_last_overrun, -1);
        return;
    }

    int dc23_new_overrun = i + 1;
    if (dc23_sub_buf->dc23_last_overrun != -1) {
        subproc_buffer_put16(dc23_sub_buf, dc23_sub_buf->dc23_last_overrun, (int16_t)dc23_new_overrun);
    }
    dc23_sub_buf->dc23_last_overrun = dc23_new_overrun;
    if (dc23_sub_buf->dc23_overrun_marker == -1) {
        dc23_sub_buf->dc23_overrun_marker = dc23_new_overrun;
    }
    subproc_buffer_put16(dc23_sub_buf, dc23_new_overrun, -1);
    dc23_sub_buf->len = dc23_new_overrun + (int)sizeof(int16_t);
}

void subproc_buffer_append_raw(subproc_buffer_t *dc23_sub_buf, const char *data, int n)
{
    dinit_event_loop_enable_fd(dc23_sub_buf->loop, dc23_sub_buf->dc23_out_watch, DINIT_EV_WRITE);
    /* Keep len within the ring: letting it pass SUBPROC_BUFSIZE would make pos and len
     * disagree about the buffer's shape. Callers that can overflow should truncate first. */
    if (n > SUBPROC_BUFSIZE - dc23_sub_buf->len) {
        n = SUBPROC_BUFSIZE - dc23_sub_buf->len;
    }
    for (int i = 0; i < n; i++) {
        int p = (dc23_sub_buf->pos + dc23_sub_buf->len) % SUBPROC_BUFSIZE;
        dc23_sub_buf->buf[p] = data[i];
        dc23_sub_buf->len++;
    }
}

void subproc_buffer_append(subproc_buffer_t *dc23_sub_buf, const char *msg)
{
    dinit_event_loop_enable_fd(dc23_sub_buf->loop, dc23_sub_buf->dc23_out_watch, DINIT_EV_WRITE);
    int len = (int)strlen(msg);
    if (SUBPROC_BUFSIZE - dc23_sub_buf->len >= len) {
        subproc_buffer_append_raw(dc23_sub_buf, msg, len);
    } else {
        /* A message longer than the whole buffer would leave mark_overflow() nothing to trim
         * (and it cannot place a marker in an empty buffer), so fill the buffer first and let
         * the marker record that the rest of this message was dropped. */
        if (dc23_sub_buf->len < (int)sizeof(int16_t) && len >= SUBPROC_BUFSIZE) {
            subproc_buffer_append_raw(dc23_sub_buf, msg, SUBPROC_BUFSIZE - (int)sizeof(int16_t));
        }
        subproc_buffer_mark_overflow(dc23_sub_buf);
    }
}

/* Output is being discarded because the buffer was full, and `data` (n bytes just read) may
 * contain the end of that run. Resume keeping output at the first newline far enough from the
 * end that the rest of the read fits: the stream picks up on a line boundary instead of
 * gluing the tail of a line onto whatever the notice is followed by.
 *
 * Returns false, having appended nothing, when no such newline exists; the caller is then still
 * in the middle of a line that has to be discarded anyway. */
bool subproc_buffer_resume_from_newline(subproc_buffer_t *dc23_sub_buf, const char *data, int n)
{
    int fr = subproc_buffer_get_free(dc23_sub_buf);
    if (fr <= 0 || n <= 0) return false;
    int first = n - ((n < fr) ? n : fr);
    for (int i = first; i < n; i++) {
        if (data[i] != '\n') continue;
        /* The first newline in the window is the earliest point whose remainder still fits, and
         * it is the only one that may be appended: appending at each newline in turn would emit
         * the same lines again (upstream does exactly that). */
        subproc_buffer_append_raw(dc23_sub_buf, data + i, n - i);
        return true;
    }
    return false;
}

void subproc_buffer_consume(subproc_buffer_t *dc23_sub_buf, int n)
{
    if (n > dc23_sub_buf->len) n = dc23_sub_buf->len;
    dc23_sub_buf->pos = (dc23_sub_buf->pos + n) % SUBPROC_BUFSIZE;
    dc23_sub_buf->len -= n;
}

void subproc_buffer_flush_to_fd(int fd, subproc_buffer_t *dc23_sub_buf)
{
    for (;;) {
        if (dc23_sub_buf->dc23_overrun_marker == 0) {
            /* A marker became current: emit the notice, then continue at the offset the
             * marker held (the marker is the only thing left of the dropped run). */
            size_t msg_len = strlen(dc23_output_lost_msg);
            size_t done = (size_t)(dc23_sub_buf->dc23_overrun_msg_ptr - dc23_output_lost_msg);
            ssize_t r = write(fd, dc23_sub_buf->dc23_overrun_msg_ptr, msg_len - done);
            if (r <= 0) return;
            dc23_sub_buf->dc23_overrun_msg_ptr += r;
            if ((size_t)r < msg_len - done) return;

            if (dc23_sub_buf->len < (int)sizeof(int16_t)) {
                dc23_sub_buf->len = 0;
                dc23_sub_buf->dc23_overrun_marker = -1;
                dc23_sub_buf->dc23_last_overrun = -1;
                continue;
            }
            int16_t next = subproc_buffer_get16(dc23_sub_buf, 0);
            subproc_buffer_consume(dc23_sub_buf, (int)sizeof(int16_t));
            dc23_sub_buf->dc23_overrun_marker = next;
            if (dc23_sub_buf->dc23_overrun_marker == -1) {
                dc23_sub_buf->dc23_last_overrun = -1;
            }
            continue;
        }

        if (dc23_sub_buf->len == 0) {
            dinit_event_loop_disable_fd(dc23_sub_buf->loop, dc23_sub_buf->dc23_out_watch);
            return;
        }

        int dc23_to_write = subproc_buffer_get_contiguous_length(dc23_sub_buf,
                subproc_buffer_get_ptr(dc23_sub_buf, 0));
        if (dc23_sub_buf->dc23_overrun_marker > 0 && dc23_sub_buf->dc23_overrun_marker < dc23_to_write) {
            dc23_to_write = dc23_sub_buf->dc23_overrun_marker;
        }
        ssize_t r = write(fd, subproc_buffer_get_ptr(dc23_sub_buf, 0), (size_t)dc23_to_write);
        if (r <= 0) return;

        subproc_buffer_consume(dc23_sub_buf, (int)r);
        if (dc23_sub_buf->dc23_overrun_marker > 0) {
            dc23_sub_buf->dc23_overrun_marker -= (int)r;
            if (dc23_sub_buf->dc23_last_overrun > 0) {
                dc23_sub_buf->dc23_last_overrun -= (int)r;
            }
            if (dc23_sub_buf->dc23_overrun_marker == 0) {
                dc23_sub_buf->dc23_overrun_msg_ptr = dc23_output_lost_msg;
            }
        }
    }
}

void subproc_buffer_set_enabled(subproc_buffer_t *dc23_sub_buf, bool enabled)
{
    if (enabled) {
        dinit_event_loop_enable_fd(dc23_sub_buf->loop, dc23_sub_buf->dc23_out_watch, DINIT_EV_WRITE);
    } else {
        dinit_event_loop_disable_fd(dc23_sub_buf->loop, dc23_sub_buf->dc23_out_watch);
    }
}
