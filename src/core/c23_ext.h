/* c23_ext.h - idiomatic C23 + GCC/Clang common-extensions toolbox.
 *
 * Only features verified to compile under BOTH gcc 16 and clang 23 with
 * `-std=c23 -pedantic-errors -Wall -Wextra -Werror` are used here.
 *
 * Design goal: replace the mechanical C++-to-C transcription patterns
 * (manual free on every OOM path, hand-rolled checked arithmetic, empty
 * macros for unused helpers) with C23 + compiler-extensions idioms that are
 * shorter, safer by construction, and still strictly portable across the two
 * compilers in the intersection.
 *
 * SPDX-License-Identifier: 0BSD
 */
#ifndef C23_EXT_H_INCLUDED
#define C23_EXT_H_INCLUDED 1

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdckdint.h>
#include <errno.h>

/* ---- Compiler capability gates ------------------------------------------- */
#if defined(__GNUC__) || defined(__clang__)
#  define C23_GNU_COMPAT 1
#else
#  define C23_GNU_COMPAT 0
#endif

/* ---- Attributes (C23 standard + [[gnu::...]] where both accept it) -------- */
#define c23_nodiscard    [[gnu::warn_unused_result]]
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define c23_unused    [[maybe_unused]]
#else
#  define c23_unused    __attribute__((unused))
#endif
#define c23_fallthrough  [[fallthrough]]
#define c23_always_inline [[gnu::always_inline]] static inline
#define c23_noinline     [[gnu::noinline]]
#define c23_pure         [[gnu::pure]]
#define c23_const        [[gnu::const]]
#define c23_noreturn     [[gnu::noreturn]]
#define c23_printf(fmt, arg) [[gnu::format(printf, fmt, arg)]]

/* Branch hint via __builtin_expect (both compilers, pedantic-clean). */
#define c23_likely(x)   __builtin_expect(!!(x), 1)
#define c23_unlikely(x) __builtin_expect(!!(x), 0)

/* ---- RAII via __attribute__((cleanup)) -----------------------------------
 * The single biggest win over the mechanical translation: every local
 * allocation / fd gets an automatic destructor, so OOM and early-return paths
 * cannot leak and no `goto done` cleanup ladder is needed.
 *
 * The destructor must take a pointer-to-pointer (T **) and free *p.
 * ------------------------------------------------------------------------ */
#define c23_cleanup(fn) __attribute__((cleanup(fn)))

/* Generic free/close destructors; the (void*) cast keeps them warning-free. */
c23_always_inline void c23_free_cleanup(void *p)
{
    void **pp = (void **)p;
    free(*pp);
    *pp = nullptr;
}

/* The cleanup callback receives the address of the variable, so for a file
 * descriptor we need a wrapper that knows the variable is an int. */
c23_always_inline void c23_fd_cleanup(void *p)
{
    int saved_errno = errno;
    int *fd = (int *)p;
    if (*fd >= 0) {
        extern int close(int);
        close(*fd);
        *fd = -1;
    }
    errno = saved_errno;   /* cleanup must not clobber the caller's errno */
}

#define _cleanup_free_ c23_cleanup(c23_free_cleanup) __attribute__((unused))
#define _cleanup_fd_   c23_cleanup(c23_fd_cleanup)   __attribute__((unused))

/* ---- Checked arithmetic via C23 <stdckdint.h> ----------------------------
 * Replaces the hand-rolled dinit_checked_add / dinit_grow_capacity overflow
 * dance. ckd_add / ckd_mul set the result on success and return true on
 * overflow, so the idiom is `if (ckd_add(&n, a, b)) return false;`.
 * ------------------------------------------------------------------------ */
#define c23_add(out, a, b) ckd_add((out), (a), (b))
#define c23_mul(out, a, b) ckd_mul((out), (a), (b))

/* Grow a capacity with overflow checks, returning the new capacity in *out.
 * `elem` is the element size; initial is the starting capacity. */
c23_always_inline bool c23_grow(size_t cap, size_t initial, size_t elem, size_t *out)
{
    size_t c = cap ? cap : initial;
    if (c23_mul(&c, c, 2)) return false;
    if (c23_mul(&c, c, elem)) return false;
    *out = c / elem;
    return true;
}

/* Grow a malloc'd dynamic array in place. `ptr` is the (typed) pointer, `cap`
 * its current element capacity, `initial` the capacity to use when cap == 0.
 * On success *ptr and *cap are updated and true is returned; on overflow or OOM
 * both are left untouched and false is returned.
 *
 * Growth policy matches dinit_grow_capacity exactly: cap==0 -> initial,
 * otherwise cap*2; then the byte size is checked for overflow via ckd_mul.
 * This collapses the mechanical "dinit_grow_capacity + realloc + assign"
 * triple that appears at every dynamic-array site in the translation. */
#define c23_array_grow(ptr, cap, initial) __extension__({ \
    typeof(cap) c23_cap_ = (cap); \
    size_t c23_newcap_ = c23_cap_ ? c23_cap_ : (initial); \
    bool c23_ok_ = c23_cap_ == 0 || !c23_mul(&c23_newcap_, c23_cap_, 2); \
    size_t c23_bytes_ = 0; \
    if (c23_ok_) c23_ok_ = !c23_mul(&c23_bytes_, c23_newcap_, sizeof(*(ptr))); \
    void *c23_p_ = c23_ok_ ? realloc((ptr), c23_bytes_) : nullptr; \
    bool c23_ret_ = c23_p_ != nullptr; \
    if (c23_ret_) { (ptr) = c23_p_; (cap) = c23_newcap_; } \
    c23_ret_; \
})

/* Grow a malloc'd dynamic array to hold at least `needed` elements.
 * Uses c23_ensure_cap (doubling with ckd_mul overflow checks) for the capacity
 * policy and realloc for the storage; on overflow or OOM *ptr and *cap are left
 * untouched and false is returned. Collapses the "dinit_grow_capacity_to +
 * realloc + assign" triple used by every "reserve room for N" site. */
#define c23_ensure_array_capacity(ptr, cap, initial, needed) __extension__({ \
    size_t c23_cap_ = (cap); \
    size_t c23_bytes_ = 0; \
    bool c23_ok_ = c23_ensure_cap((needed), &c23_cap_, (initial), sizeof(*(ptr))); \
    if (c23_ok_) c23_ok_ = !c23_mul(&c23_bytes_, c23_cap_, sizeof(*(ptr))); \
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

/* Type-safe min/max using C23 typeof + statement expression. */
#define c23_min(a, b) __extension__({ \
    typeof(a) c23_a_ = (a); typeof(b) c23_b_ = (b); \
    c23_a_ < c23_b_ ? c23_a_ : c23_b_; \
})
#define c23_max(a, b) __extension__({ \
    typeof(a) c23_a_ = (a); typeof(b) c23_b_ = (b); \
    c23_a_ > c23_b_ ? c23_a_ : c23_b_; \
})

/* Bound a dynamic array's capacity with checked growth; *cap updated on
 * success. Returns false on overflow; never allocates. */
c23_always_inline bool c23_ensure_cap(size_t need, size_t *cap, size_t initial, size_t elem)
{
    if (need <= *cap) return true;
    size_t c = *cap ? *cap : initial;
    while (c < need) {
        size_t next;
        if (c23_mul(&next, c, 2)) return false;
        c = next;
    }
    size_t bytes;
    if (c23_mul(&bytes, c, elem)) return false;
    *cap = c;
    return true;
}

#endif /* C23_EXT_H_INCLUDED */
