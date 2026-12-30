/*
 * dinit-iostream is a specialized library providing input wrappers around system I/O
 * interfaces: something more usable, robust and lightweight than a general stream library.
 * The problem being solved is obtaining useful, standardized error messages -- a general
 * purpose stream abstraction tends to collapse every error condition into one unhelpful
 * message and carries weight (locale support, for instance) that dinit does not need.
 *
 * Only the input stream remains (dio_istream_t): the daemon's log writer keeps its own
 * buffered stream (see dinit-log.c), so the output stream wrapper this file used to carry had
 * no user left.
 *
 * All names are declared with a "dio_" prefix.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef DINIT_IOSTREAM_H_INCLUDED
#define DINIT_IOSTREAM_H_INCLUDED 1

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include <core/cpbuffer.h>
#include <core/dinit-util.h>

#define IOSTREAM_BUFSIZE 16384u /* Size of the buffers */

/* Stream state bits:
 *
 * 1. DIO_EOF_BIT indicates that a read past end-of-file has been attempted (istream only).
 * 2. DIO_BUFFER_FAIL_BIT indicates an attempt to use the buffer when the buffer pointer was NULL
 *    (e.g. failure to allocate a streambuf).
 * 3. DIO_INPUT_FAIL_BIT indicates failure to store received input (e.g. failure appending a line
 *    from the buffer to the target string in get_line()).
 * 4. DIO_IO_FAIL_BIT indicates that a system I/O function failed, and the error number (errno) was
 *    recorded in the stream state.
 *
 * If all of the above bits are false, the stream status is "good".
 */
enum dio_io_state {
    DIO_EOF_BIT         = 0x01,
    DIO_BUFFER_FAIL_BIT = 0x02,
    DIO_INPUT_FAIL_BIT  = 0x04,
    DIO_IO_FAIL_BIT     = 0x08
};

/* The stream buffer is the control-protocol circular buffer. */
typedef cpbuffer_t dio_streambuf_t;

/* ========================================================================
 * Input stream
 * ======================================================================== */

typedef struct dio_istream {
    int fd;
    dio_streambuf_t *buf;
    int io_error;
    bool eof_state;
    bool string_failed;
} dio_istream_t;

void dio_istream_init(dio_istream_t *is);
bool dio_istream_init_fd(dio_istream_t *is, int fd);
bool dio_istream_init_with_buf(dio_istream_t *is, int fd, dio_streambuf_t *buf);

void dio_istream_set_fd(dio_istream_t *is, int newfd);
int  dio_istream_get_fd(const dio_istream_t *is);
bool dio_istream_is_open(const dio_istream_t *is);

bool dio_istream_open(dio_istream_t *is, const char *path);
bool dio_istream_open_flags(dio_istream_t *is, const char *path, int flags);
bool dio_istream_open_mode(dio_istream_t *is, const char *path, int flags, mode_t mode);

bool dio_istream_close(dio_istream_t *is);

int  dio_istream_get_state(const dio_istream_t *is);
void dio_istream_setstate(dio_istream_t *is, int bits);
void dio_istream_clear(dio_istream_t *is);
bool dio_istream_good(const dio_istream_t *is);
bool dio_istream_bad(const dio_istream_t *is);
bool dio_istream_eof(const dio_istream_t *is);
bool dio_istream_buffer_failure(const dio_istream_t *is);
bool dio_istream_input_failure(const dio_istream_t *is);

bool dio_istream_get(dio_istream_t *is, char *c);
bool dio_istream_peek(dio_istream_t *is, char *c);
bool dio_istream_get_line(dio_istream_t *is, ha_string_t *dest, char delim);
bool dio_istream_get_line_until_eof(dio_istream_t *is, ha_string_t *dest, char delim);

#endif /* DINIT_IOSTREAM_H_INCLUDED */
