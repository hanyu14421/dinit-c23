/*
 * dinit-iostream implementation.
 *
 * There is no throwing variant: errors are recorded as stream state bits, which the caller
 * inspects via dio_istream_get_state() and related helpers.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <string.h>
#include <errno.h>
#include <stdlib.h>

#include <sys/types.h>
#include <unistd.h>

#include <core/c23_ext.h>
#include <core/dinit-util.h>
#include <service/baseproc-sys.h>
#include <core/cpbuffer.h>
#include <core/dinit-iostream.h>

/* Allocate and initialise a stream buffer. On failure *bufp is left nullptr, which the
 * DIO_BUFFER_FAIL_BIT state reports. */
static bool alloc_streambuf(dio_streambuf_t **bufp)
{
    _cleanup_free_ dio_streambuf_t *b = (dio_streambuf_t *)malloc(sizeof(dio_streambuf_t));
    if (b == nullptr) return false;
    if (!cpbuffer_init(b, IOSTREAM_BUFSIZE)) return false;
    *bufp = b;
    b = nullptr;   /* ownership transferred */
    return true;
}

static void free_streambuf(dio_streambuf_t *buf)
{
    if (buf != nullptr) {
        cpbuffer_free(buf);
        free(buf);
    }
}

/* ========================================================================
 * dio_istream_t internals
 * ======================================================================== */

static int istream_load_into_buf(dio_istream_t *is, unsigned len)
{
    int r;
    do {
        r = cpbuffer_fill_limited(is->buf, is->fd, len);
    } while (r < 0 && errno == EINTR);

    if (r == 0) {
        is->dc23_eof_state = true;
        return -1;
    }
    if (r < 0) {
        is->dc23_io_fault = errno;
        return -1;
    }
    return r;
}

/* ========================================================================
 * dio_istream_t public API
 * ======================================================================== */

void dio_istream_init(dio_istream_t *is)
{
    is->fd = -1;
    is->buf = nullptr;
    is->dc23_io_fault = 0;
    is->dc23_eof_state = false;
    is->dc23_text_broken = false;
}

bool dio_istream_init_fd(dio_istream_t *is, int fd)
{
    dio_istream_init(is);
    is->fd = fd;
    alloc_streambuf(&is->buf);
    return !dio_istream_buffer_failure(is);
}

int dio_istream_get_fd(const dio_istream_t *is)
{
    return is->fd;
}

bool dio_istream_is_open(const dio_istream_t *is)
{
    return (is->fd >= 0);
}

bool dio_istream_close(dio_istream_t *is)
{
    if (is->fd < 0) {
        /* Only mark an error if none has been recorded yet. */
        if (dio_istream_good(is)) {
            is->dc23_io_fault = EBADF;
        }
        return false;
    }

    free_streambuf(is->buf);
    is->buf = nullptr;

    if (close(is->fd) < 0) {
        is->dc23_io_fault = errno;
        is->fd = -1;
        return false;
    }

    is->fd = -1;
    return dio_istream_good(is);
}

int dio_istream_get_state(const dio_istream_t *is)
{
    int bits = 0;
    if (is->dc23_eof_state) bits |= DIO_EOF_BIT;
    if (is->buf == nullptr) bits |= DIO_BUFFER_FAIL_BIT;
    if (is->dc23_text_broken) bits |= DIO_INPUT_FAIL_BIT;
    if (is->dc23_io_fault != 0) bits |= DIO_IO_FAIL_BIT;
    return bits;
}

void dio_istream_clear(dio_istream_t *is)
{
    is->dc23_eof_state = false;
    is->dc23_text_broken = false;
    is->dc23_io_fault = 0;
}

bool dio_istream_good(const dio_istream_t *is)
{
    return (dio_istream_get_state(is) == 0);
}

bool dio_istream_eof(const dio_istream_t *is)
{
    return is->dc23_eof_state;
}

bool dio_istream_buffer_failure(const dio_istream_t *is)
{
    return (is->buf == nullptr);
}

bool dio_istream_input_failure(const dio_istream_t *is)
{
    return is->dc23_text_broken;
}


bool dio_istream_get_line(dio_istream_t *is, dc23_dynstr_t *dest, char delim)
{
    if (!dio_istream_good(is) || is->buf == nullptr) {
        return false;
    }

    ha_string_clear(dest);
    /* Make sure the destination is a valid empty string even if no character is appended (an
     * empty line, or EOF): callers treat a nullptr cstr() as an error. */
    if (!ha_string_append_parts(dest, "", 0)) {
        /* Without this the caller sees a plain "no more lines" and accepts a description that
         * was cut in half. */
        is->dc23_text_broken = true;
        return false;
    }

    if (is->buf->length == 0) {
        int r = istream_load_into_buf(is, is->buf->capacity);
        if (r <= 0) return false;
    }

    char *ptr = cpbuffer_get_ptr(is->buf, 0);
    unsigned len = cpbuffer_get_contiguous_length(is->buf, ptr);
    char *eptr = (char *)memchr(ptr, delim, len);

    if (eptr == ptr) {
        /* An empty line: the delimiter is the first character. */
        cpbuffer_consume(is->buf, 1);
        return true;
    }

    while (eptr == nullptr) {
        /* No delimiter found yet: append the entire contiguous chunk and refill. */
        if (!ha_string_append_parts(dest, ptr, len)) {
            is->dc23_text_broken = true;
            return false;
        }
        cpbuffer_consume(is->buf, len);

        if (is->buf->length == 0) {
            int r = istream_load_into_buf(is, is->buf->capacity);
            if (r <= 0) {
                /* End of input without a trailing delimiter: the accumulated text is still a
                 * (final) line. Returning false here silently dropped the last line of any file
                 * that does not end with a newline. */
                if (dest->dc23_str_len > 0 && !is->dc23_text_broken && is->dc23_io_fault == 0) {
                    return true;
                }
                return false;
            }
        }

        ptr = cpbuffer_get_ptr(is->buf, 0);
        len = cpbuffer_get_contiguous_length(is->buf, ptr);
        eptr = (char *)memchr(ptr, delim, len);
    }

    unsigned index = (unsigned)(eptr - ptr);
    if (!ha_string_append_parts(dest, ptr, index)) {
        is->dc23_text_broken = true;
        return false;
    }
    cpbuffer_consume(is->buf, index + 1); /* Consume the delimiter as well. */
    return true;
}

bool dio_istream_get_line_until_eof(dio_istream_t *is, dc23_dynstr_t *dest, char delim)
{
    if (!dio_istream_good(is)) return false;

    bool r = dio_istream_get_line(is, dest, delim);
    if (!r) {
        if (is->dc23_io_fault == 0 && !is->dc23_text_broken) return true;
        return false;
    }
    return true;
}
