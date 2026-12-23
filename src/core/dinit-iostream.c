/*
 * dinit-iostream implementation - C23 conversion.
 *
 * The original C++ implementation provided exception-throwing and non-throwing
 * variants. This C23 version keeps only the non-throwing behaviour: errors are
 * recorded as stream state bits and the caller can inspect them via
 * dio_ostream_get_state()/dio_istream_get_state() and related helpers.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 * Converted from C++ to C23 for the dinit-c23 project.
 */

#include <string.h>
#include <errno.h>
#include <stdlib.h>

#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/uio.h>

#include <core/dinit-util.h>
#include <service/baseproc-sys.h>
#include <core/cpbuffer.h>
#include <core/dinit-iostream.h>

static ssize_t writev_unintr(int fd, struct iovec *vec, int vec_count)
{
    ssize_t r;
    do {
        r = writev(fd, vec, vec_count);
    } while (r < 1 && errno == EINTR);
    return r;
}

/* Allocate and initialise a stream buffer. On failure the stream's buf pointer
 * is left NULL (buffer_fail_bit will be set). */
static bool alloc_streambuf(dio_streambuf_t **bufp)
{
    dio_streambuf_t *b = (dio_streambuf_t *)malloc(sizeof(dio_streambuf_t));
    if (b == NULL) return false;
    if (!cpbuffer_init(b, IOSTREAM_BUFSIZE)) {
        free(b);
        return false;
    }
    *bufp = b;
    return true;
}

static void free_streambuf(dio_streambuf_t *buf)
{
    if (buf != NULL) {
        cpbuffer_free(buf);
        free(buf);
    }
}

/* ========================================================================
 * dio_ostream_t internals
 * ======================================================================== */

static ssize_t ostream_put(dio_ostream_t *os, const char *msg, size_t count)
{
    if (!dio_ostream_good(os) || os->buf == NULL) {
        return -1;
    }

    if (count == 0) {
        return 0;
    }

    size_t remaining_bytes = count;
    while (remaining_bytes > (unsigned)cpbuffer_get_free(os->buf)) {
        struct iovec bufv[3];
        char *ptr = cpbuffer_get_ptr(os->buf, 0);

        bufv[0].iov_base = ptr;
        bufv[0].iov_len = cpbuffer_get_contiguous_length(os->buf, ptr);
        if (cpbuffer_get_length(os->buf) != bufv[0].iov_len) {
            /* buffer's data is split into two parts because of cpbuffer nature. */
            bufv[1].iov_base = cpbuffer_get_buf_base(os->buf);
            bufv[1].iov_len = cpbuffer_get_length(os->buf) - bufv[0].iov_len;
        }
        else {
            bufv[1].iov_base = NULL;
            bufv[1].iov_len = 0;
        }
        /* writev() does not modify the buffers, but iovec has no const form. Cast through
         * uintptr_t so this one deliberate const-drop does not make -Wcast-qual useless for the
         * casts that might really be discarding const. */
        bufv[2].iov_base = (void *)(uintptr_t)msg;
        bufv[2].iov_len = remaining_bytes;

        ssize_t cur_written_bytes = writev_unintr(os->fd, bufv, 3);
        if (cur_written_bytes < 0) {
            os->io_error = errno;
            return (count - remaining_bytes > 0) ? (ssize_t)(count - remaining_bytes) : -1;
        }
        if ((size_t)cur_written_bytes >= cpbuffer_get_length(os->buf)) {
            cur_written_bytes -= (ssize_t)cpbuffer_get_length(os->buf);
            cpbuffer_consume(os->buf, cpbuffer_get_length(os->buf));
            remaining_bytes -= (size_t)cur_written_bytes;
            if (remaining_bytes == 0) {
                return (ssize_t)count;
            }
            msg += (size_t)cur_written_bytes;
        }
        else {
            cpbuffer_consume(os->buf, (unsigned)cur_written_bytes);
        }
    }

    cpbuffer_append(os->buf, msg, (unsigned)remaining_bytes);
    return (ssize_t)count;
}

/* ========================================================================
 * dio_ostream_t public API
 * ======================================================================== */

void dio_ostream_init(dio_ostream_t *os)
{
    os->fd = -1;
    os->buf = NULL;
    os->io_error = 0;
}

bool dio_ostream_init_fd(dio_ostream_t *os, int fd)
{
    dio_ostream_init(os);
    dio_ostream_set_fd(os, fd);
    return !dio_ostream_buffer_failure(os);
}

bool dio_ostream_init_with_buf(dio_ostream_t *os, int fd, dio_streambuf_t *buf)
{
    os->fd = fd;
    os->buf = buf;
    os->io_error = 0;
    return (buf != NULL);
}

void dio_ostream_set_fd(dio_ostream_t *os, int newfd)
{
    os->io_error = 0;
    os->fd = newfd;
    if (os->buf == NULL) {
        alloc_streambuf(&os->buf);
    }
}

int dio_ostream_get_fd(const dio_ostream_t *os)
{
    return os->fd;
}

bool dio_ostream_is_open(const dio_ostream_t *os)
{
    return (os->fd >= 0);
}

bool dio_ostream_open(dio_ostream_t *os, const char *path)
{
    int newfd = open(path, O_WRONLY);
    if (newfd < 0) {
        os->io_error = errno;
        return false;
    }

    if (os->buf == NULL) {
        dio_streambuf_t *b = (dio_streambuf_t *)malloc(sizeof(dio_streambuf_t));
        if (b == NULL) {
            /* No errno to read here: malloc failed, and the previous value belongs to an
             * unrelated call. */
            close(newfd);
            os->io_error = ENOMEM;
            return false;
        }
        if (!cpbuffer_init(b, IOSTREAM_BUFSIZE)) {
            /* Read errno once, immediately after the failure, instead of evaluating an
             * expression that reads it twice and depends on its prior value. */
            int saved_errno = errno;
            free(b);
            close(newfd);
            os->io_error = (saved_errno != 0 ? saved_errno : ENOMEM);
            return false;
        }
        os->buf = b;
    }

    os->fd = newfd;
    os->io_error = 0;
    return true;
}

bool dio_ostream_open_flags(dio_ostream_t *os, const char *path, int flags)
{
    if (os->buf == NULL) {
        if (!alloc_streambuf(&os->buf)) return false;
    }

    int newfd = open(path, O_WRONLY | flags);
    if (newfd < 0) {
        os->io_error = errno;
        return false;
    }

    os->fd = newfd;
    os->io_error = 0;
    return true;
}

bool dio_ostream_open_mode(dio_ostream_t *os, const char *path, int flags, mode_t mode)
{
    if (os->buf == NULL) {
        if (!alloc_streambuf(&os->buf)) return false;
    }

    int newfd = open(path, O_WRONLY | flags, mode);
    if (newfd < 0) {
        os->io_error = errno;
        return false;
    }

    os->fd = newfd;
    os->io_error = 0;
    return true;
}

bool dio_ostream_close(dio_ostream_t *os)
{
    if (os->fd < 0) {
        /* Only mark an error if none has been recorded yet. */
        if (dio_ostream_good(os)) {
            os->io_error = EBADF;
        }
        return false;
    }

    bool flush_ok = dio_ostream_flush(os);

    free_streambuf(os->buf);
    os->buf = NULL;

    if (close(os->fd) < 0) {
        os->io_error = errno;
        os->fd = -1;
        return false;
    }

    os->fd = -1;
    return flush_ok;
}

bool dio_ostream_flush(dio_ostream_t *os)
{
    if (!dio_ostream_good(os) || os->buf == NULL) {
        return false;
    }

    while (cpbuffer_get_length(os->buf) > 0) {
        char *ptr = cpbuffer_get_ptr(os->buf, 0);
        unsigned len = cpbuffer_get_contiguous_length(os->buf, ptr);

        int iovs_to_write = 1;   /* writev() takes int; keeping it int avoids a sign conversion */
        struct iovec bufv[2];

        bufv[0].iov_base = ptr;
        bufv[0].iov_len = len;
        if (cpbuffer_get_length(os->buf) != len) {
            /* buffer's data is split into two parts because of cpbuffer nature. */
            iovs_to_write = 2;
            bufv[1].iov_base = cpbuffer_get_buf_base(os->buf);
            bufv[1].iov_len = cpbuffer_get_length(os->buf) - len;
        }

        ssize_t r = writev_unintr(os->fd, bufv, iovs_to_write);
        if (r < 0) {
            os->io_error = errno;
            return false;
        }
        cpbuffer_consume(os->buf, (unsigned)r);
    }

    return true;
}

int dio_ostream_get_state(const dio_ostream_t *os)
{
    int bits = 0;
    if (os->buf == NULL) bits |= DIO_BUFFER_FAIL_BIT;
    if (os->io_error != 0) bits |= DIO_IO_FAIL_BIT;
    return bits;
}

void dio_ostream_setstate(dio_ostream_t *os, int bits)
{
    if ((bits & DIO_IO_FAIL_BIT) && os->io_error == 0) {
        os->io_error = (errno != 0 ? errno : EIO);
    }
}

void dio_ostream_clear(dio_ostream_t *os)
{
    os->io_error = 0;
}

bool dio_ostream_good(const dio_ostream_t *os)
{
    return (dio_ostream_get_state(os) == 0);
}

bool dio_ostream_bad(const dio_ostream_t *os)
{
    return !dio_ostream_good(os);
}

bool dio_ostream_buffer_failure(const dio_ostream_t *os)
{
    return (os->buf == NULL);
}

int dio_ostream_error(const dio_ostream_t *os)
{
    return os->io_error;
}

ssize_t dio_ostream_write_buf(dio_ostream_t *os, const char *msg, size_t len)
{
    return ostream_put(os, msg, len);
}

bool dio_ostream_write(dio_ostream_t *os, const char *msg)
{
    size_t len = strlen(msg);
    return (ostream_put(os, msg, len) == (ssize_t)len);
}

bool dio_ostream_write_cstr(dio_ostream_t *os, const char *msg)
{
    size_t len = strlen(msg);
    return (ostream_put(os, msg, len) == (ssize_t)len);
}

bool dio_ostream_write_char(dio_ostream_t *os, char c)
{
    return (ostream_put(os, &c, 1) == 1);
}

bool dio_ostream_write_string_view(dio_ostream_t *os, const dinit_string_view_t *sv)
{
    return (ostream_put(os, dsv_data(sv), dsv_length(sv)) == (ssize_t)dsv_length(sv));
}

bool dio_ostream_write_int(dio_ostream_t *os, long long num)
{
    char buf[24];
    char *end = to_dec_digits(buf, num);
    size_t len = (size_t)(end - buf);
    return (ostream_put(os, buf, len) == (ssize_t)len);
}

bool dio_ostream_write_size(dio_ostream_t *os, size_t num)
{
    char buf[24];
    char *end = to_dec_digits_unsigned(buf, (unsigned long long)num);
    size_t len = (size_t)(end - buf);
    return (ostream_put(os, buf, len) == (ssize_t)len);
}

bool dio_ostream_write_endl(dio_ostream_t *os)
{
    if (ostream_put(os, "\n", 1) != 1) return false;
    return dio_ostream_flush(os);
}

bool dio_ostream_write_flush(dio_ostream_t *os)
{
    return dio_ostream_flush(os);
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
        is->eof_state = true;
        return -1;
    }
    if (r < 0) {
        is->io_error = errno;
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
    is->buf = NULL;
    is->io_error = 0;
    is->eof_state = false;
    is->string_failed = false;
}

bool dio_istream_init_fd(dio_istream_t *is, int fd)
{
    dio_istream_init(is);
    dio_istream_set_fd(is, fd);
    return !dio_istream_buffer_failure(is);
}

bool dio_istream_init_with_buf(dio_istream_t *is, int fd, dio_streambuf_t *buf)
{
    is->fd = fd;
    is->buf = buf;
    is->io_error = 0;
    is->eof_state = false;
    is->string_failed = false;
    return (buf != NULL);
}

void dio_istream_set_fd(dio_istream_t *is, int newfd)
{
    is->io_error = 0;
    is->fd = newfd;
    is->eof_state = false;
    is->string_failed = false;
    if (is->buf == NULL) {
        alloc_streambuf(&is->buf);
    }
}

int dio_istream_get_fd(const dio_istream_t *is)
{
    return is->fd;
}

bool dio_istream_is_open(const dio_istream_t *is)
{
    return (is->fd >= 0);
}

bool dio_istream_open(dio_istream_t *is, const char *path)
{
    int newfd = open(path, O_RDONLY);
    if (newfd < 0) {
        is->io_error = errno;
        return false;
    }

    if (is->buf == NULL) {
        dio_streambuf_t *b = (dio_streambuf_t *)malloc(sizeof(dio_streambuf_t));
        if (b == NULL) {
            close(newfd);
            is->io_error = ENOMEM;
            return false;
        }
        if (!cpbuffer_init(b, IOSTREAM_BUFSIZE)) {
            int saved_errno = errno;
            free(b);
            close(newfd);
            is->io_error = (saved_errno != 0 ? saved_errno : ENOMEM);
            return false;
        }
        is->buf = b;
    }

    is->fd = newfd;
    is->io_error = 0;
    return true;
}

bool dio_istream_open_flags(dio_istream_t *is, const char *path, int flags)
{
    if (is->buf == NULL) {
        if (!alloc_streambuf(&is->buf)) return false;
    }

    int newfd = open(path, O_RDONLY | flags);
    if (newfd < 0) {
        is->io_error = errno;
        return false;
    }

    is->fd = newfd;
    is->io_error = 0;
    return true;
}

bool dio_istream_open_mode(dio_istream_t *is, const char *path, int flags, mode_t mode)
{
    if (is->buf == NULL) {
        if (!alloc_streambuf(&is->buf)) return false;
    }

    int newfd = open(path, O_RDONLY | flags, mode);
    if (newfd < 0) {
        is->io_error = errno;
        return false;
    }

    is->fd = newfd;
    is->io_error = 0;
    return true;
}

bool dio_istream_close(dio_istream_t *is)
{
    if (is->fd < 0) {
        /* Only mark an error if none has been recorded yet. */
        if (dio_istream_good(is)) {
            is->io_error = EBADF;
        }
        return false;
    }

    free_streambuf(is->buf);
    is->buf = NULL;

    if (close(is->fd) < 0) {
        is->io_error = errno;
        is->fd = -1;
        return false;
    }

    is->fd = -1;
    return dio_istream_good(is);
}

int dio_istream_get_state(const dio_istream_t *is)
{
    int bits = 0;
    if (is->eof_state) bits |= DIO_EOF_BIT;
    if (is->buf == NULL) bits |= DIO_BUFFER_FAIL_BIT;
    if (is->string_failed) bits |= DIO_INPUT_FAIL_BIT;
    if (is->io_error != 0) bits |= DIO_IO_FAIL_BIT;
    return bits;
}

void dio_istream_setstate(dio_istream_t *is, int bits)
{
    if ((bits & DIO_IO_FAIL_BIT) && is->io_error == 0) {
        is->io_error = (errno != 0 ? errno : EIO);
    }
}

void dio_istream_clear(dio_istream_t *is)
{
    is->eof_state = false;
    is->string_failed = false;
    is->io_error = 0;
}

bool dio_istream_good(const dio_istream_t *is)
{
    return (dio_istream_get_state(is) == 0);
}

bool dio_istream_bad(const dio_istream_t *is)
{
    return !dio_istream_good(is);
}

bool dio_istream_eof(const dio_istream_t *is)
{
    return is->eof_state;
}

bool dio_istream_buffer_failure(const dio_istream_t *is)
{
    return (is->buf == NULL);
}

bool dio_istream_input_failure(const dio_istream_t *is)
{
    return is->string_failed;
}

int dio_istream_error(const dio_istream_t *is)
{
    return is->io_error;
}

bool dio_istream_get(dio_istream_t *is, char *c)
{
    if (!dio_istream_good(is) || is->buf == NULL) {
        return false;
    }

    if (cpbuffer_get_length(is->buf) == 0) {
        int r = istream_load_into_buf(is, 1);
        if (r <= 0) return false;
    }

    *c = *cpbuffer_get_ptr(is->buf, 0);
    cpbuffer_consume(is->buf, 1);
    return true;
}

bool dio_istream_peek(dio_istream_t *is, char *c)
{
    if (!dio_istream_good(is) || is->buf == NULL) {
        return false;
    }

    if (cpbuffer_get_length(is->buf) == 0) {
        int r = istream_load_into_buf(is, 1);
        if (r <= 0) return false;
    }

    *c = *cpbuffer_get_ptr(is->buf, 0);
    return true;
}

bool dio_istream_get_line(dio_istream_t *is, ha_string_t *dest, char delim)
{
    if (!dio_istream_good(is) || is->buf == NULL) {
        return false;
    }

    ha_string_clear(dest);
    /* Make sure the destination is a valid empty string even if no character is appended (an
     * empty line, or EOF): callers treat a NULL cstr() as an error. */
    if (!ha_string_append_parts(dest, "", 0)) {
        /* Without this the caller sees a plain "no more lines" and accepts a description that
         * was cut in half. */
        is->string_failed = true;
        return false;
    }

    if (cpbuffer_get_length(is->buf) == 0) {
        int r = istream_load_into_buf(is, cpbuffer_get_size(is->buf));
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

    while (eptr == NULL) {
        /* No delimiter found yet: append the entire contiguous chunk and refill. */
        if (!ha_string_append_parts(dest, ptr, len)) {
            is->string_failed = true;
            return false;
        }
        cpbuffer_consume(is->buf, len);

        if (cpbuffer_get_length(is->buf) == 0) {
            int r = istream_load_into_buf(is, cpbuffer_get_size(is->buf));
            if (r <= 0) {
                /* End of input without a trailing delimiter: the accumulated text is still a
                 * (final) line. Returning false here silently dropped the last line of any file
                 * that does not end with a newline. */
                if (ha_string_length(dest) > 0 && !is->string_failed && is->io_error == 0) {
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
        is->string_failed = true;
        return false;
    }
    cpbuffer_consume(is->buf, index + 1); /* Consume the delimiter as well. */
    return true;
}

bool dio_istream_get_line_until_eof(dio_istream_t *is, ha_string_t *dest, char delim)
{
    if (!dio_istream_good(is)) return false;

    bool r = dio_istream_get_line(is, dest, delim);
    if (!r) {
        if (is->io_error == 0 && !is->string_failed) return true;
        return false;
    }
    return true;
}
