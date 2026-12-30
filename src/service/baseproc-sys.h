#ifndef BPSYS_INCLUDED
#define BPSYS_INCLUDED 1

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* The bp_sys function table wraps the system calls used by process services.
 *
 * When running tests, another header is substituted in place of this one. The substitute provides
 * mocks/stubs for the functions, to avoid calling the real functions and thus allow for unit-level
 * testing.
 *
 * The system calls sit behind a struct of function pointers, bp_sys, plus inline wrappers
 * that call the real system functions by default. Tests can substitute the function pointers.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <core/c23_ext.h>

/* bp_sys function table. Default entries point to the real system calls. */
typedef struct bp_sys {
    int (*pipe2)(int pipefd[2], int flags);
    pid_t (*fork)(void);
    int (*fcntl)(int fd, int cmd, ...);
    int (*open)(const char *pathname, int flags, ...);
    int (*openat)(int dirfd, const char *pathname, int flags, ...);
    int (*close)(int fd);
    int (*fstatat)(int dirfd, const char *pathname, struct stat *statbuf, int flags);
    int (*kill)(pid_t pid, int sig);
    pid_t (*getpgid)(pid_t pid);
    int (*tcsetpgrp)(int fd, pid_t pgrp);
    pid_t (*getpgrp)(void);
    ssize_t (*read)(int fd, void *buf, size_t count);
    ssize_t (*write)(int fd, const void *buf, size_t count);
    ssize_t (*writev)(int fd, const struct iovec *iov, int iovcnt);
    int (*waitid)(idtype_t idtype, id_t id, siginfo_t *infop, int options);
    ssize_t (*readlinkat)(int dirfd, const char *pathname, char *buf, size_t bufsiz);
    int (*dup)(int oldfd);
    char *(*getenv)(const char *name);
} bp_sys_t;

extern bp_sys_t bp_sys;

/* Inline wrappers that delegate to the current bp_sys table. */
static inline int bp_sys_pipe2(int pipefd[2], int flags)
{
    return bp_sys.pipe2(pipefd, flags);
}

static inline pid_t bp_fork(void)
{
    return bp_sys.fork();
}

/* Two wrappers instead of one varargs function: a varargs list cannot be forwarded to a
 * varargs function pointer portably, and reading an argument the caller did not pass is
 * undefined. The old single-wrapper version silently dropped the third argument, which is
 * how `F_SETFD` ended up not setting FD_CLOEXEC on the control socket and the notification
 * pipe -- those descriptors were inherited across exec. */
static inline int bp_fcntl(int fd, int cmd)
{
    return bp_sys.fcntl(fd, cmd);
}

static inline int bp_fcntl_arg(int fd, int cmd, int arg)
{
    return bp_sys.fcntl(fd, cmd, arg);
}

/* Set FD_CLOEXEC. Returns false if either call fails: a descriptor that may survive exec is a
 * correctness problem for the caller, not a detail it can ignore. */
static inline bool bp_set_cloexec(int fd)
{
    int flags = bp_fcntl(fd, F_GETFD);
    if (flags == -1) return false;
    return bp_fcntl_arg(fd, F_SETFD, flags | FD_CLOEXEC) != -1;
}

/* Two arguments only: creating a file needs a mode, and the wrapper that used to accept a
 * mode "optionally" dropped it (see bp_open_mode). Keeping the split means a call that needs
 * a mode cannot compile against this one without a deliberate edit -- and in a debug build
 * this assertion catches it at the call site instead of at the syscall. */
/* O_TMPFILE is a flags *combination* on Linux (__O_TMPFILE | O_DIRECTORY), so the test is
 * "all its bits present", not a single-bit mask. */
#ifdef O_TMPFILE
# define BP_WANTS_MODE(f) (((f) & O_CREAT) != 0 || ((f) & O_TMPFILE) == O_TMPFILE)
#else
# define BP_WANTS_MODE(f) (((f) & O_CREAT) != 0)
#endif

static inline int bp_open(const char *pathname, int flags)
{
    assert(!BP_WANTS_MODE(flags));
    return bp_sys.open(pathname, flags);
}

/* Only for O_CREAT (or O_TMPFILE): the mode must reach the real open(). */
static inline int bp_open_mode(const char *pathname, int flags, mode_t mode)
{
    return bp_sys.open(pathname, flags, mode);
}

static inline int bp_openat(int dirfd, const char *pathname, int flags)
{
    assert(!BP_WANTS_MODE(flags));
    return bp_sys.openat(dirfd, pathname, flags);
}

static inline int bp_openat_mode(int dirfd, const char *pathname, int flags, mode_t mode)
{
    return bp_sys.openat(dirfd, pathname, flags, mode);
}

static inline int bp_close(int fd)
{
    return bp_sys.close(fd);
}

/* RAII close through bp_sys.close (not raw close()), so mocked syscall tables
 * used by the unit tests see the same close as the production code. */
c23_always_inline void c23_bp_fd_cleanup(void *p)
{
    int saved_errno = errno;
    int *fd = (int *)p;
    if (*fd >= 0) { bp_close(*fd); *fd = -1; }
    errno = saved_errno;   /* cleanup must not clobber the caller's errno */
}
#define _cleanup_bp_fd_ c23_cleanup(c23_bp_fd_cleanup) __attribute__((unused))

static inline int bp_fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags)
{
    return bp_sys.fstatat(dirfd, pathname, statbuf, flags);
}

static inline int bp_kill(pid_t pid, int sig)
{
    return bp_sys.kill(pid, sig);
}

static inline pid_t bp_getpgid(pid_t pid)
{
    return bp_sys.getpgid(pid);
}

static inline int bp_tcsetpgrp(int fd, pid_t pgrp)
{
    return bp_sys.tcsetpgrp(fd, pgrp);
}

static inline pid_t bp_getpgrp(void)
{
    return bp_sys.getpgrp();
}

static inline ssize_t bp_read(int fd, void *buf, size_t count)
{
    return bp_sys.read(fd, buf, count);
}

static inline ssize_t bp_write(int fd, const void *buf, size_t count)
{
    return bp_sys.write(fd, buf, count);
}

static inline ssize_t bp_writev(int fd, const struct iovec *iov, int iovcnt)
{
    return bp_sys.writev(fd, iov, iovcnt);
}

static inline int bp_waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options)
{
    return bp_sys.waitid(idtype, id, infop, options);
}

static inline ssize_t bp_readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz)
{
    return bp_sys.readlinkat(dirfd, pathname, buf, bufsiz);
}

static inline int bp_dup(int oldfd)
{
    return bp_sys.dup(oldfd);
}

/* Clear FD_CLOEXEC. Only the child-side descriptor relocation needs this: dup2(fd, fd) succeeds
 * without changing anything, so a close-on-exec descriptor that already sits at its target number
 * would be closed by exec. Everything dinit hands to a service (log/input pipes via
 * pipe2(O_CLOEXEC), the activation socket via SOCK_CLOEXEC) is close-on-exec. */
static inline int bp_clear_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags == -1) return -1;
    if ((flags & FD_CLOEXEC) == 0) return 0;
    return fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
}

/* Move fd onto dest in the forked child, closing the source. A plain dup2() would clear
 * FD_CLOEXEC on the copy; the equal-number case has to do that itself. */
static inline int bp_move_fd(int fd, int dest)
{
    if (fd == -1) return -1;
    if (fd == dest) return bp_clear_cloexec(fd);

    int r = dup2(fd, dest);
    int saved_errno = errno;
    /* Close the source on both success and failure: a failed dup2 must not leave an orphan fd
     * behind, and close() must not clobber dup2's errno. */
    close(fd);
    errno = saved_errno;
    return r == -1 ? -1 : 0;
}

static inline char *bp_getenv(const char *name)
{
    return bp_sys.getenv(name);
}

/* 'environ' is taken at run time, not stored in the bp_sys table: a static initialiser
 * puts a relocation against the versioned glibc symbol (environ@@GLIBC_2.17) into
 * .data.rel, and the aarch64 linker cannot resolve it as R_AARCH64_ABS64
 * ("unresolvable R_AARCH64_ABS64 relocation against symbol `environ@@GLIBC_2.17'"). */
static inline char ***bp_environ_ptr(void)
{
    return &environ;
}

#endif  /* BPSYS_INCLUDED */
