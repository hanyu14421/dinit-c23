#ifndef DINIT_COMPAT_H
#define DINIT_COMPAT_H 1

/*
 * Language-level compatibility shim.
 *
 * The sources are written for C23. clang spells that mode `-std=c23`, gcc
 * spells it `-std=c2x`, and gcc before 14 does not report __STDC_VERSION__ as
 * 202311L even in that mode, so the C23 keyword `nullptr` does not exist there.
 * This header is force-included (-include) to supply it. Under a real C23
 * compiler the definition below is a no-op.
 *
 * Three things live here, all of them for toolchains older than C23:
 *
 *   nullptr   C23 keyword; NULL is `void *` in C and converts implicitly to any
 *             object pointer type, so it is a drop-in for the pointer uses.
 *   typeof    C23 keyword; both compilers accept the GNU spelling `__typeof__` in
 *             every language mode, which is what the generic helpers in
 *             core/c23_ext.h need.
 *   bool      C23 keyword; before that it comes from <stdbool.h>. Almost every
 *             translation unit used to reach the header through c23_ext.h, but
 *             not all of them did (tests/unit/fn-symbol.h is one), and a build
 *             that depends on that is -Dc_std=c18 only by accident.
 *
 * This is what lets `-Dc_std=c18` build at all: the language-level spellings above
 * plus the GNU attribute spelling in c23_ext.h are the whole list of things a
 * pre-C23 compiler does not have.
 *
 * It must stay free of project headers to avoid include-order surprises.
 */

#if !(defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L)
#  include <stdbool.h>
#  ifndef nullptr
#    define nullptr NULL
#  endif
#  ifndef typeof
#    define typeof __typeof__
#  endif
#endif

#endif /* DINIT_COMPAT_H */
