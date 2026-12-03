// LARECOMP_CLOCK's value -> the offset from the host clock (runtime/services/time.c; tests: tools/test_clock.py).
// "HH:MM" (that time today) or "YYYY-MM-DD HH:MM" / "YYYY-MM-DDTHH:MM" (that day too: the Tera raid crystals change by
// the day), local time. The whole value must match: anything else (a date without its time, 25:61, 2026-02-30, a year
// outside 2000-2099) is rejected with its reason and the host clock is used. A time in a DST gap (the hour the clocks
// skip) moves on by the gap and says so.
#ifndef CLOCK_ENV_H
#define CLOCK_ENV_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// p's next digits (between lo and hi of them): their value, or -1 (p left past them)
static int clock_env_num(const char **p, int lo, int hi) {
    int v = 0, n = 0;
    while (**p >= '0' && **p <= '9' && n < hi) v = v * 10 + (*(*p)++ - '0'), n++;
    return n < lo || (**p >= '0' && **p <= '9') ? -1 : v;
}

// true: *off is the offset (seconds) to add to the host clock. msg: the [time] line's text either way.
static bool clock_env_parse(const char *v, time_t now, int64_t *off, char *msg, size_t msg_n) {
    const char *p = v;
    int Y = 0, M = 0, D = 0, h, m;
    bool date = strchr(v, '-') != NULL;
    if (date) {
        Y = clock_env_num(&p, 4, 4);
        if (Y < 0 || *p++ != '-' || (M = clock_env_num(&p, 1, 2)) < 0 || *p++ != '-' || (D = clock_env_num(&p, 1, 2)) < 0) {
            snprintf(msg, msg_n, "not \"YYYY-MM-DD HH:MM\" or \"HH:MM\"");
            return false;
        }
        if (!*p) { snprintf(msg, msg_n, "a date needs its time too: \"YYYY-MM-DD HH:MM\""); return false; }
        if (*p != ' ' && *p != 'T') { snprintf(msg, msg_n, "not \"YYYY-MM-DD HH:MM\" or \"HH:MM\""); return false; }
        p++;
    }
    h = clock_env_num(&p, 1, 2);
    if (h < 0 || *p++ != ':' || (m = clock_env_num(&p, 2, 2)) < 0 || *p) {
        snprintf(msg, msg_n, "not \"YYYY-MM-DD HH:MM\" or \"HH:MM\"");
        return false;
    }
    if (h > 23 || m > 59) { snprintf(msg, msg_n, "no such time (hour 0-23, minute 0-59)"); return false; }
    if (date && (Y < 2000 || Y > 2099)) { snprintf(msg, msg_n, "year outside 2000-2099"); return false; }
    if (date && (M < 1 || M > 12 || D < 1 || D > 31)) { snprintf(msg, msg_n, "no such date (month 1-12, day 1-31)"); return false; }
    static const int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (date && D > days[M - 1] + (M == 2 && Y % 4 == 0)) {  // (2000-2099: every 4th year is a leap year, 2000 too)
        snprintf(msg, msg_n, "no such date (%04d-%02d has no day %d)", Y, M, D);
        return false;
    }
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    if (date) tm.tm_year = Y - 1900, tm.tm_mon = M - 1, tm.tm_mday = D;
    int want_y = tm.tm_year, want_mo = tm.tm_mon, want_d = tm.tm_mday;
    tm.tm_hour = h, tm.tm_min = m, tm.tm_sec = 0, tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) { snprintf(msg, msg_n, "no such local time here (mktime failed)"); return false; }
    // (the round trip: mktime moves an impossible date on - 2026-02-30 to 03-02 - and a time in a DST gap on by the
    // gap, which stays on that day: a gap is never at 23:xx)
    if (tm.tm_year != want_y || tm.tm_mon != want_mo || tm.tm_mday != want_d) {
        snprintf(msg, msg_n, "no such local time here (it became %04d-%02d-%02d)", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
        return false;
    }
    int got = tm.tm_hour * 60 + tm.tm_min, want = h * 60 + m;
    if (got < want) {  // (in a DST gap glibc moves on by the gap, Windows' UCRT back by it: on, everywhere)
        t += (time_t)(want - got) * 60;  // (that is the gap: 01:30 standard time + 1 h is 03:30 summer time)
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
    }
    int n = snprintf(msg, msg_n, "the clock starts at %04d-%02d-%02d %02d:%02d (local time)", tm.tm_year + 1900,
                     tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    if ((tm.tm_hour != h || tm.tm_min != m) && n > 0 && (size_t)n < msg_n)
        snprintf(msg + n, msg_n - n, ", not %02d:%02d: the clocks skip that hour there (DST)", h, m);
    *off = (int64_t)t - (int64_t)now;
    return true;
}
#endif
