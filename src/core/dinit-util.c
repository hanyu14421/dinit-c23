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

#include "core/c23_ext.h"
#include "core/dinit-util.h"
#include "service/baseproc-sys.h"

/* --------------------------------------------------------------------------
 * bp_sys function table
 * -------------------------------------------------------------------------- */

extern dc23_bp_sys_t dc23_bp_sys;  /* defined in baseproc-sys.c */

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
    if (ckd_add(&total, p1_len, need_slash ? 1 : 0)
            || ckd_add(&total, total, p2_len)
            || ckd_add(&total, total, 1)) {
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

dinit_string_view_t dc23_parent_path(dinit_string_view_t p)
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

bool dc23_readlink_at_str(int dirfd, const char *path, char **out_str, size_t *out_len)
{
    struct stat sb;
    if (bp_fstatat(dirfd, path, &sb, AT_SYMLINK_NOFOLLOW) == -1) {
        return false;
    }

    size_t dc23_buf_size = (size_t)sb.st_size + 1;
    _cleanup_free_ char *buf = (char *)malloc(dc23_buf_size);
    if (buf == nullptr) {
        errno = ENOMEM;
        return false;
    }

    for (;;) {
        ssize_t r = bp_readlinkat(dirfd, path, buf, dc23_buf_size);
        if (r < 0) {
            return false;
        }
        if ((size_t)r >= dc23_buf_size) {
            size_t dc23_new_size;
            /* Doubling a size_t buffer size: at the top of the range the growth check
             * catches the overflow instead of wrapping to 0 and handing readlinkat() an
             * empty buffer. */
            if (!dinit_grow_capacity(dc23_buf_size, dc23_buf_size, 1, &dc23_new_size)) {
                errno = ENAMETOOLONG;
                return false;
            }
            char *new_buf = (char *)realloc(buf, dc23_new_size);
            if (new_buf == nullptr) {
                errno = ENOMEM;
                return false;
            }
            buf = new_buf;
            dc23_buf_size = dc23_new_size;
            continue;
        }
        buf[r] = '\0';
        if (out_len != nullptr) *out_len = (size_t)r;
        *out_str = buf;
        buf = nullptr;   /* ownership transferred */
        return true;
    }
}

open_with_dir_result_t dc23_open_with_dir(const char *dirname, const char *basename, int dc23_find_fd)
{
    open_with_dir_result_t result = { -1, -1 };

    _cleanup_free_ char *path_buf = nullptr;
    size_t path_buf_size = 0;

    bool dc23_close_find_fd = false;
    bool dc23_close_parent_dir_fd;
    long dc23_link_find_times = sysconf(_SC_SYMLOOP_MAX);
    if (dc23_link_find_times < 0) dc23_link_find_times = 40;

#if defined(O_SEARCH)
    int dc23_dir_search_flag = O_SEARCH;
#elif defined(O_PATH)
    int dc23_dir_search_flag = O_PATH;
#else
    int dc23_dir_search_flag = O_DIRECTORY | O_RDONLY;
#endif

    const char *cur_dirname = dirname;
    const char *cur_basename = basename;

begin:
    /* A label may only precede a statement in C18; a declaration is not one, so the empty
     * statement keeps -Wpedantic quiet without moving the variable's scope. (C23 allows the
     * declaration directly after the label, but this file has to build on older compilers.) */
    ;
    int dc23_parent_dir_fd;
    if (cur_dirname == nullptr || cur_dirname[0] == '\0') {
        dc23_parent_dir_fd = dc23_find_fd;
        dc23_close_parent_dir_fd = dc23_close_find_fd;
    }
    else {
        dc23_parent_dir_fd = bp_openat(dc23_find_fd, cur_dirname, dc23_dir_search_flag | O_DIRECTORY);
        if (dc23_close_find_fd) bp_close(dc23_find_fd);
        if (dc23_parent_dir_fd == -1) {
            result.dc23_file_fd = -errno;
            return result;
        }
        dc23_close_parent_dir_fd = true;
    }

    int dc23_file_fd = bp_openat(dc23_parent_dir_fd, cur_basename, O_RDONLY | O_NOFOLLOW);
    if (dc23_file_fd == -1) {
        if (errno == ELOOP) {
            if (dc23_link_find_times == 0) {
                if (dc23_close_parent_dir_fd) bp_close(dc23_parent_dir_fd);
                result.dc23_file_fd = -ELOOP;
                return result;
            }
            dc23_link_find_times--;

            _cleanup_free_ char *link_path = nullptr;
            size_t link_len = 0;
            if (!dc23_readlink_at_str(dc23_parent_dir_fd, cur_basename, &link_path, &link_len)) {
                int saved_errno = errno;
                if (dc23_close_parent_dir_fd) bp_close(dc23_parent_dir_fd);
                result.dc23_file_fd = -saved_errno;
                return result;
            }

            size_t dc23_needed;
            if (ckd_add(&dc23_needed, link_len, 1)) {
                if (dc23_close_parent_dir_fd) bp_close(dc23_parent_dir_fd);
                result.dc23_file_fd = -ENAMETOOLONG;
                return result;
            }
            /* path_buf is NULL on the first symlink, with path_buf_size == 0 and needed >= 2,
             * so this always allocates then; stating it explicitly keeps the invariant local
             * (and the analyser can see it: `needed > 0` is not something it derives). */
            if (path_buf == nullptr || dc23_needed > path_buf_size) {
                path_buf_size = dc23_needed;
                char *new_path_buf = (char *)realloc(path_buf, path_buf_size);
                if (new_path_buf == nullptr) {
                    if (dc23_close_parent_dir_fd) bp_close(dc23_parent_dir_fd);
                    result.dc23_file_fd = -ENOMEM;
                    return result;
                }
                path_buf = new_path_buf;
            }
            memcpy(path_buf, link_path, link_len + 1);

            cur_dirname = path_buf;
            cur_basename = dc23_base_name(cur_dirname);
            if (cur_basename == cur_dirname) {
                cur_dirname = "";
            }
            else if (cur_basename[0] == '\0') {
                if (dc23_close_parent_dir_fd) bp_close(dc23_parent_dir_fd);
                result.dc23_file_fd = -ENOENT;
                return result;
            }
            else {
                dinit_string_view_t dc23_path_ish = dsv_from_parts(cur_dirname,
                        (size_t)(cur_basename - cur_dirname));
                dinit_string_view_t pp = dc23_parent_path(dc23_path_ish);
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
                    size_t pp_off = (size_t)(pp.s - dc23_path_ish.s);
                    cur_dirname = pp.s;
                    path_buf[pp_off + pp.len] = '\0';
                }
            }

            dc23_find_fd = dc23_parent_dir_fd;
            dc23_close_find_fd = true;
            goto begin;
        }

        int saved_errno = errno;
        if (dc23_close_parent_dir_fd) bp_close(dc23_parent_dir_fd);
        result.dc23_file_fd = -saved_errno;
        return result;
    }

    if (!dc23_close_parent_dir_fd) {
        if (dc23_parent_dir_fd == AT_FDCWD) {
            dc23_parent_dir_fd = bp_open(".", dc23_dir_search_flag | O_DIRECTORY);
        }
        else {
            dc23_parent_dir_fd = bp_dup(dc23_parent_dir_fd);
        }
        if (dc23_parent_dir_fd == -1) {
            int saved_errno = errno;
            bp_close(dc23_file_fd);
            result.dc23_file_fd = -saved_errno;
            return result;
        }
    }

    result.parent_fd = dc23_parent_dir_fd;
    result.dc23_file_fd = dc23_file_fd;
    return result;
}
