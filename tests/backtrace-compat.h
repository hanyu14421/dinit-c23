/* backtrace-compat.h - stack dumps where the libc has them, and a line of text where it does not.
 *
 * <execinfo.h> is a glibc/BSD extension. musl does not ship it at all (Chimera Linux builds
 * against musl), and glibc's own header is not a stable ABI either. Two of the three users below
 * are LD_PRELOAD shims that must not call stdio (every printf allocates, which would shift the
 * allocation count that names the injection point), so the fallback writes with write(2).
 *
 * This only ever degrades a *diagnostic*. A crash under injection still crashes, a failed
 * allocation is still reported; what is missing on such a libc is the symbolised stack, not the
 * finding. Nothing here is a check being turned off.
 *
 * SPDX-License-Identifier: 0BSD
 */

#ifndef DINIT_BACKTRACE_COMPAT_H
#define DINIT_BACKTRACE_COMPAT_H

#include <stddef.h>
#include <unistd.h>

#if defined(__has_include)
#  if __has_include(<execinfo.h>)
#    define DINIT_HAVE_EXECINFO 1
#  endif
#endif
#ifndef DINIT_HAVE_EXECINFO
#  define DINIT_HAVE_EXECINFO 0
#endif

#if DINIT_HAVE_EXECINFO
#  include <execinfo.h>
#endif

/* Fill bt with up to max frames, innermost first. Returns the number stored (0 when the libc has
 * no backtrace). */
static inline int dinit_backtrace(void **bt, int max)
{
#if DINIT_HAVE_EXECINFO
    return backtrace(bt, max);
#else
    (void)bt;
    (void)max;
    return 0;
#endif
}

/* Print those frames to fd. Without execinfo this prints one explanatory line so that whoever
 * reads the log knows the stack is absent because of the libc, not because nothing happened. */
static inline void dinit_backtrace_print(void **bt, int n, int fd)
{
#if DINIT_HAVE_EXECINFO
    backtrace_symbols_fd(bt, n, fd);
#else
    (void)bt;
    (void)n;
    static const char msg[] = "  (no stack: this libc has no <execinfo.h>)\n";
    ssize_t ignored = write(fd, msg, sizeof msg - 1);
    (void)ignored;
#endif
}

#endif
