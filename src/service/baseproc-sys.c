/* baseproc-sys.c - System call wrappers used by process service implementation.
 *
 *  SPDX-License-Identifier: 0BSD
 *  Copyright (c) 2026 hanyu14421.
 */

#include "service/baseproc-sys.h"

#include <unistd.h>
#include <fcntl.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>

/* Default bp_sys table: real system calls. */
bp_sys_t bp_sys = {
    .pipe2 = pipe2,
    .fork = fork,
    .fcntl = fcntl,
    .open = open,
    .openat = openat,
    .close = close,
    .fstatat = fstatat,
    .kill = kill,
    .getpgid = getpgid,
    .tcsetpgrp = tcsetpgrp,
    .getpgrp = getpgrp,
    .read = read,
    .write = write,
    .writev = writev,
    .waitid = waitid,
    .readlinkat = readlinkat,
    .dup = dup,
    .getenv = getenv,
    .environ_ptr = &environ,
};
