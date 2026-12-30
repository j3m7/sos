// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Reading a stored message's header (see header.h).

#include "proto/header.h"

#include <string.h>
#include <strings.h>

#include "time/timeconv.h"

static bool blank(char c) {
    return c == ' ' || c == '\t';
}

bool mail_header_field(const char *hdr, size_t n, const char *name, char *out, size_t cap) {
    size_t k = strlen(name);
    size_t i = 0;
    while (i < n) {
        // At the start of a line: an empty line ends the header.
        if (hdr[i] == '\n' || (hdr[i] == '\r' && i + 1 < n && hdr[i + 1] == '\n'))
            return false;
        bool match = i + k < n && hdr[i + k] == ':' && !strncasecmp(hdr + i, name, k);
        if (match) {
            size_t o = 0;
            i += k + 1;
            while (i < n) {
                if (hdr[i] == '\r' || hdr[i] == '\n') {
                    size_t j = i + (hdr[i] == '\r' && i + 1 < n && hdr[i + 1] == '\n' ? 2 : 1);
                    if (j < n && blank(hdr[j])) {   // folded: goes on
                        i = j;
                        continue;
                    }
                    break;
                }
                // A NUL would end the string early: dropped (mail may carry any byte).
                if (hdr[i] && o + 1 < cap && !(o == 0 && blank(hdr[i])))
                    out[o++] = hdr[i];
                i++;
            }
            while (o && blank(out[o - 1]))
                o--;
            out[o] = '\0';
            return true;
        }
        while (i < n && hdr[i] != '\n')     // to the next line
            i++;
        i++;
    }
    return false;
}

static const char *skip_cfws(const char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static bool number(const char **s, int min_digits, int max_digits, int *out) {
    const char *p = *s;
    int v = 0, d = 0;
    while (*p >= '0' && *p <= '9' && d < max_digits) {
        v = v * 10 + (*p - '0');
        p++;
        d++;
    }
    if (d < min_digits || (*p >= '0' && *p <= '9'))
        return false;
    *out = v;
    *s = p;
    return true;
}

bool mail_date_parse(const char *s, int64_t *t) {
    static const char *const days[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    s = skip_cfws(s);
    for (int i = 0; i < 7; i++)
        if (!strncasecmp(s, days[i], 3) && s[3] == ',') {
            s = skip_cfws(s + 4);
            break;
        }
    int day, year, hour, min, sec = 0, month = -1;
    if (!number(&s, 1, 2, &day))
        return false;
    s = skip_cfws(s);
    for (int i = 0; i < 12; i++)
        if (!strncasecmp(s, months[i], 3) && (s[3] == ' ' || s[3] == '\t')) {
            month = i + 1;
            s += 3;
            break;
        }
    if (month < 0)
        return false;
    s = skip_cfws(s);
    if (!number(&s, 2, 4, &year))
        return false;
    if (year < 50)
        year += 2000;                       // two-digit years (RFC 5322 §4.3)
    else if (year < 1000)
        year += 1900;
    s = skip_cfws(s);
    if (!number(&s, 2, 2, &hour) || *s != ':')
        return false;
    s++;
    if (!number(&s, 2, 2, &min))
        return false;
    if (*s == ':') {
        s++;
        if (!number(&s, 2, 2, &sec))
            return false;
    }
    if (day < 1 || day > 31 || hour > 23 || min > 59 || sec > 60)
        return false;
    s = skip_cfws(s);
    int offset;                             // minutes east of UTC
    if (*s == '+' || *s == '-') {
        bool neg = *s == '-';
        s++;
        int hhmm;
        if (!number(&s, 4, 4, &hhmm) || hhmm % 100 > 59)
            return false;
        offset = (hhmm / 100) * 60 + hhmm % 100;
        if (neg)
            offset = -offset;
    } else {
        static const struct {
            const char *name;
            int off;
        } zones[] = {{"UT", 0}, {"GMT", 0}, {"Z", 0}, {"EST", -300}, {"EDT", -240},
                     {"CST", -360}, {"CDT", -300}, {"MST", -420}, {"MDT", -360},
                     {"PST", -480}, {"PDT", -420}};
        size_t k = 0;
        while (s[k] >= 'A' && s[k] <= 'Z')
            k++;
        bool found = false;
        for (size_t i = 0; i < sizeof(zones) / sizeof(zones[0]) && !found; i++)
            if (strlen(zones[i].name) == k && !strncmp(s, zones[i].name, k)) {
                offset = zones[i].off;
                found = true;
            }
        if (!found)
            return false;
    }
    if (sec == 60)
        sec = 59;                           // a leap second, as its minute's last
    timeconv_cal_t cal = {.year = year, .month = month, .day = day, .hour = hour, .min = min,
                          .sec = sec};
    int64_t utc;
    if (!timeconv_from_cal(&cal, &utc))
        return false;                       // 31 Feb and the like
    *t = utc - (int64_t)offset * 60;
    return true;
}
