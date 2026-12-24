// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/time/timetrust.c, the decisions of docs/design/time-trust.md (#488): the
// floor and its day of slack, the boot check's window, when an NTS sync is retried with dates
// unchecked, and `timectl set`'s value (both forms, malformed and out-of-range ones).

#include "time/timetrust.h"
#include "test.h"

#define DAY 86400
#define BUILD   1795996800LL            // 2026-11-30 00:00:00 UTC, standing for SOS_BUILD_EPOCH
#define VERIFIED (BUILD + 10 * DAY)     // a floor record: 2026-12-10

TEST(narrow) {
    int64_t from = 100, until = 200;
    timetrust_narrow(&from, &until, 50, 180, 150);      // a longer start, an earlier end
    CHECK(from == 100 && until == 180);
    timetrust_narrow(&from, &until, 120, 300, 150);
    CHECK(from == 120 && until == 180);
    timetrust_narrow(&from, &until, 10, 140, 150);      // over at the time of the check: not used
    timetrust_narrow(&from, &until, 160, 300, 150);     // not begun
    timetrust_narrow(&from, &until, 0, 0, 150);         // unknown
    CHECK(from == 120 && until == 180);
}

TEST(in_dates) {
    CHECK(timetrust_in_dates(100, 100, 200));
    CHECK(timetrust_in_dates(200, 100, 200));
    CHECK(!timetrust_in_dates(99, 100, 200));
    CHECK(!timetrust_in_dates(201, 100, 200));
    CHECK(!timetrust_in_dates(1, 0, 0));
}

TEST(plausible_range) {
    CHECK(timetrust_plausible(BUILD, BUILD));
    CHECK(!timetrust_plausible(BUILD - 1, BUILD));
    CHECK(timetrust_plausible(TIMETRUST_LATEST, BUILD));
    CHECK(!timetrust_plausible(TIMETRUST_LATEST + 1, BUILD));
}

// No record: the build time. A record is used, but never earlier than the build time.
TEST(floor_from_record) {
    CHECK_EQ(timetrust_floor(false, 0, BUILD), BUILD);
    CHECK_EQ(timetrust_floor(true, VERIFIED, BUILD), VERIFIED);
    CHECK_EQ(timetrust_floor(true, BUILD - DAY, BUILD), BUILD);
}

// §3.3's table: a relaxed result is accepted down to a day before the floor; earlier is refused.
TEST(floor_accepts_with_a_day_of_slack) {
    CHECK(timetrust_floor_accepts(VERIFIED + 365 * DAY, VERIFIED));    // RTC ahead, real time later
    CHECK(timetrust_floor_accepts(VERIFIED, VERIFIED));
    CHECK(timetrust_floor_accepts(VERIFIED - DAY, VERIFIED));          // a cert expired yesterday
    CHECK(!timetrust_floor_accepts(VERIFIED - DAY - 1, VERIFIED));
    CHECK(!timetrust_floor_accepts(1682899200LL, VERIFIED));           // 2023: refused
    CHECK(timetrust_floor_accepts(BUILD - DAY, BUILD));                // never synced: build time
}

// A record is written when a strict sync moves the floor a day or more.
TEST(floor_written_a_day_at_a_time) {
    CHECK(!timetrust_floor_write(VERIFIED, VERIFIED));
    CHECK(!timetrust_floor_write(VERIFIED + DAY - 1, VERIFIED));
    CHECK(timetrust_floor_write(VERIFIED + DAY, VERIFIED));
    CHECK(!timetrust_floor_write(VERIFIED - 5 * DAY, VERIFIED));       // never backwards
}

// §3.4: a sync at boot only when the RTC is before the floor, or more than the window after it:
// ntp_sync_hours, or 7 days with periodic sync off, plus the floor's day of write slack.
TEST(boot_check_window) {
    CHECK_EQ(timetrust_window_s(0), 8 * DAY);
    CHECK_EQ(timetrust_window_s(24), 2 * DAY);
    CHECK_EQ(timetrust_window_s(1), 3600 + DAY);
    CHECK_EQ(timetrust_boot_check(VERIFIED, VERIFIED, 0), TIMETRUST_RTC_OK);
    CHECK_EQ(timetrust_boot_check(VERIFIED + 8 * DAY, VERIFIED, 0), TIMETRUST_RTC_OK);
    CHECK_EQ(timetrust_boot_check(VERIFIED + 8 * DAY + 1, VERIFIED, 0), TIMETRUST_RTC_AFTER);
    CHECK_EQ(timetrust_boot_check(VERIFIED - 1, VERIFIED, 0), TIMETRUST_RTC_BEFORE);
    CHECK_EQ(timetrust_boot_check(VERIFIED + 2 * DAY, VERIFIED, 24), TIMETRUST_RTC_OK);
    CHECK_EQ(timetrust_boot_check(VERIFIED + 2 * DAY + 1, VERIFIED, 24), TIMETRUST_RTC_AFTER);
    CHECK_EQ(timetrust_boot_check(1930212672LL, VERIFIED, 0), TIMETRUST_RTC_AFTER);   // 2031
}

// §3.2: once, only after a refusal on dates alone, only on a set clock that isn't verified.
TEST(retry_relaxed_only_on_dates_unverified) {
    CHECK(timetrust_retry_relaxed(true, true, false, false));
    CHECK(!timetrust_retry_relaxed(false, true, false, false));    // failed on something else
    CHECK(!timetrust_retry_relaxed(true, true, true, false));      // the clock is verified
    CHECK(!timetrust_retry_relaxed(true, false, false, false));    // unset: dates already waived
    CHECK(!timetrust_retry_relaxed(true, true, false, true));      // this was the retry: once
}

TEST(parse_date_forms) {
    int64_t t = 0;
    CHECK(timetrust_parse("2026-12-01 14:30:00", &t));
    CHECK_EQ(t, 1796135400LL);
    CHECK(timetrust_parse("2026-12-01 14:30", &t));                // seconds optional
    CHECK_EQ(t, 1796135400LL);
    CHECK(timetrust_parse("2026-12-01T14:30:05", &t));
    CHECK_EQ(t, 1796135405LL);
    CHECK(timetrust_parse("2024-02-29 12:00", &t));                // a leap day
    CHECK_EQ(t, 1709208000LL);
    CHECK(timetrust_parse("2099-12-31 23:59:59", &t));
    CHECK_EQ(t, TIMETRUST_LATEST);
}

TEST(parse_unix_seconds) {
    int64_t t = 0;
    CHECK(timetrust_parse("1796135400", &t));
    CHECK_EQ(t, 1796135400LL);
    CHECK(timetrust_parse("0", &t));                               // parses; the range refuses it
    CHECK_EQ(t, 0);
    CHECK(!timetrust_parse("123456789012", &t));                   // 12 digits
    CHECK(!timetrust_parse("-1", &t));
    CHECK(!timetrust_parse("+1796135400", &t));
    CHECK(!timetrust_parse("1796135400.5", &t));
    CHECK(!timetrust_parse("1796135400 ", &t));
}

TEST(parse_malformed) {
    int64_t t = 0;
    CHECK(!timetrust_parse("", &t));
    CHECK(!timetrust_parse(NULL, &t));
    CHECK(!timetrust_parse("2026-12-01", &t));                     // no time
    CHECK(!timetrust_parse("2026-12-01 14", &t));
    CHECK(!timetrust_parse("2026-12-01 14:3", &t));
    CHECK(!timetrust_parse("2026-12-01 14:30:", &t));
    CHECK(!timetrust_parse("2026-12-01 14:30:00Z", &t));
    CHECK(!timetrust_parse("2026-12-01  14:30", &t));              // two spaces
    CHECK(!timetrust_parse("2026-2-01 14:30", &t));
    CHECK(!timetrust_parse("2026/12/01 14:30", &t));
    CHECK(!timetrust_parse("2026-13-01 14:30", &t));               // no 13th month
    CHECK(!timetrust_parse("2026-02-29 14:30", &t));               // not a leap year
    CHECK(!timetrust_parse("2026-12-01 24:00", &t));
    CHECK(!timetrust_parse("2026-12-01 14:60", &t));
    CHECK(!timetrust_parse("2026-12-01 14:30:60", &t));
    CHECK(!timetrust_parse("tomorrow", &t));
}

// `timectl set`'s range is plausible()'s: both forms of a time before the build or after 2099 parse
// but are refused there; the floor only warns (t < floor), never refuses.
TEST(set_range_and_floor_warning) {
    int64_t t = 0;
    CHECK(timetrust_parse("2024-06-01 00:00", &t));
    CHECK(!timetrust_plausible(t, BUILD));
    CHECK(timetrust_parse("1717200000", &t));
    CHECK(!timetrust_plausible(t, BUILD));
    CHECK(timetrust_parse("4102444800", &t));                      // 2100-01-01
    CHECK(!timetrust_plausible(t, BUILD));
    CHECK(timetrust_parse("2026-12-09 00:00", &t));                // a day before the floor
    CHECK(timetrust_plausible(t, BUILD));
    CHECK(timetrust_set_warns(t, VERIFIED));
    CHECK(!timetrust_set_warns(VERIFIED, VERIFIED));
    CHECK(!timetrust_set_warns(VERIFIED + DAY, VERIFIED));
    CHECK(!timetrust_set_warns(BUILD, BUILD));                     // no NTS floor: never warns
}

// A wrong RTC isn't drift (#488 board run: 2031 measured as +1.6e12 ppm).
TEST(rtc_way_off) {
    CHECK(!timetrust_rtc_way_off(0, 60));
    CHECK(!timetrust_rtc_way_off(2, 60));               // reading slack
    CHECK(!timetrust_rtc_way_off(8, 86400));            // 93 ppm: a crystal's drift
    CHECK(!timetrust_rtc_way_off(-300, 35 * 86400));    // 300 s over 35 days: 99 ppm
    CHECK(timetrust_rtc_way_off(87, 86400));            // 1007 ppm
    CHECK(timetrust_rtc_way_off(134022788, 60));        // 2031 against 2026
    CHECK(timetrust_rtc_way_off(-134022788, 60));
}

// timesync_clock_checked() (cron's clock, the LED): an RTC time waits for the boot check on a
// board whose network can come up; boards without a network count a set RTC at once.
static bool checked(bool set, bool from_rtc, bool boot_checked, bool owed, bool net) {
    timetrust_clock_t c = {set, from_rtc, boot_checked, owed, net};
    return timetrust_clock_checked(&c);
}

TEST(clock_checked) {
    CHECK(!checked(false, false, false, false, true));     // unset
    CHECK(!checked(true, true, false, false, true));       // RTC at boot, before Wi-Fi
    CHECK(checked(true, true, true, false, true));         // ...the check found it fine
    CHECK(!checked(true, true, true, true, true));         // ...the check owes a sync
    CHECK(checked(true, false, true, false, true));        // the owed sync was accepted
    CHECK(checked(true, false, false, false, true));       // `timectl set` before Wi-Fi
    CHECK(!checked(true, false, true, true, true));        // ...with a sync owed
    // A network that's set but unreachable (out of range, a wrong password) is still possible:
    // it may come back and check. One that can't come up (no network set, no Wi-Fi chip): the
    // RTC counts.
    CHECK(!checked(true, true, false, false, true));       // set but unreachable: waits
    CHECK(checked(true, true, false, false, false));       // can't come up: counts
    CHECK(!checked(true, true, false, true, false));       // (owed is still owed)
}

TEST_MAIN(
    RUN(in_dates);
    RUN(narrow);
    RUN(clock_checked);
    RUN(rtc_way_off);
    RUN(plausible_range);
    RUN(floor_from_record);
    RUN(floor_accepts_with_a_day_of_slack);
    RUN(floor_written_a_day_at_a_time);
    RUN(boot_check_window);
    RUN(retry_relaxed_only_on_dates_unverified);
    RUN(parse_date_forms);
    RUN(parse_unix_seconds);
    RUN(parse_malformed);
    RUN(set_range_and_floor_warning);
)
