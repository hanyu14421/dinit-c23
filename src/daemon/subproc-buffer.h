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

void subproc_buffer_init(subproc_buffer_t *sub_buf, dinit_event_loop_t *loop, int out_fd);
void subproc_buffer_destroy(subproc_buffer_t *sub_buf);
void subproc_buffer_append(subproc_buffer_t *sub_buf, const char *msg);
bool subproc_buffer_resume_from_newline(subproc_buffer_t *sub_buf, const char *data, int n);
void subproc_buffer_mark_overflow(subproc_buffer_t *sub_buf);
void subproc_buffer_append_raw(subproc_buffer_t *sub_buf, const char *data, int n);
void subproc_buffer_consume(subproc_buffer_t *sub_buf, int n);
void subproc_buffer_flush_to_fd(int fd, subproc_buffer_t *sub_buf);
void subproc_buffer_set_enabled(subproc_buffer_t *sub_buf, bool enabled);
int subproc_buffer_get_free(const subproc_buffer_t *sub_buf);
char *subproc_buffer_get_ptr(subproc_buffer_t *sub_buf, int index);

#endif
