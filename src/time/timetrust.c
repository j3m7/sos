// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See timetrust.h.

#include "time/timetrust.h"

#include "time/timeconv.h"

bool timetrust_plausible(int64_t t, int64_t earliest) {
    return t >= earliest && t <= TIMETRUST_LATEST;
}

int64_t timetrust_floor(bool have_record, int64_t record, int64_t earliest) {
    return have_record && record > earliest ? record : earliest;
}

int64_t timetrust_window_s(unsigned sync_hours) {
    return (sync_hours ? (int64_t)sync_hours * 3600 : TIMETRUST_IDLE_WINDOW_S) + TIMETRUST_SLACK_S;
}

bool timetrust_clock_checked(const timetrust_clock_t *c) {
    if (!c->set || c->check_owed)
        return false;
    if (c->from_rtc && !c->boot_checked && c->network_possible)
        return false;                       // the boot check hasn't looked yet
    return true;
}

timetrust_rtc_t timetrust_boot_check(int64_t rtc, int64_t floor, unsigned sync_hours) {
    if (rtc < floor)
        return TIMETRUST_RTC_BEFORE;
    if (rtc - floor > timetrust_window_s(sync_hours))
        return TIMETRUST_RTC_AFTER;
    return TIMETRUST_RTC_OK;
}

bool timetrust_retry_relaxed(bool dates_refused, bool clock_set, bool verified, bool relaxed) {
    return dates_refused && clock_set && !verified && !relaxed;
}

bool timetrust_floor_accepts(int64_t t, int64_t floor) {
    return t >= floor - TIMETRUST_SLACK_S;
}

bool timetrust_in_dates(int64_t t, int64_t from, int64_t until) {
    return t >= from && t <= until;
}

void timetrust_narrow(int64_t *from, int64_t *until, int64_t a, int64_t b, int64_t clock) {
    if (!timetrust_in_dates(clock, a, b))
        return;
    *from = a > *from ? a : *from;
    *until = b < *until ? b : *until;
}

bool timetrust_floor_write(int64_t t, int64_t stored) {
    return t >= stored + TIMETRUST_SLACK_S;
}

bool timetrust_set_warns(int64_t t, int64_t floor) {
    return t < floor;
}

// `n` digits at *s as a number; advances *s. False if one isn't a digit.
static bool digits(const char **s, int n, int *out) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        char c = (*s)[i];
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + (c - '0');
    }
    *s += n;
    *out = v;
    return true;
}

static bool expect(const char **s, char c) {
    if (**s != c)
        return false;
    (*s)++;
    return true;
}

bool timetrust_parse(const char *s, int64_t *t) {
    if (!s || !*s)
        return false;
    const char *p = s;
    while (*p >= '0' && *p <= '9')
        p++;
    if (!*p) {                                  // Unix seconds: up to 2099 is 10 digits
        if (p - s > 11)
            return false;
        int64_t v = 0;
        for (p = s; *p; p++)
            v = v * 10 + (*p - '0');
        *t = v;
        return true;
    }
    timeconv_cal_t cal = {0};
    p = s;
    if (!digits(&p, 4, &cal.year) || !expect(&p, '-') || !digits(&p, 2, &cal.month) ||
        !expect(&p, '-') || !digits(&p, 2, &cal.day) || !(expect(&p, ' ') || expect(&p, 'T')) ||
        !digits(&p, 2, &cal.hour) || !expect(&p, ':') || !digits(&p, 2, &cal.min))
        return false;
    if (*p && (!expect(&p, ':') || !digits(&p, 2, &cal.sec)))
        return false;
    return !*p && timeconv_from_cal(&cal, t);
}

bool timetrust_rtc_way_off(int64_t err_s, int64_t interval_s) {
    int64_t e = err_s < 0 ? -err_s : err_s;
    return e > 2 && e * 1000000 > interval_s * TIMETRUST_DRIFT_MAX_PPM;
}
