#ifndef DINIT_UTIL_H_INCLUDED
#define DINIT_UTIL_H_INCLUDED 1

/* General utility definitions for dinit.
 *
 * String views, owning strings, hash containers, path helpers, numeric conversion, fd holders
 * and the generic dynamic vector all live here.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stdint.h>

#include <core/c23_ext.h>

/* `nullptr` comes from src/core/dinit-compat.h, which is force-included into every translation
 * unit and maps it only when the language does not provide the keyword. This header used to
 * carry a second copy of that mapping (and file-input-stack.h a third), which is what made
 * clang's -Wkeyword-macro fire under -std=c2y: a copy guarded by `#ifndef nullptr` is defined
 * even where the keyword exists, and defining it replaces the keyword rather than standing in
 * for it. One definition, in the header whose job that is.
 */

/* printf-style argument checking for the port's own formatting wrappers.
 *
 * The wrappers (report_parse_error, report_service_error, log_fmt_unknown and the test helpers)
 * all take a format string plus variadic arguments, and without this attribute the compiler
 * cannot check a single call: a wrong conversion specifier or a mismatched argument type is
 * invisible until it prints garbage or crashes. clang states it as
 * -Wmissing-format-attribute when -Wformat=2 is on; GCC accepts the attribute silently. */
#if defined(__GNUC__) || defined(__clang__)
#define DINIT_PRINTF_FMT(fmt_index, arg_index) \
    __attribute__((format(printf, fmt_index, arg_index)))
#else
#define DINIT_PRINTF_FMT(fmt_index, arg_index)
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

#include <service/baseproc-sys.h>
#include <mconfig.h>

#if SUPPORT_CAPABILITIES
#include <sys/capability.h>
#endif

/* ==========================================================================
 * Non-owning string view
 * ========================================================================== */

typedef struct dinit_string_view {
    const char *s;
    size_t len;
} dinit_string_view_t;

static inline dinit_string_view_t dsv_from_parts(const char *s, size_t len)
{
    return (dinit_string_view_t){ s, len };
}

static inline dinit_string_view_t dsv_from_cstr(const char *s)
{
    return (dinit_string_view_t){ s, strlen(s) };
}

static inline bool dsv_equals(const dinit_string_view_t *a, const dinit_string_view_t *b)
{
    if (a->len != b->len) return false;
    return memcmp(a->s, b->s, a->len) == 0;
}

static inline bool dsv_equals_cstr(const dinit_string_view_t *a, const char *b)
{
    const char *sp = a->s;
    const char *op = b;
    while (*op != '\0') {
        if (*op != *sp) return false;
        ++op; ++sp;
    }
    return (size_t)(op - b) == a->len;
}

static inline dinit_string_view_t dsv_substr(const dinit_string_view_t *sv, size_t begin, size_t len)
{
    if (begin > sv->len) begin = sv->len;
    size_t rem = sv->len - begin;
    if (len > rem) len = rem;
    return (dinit_string_view_t){ sv->s + begin, len };
}

static inline size_t dsv_find(const dinit_string_view_t *sv, char c)
{
    for (size_t i = 0; i < sv->len; i++) {
        if (sv->s[i] == c) return i;
    }
    return (size_t)-1;
}

static inline size_t dsv_rfind(const dinit_string_view_t *sv, char c)
{
    for (size_t i = sv->len; i > 0; i--) {
        if (sv->s[i - 1] == c) return i - 1;
    }
    return (size_t)-1;
}

static inline char dsv_char_at(const dinit_string_view_t *sv, size_t index)
{
    return sv->s[index];
}

/* ==========================================================================
 * Checked capacity growth
 * ========================================================================== */

/* Compute the capacity that a full dynamic array should grow to, or fail when the arithmetic
 * would wrap.
 *
 * Growing an array involves two multiplications that can both overflow size_t: the doubling
 * (cap * 2) and the allocation size (next * elem_size). Either one wrapping produces an
 * undersized allocation followed by out-of-bounds writes -- silent heap corruption instead of a
 * clean allocation failure, and at a capacity where nothing else is left to notice it.
 *
 * Every growth site shares this one rule: check the doubling, then check the element
 * multiplication. On success *new_cap receives the new capacity and the caller may realloc. On
 * failure nothing is written, so the caller keeps its current pointer and capacity untouched and
 * returns its own "cannot register the watcher" error.
 *
 * `initial_cap` is used when cap == 0; it is checked against elem_size too. */
static inline bool dinit_grow_capacity(size_t cap, size_t initial_cap, size_t elem_size,
        size_t *new_cap)
{
    size_t next;
    if (cap == 0) {
        next = initial_cap;
    }
    else {
        if (cap > SIZE_MAX / 2) return false;
        next = cap * 2;
    }
    if (elem_size != 0 && next > SIZE_MAX / elem_size) return false;
    *new_cap = next;
    return true;
}

/* Checked addition for sizes and lengths: a + b must fit in size_t.
 *
 * This is the other half of the growth rule. Capacity arithmetic is covered by
 * dinit_grow_capacity(), but the same wrap can happen one level up, where a length is computed
 * before a buffer is allocated or a string is appended ("len + n", "cap + 1", "size + header +
 * payload"). A wrapped length produces an undersized allocation and then a memcpy past it, or --
 * with the NUL terminator -- an allocation of zero bytes. */
static inline bool dinit_checked_add(size_t a, size_t b, size_t *out)
{
    if (b > SIZE_MAX - a) return false;
    *out = a + b;
    return true;
}

/* Capacity for "grow until at least `needed` entries fit", by repeated doubling.
 *
 * The doubling loop is where a wrap turns into an infinite loop rather than a failed
 * allocation: once cap * 2 has wrapped to 0, "0 < needed" stays true forever. Each step goes
 * through dinit_grow_capacity(), so the loop can only end in success or in a clean false. */
static inline bool dinit_grow_capacity_to(size_t cap, size_t initial_cap, size_t elem_size,
        size_t dc23_needed, size_t *new_cap)
{
    size_t next;
    /* Already large enough: growth is idempotent, so callers may use this unconditionally. */
    if (cap >= dc23_needed) {
        *new_cap = cap;
        return true;
    }
    if (!dinit_grow_capacity(cap, initial_cap, elem_size, &next)) return false;
    while (next < dc23_needed) {
        if (!dinit_grow_capacity(next, initial_cap, elem_size, &next)) return false;
    }
    *new_cap = next;
    return true;
}

/* ==========================================================================
 * Dynamic array (dinit_vector)
 * ========================================================================== */

typedef struct dinit_vector {
    void *data;
    size_t elem_size;
    size_t count;
    size_t capacity;
} dinit_vector_t;

static inline void dvec_init(dinit_vector_t *vec, size_t elem_size)
{
    vec->data = nullptr;
    vec->elem_size = elem_size;
    vec->count = 0;
    vec->capacity = 0;
}

static inline bool dvec_reserve(dinit_vector_t *vec, size_t new_cap)
{
    if (new_cap <= vec->capacity) return true;
    /* elem_size == 0 is a broken vector, not a request for an empty one: the byte count below
     * would be 0 and realloc(data, 0) is free() in disguise -- it can release the buffer and
     * still hand back a non-null pointer that the caller then writes through. Growing such a
     * vector cannot produce a usable slot, so refuse it here (clang's "use of memory allocated
     * with size zero" at every dvec_push_back call site comes from exactly this path). */
    if (vec->elem_size == 0) return false;
    /* Same overflow rule as dinit_grow_capacity(): an oversized request must fail cleanly rather
     * than wrap into a small allocation. */
    if (new_cap > SIZE_MAX / vec->elem_size) return false;
    void *new_data = realloc(vec->data, new_cap * vec->elem_size);
    if (new_data == nullptr) return false;
    vec->data = new_data;
    vec->capacity = new_cap;
    return true;
}

static inline bool dvec_resize(dinit_vector_t *vec, size_t new_count)
{
    if (new_count > vec->capacity) {
        /* The doubling loop used to run on a bare "new_cap *= 2": once that wrapped to 0 the
         * comparison stayed true and the call never returned. dinit_grow_capacity_to() stops at
         * the first capacity that cannot be doubled and reports failure. */
        size_t new_cap;
        if (!dinit_grow_capacity_to(vec->capacity, 4, vec->elem_size, new_count, &new_cap)) {
            return false;
        }
        if (!dvec_reserve(vec, new_cap)) return false;
    }
    vec->count = new_count;
    return true;
}

static inline void *dvec_get(const dinit_vector_t *vec, size_t index)
{
    return (char *)vec->data + index * vec->elem_size;
}

static inline void *dvec_push_back(dinit_vector_t *vec)
{
    if (vec->count == vec->capacity) {
        size_t new_cap;
        if (!dinit_grow_capacity(vec->capacity, 4, vec->elem_size, &new_cap)) return nullptr;
        if (!dvec_reserve(vec, new_cap)) return nullptr;
    }
    void *slot = (char *)vec->data + vec->count * vec->elem_size;
    vec->count++;
    return slot;
}

static inline void dvec_pop_back(dinit_vector_t *vec)
{
    if (vec->count > 0) vec->count--;
}

static inline void dvec_free(dinit_vector_t *vec)
{
    free(vec->data);
    vec->data = nullptr;
    vec->count = 0;
    vec->capacity = 0;
}

/* ==========================================================================
 * Hashing utilities
 * ========================================================================== */

static inline size_t dinit_hash_sv(const dinit_string_view_t *str)
{
    size_t dc23_end_pos = str->len;
    size_t dc23_hash_val = 0;
    for (size_t i = 0; i < dc23_end_pos; i += sizeof(size_t)) {
        size_t dc23_hash_unit = 0;
        size_t chunk = dc23_end_pos - i;
        if (chunk > sizeof(size_t)) chunk = sizeof(size_t);
        memcpy(&dc23_hash_unit, str->s + i, chunk);
        dc23_hash_val *= 31;
        dc23_hash_val += dc23_hash_unit;
    }
    return dc23_hash_val;
}

static inline size_t dinit_hash_cstr(const char *s)
{
    dinit_string_view_t sv = dsv_from_cstr(s);
    return dinit_hash_sv(&sv);
}

static inline size_t dinit_hash_env_name(const char *s)
{
    const char *p = s;
    while (*p != '\0' && *p != '=') p++;
    dinit_string_view_t sv = dsv_from_parts(s, (size_t)(p - s));
    return dinit_hash_sv(&sv);
}

/* Compare two environment strings by name only. */
static inline bool dinit_env_name_equal(const char *a, const char *b)
{
    const char *ap = a;
    while (*ap != '\0' && *ap != '=') ap++;
    const char *bp = b;
    while (*bp != '\0' && *bp != '=') bp++;
    size_t alen = (size_t)(ap - a);
    size_t blen = (size_t)(bp - b);
    if (alen != blen) return false;
    return memcmp(a, b, alen) == 0;
}

/* Compare an environment string with a name-only string view. */
static inline bool dinit_env_name_equal_sv(const char *a, const dinit_string_view_t *b)
{
    const char *ap = a;
    while (*ap != '\0' && *ap != '=') ap++;
    size_t alen = (size_t)(ap - a);
    if (alen != b->len) return false;
    return memcmp(a, b->s, alen) == 0;
}

/* ==========================================================================
 * Simple hash set (string keys, open-addressing)
 * ========================================================================== */

typedef struct dinit_hashset_entry {
    char *key;
    bool occupied;
} dinit_hashset_entry_t;

typedef struct dinit_hashset {
    dinit_hashset_entry_t *dc23_buckets;
    size_t bucket_count;
    size_t size;
} dinit_hashset_t;

static inline void dinit_hashset_init(dinit_hashset_t *set)
{
    set->dc23_buckets = nullptr;
    set->bucket_count = 0;
    set->size = 0;
}

static inline void dinit_hashset_free(dinit_hashset_t *set)
{
    if (set->dc23_buckets != nullptr) {
        for (size_t i = 0; i < set->bucket_count; i++) {
            if (set->dc23_buckets[i].occupied) {
                free(set->dc23_buckets[i].key);
            }
        }
        free(set->dc23_buckets);
    }
    set->dc23_buckets = nullptr;
    set->bucket_count = 0;
    set->size = 0;
}

static inline size_t dinit_hashset_find_slot(dinit_hashset_t *set, const char *key, size_t hash)
{
    if (set->bucket_count == 0) return (size_t)-1;
    size_t idx = hash % set->bucket_count;
    while (set->dc23_buckets[idx].occupied) {
        if (dinit_env_name_equal(set->dc23_buckets[idx].key, key)) return idx;
        idx = (idx + 1) % set->bucket_count;
    }
    return idx;
}

static inline bool dinit_hashset_rehash(dinit_hashset_t *set);

/* Insert a heap-owned key. On success the set takes ownership and returns true. If the key
 * already exists, returns false and the caller keeps ownership of (and must free) the key.
 * (Freeing the key here would be a double free for callers that free on failure, and would
 * leave the set's existing key dangling during a rehash.) */
static inline bool dinit_hashset_insert(dinit_hashset_t *set, char *key)
{
    if (set->bucket_count == 0 || set->size * 4 >= set->bucket_count * 3) {
        if (!dinit_hashset_rehash(set)) return false;
    }
    size_t hash = dinit_hash_env_name(key);
    size_t idx = dinit_hashset_find_slot(set, key, hash);
    if (set->dc23_buckets[idx].occupied) {
        return false;
    }
    set->dc23_buckets[idx].key = key;
    set->dc23_buckets[idx].occupied = true;
    set->size++;
    return true;
}

static inline bool dinit_hashset_rehash(dinit_hashset_t *set)
{
    size_t old_count = set->bucket_count;
    dinit_hashset_entry_t *dc23_old_buckets = set->dc23_buckets;
    size_t new_count;
    if (!dinit_grow_capacity(old_count, 16, sizeof(dinit_hashset_entry_t), &new_count)) {
        return false;
    }
    dinit_hashset_entry_t *dc23_new_buckets = calloc(new_count, sizeof(dinit_hashset_entry_t));
    if (dc23_new_buckets == nullptr) return false;
    set->dc23_buckets = dc23_new_buckets;
    set->bucket_count = new_count;
    set->size = 0;
    for (size_t i = 0; i < old_count; i++) {
        if (dc23_old_buckets[i].occupied) {
            dinit_hashset_insert(set, dc23_old_buckets[i].key);
        }
    }
    free(dc23_old_buckets);
    return true;
}

/* Make room for `min_size` keys, so that the following inserts cannot fail. Modifying a
 * container has to be preceded by a step that can fail without changing anything: callers that
 * promise "on failure the old state is intact" reserve first, then commit. */
static inline bool dinit_hashset_reserve(dinit_hashset_t *set, size_t min_size)
{
    if (min_size == 0) return true;
    if (min_size > SIZE_MAX / 4) return false;
    /* dinit_hashset_insert() grows when size * 4 >= bucket_count * 3. After this loop the
     * (min_size - 1) keys already present plus one more keep the load factor below 3/4. */
    while (set->bucket_count == 0 || (min_size - 1) * 4 >= set->bucket_count * 3) {
        if (!dinit_hashset_rehash(set)) return false;
    }
    return true;
}

static inline bool dinit_hashset_contains(const dinit_hashset_t *set, const char *key)
{
    if (set->bucket_count == 0) return false;
    size_t hash = dinit_hash_env_name(key);
    size_t idx = hash % set->bucket_count;
    while (set->dc23_buckets[idx].occupied) {
        if (dinit_env_name_equal(set->dc23_buckets[idx].key, key)) return true;
        idx = (idx + 1) % set->bucket_count;
    }
    return false;
}

static inline bool dinit_hashset_contains_sv(const dinit_hashset_t *set, const dinit_string_view_t *key)
{
    if (set->bucket_count == 0) return false;
    size_t hash = dinit_hash_sv(key);
    size_t idx = hash % set->bucket_count;
    while (set->dc23_buckets[idx].occupied) {
        const char *ap = set->dc23_buckets[idx].key;
        while (*ap != '\0' && *ap != '=') ap++;
        size_t alen = (size_t)(ap - set->dc23_buckets[idx].key);
        if (alen == key->len && memcmp(set->dc23_buckets[idx].key, key->s, alen) == 0) return true;
        idx = (idx + 1) % set->bucket_count;
    }
    return false;
}

static inline bool dinit_hashset_erase(dinit_hashset_t *set, const char *key)
{
    if (set->bucket_count == 0) return false;
    size_t hash = dinit_hash_env_name(key);
    size_t idx = hash % set->bucket_count;
    while (set->dc23_buckets[idx].occupied) {
        if (dinit_env_name_equal(set->dc23_buckets[idx].key, key)) {
            free(set->dc23_buckets[idx].key);
            set->dc23_buckets[idx].occupied = false;
            set->dc23_buckets[idx].key = nullptr;
            set->size--;

            /* Open addressing with linear probing: emptying a slot in the middle of a probe
             * chain would make the entries that collided with it unreachable. Shift the rest of
             * the cluster back one slot each (Robin Hood deletion). */
            size_t n = set->bucket_count;
            size_t i = idx;
            size_t j = (i + 1) % n;
            while (set->dc23_buckets[j].occupied) {
                size_t k = dinit_hash_env_name(set->dc23_buckets[j].key) % n;
                bool move;
                if (i <= j) {
                    move = (k <= i || k > j);
                }
                else {
                    move = (k <= i && k > j);
                }
                if (move) {
                    set->dc23_buckets[i] = set->dc23_buckets[j];
                    set->dc23_buckets[j].occupied = false;
                    set->dc23_buckets[j].key = nullptr;
                    i = j;
                }
                j = (j + 1) % n;
            }
            return true;
        }
        idx = (idx + 1) % set->bucket_count;
    }
    return false;
}

static inline void dinit_hashset_clear(dinit_hashset_t *set)
{
    for (size_t i = 0; i < set->bucket_count; i++) {
        if (set->dc23_buckets[i].occupied) {
            free(set->dc23_buckets[i].key);
            set->dc23_buckets[i].occupied = false;
            set->dc23_buckets[i].key = nullptr;
        }
    }
    set->size = 0;
}

/* ==========================================================================
 * Capabilities wrapper (Linux-only)
 * ========================================================================== */

#if SUPPORT_CAPABILITIES
typedef struct cap_iab_wrapper {
    cap_iab_t iab;
} cap_iab_wrapper_t;

static inline void cap_iab_wrapper_init(cap_iab_wrapper_t *w)
{
    w->iab = nullptr;
}

static inline bool cap_iab_wrapper_parse(cap_iab_wrapper_t *w, const char *text)
{
    /* Upstream's cap_iab_wrapper constructor returns early on an empty string and leaves
     * the wrapped handle null, so an empty value is rejected as "invalid capabilities"
     * even though libcap itself accepts "". A whitespace-only value is not empty, goes to
     * libcap, and is rejected there. Both therefore fail. (This used to return true for
     * "", silently accepting `capabilities =` where the reference errors out.) */
    if (text == nullptr || text[0] == '\0') {
        w->iab = nullptr;
        errno = 0;   /* not a libcap failure: the caller must not read it as ENOMEM */
        return false;
    }
    /* libcap reports allocation failure through errno and an invalid text through a null
     * handle with errno left alone. The two need to stay distinguishable: a transient
     * allocation failure that is reported as a malformed description sends the reader to fix a
     * service file that is fine, and upstream treats it as std::bad_alloc (issue #145). */
    errno = 0;
    w->iab = cap_iab_from_text(text);
    return w->iab != nullptr;
}

static inline void cap_iab_wrapper_move(cap_iab_wrapper_t *dest, cap_iab_wrapper_t *src)
{
    dest->iab = src->iab;
    src->iab = nullptr;
}

static inline void cap_iab_wrapper_free(cap_iab_wrapper_t *w)
{
    if (w->iab != nullptr) {
        cap_free(w->iab);
        w->iab = nullptr;
    }
}

#endif

/* ==========================================================================
 * File descriptor holder
 * ========================================================================== */

typedef struct dc23_fd_guard {
    int fd;
} fd_holder_t;

static inline void fd_holder_init(fd_holder_t *fh)
{
    fh->fd = -1;
}

static inline void fd_holder_set(fd_holder_t *fh, int fd_v)
{
    if (fh->fd != -1) bp_close(fh->fd);
    fh->fd = fd_v;
}

static inline void fd_holder_free(fd_holder_t *fh)
{
    if (fh->fd != -1) {
        bp_close(fh->fd);
        fh->fd = -1;
    }
}

static inline int fd_holder_release(fd_holder_t *fh)
{
    int r = fh->fd;
    fh->fd = -1;
    return r;
}

/* ==========================================================================
 * Complete read
 * ========================================================================== */

static inline ssize_t dc23_complete_read(int fd, void *buf, size_t n)
{
    char *cbuf = (char *)buf;
    ssize_t r = 0;
    /* r is non-negative and <= n by construction (it only grows by a positive `res`), so the
     * cast is a widening one; comparing the signed value first keeps -Wsign-conversion honest
     * instead of silencing it. */
    while (r >= 0 && (size_t)r < n) {
        ssize_t res = bp_read(fd, cbuf + (size_t)r, n - (size_t)r);
        if (res == 0) {
            return r;
        }
        if (res < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (r == 0) {
                return -1;
            }
            return r;
        }
        r += res;
    }
    return (ssize_t)n;
}

/* ==========================================================================
 * timespec helper (Linux uses st_mtim)
 * ========================================================================== */

static inline const struct timespec *dc23_get_timespec(const struct stat *t)
{
    return &t->st_mtim;
}

/* ==========================================================================
 * Path helpers
 * ========================================================================== */

/* Combine two paths. The result is heap-allocated; caller must free. */
char *combine_paths_cstr(const char *p1, const char *p2);

/* Return the parent path as a string view. If there is no directory component, returns an empty
 * view. For a root path, returns a view of length 1 pointing to '/'. */
dinit_string_view_t dc23_parent_path(dinit_string_view_t p);

static inline const char *dc23_base_name(const char *path)
{
    const char *basen = path;
    const char *s = path;
    while (*s != '\0') {
        if (*s == '/') basen = s + 1;
        s++;
    }
    return basen;
}

/* Read a symbolic link into a heap-allocated, nul-terminated string.
 * Returns true on success, false on failure (errno set). */
bool dc23_readlink_at_str(int dirfd, const char *path, char **out_str, size_t *out_len);

/* Open a file and its real parent directory.
 * Returns {parent_dir_fd, file_fd} or {-1, errno} on failure. */
typedef struct open_with_dir_result {
    int parent_fd;
    int dc23_file_fd;
} open_with_dir_result_t;

open_with_dir_result_t dc23_open_with_dir(const char *dirname, const char *basename, int dc23_find_fd);

/* Check if a string starts with a prefix. */
static inline bool dc23_starts_with(const char *s, const char *dc23_prefix)
{
    const char *sp = s;
    while (*sp != '\0' && *dc23_prefix != '\0') {
        if (*sp != *dc23_prefix) return false;
        sp++; dc23_prefix++;
    }
    return *dc23_prefix == '\0';
}

/* ==========================================================================
 * Numeric conversion
 * ========================================================================== */

/* Maximum of two values. */
#define DINIT_MAX(a, b) ((a) > (b) ? (a) : (b))

static inline unsigned type_max_num_digits_unsigned(unsigned long long num, unsigned pow)
{
    return (num == 0) ? pow : type_max_num_digits_unsigned(num / 10, pow + 1);
}

/* Convert a signed or unsigned integer to decimal digits. Returns pointer to nul terminator. */
static inline char *dc23_to_dec_digits(char *begin, long long val)
{
    unsigned long long uval;
    char *cp = begin;
    if (val < 0) {
        *cp++ = '-';
        uval = -(unsigned long long)val;
    }
    else {
        uval = (unsigned long long)val;
    }
    if (uval == 0) {
        *cp++ = '0';
    }
    else {
        char *dc23_first_digit = cp;
        do {
            unsigned dc23_digit_val = (unsigned)(uval % 10ULL);
            *cp++ = (char)('0' + dc23_digit_val);
            uval /= 10ULL;
        }
        while (uval > 0);
        char *dc23_last_pos = cp - 1;
        while (dc23_first_digit < dc23_last_pos) {
            char tmp = *dc23_first_digit;
            *dc23_first_digit = *dc23_last_pos;
            *dc23_last_pos = tmp;
            dc23_first_digit++;
            dc23_last_pos--;
        }
    }
    *cp = '\0';
    return cp;
}

/* Convert an unsigned integer to decimal digits. */
static inline char *to_dec_digits_unsigned(char *begin, unsigned long long uval)
{
    char *cp = begin;
    if (uval == 0) {
        *cp++ = '0';
    }
    else {
        char *dc23_first_digit = cp;
        do {
            unsigned dc23_digit_val = (unsigned)(uval % 10ULL);
            *cp++ = (char)('0' + dc23_digit_val);
            uval /= 10ULL;
        }
        while (uval > 0);
        char *dc23_last_pos = cp - 1;
        while (dc23_first_digit < dc23_last_pos) {
            char tmp = *dc23_first_digit;
            *dc23_first_digit = *dc23_last_pos;
            *dc23_last_pos = tmp;
            dc23_first_digit++;
            dc23_last_pos--;
        }
    }
    *cp = '\0';
    return cp;
}

/* Buffer large enough for the decimal representation of an integer type. */
#define DEC_DIGITS_BUF(type) \
    struct { char buf[(sizeof(type) <= 1 ? 4 : (sizeof(type) <= 2 ? 6 : (sizeof(type) <= 4 ? 11 : 20))) + 1]; }

typedef DEC_DIGITS_BUF(int) dec_digits_buf_t;

/* ==========================================================================
 * Buffer print helpers
 * ========================================================================== */

static inline char *buf_print_int(char *buf, long long value)
{
    return dc23_to_dec_digits(buf, value);
}

static inline char *buf_print_str(char *buf, const char *str)
{
    return stpcpy(buf, str);
}

static inline char *buf_print_char(char *buf, char c)
{
    *buf++ = c;
    *buf = '\0';
    return buf;
}

/* ==========================================================================
 * Heap-allocated string (ha_string equivalent)
 * ========================================================================== */

typedef struct dc23_dynstr {
    char *dc23_str_data;
    size_t dc23_str_len;
} ha_string_t;

static inline void ha_string_init(ha_string_t *str)
{
    str->dc23_str_data = nullptr;
    str->dc23_str_len = 0;
}

static inline bool ha_string_assign_parts(ha_string_t *str, const char *cstr, size_t clen)
{
    char *new_data = (char *)malloc(clen + 1);
    if (new_data == nullptr) return false;
    free(str->dc23_str_data);
    memcpy(new_data, cstr, clen);
    new_data[clen] = '\0';
    str->dc23_str_data = new_data;
    str->dc23_str_len = clen;
    return true;
}

static inline bool ha_string_assign_cstr(ha_string_t *str, const char *cstr)
{
    return ha_string_assign_parts(str, cstr, strlen(cstr));
}

static inline void ha_string_free(ha_string_t *str)
{
    free(str->dc23_str_data);
    str->dc23_str_data = nullptr;
    str->dc23_str_len = 0;
}

/* RAII: release an owning string at scope exit. Defined once here; the loader,
 * dinitctl and the control client all own ha_string_t locals. */
c23_always_inline void c23_ha_string_cleanup(void *p)
{
    ha_string_free((ha_string_t *)p);
}
#define _cleanup_ha_string_ c23_cleanup(c23_ha_string_cleanup) c23_unused

/* A cleared string owns no buffer. Callers treat the result as a C string
 * (strdup, strcmp, printf), and an owning string is never null, so the
 * empty case is reported as "" rather than NULL. This is the same invariant the
 * line reader needed: "" and "no buffer" are different things, and only the
 * second one may be NULL internally.
 *
 * It is not cosmetic. `type =` or `depends-on =` (an empty value) used to leave
 * a NULL here, and the first strcmp()/strdup() on it killed the loader -- in
 * PID 1, a malformed service file took the init down. */
/* Read-only view: the string, or "" for one with no buffer.
 *
 * The result is const, and that is the whole point. It used to be `char *`, which made `free()`
 * on the "" literal look legal -- that is exactly how item 168 aborted glibc, and the type was
 * only kept dishonest with a `(char *)(uintptr_t)` cast so that -Wcast-qual stayed meaningful
 * for the casts that might really be wrong. Callers that write into the buffer must say so by
 * taking str_data directly. */
static inline const char *ha_string_cstr(const ha_string_t *str)
{
    return str->dc23_str_data != nullptr ? str->dc23_str_data : "";
}

/* Give up ownership of the buffer: the string is left empty and the caller owns the result
 * (free() it). This is the honest form of "build a string, hand the bytes out"; returning
 * ha_string_cstr() instead left the caller's ownership implicit, which is what the const return
 * type above now refuses to allow. */
static inline char *ha_string_release(ha_string_t *str)
{
    char *p = str->dc23_str_data;
    str->dc23_str_data = nullptr;
    str->dc23_str_len = 0;
    return p;
}

static inline bool ha_string_reserve(ha_string_t *str, size_t cap)
{
    if (cap <= str->dc23_str_len) return true;
    /* cap + 1 is the terminator slot; at SIZE_MAX it wraps to a zero-byte allocation and the
     * first byte written is already out of bounds. */
    size_t alloc_size;
    if (!dinit_checked_add(cap, 1, &alloc_size)) return false;
    char *new_data = realloc(str->dc23_str_data, alloc_size);
    if (new_data == nullptr) return false;
    str->dc23_str_data = new_data;
    return true;
}

static inline bool ha_string_append_parts(ha_string_t *str, const char *s, size_t n)
{
    if (n == 0) {
        /* Appending nothing must still leave the string in a valid (possibly
         * empty) state; do not touch the buffer, but make sure it is allocated
         * so that cstr accessors never hand out NULL. */
        if (str->dc23_str_data == nullptr) return ha_string_assign_parts(str, "", 0);
        return true;
    }
    size_t new_len;
    if (!dinit_checked_add(str->dc23_str_len, n, &new_len)) return false;
    /* n >= 1 here, so new_len > str_len and ha_string_reserve() must have gone through the
     * realloc branch: a successful reserve means the buffer exists. Asserting it keeps that
     * link explicit instead of relying on the caller to reason about it. */
    if (!ha_string_reserve(str, new_len) || str->dc23_str_data == nullptr) return false;
    memcpy(str->dc23_str_data + str->dc23_str_len, s, n);
    str->dc23_str_data[new_len] = '\0';
    str->dc23_str_len = new_len;
    return true;
}

static inline bool ha_string_append_cstr(ha_string_t *str, const char *s)
{
    return ha_string_append_parts(str, s, strlen(s));
}

static inline bool ha_string_append_char(ha_string_t *str, char c)
{
    return ha_string_append_parts(str, &c, 1);
}

static inline void ha_string_erase(ha_string_t *str, size_t pos, size_t n)
{
    if (pos >= str->dc23_str_len) return;
    if (pos + n > str->dc23_str_len) n = str->dc23_str_len - pos;
    memmove(str->dc23_str_data + pos, str->dc23_str_data + pos + n, str->dc23_str_len - pos - n);
    str->dc23_str_len -= n;
    str->dc23_str_data[str->dc23_str_len] = '\0';
}

static inline void ha_string_clear(ha_string_t *str)
{
    if (str->dc23_str_data != nullptr) str->dc23_str_data[0] = '\0';
    str->dc23_str_len = 0;
}

#endif
