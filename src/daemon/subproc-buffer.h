/* subproc-buffer.h - buffered output of a subprocess, with overflow marking.
 *
 * The buffer keeps a small ring of output and is drained into a file descriptor. When output
 * arrives faster than it is drained, the oldest complete lines are kept, everything after the
 * last newline is dropped, and a marker records where output was lost; draining then emits a
 * notice at that point instead of silently concatenating unrelated lines.
 *
 * SPDX-License-Identifier: 0BSD
 */
#ifndef DINIT_SUBPROC_BUFFER_H
#define DINIT_SUBPROC_BUFFER_H

#include <stdbool.h>

#include <core/event-loop.h>

#define SUBPROC_BUFSIZE 4096
#define SUBPROC_OVERFLOW_NOTICE "[Some output has not been shown due to buffer overflow]\n"

typedef struct dc23_child_buf {
    char buf[SUBPROC_BUFSIZE];
    int len;
    int pos;

    int dc23_overrun_marker;
    int dc23_last_overrun;
    const char *dc23_overrun_msg_ptr;

    dinit_event_loop_t *loop;
    dinit_fd_watcher_t dc23_out_watch;
    int dc23_out_fd;       /* fd we are watching (duped if necessary) */
    bool own_out_fd;  /* true if we should close out_fd on destroy */
} dc23_child_buf_t;

void subproc_buffer_init(dc23_child_buf_t *dc23_sub_buf, dinit_event_loop_t *loop, int dc23_out_fd);
void subproc_buffer_destroy(dc23_child_buf_t *dc23_sub_buf);
void subproc_buffer_append(dc23_child_buf_t *dc23_sub_buf, const char *msg);
bool subproc_buffer_resume_from_newline(dc23_child_buf_t *dc23_sub_buf, const char *data, int n);
void subproc_buffer_mark_overflow(dc23_child_buf_t *dc23_sub_buf);
void subproc_buffer_append_raw(dc23_child_buf_t *dc23_sub_buf, const char *data, int n);
void subproc_buffer_consume(dc23_child_buf_t *dc23_sub_buf, int n);
void subproc_buffer_flush_to_fd(int fd, dc23_child_buf_t *dc23_sub_buf);
void subproc_buffer_set_enabled(dc23_child_buf_t *dc23_sub_buf, bool enabled);
int subproc_buffer_get_free(const dc23_child_buf_t *dc23_sub_buf);
char *subproc_buffer_get_ptr(dc23_child_buf_t *dc23_sub_buf, int index);

#endif
