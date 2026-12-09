/*
 * dinit-iostream is a specialized library providing input/output wrappers around system I/O interfaces.
 * The purpose is to replace standard library iostreams with something more usable, robust, and
 * lightweight. One of the major issues with stdlib iostreams is the difficulty of obtaining useful
 * error messages in a standardized way. The language spec allows for it, but implementations often
 * map all error conditions to the same unhelpful message. std::ios::failure extends std::system_error
 * but doesn't use errno as the error code. Also, they are heavyweight due to support for different
 * locales (which is unnecessary in dinit).
 *
 * This library provides two stream types for output and input: dio_ostream_t and dio_istream_t.
 *
 * All names are declared with a "dio_" prefix (replacing the original C++ "dio" namespace).
 *
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2017-2024 The dinit authors.
 * Converted from C++ to C23 for the dinit-c23 project.
 */

#ifndef DINIT_IOSTREAM_H_INCLUDED
#define DINIT_IOSTREAM_H_INCLUDED 1

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include <core/cpbuffer.h>
#include <core/dinit-util.h>

#define IOSTREAM_BUFSIZE 16384u /* Size of the buffers */

#ifdef __cplusplus
extern "C" {
#endif

/* Stream state bits:
 *
 * 1. DIO_EOF_BIT indicates that a read past end-of-file has been attempted (istream only).
 * 2. DIO_BUFFER_FAIL_BIT indicates an attempt to use the buffer when the buffer pointer was NULL
 *    (e.g. failure to allocate a streambuf) (ostream & istream).
 * 3. DIO_INPUT_FAIL_BIT indicates failure to store received input (e.g. failure appending a line
 *    from the buffer to the target string in get_line()) (istream only).
 * 4. DIO_IO_FAIL_BIT indicates that a system I/O function failed, and the error number (errno) was
 *    recorded in the stream state (istream & ostream).
 *
 * If all of the above bits are false, the stream status is "good".
 */
enum dio_io_state {
    DIO_EOF_BIT         = 0x01,
    DIO_BUFFER_FAIL_BIT = 0x02,
    DIO_INPUT_FAIL_BIT  = 0x04,
    DIO_IO_FAIL_BIT     = 0x08
};

#define DIO_ALL_ERRORS (DIO_EOF_BIT | DIO_BUFFER_FAIL_BIT | DIO_INPUT_FAIL_BIT | DIO_IO_FAIL_BIT)

/* The stream buffer is the control-protocol circular buffer. */
typedef cpbuffer_t dio_streambuf_t;

/* ========================================================================
 * Output stream
 * ======================================================================== */

typedef struct dio_ostream {
    int fd;
    dio_streambuf_t *buf;
    int io_error;
} dio_ostream_t;

void dio_ostream_init(dio_ostream_t *os);
bool dio_ostream_init_fd(dio_ostream_t *os, int fd);
bool dio_ostream_init_with_buf(dio_ostream_t *os, int fd, dio_streambuf_t *buf);

void dio_ostream_set_fd(dio_ostream_t *os, int newfd);
int  dio_ostream_get_fd(const dio_ostream_t *os);
bool dio_ostream_is_open(const dio_ostream_t *os);

bool dio_ostream_open(dio_ostream_t *os, const char *path);
bool dio_ostream_open_flags(dio_ostream_t *os, const char *path, int flags);
bool dio_ostream_open_mode(dio_ostream_t *os, const char *path, int flags, mode_t mode);

bool dio_ostream_close(dio_ostream_t *os);
bool dio_ostream_flush(dio_ostream_t *os);

int  dio_ostream_get_state(const dio_ostream_t *os);
void dio_ostream_setstate(dio_ostream_t *os, int bits);
void dio_ostream_clear(dio_ostream_t *os);
bool dio_ostream_good(const dio_ostream_t *os);
bool dio_ostream_bad(const dio_ostream_t *os);
bool dio_ostream_buffer_failure(const dio_ostream_t *os);
int  dio_ostream_error(const dio_ostream_t *os);

ssize_t dio_ostream_write_buf(dio_ostream_t *os, const char *msg, size_t len);
bool dio_ostream_write(dio_ostream_t *os, const char *msg);
bool dio_ostream_write_cstr(dio_ostream_t *os, const char *msg);
bool dio_ostream_write_char(dio_ostream_t *os, char c);
bool dio_ostream_write_string_view(dio_ostream_t *os, const dinit_string_view_t *sv);
bool dio_ostream_write_int(dio_ostream_t *os, long long num);
bool dio_ostream_write_size(dio_ostream_t *os, size_t num);
bool dio_ostream_write_endl(dio_ostream_t *os);
bool dio_ostream_write_flush(dio_ostream_t *os);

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
int  dio_istream_error(const dio_istream_t *is);

bool dio_istream_get(dio_istream_t *is, char *c);
bool dio_istream_peek(dio_istream_t *is, char *c);
bool dio_istream_get_line(dio_istream_t *is, ha_string_t *dest, char delim);
bool dio_istream_get_line_until_eof(dio_istream_t *is, ha_string_t *dest, char delim);

#ifdef __cplusplus
}
#endif

#endif /* DINIT_IOSTREAM_H_INCLUDED */
