// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Dates (<time.h>): UTC, and local time by TZ, which SOS sets to the board's zone: a POSIX rule. Without one, or with one that
// isn't a rule, it is UTC. The rules are the firmware's source (src/time/tzrule.c).

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "time/tzrule.h"

static int leap(long y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

// More than a time_t holds: near its ends the local time is past them.
static struct tm *date(long long s, struct tm *to) {
    static const unsigned char month[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    long long days = s / 86400, rest = s % 86400;
    if (rest < 0) {
        rest += 86400;
        days--;
    }
    // Eras of 400 years, 146097 days, from 2000-01-01 (day 10957).
    long long since = days - 10957, era = since / 146097;
    long left = (long)(since - era * 146097);
    if (left < 0) {
        left += 146097;
        era--;
    }
    if (era > 5000000 || era < -5000000) {
        errno = EINVAL;
        return NULL;
    }
    long y = 2000 + 400 * (long)era;
    while (left >= 365 + leap(y))
        left -= 365 + leap(y++);
    to->tm_yday = (int)left;
    int m = 0;
    while (left >= month[m] + (m == 1 && leap(y))) {
        left -= month[m] + (m == 1 && leap(y));
        m++;
    }
    to->tm_year = (int)(y - 1900);
    to->tm_mon = m;
    to->tm_mday = (int)left + 1;
    to->tm_hour = (int)(rest / 3600);
    to->tm_min = (int)(rest / 60 % 60);
    to->tm_sec = (int)(rest % 60);
    to->tm_wday = (int)(((days + 4) % 7 + 7) % 7);
    to->tm_isdst = 0;
    to->tm_gmtoff = 0;
    to->tm_zone = "UTC";
    return to;
}

static struct tm last;
struct tm *gmtime_r(const time_t *when, struct tm *to) { return date(*when, to); }
struct tm *gmtime(const time_t *when) { return gmtime_r(when, &last); }

struct tm *localtime_r(const time_t *when, struct tm *to) {
    static tzrule_t zone;               // tm_zone points into it
    static char of[72];                 // the rule it was made from
    static int made;
    const char *tz = getenv("TZ");
    if (!tz || strlen(tz) >= sizeof of)
        tz = "";
    if (!made || strcmp(of, tz)) {
        tzrule_parse(tz, &zone, NULL);  // UTC if it isn't one
        strcpy(of, tz);
        made = 1;
    }
    tzrule_local_t l = tzrule_at(&zone, *when);
    if (!date((long long)*when + l.offset, to))
        return NULL;
    to->tm_isdst = l.dst;
    to->tm_gmtoff = l.offset;
    to->tm_zone = (char *)l.abbr;
    return to;
}
struct tm *localtime(const time_t *when) { return localtime_r(when, &last); }
