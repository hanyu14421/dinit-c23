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

static const char output_lost_msg[] = SUBPROC_OVERFLOW_NOTICE;


/* --------------------------------------------------------------------------
 * Subprocess output buffer
 * -------------------------------------------------------------------------- */


static dinit_rearm_t subproc_buffer_fd_cb(int fd, [[maybe_unused]] unsigned revents,
        void *user)
{
    subproc_buffer_t *sub_buf = (subproc_buffer_t *)user;
    if (fd != sub_buf->out_fd) {
        /* Unreachable: the dispatcher passes the fd the watcher was registered with. If it
         * ever happened, the fd belongs to someone else and must not be closed here. */
        return DINIT_REARM_NONE;
    }
    subproc_buffer_flush_to_fd(fd, sub_buf);
    return DINIT_REARM_REARM;
}

void subproc_buffer_init(subproc_buffer_t *sub_buf, dinit_event_loop_t *loop, int out_fd)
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

void subproc_buffer_destroy(subproc_buffer_t *sub_buf)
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

int subproc_buffer_get_free(const subproc_buffer_t *sub_buf)
{
    return SUBPROC_BUFSIZE - sub_buf->len;
}

char *subproc_buffer_get_ptr(subproc_buffer_t *sub_buf, int index)
{
    int p = (sub_buf->pos + index) % SUBPROC_BUFSIZE;
    return &sub_buf->buf[p];
}

static int subproc_buffer_get_contiguous_length(const subproc_buffer_t *sub_buf, const char *ptr)
{
    int offset = (int)(ptr - sub_buf->buf);
    if (offset < 0 || offset >= SUBPROC_BUFSIZE) return 0;
    if (offset + sub_buf->len <= SUBPROC_BUFSIZE) return sub_buf->len;
    return SUBPROC_BUFSIZE - offset;
}

/* 16-bit marker values are stored inside the ring, so they may straddle its end. */
static void subproc_buffer_put16(subproc_buffer_t *sub_buf, int at, int16_t v)
{
    char bytes[2];
    memcpy(bytes, &v, sizeof bytes);
    *subproc_buffer_get_ptr(sub_buf, at) = bytes[0];
    *subproc_buffer_get_ptr(sub_buf, at + 1) = bytes[1];
}

static int16_t subproc_buffer_get16(subproc_buffer_t *sub_buf, int at)
{
    char bytes[2];
    bytes[0] = *subproc_buffer_get_ptr(sub_buf, at);
    bytes[1] = *subproc_buffer_get_ptr(sub_buf, at + 1);
    int16_t v;
    memcpy(&v, bytes, sizeof v);
    return v;
}

/* The buffer is full and more output is arriving. Rather than discarding everything, mark the
 * point where output was dropped: everything up to the last newline is kept, a marker records
 * how far the buffer used to run, and on output that marker is replaced by a notice. Repeated
 * overflow rewrites the last marker instead of adding another one, so a stream of noise cannot
 * consume the buffer with markers. */
void subproc_buffer_mark_overflow(subproc_buffer_t *sub_buf)
{
    if (sub_buf->len < (int)sizeof(int16_t)) {
        return;
    }

    int begin = 0;
    if (sub_buf->last_overflow != -1) {
        begin = sub_buf->last_overflow + (int)sizeof(int16_t);
    }
    int end = sub_buf->len - 1 - (int)sizeof(int16_t);

    int i;
    for (i = end; i >= begin; i--) {
        if (*subproc_buffer_get_ptr(sub_buf, i) == '\n') break;
    }

    if (sub_buf->last_overflow != -1 && i < begin) {
        /* Nothing complete after the existing marker: drop the partial tail and keep the
         * marker we already have. */
        sub_buf->len = begin;
        return;
    }

    if (i < begin) {
        /* No newline at all: keep the partial line and put the marker at the end, which beats
         * throwing the content away. */
        sub_buf->last_overflow = sub_buf->len - (int)sizeof(int16_t);
        sub_buf->overflow_marker = sub_buf->last_overflow;
        subproc_buffer_put16(sub_buf, sub_buf->last_overflow, -1);
        return;
    }

    int new_overflow = i + 1;
    if (sub_buf->last_overflow != -1) {
        subproc_buffer_put16(sub_buf, sub_buf->last_overflow, (int16_t)new_overflow);
    }
    sub_buf->last_overflow = new_overflow;
    if (sub_buf->overflow_marker == -1) {
        sub_buf->overflow_marker = new_overflow;
    }
    subproc_buffer_put16(sub_buf, new_overflow, -1);
    sub_buf->len = new_overflow + (int)sizeof(int16_t);
}

void subproc_buffer_append_raw(subproc_buffer_t *sub_buf, const char *data, int n)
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

void subproc_buffer_append(subproc_buffer_t *sub_buf, const char *msg)
{
    dinit_event_loop_enable_fd(sub_buf->loop, sub_buf->out_watch, DINIT_EV_WRITE);
    int len = (int)strlen(msg);
    if (SUBPROC_BUFSIZE - sub_buf->len >= len) {
        subproc_buffer_append_raw(sub_buf, msg, len);
    } else {
        /* A message longer than the whole buffer would leave mark_overflow() nothing to trim
         * (and it cannot place a marker in an empty buffer), so fill the buffer first and let
         * the marker record that the rest of this message was dropped. */
        if (sub_buf->len < (int)sizeof(int16_t) && len >= SUBPROC_BUFSIZE) {
            subproc_buffer_append_raw(sub_buf, msg, SUBPROC_BUFSIZE - (int)sizeof(int16_t));
        }
        subproc_buffer_mark_overflow(sub_buf);
    }
}

/* Output is being discarded because the buffer was full, and `data` (n bytes just read) may
 * contain the end of that run. Resume keeping output at the first newline far enough from the
 * end that the rest of the read fits: the stream picks up on a line boundary instead of
 * gluing the tail of a line onto whatever the notice is followed by.
 *
 * Returns false, having appended nothing, when no such newline exists; the caller is then still
 * in the middle of a line that has to be discarded anyway. */
bool subproc_buffer_resume_from_newline(subproc_buffer_t *sub_buf, const char *data, int n)
{
    int fr = subproc_buffer_get_free(sub_buf);
    if (fr <= 0 || n <= 0) return false;
    int first = n - ((n < fr) ? n : fr);
    for (int i = first; i < n; i++) {
        if (data[i] != '\n') continue;
        /* The first newline in the window is the earliest point whose remainder still fits, and
         * it is the only one that may be appended: appending at each newline in turn would emit
         * the same lines again (upstream does exactly that). */
        subproc_buffer_append_raw(sub_buf, data + i, n - i);
        return true;
    }
    return false;
}

void subproc_buffer_consume(subproc_buffer_t *sub_buf, int n)
{
    if (n > sub_buf->len) n = sub_buf->len;
    sub_buf->pos = (sub_buf->pos + n) % SUBPROC_BUFSIZE;
    sub_buf->len -= n;
}

void subproc_buffer_flush_to_fd(int fd, subproc_buffer_t *sub_buf)
{
    for (;;) {
        if (sub_buf->overflow_marker == 0) {
            /* A marker became current: emit the notice, then continue at the offset the
             * marker held (the marker is the only thing left of the dropped run). */
            size_t msg_len = strlen(output_lost_msg);
            size_t done = (size_t)(sub_buf->overflow_msg_ptr - output_lost_msg);
            ssize_t r = write(fd, sub_buf->overflow_msg_ptr, msg_len - done);
            if (r <= 0) return;
            sub_buf->overflow_msg_ptr += r;
            if ((size_t)r < msg_len - done) return;

            if (sub_buf->len < (int)sizeof(int16_t)) {
                sub_buf->len = 0;
                sub_buf->overflow_marker = -1;
                sub_buf->last_overflow = -1;
                continue;
            }
            int16_t next = subproc_buffer_get16(sub_buf, 0);
            subproc_buffer_consume(sub_buf, (int)sizeof(int16_t));
            sub_buf->overflow_marker = next;
            if (sub_buf->overflow_marker == -1) {
                sub_buf->last_overflow = -1;
            }
            continue;
        }

        if (sub_buf->len == 0) {
            dinit_event_loop_disable_fd(sub_buf->loop, sub_buf->out_watch);
            return;
        }

        int to_write = subproc_buffer_get_contiguous_length(sub_buf,
                subproc_buffer_get_ptr(sub_buf, 0));
        if (sub_buf->overflow_marker > 0 && sub_buf->overflow_marker < to_write) {
            to_write = sub_buf->overflow_marker;
        }
        ssize_t r = write(fd, subproc_buffer_get_ptr(sub_buf, 0), (size_t)to_write);
        if (r <= 0) return;

        subproc_buffer_consume(sub_buf, (int)r);
        if (sub_buf->overflow_marker > 0) {
            sub_buf->overflow_marker -= (int)r;
            if (sub_buf->last_overflow > 0) {
                sub_buf->last_overflow -= (int)r;
            }
            if (sub_buf->overflow_marker == 0) {
                sub_buf->overflow_msg_ptr = output_lost_msg;
            }
        }
    }
}

void subproc_buffer_set_enabled(subproc_buffer_t *sub_buf, bool enabled)
{
    if (enabled) {
        dinit_event_loop_enable_fd(sub_buf->loop, sub_buf->out_watch, DINIT_EV_WRITE);
    } else {
        dinit_event_loop_disable_fd(sub_buf->loop, sub_buf->out_watch);
    }
}
