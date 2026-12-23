/*
 * Wrappers for utmp/wtmp & equivalent database access - C23 conversion.
 * Linux-only.
 */
#ifndef DINIT_UTMP_H_INCLUDED
#define DINIT_UTMP_H_INCLUDED

#include <stdbool.h>
#include <string.h>
#include <sys/time.h>
#include <utmpx.h>

#include "mconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if USE_UTMPX

static inline void set_current_time(struct utmpx *record)
{
    struct timeval curtime;
    gettimeofday(&curtime, NULL);
    /* struct utmpx defines these as int32_t on Linux; the truncation is part of the ABI. */
    record->ut_tv.tv_sec = (int32_t)curtime.tv_sec;
    record->ut_tv.tv_usec = (int32_t)curtime.tv_usec;
}

static inline bool log_boot(void)
{
    struct utmpx record;
    memset(&record, 0, sizeof(record));
    record.ut_type = BOOT_TIME;

    set_current_time(&record);

#if USE_UPDWTMPX
    updwtmpx(_PATH_WTMPX, &record);
#endif

#if CLEAR_UTMP_ON_BOOT
    truncate(_PATH_UTMPX, 0);
#endif

    setutxent();
    bool success = (pututxline(&record) != NULL);
    endutxent();

    return success;
}

static inline bool create_utmp_entry(const char *utmp_id, const char *utmp_line, pid_t pid)
{
    struct utmpx record;
    memset(&record, 0, sizeof(record));

    record.ut_type = INIT_PROCESS;
    record.ut_pid = pid;
    set_current_time(&record);
    /* Bound-copy with silent truncation: these fields are fixed-width arrays and the caller
     * may pass an arbitrarily long name/line. memcpy() keeps -Wstringop-truncation quiet and
     * behaves identically on glibc and musl (neither NUL-terminates when the field is full). */
    memcpy(record.ut_id, utmp_id, strnlen(utmp_id, sizeof(record.ut_id)));
    memcpy(record.ut_line, utmp_line, strnlen(utmp_line, sizeof(record.ut_line)));

    setutxent();
    bool success = (pututxline(&record) != NULL);
    endutxent();

    return success;
}

static inline void clear_utmp_entry(const char *utmp_id, const char *utmp_line)
{
    /* Both are used unconditionally below (strnlen and the *utmp_id test), so a null here is a
     * caller bug, not a "no id" case. */
    assert(utmp_id != nullptr);
    assert(utmp_line != nullptr);

    struct utmpx record;
    memset(&record, 0, sizeof(record));

    record.ut_type = DEAD_PROCESS;
    set_current_time(&record);
    /* Bound-copy with silent truncation: these fields are fixed-width arrays and the caller
     * may pass an arbitrarily long name/line. memcpy() keeps -Wstringop-truncation quiet and
     * behaves identically on glibc and musl (neither NUL-terminates when the field is full). */
    memcpy(record.ut_id, utmp_id, strnlen(utmp_id, sizeof(record.ut_id)));
    memcpy(record.ut_line, utmp_line, strnlen(utmp_line, sizeof(record.ut_line)));

    struct utmpx *result;

    setutxent();

    if (*utmp_id) {
        result = getutxid(&record);
    }
    else {
        result = getutxline(&record);
    }

    if (result) {
        record.ut_pid = result->ut_pid;
    }

    pututxline(&record);
    endutxent();
}

#else

static inline bool log_boot(void)
{
    return true;
}

static inline bool create_utmp_entry(const char *utmp_id, const char *utmp_line, pid_t pid)
{
    (void)utmp_id; (void)utmp_line; (void)pid;
    return true;
}

static inline void clear_utmp_entry(const char *utmp_id, const char *utmp_line)
{
    (void)utmp_id; (void)utmp_line;
}

#endif

#ifdef __cplusplus
}
#endif

#endif
