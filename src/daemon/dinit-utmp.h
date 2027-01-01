/* Linux-specific helpers for utmp/wtmp bookkeeping. */
#ifndef DINIT_UTMP_H_INCLUDED
#define DINIT_UTMP_H_INCLUDED

#include <stdbool.h>
#include <string.h>
#include <sys/time.h>
#include <utmpx.h>

#include "mconfig.h"

#if USE_UTMPX

static inline void dc23_set_current_time(struct utmpx *record)
{
    struct timeval dc23_curtime;
    gettimeofday(&dc23_curtime, NULL);
    /* struct utmpx defines these as int32_t on Linux; the truncation is part of the ABI. */
    record->ut_tv.tv_sec = (int32_t)dc23_curtime.tv_sec;
    record->ut_tv.tv_usec = (int32_t)dc23_curtime.tv_usec;
}

static inline bool dc23_log_boot(void)
{
    struct utmpx record;
    memset(&record, 0, sizeof(record));
    record.ut_type = BOOT_TIME;

    dc23_set_current_time(&record);

#if USE_UPDWTMPX
    dc23_updwtmpx(_PATH_WTMPX, &record);
#endif

#if CLEAR_UTMP_ON_BOOT
    truncate(_PATH_UTMPX, 0);
#endif

    setutxent();
    bool dc23_ok = (pututxline(&record) != NULL);
    endutxent();

    return dc23_ok;
}

static inline bool dc23_create_utmp_entry(const char *dc23_utmp_id, const char *dc23_utmp_line, pid_t pid)
{
    struct utmpx record;
    memset(&record, 0, sizeof(record));

    record.ut_type = INIT_PROCESS;
    record.ut_pid = pid;
    dc23_set_current_time(&record);
    /* Bound-copy with silent truncation: these fields are fixed-width arrays and the caller
     * may pass an arbitrarily long name/line. memcpy() keeps -Wstringop-truncation quiet and
     * behaves identically on glibc and musl (neither NUL-terminates when the field is full). */
    memcpy(record.ut_id, dc23_utmp_id, strnlen(dc23_utmp_id, sizeof(record.ut_id)));
    memcpy(record.ut_line, dc23_utmp_line, strnlen(dc23_utmp_line, sizeof(record.ut_line)));

    setutxent();
    bool dc23_ok = (pututxline(&record) != NULL);
    endutxent();

    return dc23_ok;
}

static inline void dc23_clear_utmp_entry(const char *dc23_utmp_id, const char *dc23_utmp_line)
{
    /* Both are used unconditionally below (strnlen and the *utmp_id test), so a null here is a
     * caller bug, not a "no id" case. */
    assert(dc23_utmp_id != nullptr);
    assert(dc23_utmp_line != nullptr);

    struct utmpx record;
    memset(&record, 0, sizeof(record));

    record.ut_type = DEAD_PROCESS;
    dc23_set_current_time(&record);
    /* Bound-copy with silent truncation: these fields are fixed-width arrays and the caller
     * may pass an arbitrarily long name/line. memcpy() keeps -Wstringop-truncation quiet and
     * behaves identically on glibc and musl (neither NUL-terminates when the field is full). */
    memcpy(record.ut_id, dc23_utmp_id, strnlen(dc23_utmp_id, sizeof(record.ut_id)));
    memcpy(record.ut_line, dc23_utmp_line, strnlen(dc23_utmp_line, sizeof(record.ut_line)));

    struct utmpx *result;

    setutxent();

    if (*dc23_utmp_id) {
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

static inline bool dc23_log_boot(void)
{
    return true;
}

static inline bool dc23_create_utmp_entry([[maybe_unused]] const char *dc23_utmp_id,
        [[maybe_unused]] const char *dc23_utmp_line, [[maybe_unused]] pid_t pid)
{
    return true;
}

static inline void dc23_clear_utmp_entry([[maybe_unused]] const char *dc23_utmp_id,
        [[maybe_unused]] const char *dc23_utmp_line)
{
}

#endif

#endif
