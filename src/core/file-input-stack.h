#ifndef FILE_INPUT_STACK_H_INCLUDED
#define FILE_INPUT_STACK_H_INCLUDED 1

/* Stack of nested file inputs (an '@include' chain), each with a position and a line number.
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
    char *dc23_file_name;        /* heap allocated */
    dio_istream_t dc23_stream;   /* owns the fd */
    int dc23_find_dir_fd;     /* dir fd for resolving relative includes */
    unsigned dc23_line_num;
    struct file_input_frame *next;
} file_input_frame_t;

typedef struct dc23_inputstack {
    file_input_frame_t *top;
    dc23_dynstr_t line;        /* reused line buffer */
    /* Sticky: set when a frame could not be read to the end (allocation failure in
     * the line buffer, or a read error). Without it the reader cannot tell "the file
     * ended" from "the file stopped being readable", and the caller would accept a
     * description that was silently cut in half. */
    bool stopped_early;
    bool stopped_for_memory;
    int stopped_errno;
} dc23_inputstack_t;

void file_input_stack_init(dc23_inputstack_t *stk);
bool file_input_stack_push(dc23_inputstack_t *stk, const char *dc23_file_name,
                            dio_istream_t *dc23_stream, int dc23_find_dir_fd);

/* Read the next line from the topmost file.  Returns false when the stack is
 * empty (i.e. all files exhausted).  The returned pointer is valid until the
 * next call that modifies the stack or its internal buffer. */
bool file_input_stack_getline(dc23_inputstack_t *stk, dc23_dynstr_t *rline);
bool file_input_stack_getline_same_file(dc23_inputstack_t *stk, dc23_dynstr_t *rline);

/* True when getline stopped before the end of the input rather than reaching it:
 * the description must then be treated as unread, not as complete. */

unsigned file_input_stack_current_line(const dc23_inputstack_t *stk);
const char *file_input_stack_current_file_name(const dc23_inputstack_t *stk);
int file_input_stack_current_resolve_dir(const dc23_inputstack_t *stk);

void file_input_stack_destroy(dc23_inputstack_t *stk);

#endif
