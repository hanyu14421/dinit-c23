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
 * Nothing else belongs here: every other C23 spelling the sources use is
 * accepted by both gcc 13 and clang 17 in their C23 modes.
 *
 * It must stay free of project headers to avoid include-order surprises.
 */

#if !(defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L)
/* C23 keyword `nullptr`. NULL is `void *` in C, which converts implicitly to any
 * object pointer type, so it is a drop-in for the pointer uses in the sources. */
#  ifndef nullptr
#    define nullptr NULL
#  endif
#endif

#endif /* DINIT_COMPAT_H */
