/* General utility implementations for dinit.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/types.h>

#include "core/dinit-util.h"
#include "service/baseproc-sys.h"

/* --------------------------------------------------------------------------
 * bp_sys function table
 * -------------------------------------------------------------------------- */

extern bp_sys_t bp_sys;  /* defined in baseproc-sys.c */

/* --------------------------------------------------------------------------
 * Path helpers
 * -------------------------------------------------------------------------- */

char *combine_paths_cstr(const char *p1, const char *p2)
{
    if (p2 == nullptr || p2[0] == '\0') {
        if (p1 == nullptr) return nullptr;
        return strdup(p1);
    }
    if (p1 == nullptr || p1[0] == '\0') {
        return strdup(p2);
    }
    if (p2[0] == '/') {
        return strdup(p2);
    }

    size_t p1_len = strlen(p1);
    bool need_slash = (p1_len > 0 && p1[p1_len - 1] != '/');
    size_t p2_len = strlen(p2);
    size_t total;
    if (!dinit_checked_add(p1_len, need_slash ? 1 : 0, &total)
            || !dinit_checked_add(total, p2_len, &total)
            || !dinit_checked_add(total, 1, &total)) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    char *r = (char *)malloc(total);
    if (r == nullptr) {
        errno = ENOMEM;
        return nullptr;
    }
    memcpy(r, p1, p1_len);
    if (need_slash) r[p1_len] = '/';
    memcpy(r + p1_len + (need_slash ? 1 : 0), p2, p2_len + 1);
    return r;
}

dinit_string_view_t parent_path(dinit_string_view_t p)
{
    size_t spos = dsv_rfind(&p, '/');
    if (spos == (size_t)-1) {
        return dsv_from_parts(nullptr, 0);
    }

    /* Remove duplicate slashes. */
    while (spos > 0 && p.s[spos - 1] == '/') {
        spos--;
    }

    if (spos == 0) {
        return dsv_from_parts(p.s, 1);
    }
    return dsv_from_parts(p.s, spos);
}

bool readlink_at_str(int dirfd, const char *path, char **out_str, size_t *out_len)
{
    struct stat sb;
    if (bp_fstatat(dirfd, path, &sb, AT_SYMLINK_NOFOLLOW) == -1) {
        return false;
    }

    size_t buf_size = (size_t)sb.st_size + 1;
    char *buf = (char *)malloc(buf_size);
    if (buf == nullptr) {
        errno = ENOMEM;
        return false;
    }

    for (;;) {
        ssize_t r = bp_readlinkat(dirfd, path, buf, buf_size);
        if (r < 0) {
            free(buf);
            return false;
        }
        if ((size_t)r >= buf_size) {
            size_t new_size;
            /* Doubling a size_t buffer size: at the top of the range this wraps to 0 and the
             * next readlinkat() call would be handed a zero-length buffer. */
            if (!dinit_grow_capacity(buf_size, buf_size, 1, &new_size)) {
                free(buf);
                errno = ENAMETOOLONG;
                return false;
            }
            buf_size = new_size;
            char *new_buf = (char *)realloc(buf, buf_size);
            if (new_buf == nullptr) {
                free(buf);
                errno = ENOMEM;
                return false;
            }
            buf = new_buf;
            continue;
        }
        buf[r] = '\0';
        if (out_len != nullptr) *out_len = (size_t)r;
        *out_str = buf;
        return true;
    }
}

open_with_dir_result_t open_with_dir(const char *dirname, const char *basename, int resolve_fd)
{
    open_with_dir_result_t result = { -1, -1 };

    char *path_buf = nullptr;
    size_t path_buf_size = 0;

    bool close_resolve_fd = false;
    bool close_parent_dir_fd;
    long link_resolve_times = sysconf(_SC_SYMLOOP_MAX);
    if (link_resolve_times < 0) link_resolve_times = 40;

#if defined(O_SEARCH)
    int dir_search_flag = O_SEARCH;
#elif defined(O_PATH)
    int dir_search_flag = O_PATH;
#else
    int dir_search_flag = O_DIRECTORY | O_RDONLY;
#endif

    const char *cur_dirname = dirname;
    const char *cur_basename = basename;

begin:
    /* A label may only precede a statement in C18; a declaration is not one, so the empty
     * statement keeps -Wpedantic quiet without moving the variable's scope. (C23 allows the
     * declaration directly after the label, but this file has to build on older compilers.) */
    ;
    int parent_dir_fd;
    if (cur_dirname == nullptr || cur_dirname[0] == '\0') {
        parent_dir_fd = resolve_fd;
        close_parent_dir_fd = close_resolve_fd;
    }
    else {
        parent_dir_fd = bp_openat(resolve_fd, cur_dirname, dir_search_flag | O_DIRECTORY);
        if (close_resolve_fd) bp_close(resolve_fd);
        if (parent_dir_fd == -1) {
            result.file_fd = -errno;
            free(path_buf);
            return result;
        }
        close_parent_dir_fd = true;
    }

    int file_fd = bp_openat(parent_dir_fd, cur_basename, O_RDONLY | O_NOFOLLOW);
    if (file_fd == -1) {
        if (errno == ELOOP) {
            if (link_resolve_times == 0) {
                if (close_parent_dir_fd) bp_close(parent_dir_fd);
                result.file_fd = -ELOOP;
                free(path_buf);
                return result;
            }
            link_resolve_times--;

            char *link_path = nullptr;
            size_t link_len = 0;
            if (!readlink_at_str(parent_dir_fd, cur_basename, &link_path, &link_len)) {
                int saved_errno = errno;
                if (close_parent_dir_fd) bp_close(parent_dir_fd);
                result.file_fd = -saved_errno;
                free(path_buf);
                return result;
            }

            size_t needed;
            if (!dinit_checked_add(link_len, 1, &needed)) {
                free(link_path);
                if (close_parent_dir_fd) bp_close(parent_dir_fd);
                result.file_fd = -ENAMETOOLONG;
                free(path_buf);
                return result;
            }
            /* path_buf is NULL on the first symlink, with path_buf_size == 0 and needed >= 2,
             * so this always allocates then; stating it explicitly keeps the invariant local
             * (and the analyser can see it: `needed > 0` is not something it derives). */
            if (path_buf == nullptr || needed > path_buf_size) {
                path_buf_size = needed;
                char *new_path_buf = (char *)realloc(path_buf, path_buf_size);
                if (new_path_buf == nullptr) {
                    free(link_path);
                    if (close_parent_dir_fd) bp_close(parent_dir_fd);
                    result.file_fd = -ENOMEM;
                    free(path_buf);
                    return result;
                }
                path_buf = new_path_buf;
            }
            memcpy(path_buf, link_path, link_len + 1);
            free(link_path);

            cur_dirname = path_buf;
            cur_basename = base_name(cur_dirname);
            if (cur_basename == cur_dirname) {
                cur_dirname = "";
            }
            else if (cur_basename[0] == '\0') {
                if (close_parent_dir_fd) bp_close(parent_dir_fd);
                result.file_fd = -ENOENT;
                free(path_buf);
                return result;
            }
            else {
                dinit_string_view_t path_ish = dsv_from_parts(cur_dirname,
                        (size_t)(cur_basename - cur_dirname));
                dinit_string_view_t pp = parent_path(path_ish);
                if (pp.len == 1) {
                    cur_dirname = "/";
                }
                else if (pp.len == 0) {
                    cur_dirname = "";
                }
                else {
                    /* Terminate parent directory path in place. The view points into path_buf,
                     * which this function owns, so the write goes through path_buf: casting the
                     * const view back to char * would silently disable -Wcast-qual for every
                     * other cast in this file. */
                    size_t pp_off = (size_t)(pp.s - path_ish.s);
                    cur_dirname = pp.s;
                    path_buf[pp_off + pp.len] = '\0';
                }
            }

            resolve_fd = parent_dir_fd;
            close_resolve_fd = true;
            goto begin;
        }

        int saved_errno = errno;
        if (close_parent_dir_fd) bp_close(parent_dir_fd);
        result.file_fd = -saved_errno;
        free(path_buf);
        return result;
    }

    if (!close_parent_dir_fd) {
        if (parent_dir_fd == AT_FDCWD) {
            parent_dir_fd = bp_open(".", dir_search_flag | O_DIRECTORY);
        }
        else {
            parent_dir_fd = bp_dup(parent_dir_fd);
        }
        if (parent_dir_fd == -1) {
            int saved_errno = errno;
            bp_close(file_fd);
            result.file_fd = -saved_errno;
            free(path_buf);
            return result;
        }
    }

    result.parent_fd = parent_dir_fd;
    result.file_fd = file_fd;
    free(path_buf);
    return result;
}
