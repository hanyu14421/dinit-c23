#ifndef DINIT_COMPAT_H
#define DINIT_COMPAT_H 1

/*
 * Language-level compatibility shim.
 *
 * The sources are written for C23 and are built with `-std=c23` whenever the toolchain
 * supports it (gcc 13+, clang 16+). On older compilers the Makefile falls back to
 * `-std=c18`, and this header supplies the C23 spellings that the sources use.
 *
 * This file is force-included by the Makefile (-include), so no source needs to
 * reference it. It must stay free of project headers to avoid include-order surprises.
 *
 * C23 features actually used by the sources:
 *   - `nullptr` (a keyword in C23; mapped to NULL here)
 *   - `bool` / `true` / `false` as keywords (macro-free <stdbool.h> in C23)
 *
 * The remaining shims cover spellings that may be introduced later; all of them are
 * no-ops under a real C23 compiler, so carrying them costs nothing.
 */

#include <stddef.h>
#include <stdbool.h>

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define DINIT_C23 1
#else
#  define DINIT_C23 0
#endif

#if !DINIT_C23
/* C23 keyword `nullptr`. NULL is `void *` in C, which converts implicitly to any object
 * pointer type, so it is a drop-in for the pointer uses in the sources. */
#  ifndef nullptr
#    define nullptr NULL
#  endif

/* nullptr_t exists only in C23; defined here so that declarations stay portable. */
typedef void *nullptr_t;

/* C23 `static_assert` is a keyword; C11..C17 get it as a macro from <assert.h>. */
#  ifndef static_assert
#    define static_assert _Static_assert
#  endif

/* C23 `alignas` / `alignof` keywords (C11 spellings: _Alignas / _Alignof). */
#  ifndef alignas
#    define alignas _Alignas
#  endif
#  ifndef alignof
#    define alignof _Alignof
#  endif

/* C23 `thread_local` keyword. */
#  ifndef thread_local
#    define thread_local _Thread_local
#  endif

/* C23 `constexpr` (object definitions only). Not used yet, but harmless. */
#  ifndef constexpr
#    define constexpr const
#  endif

/* C23 boolean literals are keywords; <stdbool.h> provides macros here. */
#  if !defined(bool)
#    define bool _Bool
#  endif
#  if !defined(true)
#    define true 1
#  endif
#  if !defined(false)
#    define false 0
#  endif

/* C23 attribute spellings. Double-bracket attributes need a C2x-capable compiler, so
 * map them to the GNU form that every gcc/clang in use understands. */
#  ifndef nodiscard
#    define nodiscard __attribute__((warn_unused_result))
#  endif
#  ifndef maybe_unused
#    define maybe_unused __attribute__((unused))
#  endif
#  ifndef fallthrough
#    define fallthrough __attribute__((fallthrough))
#  endif
#  ifndef deprecated_msg
#    define deprecated_msg(msg) __attribute__((deprecated(msg)))
#  endif
#endif /* !DINIT_C23 */

#endif /* DINIT_COMPAT_H */