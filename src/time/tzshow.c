// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Times shown to a person, in the saved time zone (tzshow.h, #672).

#include "time/tzshow.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "time/timeconv.h"

static const char *(*source)(void);
static char parsed_text[64];        // the rule text last parsed (CONFIG_TZ_RULE_MAX is 63)
static bool parsed;
static tzrule_t saved;

// Calendar fields as text, then the abbreviation (padded on request).
static void put(const timeconv_cal_t *c, const char *abbr, int form, char *buf, unsigned len) {
    char pad[TZSHOW_ABBR_COLUMN + 1];
    if (form & TZSHOW_PAD) {
        snprintf(pad, sizeof(pad), "%-*s", TZSHOW_ABBR_COLUMN, abbr);
        if (strlen(abbr) < TZSHOW_ABBR_COLUMN)
            abbr = pad;
    }
    // Fields bounded to their digits, so the compiler sees the text fits; same result for any
    // year a FAT date or a certificate can hold.
    unsigned y = (unsigned)c->year % 10000u, mo = (unsigned)c->month % 100u,
             d = (unsigned)c->day % 100u, h = (unsigned)c->hour % 100u,
             mi = (unsigned)c->min % 100u, s = (unsigned)c->sec % 100u;
    switch (form & ~TZSHOW_PAD) {
    case TZSHOW_DATE_TIME_SEC:
        snprintf(buf, len, "%04u-%02u-%02u %02u:%02u:%02u %s", y, mo, d, h, mi, s, abbr);
        break;
    case TZSHOW_TIME:
        snprintf(buf, len, "%02u:%02u %s", h, mi, abbr);
        break;
    case TZSHOW_DATE:
        snprintf(buf, len, "%04u-%02u-%02u %s", y, mo, d, abbr);
        break;
    default:
        snprintf(buf, len, "%04u-%02u-%02u %02u:%02u %s", y, mo, d, h, mi, abbr);
        break;
    }
}

void tzshow_format(const tzrule_t *r, int64_t t, int form, char *buf, unsigned len) {
    tzrule_local_t l = tzrule_at(r, t);
    timeconv_cal_t c;
    timeconv_to_cal(t + l.offset, &c);
    put(&c, l.abbr, form, buf, len);
}

void tzshow_source(const char *(*rule)(void)) {
    source = rule;
    parsed = false;
}

const tzrule_t *tzshow_rule(void) {
    const char *text = source ? source() : "";
    if (!text)
        text = "";
    if (!parsed || strcmp(text, parsed_text)) {
        snprintf(parsed_text, sizeof(parsed_text), "%s", text);
        tzrule_parse(text, &saved, NULL);           // "" or a bad rule: UTC, named "UTC"
        parsed = true;
    }
    return &saved;
}

void tzshow(int64_t t, int form, char *buf, unsigned len) {
    tzshow_format(tzshow_rule(), t, form, buf, len);
}

void tzshow_fat(uint16_t fdate, uint16_t ftime, int form, char *buf, unsigned len) {
    timeconv_cal_t c = {
        .year = (fdate >> 9) + 1980, .month = (fdate >> 5) & 15, .day = fdate & 31,
        .hour = ftime >> 11, .min = (ftime >> 5) & 63, .sec = (ftime & 31) * 2,
    };
    int64_t t;
    if (timeconv_from_cal(&c, &t))
        tzshow(t, form, buf, len);
    else
        put(&c, "UTC", form, buf, len);
}
