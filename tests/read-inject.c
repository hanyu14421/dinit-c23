/* read-inject.c - LD_PRELOAD helper that makes read() fail part-way through a file.
 *
 *   READFAIL_MATCH=<substring>  only fds whose /proc/self/fd target contains this string are
 *                               affected; every other read is passed through untouched.
 *   READFAIL_AFTER=<n>          how many bytes of that file may be read successfully; the
 *                               next read returns -1/EIO (default 100).
 *
 * Build:  cc -shared -fPIC -O1 -g -o /tmp/libreadfail.so tests/read-inject.c -ldl
 * Use:    LD_PRELOAD=/tmp/libreadfail.so READFAIL_MATCH=envfail READFAIL_AFTER=100 \
 *             dinit -d svc-dir -p sock -u --env-file svc-dir/envfail
 *
 * tests/env-file-tests.sh uses this to check that a read error is reported as a failure and
 * not mistaken for end-of-file, which is the only way to reach that branch: an ordinary file
 * either reads cleanly or fails before any byte is returned.
 *
 * Nothing in here may call malloc (read()/readlink() are called from everywhere, including
 * the allocator's own error paths): only fixed buffers and the resolved symbols are used.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static ssize_t (*real_read)(int, void *, size_t);
static ssize_t (*real_readlink)(const char *, char *, size_t);

static int match_set;
static char match[256];
static long long budget = 100;
static int armed;
static int inited;

static void rf_init(void)
{
    real_read = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT, "read");
    real_readlink = (ssize_t (*)(const char *, char *, size_t))dlsym(RTLD_NEXT, "readlink");

    const char *s = getenv("READFAIL_MATCH");
    if (s != NULL && s[0] != '\0') {
        size_t n = strlen(s);
        if (n >= sizeof(match)) n = sizeof(match) - 1;
        memcpy(match, s, n);
        match[n] = '\0';
        match_set = 1;
    }
    s = getenv("READFAIL_AFTER");
    if (s != NULL) {
        budget = atoll(s);
    }
    armed = match_set;
    inited = 1;
}

/* Is this fd pointing at the file we were told to break? */
static int fd_matches(int fd)
{
    char link[64];
    char path[PATH_MAX];
    int n = snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    if (n <= 0 || (size_t)n >= sizeof(link)) return 0;

    ssize_t got = real_readlink(link, path, sizeof(path) - 1);
    if (got <= 0) return 0;
    path[got] = '\0';

    return strstr(path, match) != NULL;
}

ssize_t read(int fd, void *buf, size_t count)
{
    if (!inited) {
        if (real_read == NULL && real_readlink == NULL) rf_init();
        if (!inited) rf_init();
    }
    if (real_read == NULL) {
        real_read = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT, "read");
        if (real_read == NULL) {
            errno = EIO;
            return -1;
        }
    }

    if (!armed || !fd_matches(fd)) {
        return real_read(fd, buf, count);
    }

    if (budget <= 0) {
        errno = EIO;
        return -1;
    }

    size_t want = count;
    if ((long long)want > budget) want = (size_t)budget;

    ssize_t got = real_read(fd, buf, want);
    if (got < 0) return got;
    budget -= got;

    /* Short read on purpose: the caller comes back for more and gets the error. A caller that
     * ignores short reads is not being tested here. */
    return got;
}
