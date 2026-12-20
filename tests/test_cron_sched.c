// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/cron/cron_sched.c: schedule words, due minutes, the next run, the tick
// across DST changes, clock steps and pauses (docs/design/cron.md §5), and cron.tab lines.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cron/cron_sched.h"
#include "test.h"
#include "time/timeconv.h"
#include "time/tzrule.h"

static int64_t utc(int y, int mo, int d, int h, int mi) {
    timeconv_cal_t cal = {.year = y, .month = mo, .day = d, .hour = h, .min = mi};
    int64_t t = 0;
    CHECK(timeconv_from_cal(&cal, &t));
    return t;
}

// Local seconds for a local calendar time: the same arithmetic as UTC's.
#define LOCAL(y, mo, d, h, mi) utc(y, mo, d, h, mi)

static cron_sched_t sched(const char *s) {
    cron_sched_t c;
    char why[96] = "";
    const char *rest = cron_sched_parse(s, &c, why, sizeof(why));
    if (!rest)
        fprintf(stderr, "%s: %s\n", s, why);
    CHECK(rest != NULL);
    CHECK(rest && *rest == 0);
    return c;
}

static void refused(const char *s, const char *expect) {
    cron_sched_t c;
    char why[96] = "";
    CHECK(cron_sched_parse(s, &c, why, sizeof(why)) == NULL);
    if (strcmp(why, expect))
        fprintf(stderr, "%s: got '%s', expected '%s'\n", s, why, expect);
    CHECK(!strcmp(why, expect));
}

static void round_trip(const char *in, const char *out) {
    cron_sched_t c = sched(in);
    char buf[64];
    cron_sched_format(&c, buf, sizeof(buf));
    if (strcmp(buf, out))
        fprintf(stderr, "%s: formatted '%s', expected '%s'\n", in, buf, out);
    CHECK(!strcmp(buf, out));
}

TEST(syntax) {
    round_trip("every 15m", "every 15m");
    round_trip("every 1440m", "every 1440m");
    round_trip("every 5h", "every 5h");
    round_trip("every 24h", "every 24h");
    round_trip("every 2d", "every 2d");
    round_trip("every 366d", "every 366d");
    round_trip("at 03:15", "at 03:15");
    round_trip("at 3:15 daily", "at 03:15");
    round_trip("at 23:59 thu,mon", "at 23:59 mon,thu");
    round_trip("at 00:00 sun,sat,sun", "at 00:00 sat,sun");
    round_trip("at 00:00 mon,tue,wed,thu,fri,sat,sun", "at 00:00");
    round_trip("at boot", "at boot");
    round_trip("  every   7m  ", "every 7m");

    cron_sched_t c = sched("every 5h");
    CHECK_EQ(c.kind, CRON_EVERY);
    CHECK_EQ(c.n, 300);
    c = sched("at 03:15 mon");
    CHECK_EQ(c.kind, CRON_AT);
    CHECK_EQ(c.n, 195);
    CHECK_EQ(c.days, 1u << 1);

    // What follows the schedule is left for the caller.
    char why[96];
    const char *rest = cron_sched_parse("at 03:15 mon,thu limit=20 on ls", &c, why, sizeof(why));
    CHECK(rest && !strcmp(rest, "limit=20 on ls"));
    rest = cron_sched_parse("at 03:15 on ls", &c, why, sizeof(why));
    CHECK(rest && !strcmp(rest, "on ls"));
    CHECK_EQ(c.days, CRON_DAYS_ALL);
    rest = cron_sched_parse("every 1m sunrise", &c, why, sizeof(why));
    CHECK(rest && !strcmp(rest, "sunrise"));
}

TEST(syntax_refused) {
    refused("", "no schedule (every <n>m|h|d, at HH:MM [days], at boot)");
    refused("weekly", "unknown schedule 'weekly' (every <n>m|h|d, at HH:MM [days], at boot)");
    refused("every", "every '': a number and m, h or d, like 15m");
    refused("every 15", "every '15': a number and m, h or d, like 15m");
    refused("every m", "every 'm': a number and m, h or d, like 15m");
    refused("every 15s", "every '15s': a number and m, h or d, like 15m");
    refused("every -5m", "every '-5m': a number and m, h or d, like 15m");
    refused("every 0m", "every 0m: minutes 1-1440");
    refused("every 1441m", "every 1441m: minutes 1-1440");
    refused("every 25h", "every 25h: hours 1-24");
    refused("every 0d", "every 0d: days 1-366");
    refused("every 367d", "every 367d: days 1-366");
    refused("every 999999m", "every '999999m': a number and m, h or d, like 15m");
    refused("at", "at '': a time from 00:00 to 23:59, or boot");
    refused("at 24:00", "at '24:00': a time from 00:00 to 23:59, or boot");
    refused("at 12:60", "at '12:60': a time from 00:00 to 23:59, or boot");
    refused("at 1215", "at '1215': a time from 00:00 to 23:59, or boot");
    refused("at 12:5", "at '12:5': a time from 00:00 to 23:59, or boot");
    refused("at 123:15", "at '123:15': a time from 00:00 to 23:59, or boot");
    refused("at 03:15 mon,thurs", "'thurs': not a day (mon tue wed thu fri sat sun, or daily)");
    refused("at 03:15 mon,", "'': not a day (mon tue wed thu fri sat sun, or daily)");
    refused("at 03:15 mon,,tue", "'': not a day (mon tue wed thu fri sat sun, or daily)");
}

// Counts the minutes due in a span of local time, one minute per tick.
static int count_due(const char *s, int64_t from, int64_t to) {
    cron_sched_t c = sched(s);
    int n = 0;
    for (int64_t t = from; t < to; t += 60)
        n += cron_due(&c, t, t + 60);
    return n;
}

TEST(due_minutes) {
    int64_t day = LOCAL(2026, 12, 3, 0, 0);               // a Thursday
    CHECK_EQ(count_due("every 1m", day, day + 86400), 1440);
    CHECK_EQ(count_due("every 15m", day, day + 86400), 96);
    CHECK_EQ(count_due("every 7m", day, day + 86400), 206);  // 0, 7 ... 1435: restarts at 00:00
    CHECK_EQ(count_due("every 5h", day, day + 86400), 5);    // 00, 05, 10, 15, 20
    CHECK_EQ(count_due("every 24h", day, day + 86400), 1);
    CHECK_EQ(count_due("at 03:15", day, day + 86400), 1);
    CHECK_EQ(count_due("at 03:15 thu", day, day + 86400), 1);
    CHECK_EQ(count_due("at 03:15 mon,fri", day, day + 86400), 0);
    CHECK_EQ(count_due("at 03:15 mon,fri", day, day + 7 * 86400), 2);
    CHECK_EQ(count_due("at boot", day, day + 86400), 0);

    cron_sched_t c = sched("every 5h");
    CHECK(cron_due(&c, LOCAL(2026, 12, 3, 4, 59), LOCAL(2026, 12, 3, 5, 0)));
    CHECK(!cron_due(&c, LOCAL(2026, 12, 3, 5, 0), LOCAL(2026, 12, 3, 5, 1)));
    CHECK(cron_due(&c, LOCAL(2026, 12, 3, 23, 59), LOCAL(2026, 12, 4, 0, 0)));
    c = sched("at 03:15");
    CHECK(cron_due(&c, LOCAL(2026, 12, 3, 3, 14), LOCAL(2026, 12, 3, 3, 15)));
    CHECK(cron_due(&c, LOCAL(2026, 12, 3, 3, 14) + 30, LOCAL(2026, 12, 3, 3, 15) + 30));
    CHECK(!cron_due(&c, LOCAL(2026, 12, 3, 3, 15), LOCAL(2026, 12, 3, 3, 16)));
    CHECK(!cron_due(&c, LOCAL(2026, 12, 3, 3, 16), LOCAL(2026, 12, 3, 3, 15)));   // backwards
    CHECK(cron_due(&c, LOCAL(2026, 12, 3, 1, 59), LOCAL(2026, 12, 3, 4, 0)));     // a wide span
    CHECK(cron_due(&c, LOCAL(2026, 11, 1, 0, 0), LOCAL(2026, 12, 3, 4, 0)));      // days wide
}

TEST(every_days) {
    // Day 20000 since 1970 (2024-10-04) is a multiple of 4 and of 5.
    int64_t d20000 = 20000LL * 86400;
    cron_sched_t c = sched("every 4d");
    CHECK(cron_due(&c, d20000 - 60, d20000));
    CHECK(!cron_due(&c, d20000 + 86400 - 60, d20000 + 86400));
    CHECK(cron_due(&c, d20000 + 4 * 86400 - 60, d20000 + 4 * 86400));
    CHECK_EQ(count_due("every 4d", d20000, d20000 + 40 * 86400), 10);
    CHECK_EQ(count_due("every 1d", d20000, d20000 + 10 * 86400), 10);
    CHECK_EQ(count_due("every 366d", 0, 366LL * 86400 * 3), 3);
    int64_t next;
    CHECK(cron_next(&c, d20000, &next));
    CHECK_EQ(next, d20000 + 4 * 86400);
    CHECK(cron_next(&c, d20000 - 1, &next));
    CHECK_EQ(next, d20000);
    CHECK(cron_next(&c, d20000 + 86400 + 5, &next));
    CHECK_EQ(next, d20000 + 4 * 86400);
}

TEST(next_run) {
    int64_t next;
    cron_sched_t c = sched("every 15m");
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 10, 7) + 20, &next));
    CHECK_EQ(next, LOCAL(2026, 12, 3, 10, 15));
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 10, 15), &next));       // due now: the one after
    CHECK_EQ(next, LOCAL(2026, 12, 3, 10, 30));
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 23, 50), &next));
    CHECK_EQ(next, LOCAL(2026, 12, 4, 0, 0));
    c = sched("every 7m");
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 23, 56), &next));      // 23:55 was the last of the day
    CHECK_EQ(next, LOCAL(2026, 12, 4, 0, 0));
    c = sched("at 03:15 mon,thu");                                  // 2026-12-03 is a Thursday
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 3, 0), &next));
    CHECK_EQ(next, LOCAL(2026, 12, 3, 3, 15));
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 3, 15), &next));
    CHECK_EQ(next, LOCAL(2026, 12, 7, 3, 15));
    c = sched("at 03:15 thu");
    CHECK(cron_next(&c, LOCAL(2026, 12, 3, 4, 0), &next));          // a week on
    CHECK_EQ(next, LOCAL(2026, 12, 10, 3, 15));
    c = sched("at boot");
    CHECK(!cron_next(&c, 0, &next));
}

TEST(leap_day_and_year_end) {
    cron_sched_t c = sched("at 12:00 sun");                         // 2028-02-27 is a Sunday
    int64_t next;
    CHECK(cron_next(&c, LOCAL(2028, 2, 28, 0, 0), &next));
    CHECK_EQ(next, LOCAL(2028, 3, 5, 12, 0));
    CHECK_EQ(count_due("at 00:00", LOCAL(2028, 2, 28, 0, 0), LOCAL(2028, 3, 1, 0, 1)), 2);
    c = sched("at 00:00 fri");                                      // 2027-01-01 is a Friday
    CHECK(cron_next(&c, LOCAL(2026, 12, 31, 23, 59), &next));
    CHECK_EQ(next, LOCAL(2027, 1, 1, 0, 0));
    CHECK_EQ(count_due("every 1h", LOCAL(2026, 12, 31, 22, 0), LOCAL(2027, 1, 1, 2, 0)), 4);
}

// Ticks once a minute over [from, to) UTC in zone r, counting each entry's runs.
typedef struct {
    const char *sched;
    int runs;
} counted_t;

static int64_t local_at(const tzrule_t *r, int64_t t) {
    return t + tzrule_at(r, t).offset;
}

static void tick_through(const tzrule_t *r, int64_t from, int64_t to, counted_t *e, int n) {
    cron_clock_t clock = {0};
    for (int64_t t = from; t < to; t += 60) {
        int64_t a, b;
        if (!cron_tick(&clock, t, local_at(r, t), &a, &b))
            continue;
        for (int i = 0; i < n; i++) {
            cron_sched_t c = sched(e[i].sched);
            e[i].runs += cron_due(&c, a, b);
        }
    }
}

TEST(dst_gap_and_repeat) {
    tzrule_t cet;
    CHECK(tzrule_parse("CET-1CEST,M3.5.0,M10.5.0/3", &cet, NULL));
    // 2026-03-29: 02:00 CET becomes 03:00 CEST (01:00 UTC).
    counted_t spring[] = {{"at 02:30", 0}, {"at 03:00", 0}, {"at 01:59", 0}, {"every 15m", 0},
                          {"every 1m", 0}, {"at 02:00", 0}};
    int64_t d = utc(2026, 3, 28, 23, 0);                            // 00:00 local
    tick_through(&cet, d, d + 23 * 3600, spring, 6);
    CHECK_EQ(spring[0].runs, 1);            // in the gap: once, at the jump
    CHECK_EQ(spring[1].runs, 1);            // at the jump itself: once
    CHECK_EQ(spring[2].runs, 1);
    CHECK_EQ(spring[3].runs, 95 - 4);       // 02:00..02:45 and 03:00 in one tick; 00:00 starts
    CHECK_EQ(spring[4].runs, 23 * 60 - 1);  // 00:01 .. 23:59 local, the gap's minutes in one tick
    CHECK_EQ(spring[5].runs, 1);

    // 2026-10-25: 03:00 CEST becomes 02:00 CET (01:00 UTC): 02:00-02:59 local happen twice.
    counted_t autumn[] = {{"at 02:30", 0}, {"at 02:00", 0}, {"at 03:00", 0}, {"every 15m", 0},
                          {"every 1m", 0}};
    d = utc(2026, 10, 24, 22, 0);                                   // 00:00 local (CEST)
    tick_through(&cet, d, d + 25 * 3600, autumn, 5);
    CHECK_EQ(autumn[0].runs, 1);            // repeated: ran the first time only
    CHECK_EQ(autumn[1].runs, 1);
    CHECK_EQ(autumn[2].runs, 1);
    CHECK_EQ(autumn[3].runs, 96 - 1);       // 00:00 isn't in (00:00, ...]: the start of the run
    CHECK_EQ(autumn[4].runs, 24 * 60 - 1);  // each local minute once (00:00 is the start)
}

TEST(steps_and_pauses) {
    tzrule_t utc0;
    CHECK(tzrule_parse("UTC0", &utc0, NULL));
    cron_clock_t c = {0};
    int64_t a, b, t = utc(2026, 12, 3, 10, 0);
    CHECK(!cron_tick(&c, t, t, &a, &b));                            // the first tick only starts
    CHECK(cron_tick(&c, t + 60, t + 60, &a, &b));
    CHECK_EQ(a, t);
    CHECK_EQ(b, t + 60);
    CHECK(cron_tick(&c, t + 180, t + 180, &a, &b));                 // 2 min late: still a span
    CHECK_EQ(a, t + 60);
    CHECK(!cron_tick(&c, t + 400, t + 400, &a, &b));                // > 2 min: a step, no catch-up
    CHECK(cron_tick(&c, t + 460, t + 460, &a, &b));
    CHECK_EQ(a, t + 400);
    CHECK(!cron_tick(&c, t + 300, t + 300, &a, &b));                // backwards: a step
    CHECK(cron_tick(&c, t + 360, t + 360, &a, &b));                 // from the new time on
    CHECK_EQ(a, t + 300);
    CHECK(!cron_tick(&c, t + 360, t + 360, &a, &b));                // the same minute again

    // A small step back just after a minute's tick (10:01:00.3 to 10:00:58): the minute isn't
    // ticked again when the clock gets back to it (#771); the next one is.
    c = (cron_clock_t){0};
    cron_sched_t at1001 = sched("at 10:01");
    int runs = 0;
    static const int64_t clock_at[] = {0, 60, 58, 60, 120};         // 10:01 ticked, back 2 s
    for (size_t i = 0; i < sizeof(clock_at) / sizeof(clock_at[0]); i++)
        if (cron_tick(&c, t + clock_at[i], t + clock_at[i], &a, &b))
            runs += cron_due(&at1001, a, b);
    CHECK_EQ(runs, 1);                                              // not twice
    CHECK_EQ(a, t + 60);                                            // the last span: 10:02's
    CHECK_EQ(b, t + 120);

    // A pause (the board off for an hour) runs nothing for the missed time.
    counted_t e[] = {{"every 15m", 0}};
    int64_t d = utc(2026, 12, 3, 0, 0);
    tick_through(&utc0, d, d + 3600, e, 1);
    CHECK_EQ(e[0].runs, 3);                 // 00:15 00:30 00:45 (00:00 starts the run)
}

TEST(lines) {
    cron_line_t e;
    char why[96] = "";
    CHECK(cron_line_parse("3 at 03:15 mon,thu limit=20 on sh /var/conf/scripts/refresh.sh", &e,
                          why, sizeof(why)));
    CHECK_EQ(e.num, 3);
    CHECK_EQ(e.sched.kind, CRON_AT);
    CHECK_EQ(e.limit, 20);
    CHECK(e.on);
    CHECK(!strcmp(e.what, "sh /var/conf/scripts/refresh.sh"));
    char buf[160];
    cron_line_format(&e, buf, sizeof(buf));
    CHECK(!strcmp(buf, "3 at 03:15 mon,thu limit=20 on sh /var/conf/scripts/refresh.sh"));

    CHECK(cron_line_parse("16 every 1m off uptime", &e, why, sizeof(why)));
    CHECK_EQ(e.limit, CRON_LIMIT_DEFAULT);
    CHECK(!e.on);
    cron_line_format(&e, buf, sizeof(buf));
    CHECK(!strcmp(buf, "16 every 1m off uptime"));
    CHECK(cron_line_parse("1 at boot limit=10 on echo 'a  b' | grep a", &e, why, sizeof(why)));
    cron_line_format(&e, buf, sizeof(buf));
    CHECK(!strcmp(buf, "1 at boot on echo 'a  b' | grep a"));

    // A line's user (docs/design/permissions.md §8.1): user=<uid> beside limit=, no user= is
    // root's, and root's lines are written without it, so a table from before reads the same.
    CHECK(cron_line_parse("3 every 15m limit=20 user=1001 off sh /home/bob/x.sh", &e, why,
                          sizeof(why)));
    CHECK_EQ(e.uid, 1001);
    CHECK_EQ(e.limit, 20);
    CHECK(!e.on);
    cron_line_format(&e, buf, sizeof(buf));
    CHECK(!strcmp(buf, "3 every 15m limit=20 user=1001 off sh /home/bob/x.sh"));
    CHECK(cron_line_parse("4 every 1h user=1000 on say a", &e, why, sizeof(why)));
    CHECK_EQ(e.uid, 1000);
    CHECK_EQ(e.limit, CRON_LIMIT_DEFAULT);
    cron_line_format(&e, buf, sizeof(buf));
    CHECK(!strcmp(buf, "4 every 1h user=1000 on say a"));
    CHECK(cron_line_parse("5 every 1h on say a", &e, why, sizeof(why)));    // from before
    CHECK_EQ(e.uid, 0);
    CHECK(cron_line_parse("5 every 1h user=0 on say a", &e, why, sizeof(why)));
    CHECK_EQ(e.uid, 0);
    cron_line_format(&e, buf, sizeof(buf));
    CHECK(!strcmp(buf, "5 every 1h on say a"));
    // A command that starts with the word is the command's, after on or off.
    CHECK(cron_line_parse("6 every 1h on user=1000 x", &e, why, sizeof(why)));
    CHECK_EQ(e.uid, 0);
    CHECK(!strcmp(e.what, "user=1000 x"));

    struct {
        const char *line, *why;
    } bad[] = {
        {"3 every 1m user=x on ls", "user=x: a user's number"},
        {"3 every 1m user= on ls", "user=: a user's number"},
        {"3 every 1m user=65534 on ls", "user=65534: a user's number"},     // nobody's
        {"3 every 1m user=70000 on ls", "user=70000: a user's number"},
        {"3 every 1m user=-1 on ls", "user=-1: a user's number"},
        {"3 every 1m user=1000 limit=5 on ls", "'limit=5': on or off expected"},
        {"", "'': an entry number 1-16 first"},
        {"0 every 1m on ls", "'0': an entry number 1-16 first"},
        {"17 every 1m on ls", "'17': an entry number 1-16 first"},
        {"x every 1m on ls", "'x': an entry number 1-16 first"},
        {"3 sometimes on ls", "unknown schedule 'sometimes' (every <n>m|h|d, at HH:MM [days], at boot)"},
        {"3 every 1m limit=0 on ls", "limit=0: minutes 1-1440"},
        {"3 every 1m limit=1441 on ls", "limit=1441: minutes 1-1440"},
        {"3 every 1m limit= on ls", "limit=: minutes 1-1440"},
        {"3 every 1m maybe ls", "'maybe': on or off expected"},
        {"3 every 1m on", "nothing to run"},
        {"3 every 1m on   ", "nothing to run"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        why[0] = 0;
        CHECK(!cron_line_parse(bad[i].line, &e, why, sizeof(why)));
        if (strcmp(why, bad[i].why))
            fprintf(stderr, "'%s': got '%s'\n", bad[i].line, why);
        CHECK(!strcmp(why, bad[i].why));
    }
    // A small why buffer is cut, never overrun; NULL is allowed.
    char tiny[8];
    CHECK(!cron_line_parse("3 sometimes on ls", &e, tiny, sizeof(tiny)));
    CHECK_EQ(strlen(tiny), 7);
    CHECK(!cron_line_parse("3 sometimes on ls", &e, NULL, 0));
}

TEST_MAIN(
    RUN(syntax);
    RUN(syntax_refused);
    RUN(due_minutes);
    RUN(every_days);
    RUN(next_run);
    RUN(leap_day_and_year_end);
    RUN(dst_gap_and_repeat);
    RUN(steps_and_pauses);
    RUN(lines);
)
