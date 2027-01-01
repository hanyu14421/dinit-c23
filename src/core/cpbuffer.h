/*
 * Control protocol buffer.
 *
 * Fixed-size once allocated: the capacity is stored explicitly and the backing buffer is
 * heap-allocated.
 */
#ifndef CPBUFFER_H
#define CPBUFFER_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <core/c23_ext.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct dc23_ringbuf {
    char *buf;
    unsigned capacity;
    unsigned dc23_cur_idx;
    unsigned length;
} dc23_ringbuf_t;

static inline bool cpbuffer_init(dc23_ringbuf_t *pb, unsigned capacity)
{
    pb->buf = (char *)malloc(capacity);
    if (capacity != 0 && pb->buf == NULL) return false;
    pb->capacity = capacity;
    pb->dc23_cur_idx = 0;
    pb->length = 0;
    return true;
}

static inline void cpbuffer_free(dc23_ringbuf_t *pb)
{
    free(pb->buf);
    pb->buf = NULL;
    pb->capacity = 0;
    pb->dc23_cur_idx = 0;
    pb->length = 0;
}

/* RAII: free a cpbuffer_t at scope exit. Defined once here; the daemon, the
 * tools and the control client all own cpbuffers. */
c23_always_inline void c23_cpbuffer_cleanup(void *p)
{
    cpbuffer_free((dc23_ringbuf_t *)p);
}
#define _cleanup_cpbuffer_ c23_cleanup(c23_cpbuffer_cleanup) c23_unused

static inline int cpbuffer_get_free(const dc23_ringbuf_t *pb)
{
    return (int)(pb->capacity - pb->length);
}

static inline char *cpbuffer_get_ptr(const dc23_ringbuf_t *pb, int index)
{
    unsigned pos = pb->dc23_cur_idx + (unsigned)index;
    if (pos >= pb->capacity) pos -= pb->capacity;
    return &pb->buf[pos];
}

static inline unsigned cpbuffer_get_contiguous_length(const dc23_ringbuf_t *pb, const char *ptr)
{
    if (pb->length == 0) return 0;

    unsigned eidx = pb->dc23_cur_idx + pb->length;
    if (eidx >= pb->capacity) eidx -= pb->capacity;

    if (pb->buf + eidx > ptr) {
        return (unsigned)((pb->buf + eidx) - ptr);
    }
    else {
        return pb->capacity - (unsigned)(ptr - pb->buf);
    }
}

static inline int cpbuffer_fill(dc23_ringbuf_t *pb, int fd)
{
    unsigned pos = pb->dc23_cur_idx + pb->length;
    if (pos >= pb->capacity) pos -= pb->capacity;
    unsigned space_end = pb->capacity - pos;
    unsigned space_total = pb->capacity - pb->length;
    unsigned dc23_max_cnt = space_end < space_total ? space_end : space_total;
    if (dc23_max_cnt == 0) {
        /* Nothing to read into. read(fd, p, 0) returns 0, and every caller in this tree reads
         * a 0 as end-of-file -- "the peer closed the connection" -- which is the opposite of
         * what a full buffer means. Say what actually happened. Upstream has the same read with
         * a zero count; not inheriting that. */
        errno = ENOBUFS;
        return -1;
    }
    ssize_t r = read(fd, pb->buf + pos, dc23_max_cnt);
    if (r >= 0) {
        pb->length += (unsigned)r;
    }
    return (int)r;
}

static inline int cpbuffer_fill_limited(dc23_ringbuf_t *pb, int fd, unsigned limit)
{
    unsigned pos = pb->dc23_cur_idx + pb->length;
    if (pos >= pb->capacity) pos -= pb->capacity;
    unsigned space_end = pb->capacity - pos;
    unsigned space_total = pb->capacity - pb->length;
    unsigned dc23_max_cnt = space_end < space_total ? space_end : space_total;
    if (dc23_max_cnt > limit) dc23_max_cnt = limit;
    if (dc23_max_cnt == 0) {
        /* Same as above: a zero-byte read would be reported as end-of-file. */
        errno = ENOBUFS;
        return -1;
    }
    ssize_t r = read(fd, pb->buf + pos, dc23_max_cnt);
    if (r >= 0) {
        pb->length += (unsigned)r;
    }
    return (int)r;
}

/* Fill by reading until at least the specified number of bytes are in the buffer. */
static inline int cpbuffer_fill_to(dc23_ringbuf_t *pb, int fd, unsigned dc23_rlength)
{
    while (pb->length < dc23_rlength) {
        int r = cpbuffer_fill(pb, fd);
        if (r <= 0) return r;
    }
    return 1;
}

static inline char cpbuffer_get_char(const dc23_ringbuf_t *pb, int idx)
{
    unsigned dc23_dest_idx = pb->dc23_cur_idx + (unsigned)idx;
    if (dc23_dest_idx >= pb->capacity) dc23_dest_idx -= pb->capacity;
    return pb->buf[dc23_dest_idx];
}

static inline void cpbuffer_consume(dc23_ringbuf_t *pb, unsigned amount)
{
    pb->dc23_cur_idx += amount;
    if (pb->dc23_cur_idx >= pb->capacity) pb->dc23_cur_idx -= pb->capacity;
    pb->length -= amount;
}

static inline void cpbuffer_extract(const dc23_ringbuf_t *pb, void *dest, unsigned index, unsigned length)
{
    index += pb->dc23_cur_idx;
    if (index >= pb->capacity) index -= pb->capacity;
    if (index + length > pb->capacity) {
        unsigned half = pb->capacity - index;
        memcpy(dest, pb->buf + index, half);
        memcpy((char *)dest + half, pb->buf, length - half);
    }
    else {
        memcpy(dest, pb->buf + index, length);
    }
}

/* Return the byte at logical position offset (0 = oldest). */
static inline char cpbuffer_char_at(const dc23_ringbuf_t *pb, unsigned offset)
{
    unsigned dc23_dest_idx = pb->dc23_cur_idx + offset;
    if (dc23_dest_idx >= pb->capacity) dc23_dest_idx -= pb->capacity;
    return pb->buf[dc23_dest_idx];
}

/* Extract a null-terminated copy of a string of given length from given index.
 * Returns NULL on allocation failure. Caller must free the returned pointer. */
static inline char *cpbuffer_extract_string(const dc23_ringbuf_t *pb, unsigned index, unsigned length)
{
    char *r = (char *)malloc(length + 1);
    if (r == NULL) return NULL;
    cpbuffer_extract(pb, r, index, length);
    r[length] = '\0';
    return r;
}

/* Append characters to the buffer. Caller must ensure there is enough space. */
static inline void cpbuffer_append(dc23_ringbuf_t *pb, const char *s, unsigned len)
{
    unsigned index = pb->dc23_cur_idx + pb->length;
    if (index >= pb->capacity) index -= pb->capacity;

    pb->length += len;

    unsigned max = pb->capacity - index;
    unsigned first = len < max ? len : max;
    memcpy(pb->buf + index, s, first);
    if (len > max) {
        s += max;
        len -= max;
        memcpy(pb->buf, s, len);
    }
}

static inline void cpbuffer_reset(dc23_ringbuf_t *pb)
{
    pb->dc23_cur_idx = 0;
    pb->length = 0;
}

#endif
