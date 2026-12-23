#ifndef FILE_INPUT_STACK_H_INCLUDED
#define FILE_INPUT_STACK_H_INCLUDED 1

/* C23 replacement for the C++ file_input_stack class.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>
#include <unistd.h>

#include "core/dinit-iostream.h"

/* `nullptr` is supplied by core/dinit-compat.h (force-included); see the note there. */

typedef struct file_input_frame {
    char *file_name;        /* heap allocated */
    dio_istream_t stream;   /* owns the fd */
    int resolve_dir_fd;     /* dir fd for resolving relative includes */
    unsigned line_num;
    struct file_input_frame *next;
} file_input_frame_t;

typedef struct file_input_stack {
    file_input_frame_t *top;
    ha_string_t line;        /* reused line buffer */
    /* Sticky: set when a frame could not be read to the end (allocation failure in
     * the line buffer, or a read error). Without it the reader cannot tell "the file
     * ended" from "the file stopped being readable", and the caller would accept a
     * description that was silently cut in half. */
    bool stopped_early;
    bool stopped_for_memory;
    int stopped_errno;
} file_input_stack_t;

#ifdef __cplusplus
extern "C" {
#endif

void file_input_stack_init(file_input_stack_t *stk);
bool file_input_stack_push(file_input_stack_t *stk, const char *file_name,
                            dio_istream_t *stream, int resolve_dir_fd);

/* Read the next line from the topmost file.  Returns false when the stack is
 * empty (i.e. all files exhausted).  The returned pointer is valid until the
 * next call that modifies the stack or its internal buffer. */
bool file_input_stack_getline(file_input_stack_t *stk, ha_string_t *rline);
bool file_input_stack_getline_same_file(file_input_stack_t *stk, ha_string_t *rline);

/* True when getline stopped before the end of the input rather than reaching it:
 * the description must then be treated as unread, not as complete. */
bool file_input_stack_stopped_early(const file_input_stack_t *stk);
bool file_input_stack_stopped_for_memory(const file_input_stack_t *stk);
int file_input_stack_stopped_errno(const file_input_stack_t *stk);

unsigned file_input_stack_current_line(const file_input_stack_t *stk);
const char *file_input_stack_current_file_name(const file_input_stack_t *stk);
int file_input_stack_current_resolve_dir(const file_input_stack_t *stk);

void file_input_stack_destroy(file_input_stack_t *stk);

#ifdef __cplusplus
}
#endif

#endif
