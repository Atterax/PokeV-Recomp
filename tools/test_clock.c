// LARECOMP_CLOCK's parsing (runtime/services/clock_env.h) against fixed values: no game files, no window.
// Build + run: tools/test_clock.py, which runs it with TZ=UTC0 (every case but the DST gap) and with a US Pacific TZ
// ("dst": the gap case alone, skipped when this C library has no such rules).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/services/clock_env.h"

static int64_t days_from_civil(int y, int m, int d) {  // (proleptic Gregorian, days since 1970-01-01)
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
static int64_t utc(int y, int mo, int d, int h, int mi) { return days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60; }

static int failed, ran;
static const time_t NOW = 1796214645;  // (2026-12-02 12:30:45 UTC)

static void ok(const char *v, int64_t want) {
    int64_t off = 12345;
    char msg[160];
    bool r = clock_env_parse(v, NOW, &off, msg, sizeof msg);
    ran++;
    if (!r || off != want - (int64_t)NOW) {
        printf("FAIL \"%s\": %s (offset %lld, want %lld)\n", v, msg, (long long)off, (long long)(want - (int64_t)NOW));
        failed++;
    } else printf("ok   \"%s\": %s\n", v, msg);
}

static void bad(const char *v, const char *why) {
    int64_t off = 12345;
    char msg[160];
    bool r = clock_env_parse(v, NOW, &off, msg, sizeof msg);
    ran++;
    if (r || off != 12345 || !strstr(msg, why)) {
        printf("FAIL \"%s\" should be rejected (\"%s\"): %s, offset %lld\n", v, why, msg, (long long)off);
        failed++;
    } else printf("ok   \"%s\" rejected: %s\n", v, msg);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "dst")) {
        // US Pacific, 2026-03-08: 02:00 -> 03:00. 02:30 isn't there: it moves on by the gap, to 03:30, and says so.
        int64_t off;
        char msg[160];
        if (!clock_env_parse("2026-03-08 01:30", NOW, &off, msg, sizeof msg) ||
            !clock_env_parse("2026-03-08 03:30", NOW, &off, msg, sizeof msg)) {
            printf("FAIL the days around the gap: %s\n", msg);
            return 1;
        }
        int64_t before, after;
        clock_env_parse("2026-03-08 01:30", NOW, &before, msg, sizeof msg);
        clock_env_parse("2026-03-08 03:30", NOW, &after, msg, sizeof msg);
        if (after - before != 3600) {  // (no gap here: no DST rules for this TZ in this C library)
            printf("skip DST gap: this C library has no DST rules for TZ=%s\n", getenv("TZ") ? getenv("TZ") : "(unset)");
            return 0;
        }
        bool r = clock_env_parse("2026-03-08 02:30", NOW, &off, msg, sizeof msg);
        if (!r || off != after || !strstr(msg, "03:30") || !strstr(msg, "DST")) {
            printf("FAIL \"2026-03-08 02:30\" in the DST gap: %s\n", msg);
            return 1;
        }
        printf("ok   \"2026-03-08 02:30\" in the DST gap: %s\n", msg);
        return 0;
    }
    // valid
    ok("11:10", utc(2026, 12, 2, 11, 10));
    ok("0:00", utc(2026, 12, 2, 0, 0));
    ok("23:59", utc(2026, 12, 2, 23, 59));
    ok("2026-11-27 11:10", utc(2026, 11, 27, 11, 10));
    ok("2026-11-27T11:10", utc(2026, 11, 27, 11, 10));
    ok("2026-1-5 7:05", utc(2026, 1, 5, 7, 5));
    ok("2024-02-29 12:00", utc(2024, 2, 29, 12, 0));  // (leap day)
    ok("2000-02-29 00:00", utc(2000, 2, 29, 0, 0));   // (2000: a leap year)
    ok("2099-12-31 23:59", utc(2099, 12, 31, 23, 59));
    // impossible dates (mktime would have moved them on)
    bad("2026-02-30 10:00", "no such date");
    bad("2025-02-29 10:00", "no such date");
    bad("2026-04-31 10:00", "no such date");
    bad("2026-13-01 10:00", "no such date");
    bad("2026-00-10 10:00", "no such date");
    bad("2026-12-00 10:00", "no such date");
    bad("2026-12-32 10:00", "no such date");
    // out-of-range fields
    bad("25:61", "no such time");
    bad("24:00", "no such time");
    bad("12:60", "no such time");
    bad("2026-12-02 24:00", "no such time");
    // years: before 1970 (UCRT's mktime fails there), and outside 2000-2099
    bad("1969-12-31 23:00", "year outside");
    bad("1900-01-01 10:00", "year outside");
    bad("1999-12-31 10:00", "year outside");
    bad("2100-01-01 10:00", "year outside");
    bad("99999-01-01 10:00", "not \"YYYY");
    // wrong formats
    bad("-5:00", "not \"YYYY");
    bad("+5:00", "not \"YYYY");
    bad(" 5:00", "not \"YYYY");
    bad("5:00 ", "not \"YYYY");
    bad("5:0", "not \"YYYY");
    bad("5", "not \"YYYY");
    bad("11:10:30", "not \"YYYY");
    bad("123:00", "not \"YYYY");
    bad("2026-12-02", "needs its time");
    bad("2026-12-02 ", "not \"YYYY");
    bad("2026/12/02 10:00", "not \"YYYY");
    bad("26-12-02 10:00", "not \"YYYY");
    bad("2026-12-02  10:00", "not \"YYYY");
    bad("2026-12-02 10:00x", "not \"YYYY");
    bad("noon", "not \"YYYY");
    printf("%d of %d cases passed\n", ran - failed, ran);
    return failed != 0;
}
