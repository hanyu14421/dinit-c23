/* c23_ext.h - C23 plus the GCC/Clang extensions both compilers share.
 *
 * Everything here compiles under gcc 13 (-std=c2x) and clang 17 (-std=c23)
 * with -Wall -Wextra -pedantic. Where the language has the feature but the
 * older toolchain does not ship it yet, the fallback is the __builtin_ form
 * that both compilers have provided for years.
 *
 * SPDX-License-Identifier: 0BSD
 */
#ifndef C23_EXT_H_INCLUDED
#define C23_EXT_H_INCLUDED 1

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>

/* ---- Attributes ---------------------------------------------------------- */
/* The GNU spelling is what both compilers implement for both of these, in every
 * language mode: `[[gnu::always_inline]]` is only parsed as an attribute once the
 * compiler has C2x attribute syntax, and before that it is a warning ("attribute
 * ignored") in -std=c18 and an error under -Werror. */
#define c23_unused       __attribute__((unused))
#define c23_always_inline __attribute__((always_inline)) static inline

/* Branch hint. Both compilers support __builtin_expect identically. */
#define c23_unlikely(x)  __builtin_expect(!!(x), 0)

/* ---- RAII via __attribute__((cleanup)) -----------------------------------
 * A local gets an automatic destructor, so early returns cannot leak and no
 * `goto done` cleanup ladder is needed.
 *
 * The destructor receives the address of the variable, i.e. a T **.
 * ------------------------------------------------------------------------ */
#define c23_cleanup(fn) __attribute__((cleanup(fn)))

c23_always_inline void c23_free_cleanup(void *p)
{
    void **pp = (void **)p;
    free(*pp);
    *pp = nullptr;
}

/* The cleanup callback receives the address of the variable, so a file
 * descriptor needs a wrapper that knows the variable is an int. */
c23_always_inline void c23_fd_cleanup(void *p)
{
    int saved_errno = errno;
    int *fd = (int *)p;
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
    errno = saved_errno;   /* cleanup must not clobber the caller's errno */
}

#define _cleanup_free_ c23_cleanup(c23_free_cleanup) __attribute__((unused))
#define _cleanup_fd_   c23_cleanup(c23_fd_cleanup)   __attribute__((unused))

/* ---- Checked arithmetic --------------------------------------------------
 * <stdckdint.h> is C23, but gcc only ships it from 14 and clang from 18. Its
 * macros are wrappers over __builtin_{add,mul}_overflow with identical
 * semantics: the result is stored unconditionally, and a true return means the
 * value did not fit in the destination type.
 * ------------------------------------------------------------------------ */
#if defined(__has_include)
#  if __has_include(<stdckdint.h>)
#    include <stdckdint.h>
#  endif
#endif

#ifdef ckd_add
/* The header is present; nothing to define. */
#else
#  define ckd_add(out, a, b) __builtin_add_overflow((a), (b), (out))
#endif

#ifndef ckd_mul
#  define ckd_mul(out, a, b) __builtin_mul_overflow((a), (b), (out))
#endif

/* Grow a malloc'd dynamic array in place. `ptr` is the (typed) pointer, `cap`
 * its current element capacity, `initial` the capacity to use when cap == 0.
 * On success *ptr and *cap are updated and true is returned; on overflow or OOM
 * both are left untouched and false is returned.
 *
 * Growth policy: cap == 0 -> initial, otherwise cap * 2; the byte size is then
 * checked for overflow with ckd_mul. */
#define c23_array_grow(ptr, cap, initial) __extension__({ \
    typeof(cap) c23_cap_ = (cap); \
    size_t c23_newcap_ = c23_cap_ ? c23_cap_ : (initial); \
    bool c23_ok_ = c23_cap_ == 0 || !ckd_mul(&c23_newcap_, (size_t)c23_cap_, 2); \
    size_t c23_bytes_ = 0; \
    if (c23_ok_) c23_ok_ = !ckd_mul(&c23_bytes_, c23_newcap_, sizeof(*(ptr))); \
    void *c23_p_ = c23_ok_ ? realloc((ptr), c23_bytes_) : nullptr; \
    bool c23_ret_ = c23_p_ != nullptr; \
    if (c23_ret_) { (ptr) = c23_p_; (cap) = c23_newcap_; } \
    c23_ret_; \
})

/* Grow a malloc'd dynamic array to hold at least `needed` elements, doubling
 * from `initial` until it fits. On overflow or OOM *ptr and *cap are left
 * untouched and false is returned. */
#define c23_ensure_array_capacity(ptr, cap, initial, needed) __extension__({ \
    size_t c23_cap_ = (cap); \
    size_t c23_need_ = (needed); \
    bool c23_ok_ = true; \
    if (c23_cap_ < c23_need_) { \
        c23_cap_ = c23_cap_ ? c23_cap_ : (initial); \
        while (c23_cap_ < c23_need_) { \
            size_t c23_next_; \
            if (ckd_mul(&c23_next_, c23_cap_, 2)) { c23_ok_ = false; break; } \
            c23_cap_ = c23_next_; \
        } \
    } \
    size_t c23_bytes_ = 0; \
    if (c23_ok_) c23_ok_ = !ckd_mul(&c23_bytes_, c23_cap_, sizeof(*(ptr))); \
    void *c23_p_ = c23_ok_ ? realloc((ptr), c23_bytes_) : nullptr; \
    bool c23_ret_ = c23_p_ != nullptr; \
    if (c23_ret_) { (ptr) = c23_p_; (cap) = c23_cap_; } \
    c23_ret_; \
})

/* ---- typeof-based generic helpers ---------------------------------------- */
/* Swap two values of any type without a macro-evaluation hazard. */
#define c23_swap(a, b) do { \
    typeof(a) c23_tmp_ = (a); \
    (a) = (b); \
    (b) = c23_tmp_; \
} while (0)

#endif /* C23_EXT_H_INCLUDED */
