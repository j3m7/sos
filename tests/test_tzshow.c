// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/time/tzshow.c: times shown to a person in the saved zone (#672).

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test.h"
#include "time/timeconv.h"
#include "time/tzshow.h"

static int64_t utc(int y, int mo, int d, int h, int mi, int s) {
    timeconv_cal_t cal = {.year = y, .month = mo, .day = d, .hour = h, .min = mi, .sec = s};
    int64_t t = 0;
    CHECK(timeconv_from_cal(&cal, &t));
    return t;
}

#define CHECK_STR(actual, expected) do {                                                    \
        const char *a_ = (actual), *e_ = (expected);                                        \
        CHECK(!strcmp(a_, e_));                                                             \
        if (strcmp(a_, e_))                                                                 \
            fprintf(stderr, "  got \"%s\", expected \"%s\"\n", a_, e_);                      \
    } while (0)

static const char *zone;
static const char *zone_rule(void) {
    return zone;
}

static const char *show(int64_t t, int form) {
    static char buf[TZSHOW_LEN];
    tzshow(t, form, buf, sizeof(buf));
    return buf;
}

TEST(no_zone_is_utc_and_says_so) {
    tzshow_source(NULL);
    int64_t t = utc(2026, 11, 27, 17, 42, 5);
    CHECK_STR(show(t, TZSHOW_DATE_TIME), "2026-11-27 17:42 UTC");
    CHECK_STR(show(t, TZSHOW_DATE_TIME_SEC), "2026-11-27 17:42:05 UTC");
    CHECK_STR(show(t, TZSHOW_TIME), "17:42 UTC");
    CHECK_STR(show(t, TZSHOW_DATE), "2026-11-27 UTC");
    zone = "";
    tzshow_source(zone_rule);
    CHECK_STR(show(t, TZSHOW_TIME), "17:42 UTC");
}

TEST(forms_in_a_zone) {
    zone = "CET-1CEST,M3.5.0,M10.5.0/3";
    tzshow_source(zone_rule);
    int64_t t = utc(2026, 11, 27, 23, 30, 9);               // past midnight in Madrid
    CHECK_STR(show(t, TZSHOW_DATE_TIME), "2026-11-28 00:30 CET");
    CHECK_STR(show(t, TZSHOW_DATE_TIME_SEC), "2026-11-28 00:30:09 CET");
    CHECK_STR(show(t, TZSHOW_TIME), "00:30 CET");
    CHECK_STR(show(t, TZSHOW_DATE), "2026-11-28 CET");
}

TEST(dst_changeover) {
    zone = "CET-1CEST,M3.5.0,M10.5.0/3";                    // 2026: 29 March and 25 October
    tzshow_source(zone_rule);
    CHECK_STR(show(utc(2026, 3, 29, 0, 59, 59), TZSHOW_DATE_TIME_SEC), "2026-03-29 01:59:59 CET");
    CHECK_STR(show(utc(2026, 3, 29, 1, 0, 0), TZSHOW_DATE_TIME_SEC), "2026-03-29 03:00:00 CEST");
    CHECK_STR(show(utc(2026, 10, 25, 0, 59, 59), TZSHOW_DATE_TIME_SEC),
              "2026-10-25 02:59:59 CEST");
    CHECK_STR(show(utc(2026, 10, 25, 1, 0, 0), TZSHOW_DATE_TIME_SEC), "2026-10-25 02:00:00 CET");
    zone = "AEST-10AEDT,M10.1.0,M4.1.0/3";                  // southern: DST over new year
    CHECK_STR(show(utc(2026, 12, 31, 13, 0, 0), TZSHOW_DATE_TIME), "2027-01-01 00:00 AEDT");
    CHECK_STR(show(utc(2026, 7, 1, 0, 0, 0), TZSHOW_DATE_TIME), "2026-07-01 10:00 AEST");
}

TEST(padding_keeps_columns) {
    int64_t t = utc(2026, 11, 27, 17, 42, 0);
    char a[TZSHOW_LEN], b[TZSHOW_LEN], c[TZSHOW_LEN];
    zone = "CET-1CEST,M3.5.0,M10.5.0/3";
    tzshow_source(zone_rule);
    tzshow(t, TZSHOW_DATE_TIME | TZSHOW_PAD, a, sizeof(a));
    zone = "<+0530>-5:30";
    tzshow(t, TZSHOW_DATE_TIME | TZSHOW_PAD, b, sizeof(b));
    zone = "ChST-10";
    tzshow(t, TZSHOW_TIME | TZSHOW_PAD, c, sizeof(c));
    CHECK_STR(a, "2026-11-27 18:42 CET   ");
    CHECK_STR(b, "2026-11-27 23:12 +0530 ");
    CHECK_STR(c, "03:42 ChST  ");
    CHECK_EQ(strlen(a), TZSHOW_DATE_TIME_WIDTH);
    CHECK_EQ(strlen(b), TZSHOW_DATE_TIME_WIDTH);
    zone = "<+1234567>-1";                                  // longer than the column: whole
    tzshow(t, TZSHOW_TIME | TZSHOW_PAD, c, sizeof(c));
    CHECK_STR(c, "18:42 +1234567");
}

TEST(rule_parsed_only_when_it_changes) {
    static char text[64] = "CET-1CEST,M3.5.0,M10.5.0/3";
    zone = text;
    tzshow_source(zone_rule);
    int64_t t = utc(2026, 1, 1, 12, 0, 0);
    CHECK_STR(show(t, TZSHOW_TIME), "13:00 CET");
    const tzrule_t *r = tzshow_rule();
    CHECK(!strcmp(r->std, "CET"));
    snprintf(text, sizeof(text), "EST5EDT,M3.2.0,M11.1.0"); // changed in place (`time zone`)
    CHECK_STR(show(t, TZSHOW_TIME), "07:00 EST");
    text[0] = '\0';                                         // `time zone utc`
    CHECK_STR(show(t, TZSHOW_TIME), "12:00 UTC");
    snprintf(text, sizeof(text), "not a rule");             // falls back to UTC, named UTC
    CHECK_STR(show(t, TZSHOW_TIME), "12:00 UTC");
    zone = NULL;
    CHECK_STR(show(t, TZSHOW_TIME), "12:00 UTC");
}

// File stamps (UTC on the card) at a US zone's changes, 2026: 8 March 02:00 EST skips to 03:00
// EDT; 1 November 02:00 EDT goes back to 01:00 EST, so 01:00-01:59 happens twice and only the
// abbreviation tells the two apart. The padded form (ls) names the zone too.
TEST(dst_edges_for_file_stamps) {
    zone = "EST5EDT,M3.2.0,M11.1.0";
    tzshow_source(zone_rule);
    char buf[TZSHOW_LEN];
#define FAT(mo, d, h, mi, s) (uint16_t)(((2026 - 1980) << 9) | ((mo) << 5) | (d)), \
                             (uint16_t)(((h) << 11) | ((mi) << 5) | ((s) / 2))
    tzshow_fat(FAT(3, 8, 6, 59, 58), TZSHOW_DATE_TIME_SEC, buf, sizeof(buf));
    CHECK_STR(buf, "2026-03-08 01:59:58 EST");
    tzshow_fat(FAT(3, 8, 7, 0, 0), TZSHOW_DATE_TIME_SEC, buf, sizeof(buf));
    CHECK_STR(buf, "2026-03-08 03:00:00 EDT");             // 02:xx never shows
    tzshow_fat(FAT(3, 8, 7, 30, 0), TZSHOW_DATE_TIME | TZSHOW_PAD, buf, sizeof(buf));
    CHECK_STR(buf, "2026-03-08 03:30 EDT   ");
    tzshow_fat(FAT(11, 1, 5, 30, 0), TZSHOW_DATE_TIME | TZSHOW_PAD, buf, sizeof(buf));
    CHECK_STR(buf, "2026-11-01 01:30 EDT   ");             // the first 01:30
    tzshow_fat(FAT(11, 1, 6, 30, 0), TZSHOW_DATE_TIME | TZSHOW_PAD, buf, sizeof(buf));
    CHECK_STR(buf, "2026-11-01 01:30 EST   ");             // an hour later, the second
    tzshow_fat(FAT(11, 1, 5, 59, 58), TZSHOW_DATE_TIME_SEC, buf, sizeof(buf));
    CHECK_STR(buf, "2026-11-01 01:59:58 EDT");
    tzshow_fat(FAT(11, 1, 6, 0, 0), TZSHOW_DATE_TIME_SEC, buf, sizeof(buf));
    CHECK_STR(buf, "2026-11-01 01:00:00 EST");
#undef FAT
}

TEST(fat_dates) {
    zone = "CET-1CEST,M3.5.0,M10.5.0/3";
    tzshow_source(zone_rule);
    char buf[TZSHOW_LEN];
    uint16_t fdate = (uint16_t)(((2026 - 1980) << 9) | (7 << 5) | 1);
    uint16_t ftime = (uint16_t)((22 << 11) | (15 << 5) | 3);   // 22:15:06 UTC
    tzshow_fat(fdate, ftime, TZSHOW_DATE_TIME_SEC, buf, sizeof(buf));
    CHECK_STR(buf, "2026-07-02 00:15:06 CEST");
    fdate = (uint16_t)(((2026 - 1980) << 9) | (2 << 5) | 30);  // February 30: shown as stored
    tzshow_fat(fdate, 0, TZSHOW_DATE_TIME, buf, sizeof(buf));
    CHECK_STR(buf, "2026-02-30 00:00 UTC");
}

TEST_MAIN(
    RUN(no_zone_is_utc_and_says_so);
    RUN(forms_in_a_zone);
    RUN(dst_changeover);
    RUN(padding_keeps_columns);
    RUN(rule_parsed_only_when_it_changes);
    RUN(dst_edges_for_file_stamps);
    RUN(fat_dates);
)
