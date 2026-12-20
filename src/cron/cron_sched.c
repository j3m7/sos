// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks: schedules, due times and cron.tab lines (cron_sched.h).

#include "cron/cron_sched.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MIN_PER_DAY 1440

// Division and remainder rounding down, for times before 1970 (a fuzzer's, not a board's).
static int64_t fdiv(int64_t a, int64_t b) {
    int64_t q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

static int64_t fmod_pos(int64_t a, int64_t b) {
    return a - fdiv(a, b) * b;
}

static const char *const day_names[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};

static const char *skip_spaces(const char *s) {
    while (*s == ' ')
        s++;
    return s;
}

static size_t word_len(const char *s) {
    size_t n = 0;
    while (s[n] && s[n] != ' ')
        n++;
    return n;
}

static bool word_is(const char *s, size_t len, const char *w) {
    return strlen(w) == len && !memcmp(s, w, len);
}

// A word shown in a message: at most 24 bytes of it.
static int shown(size_t len) {
    return len > 24 ? 24 : (int)len;
}

__attribute__((format(printf, 3, 4)))
static void say(char *why, size_t size, const char *fmt, ...) {
    if (!why || !size)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, size, fmt, ap);
    va_end(ap);
}

// Digits only, at most 5 of them: the value into *v. False otherwise.
static bool number(const char *s, size_t len, unsigned *v) {
    if (len == 0 || len > 5)
        return false;
    unsigned n = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        n = n * 10 + (unsigned)(s[i] - '0');
    }
    *v = n;
    return true;
}

static int day_index(const char *s, size_t len) {
    for (int d = 0; d < 7; d++)
        if (word_is(s, len, day_names[d]))
            return d;
    return -1;
}

// A comma-separated list of day names: the mask into *mask, or false (with the bad item).
static bool day_list(const char *s, size_t len, uint8_t *mask, const char **bad, size_t *bad_len) {
    uint8_t m = 0;
    size_t i = 0;
    while (true) {
        size_t j = i;
        while (j < len && s[j] != ',')
            j++;
        int d = day_index(s + i, j - i);
        if (d < 0) {
            *bad = s + i;
            *bad_len = j - i;
            return false;
        }
        m |= (uint8_t)(1u << d);
        if (j == len)
            break;
        i = j + 1;
    }
    *mask = m;
    return true;
}

// "HH:MM" or "H:MM", 00:00 to 23:59: the minute of the day into *mod.
static bool clock_time(const char *s, size_t len, unsigned *mod) {
    if (len < 4 || len > 5 || s[len - 3] != ':')
        return false;
    unsigned h, m;
    if (!number(s, len - 3, &h) || !number(s + len - 2, 2, &m) || h > 23 || m > 59)
        return false;
    *mod = h * 60 + m;
    return true;
}

const char *cron_sched_parse(const char *s, cron_sched_t *out, char *why, size_t size) {
    memset(out, 0, sizeof(*out));
    s = skip_spaces(s);
    size_t len = word_len(s);
    if (word_is(s, len, "every")) {
        const char *w = skip_spaces(s + len);
        size_t wl = word_len(w);
        unsigned n;
        char unit = wl ? w[wl - 1] : 0;
        if (wl < 2 || !number(w, wl - 1, &n) || (unit != 'm' && unit != 'h' && unit != 'd')) {
            say(why, size, "every '%.*s': a number and m, h or d, like 15m", shown(wl), w);
            return NULL;
        }
        unsigned max = unit == 'm' ? MIN_PER_DAY : unit == 'h' ? 24 : 366;
        if (n < 1 || n > max) {
            const char *what = unit == 'm' ? "minutes" : unit == 'h' ? "hours" : "days";
            say(why, size, "every %.*s: %s 1-%u", shown(wl), w, what, max);
            return NULL;
        }
        if (unit == 'd') {
            out->kind = CRON_EVERY_DAYS;
            out->n = (uint16_t)n;
        } else {
            out->kind = CRON_EVERY;
            out->unit = unit;
            out->n = (uint16_t)(unit == 'h' ? n * 60 : n);
        }
        return skip_spaces(w + wl);
    }
    if (word_is(s, len, "at")) {
        const char *w = skip_spaces(s + len);
        size_t wl = word_len(w);
        if (word_is(w, wl, "boot")) {
            out->kind = CRON_BOOT;
            return skip_spaces(w + wl);
        }
        unsigned mod;
        if (!clock_time(w, wl, &mod)) {
            say(why, size, "at '%.*s': a time from 00:00 to 23:59, or boot", shown(wl), w);
            return NULL;
        }
        out->kind = CRON_AT;
        out->n = (uint16_t)mod;
        out->days = CRON_DAYS_ALL;
        const char *d = skip_spaces(w + wl);
        size_t dl = word_len(d);
        if (word_is(d, dl, "daily"))
            return skip_spaces(d + dl);
        // A word that starts like a day list is one: "mon,thu"; a mistake in it is reported.
        if (dl >= 3 && day_index(d, 3) >= 0 && (dl == 3 || d[3] == ',')) {
            const char *bad;
            size_t bad_len;
            if (!day_list(d, dl, &out->days, &bad, &bad_len)) {
                say(why, size, "'%.*s': not a day (mon tue wed thu fri sat sun, or daily)",
                    shown(bad_len), bad);
                return NULL;
            }
            return skip_spaces(d + dl);
        }
        return d;
    }
    if (len == 0)
        say(why, size, "no schedule (every <n>m|h|d, at HH:MM [days], at boot)");
    else
        say(why, size, "unknown schedule '%.*s' (every <n>m|h|d, at HH:MM [days], at boot)",
            shown(len), s);
    return NULL;
}

int cron_sched_format(const cron_sched_t *s, char *buf, size_t size) {
    switch (s->kind) {
    case CRON_EVERY:
        return snprintf(buf, size, "every %u%c", s->unit == 'h' ? s->n / 60u : s->n,
                        s->unit == 'h' ? 'h' : 'm');
    case CRON_EVERY_DAYS:
        return snprintf(buf, size, "every %ud", s->n);
    case CRON_AT: {
        int n = snprintf(buf, size, "at %02u:%02u", s->n / 60u, s->n % 60u);
        if ((s->days & CRON_DAYS_ALL) == CRON_DAYS_ALL)
            return n;
        char sep = ' ';
        for (int i = 1; i <= 7; i++) {                  // mon ... sat, then sun
            int d = i % 7;
            if (!(s->days & (1u << d)))
                continue;
            size_t at = n < 0 ? 0 : (size_t)n;
            n += snprintf(at < size ? buf + at : NULL, at < size ? size - at : 0, "%c%s", sep,
                          day_names[d]);
            sep = ',';
        }
        return n;
    }
    case CRON_BOOT:
        return snprintf(buf, size, "at boot");
    default:
        return snprintf(buf, size, "?");
    }
}

static bool minute_due(const cron_sched_t *s, int64_t minute) {
    int64_t day = fdiv(minute, MIN_PER_DAY);
    int64_t mod = minute - day * MIN_PER_DAY;
    switch (s->kind) {
    case CRON_EVERY:
        return s->n && mod % s->n == 0;
    case CRON_EVERY_DAYS:
        return s->n && mod == 0 && fmod_pos(day, s->n) == 0;
    case CRON_AT: {
        int wday = (int)fmod_pos(day + 4, 7);             // 1970-01-01 was a Thursday
        return mod == s->n && (s->days >> wday & 1u);
    }
    default:
        return false;
    }
}

bool cron_due(const cron_sched_t *s, int64_t prev_local, int64_t now_local) {
    if (s->kind == CRON_BOOT || now_local <= prev_local)
        return false;
    int64_t first = fdiv(prev_local, 60) + 1, last = fdiv(now_local, 60);
    if (last - first >= MIN_PER_DAY)
        first = last - MIN_PER_DAY + 1;
    for (int64_t m = first; m <= last; m++)
        if (minute_due(s, m))
            return true;
    return false;
}

bool cron_next(const cron_sched_t *s, int64_t now_local, int64_t *next) {
    int64_t now_min = fdiv(now_local, 60);
    int64_t today = fdiv(now_min, MIN_PER_DAY);
    switch (s->kind) {
    case CRON_EVERY:
        for (int64_t m = now_min + 1; m <= now_min + MIN_PER_DAY; m++)
            if (minute_due(s, m)) {
                *next = m * 60;
                return true;
            }
        return false;
    case CRON_EVERY_DAYS: {
        if (!s->n)
            return false;
        int64_t d = today + 1;
        d += fmod_pos(-d, s->n);
        *next = d * MIN_PER_DAY * 60;
        return true;
    }
    case CRON_AT:
        for (int64_t d = today; d <= today + 7; d++) {
            int64_t m = d * MIN_PER_DAY + s->n;
            if (m > now_min && minute_due(s, m)) {
                *next = m * 60;
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

bool cron_tick(cron_clock_t *c, int64_t utc, int64_t local, int64_t *from, int64_t *to) {
    // A small step back (a sync correcting a fast clock): c->local stays the highest local time
    // ticked, so a minute ticked just before the step isn't due again when the clock gets back
    // to it (#771). A larger one starts afresh, as at the first tick.
    if (c->set && utc < c->utc && c->utc - utc <= CRON_STEP_MAX) {
        c->utc = utc;
        return false;
    }
    if (!c->set || utc < c->utc || utc - c->utc > CRON_STEP_MAX) {
        c->set = true;
        c->utc = utc;
        c->local = local;
        return false;
    }
    c->utc = utc;
    if (local <= c->local)
        return false;
    *from = c->local;
    *to = local;
    c->local = local;
    return true;
}

const char *cron_limit_parse(const char *s, unsigned *limit, char *why, size_t size) {
    if (strncmp(s, "limit=", 6) != 0)
        return s;
    const char *v = s + 6;
    size_t len = word_len(v);
    unsigned n;
    if (!number(v, len, &n) || n < 1 || n > CRON_LIMIT_MAX) {
        say(why, size, "limit=%.*s: minutes 1-1440", shown(len), v);
        return NULL;
    }
    *limit = n;
    return skip_spaces(v + len);
}

const char *cron_user_parse(const char *s, uint16_t *uid, char *why, size_t size) {
    if (strncmp(s, "user=", 5) != 0)
        return s;
    const char *v = s + 5;
    size_t len = word_len(v);
    unsigned n;
    if (!number(v, len, &n) || n >= CRON_UID_MAX) {
        say(why, size, "user=%.*s: a user's number", shown(len), v);
        return NULL;
    }
    *uid = (uint16_t)n;
    return skip_spaces(v + len);
}

bool cron_line_parse(const char *line, cron_line_t *e, char *why, size_t size) {
    memset(e, 0, sizeof(*e));
    const char *s = skip_spaces(line);
    size_t len = word_len(s);
    unsigned num;
    if (!number(s, len, &num) || num < 1 || num > CRON_MAX) {
        say(why, size, "'%.*s': an entry number 1-16 first", shown(len), s);
        return false;
    }
    e->num = num;
    s = cron_sched_parse(s + len, &e->sched, why, size);
    if (!s)
        return false;
    e->limit = CRON_LIMIT_DEFAULT;
    s = cron_limit_parse(s, &e->limit, why, size);
    if (!s)
        return false;
    s = cron_user_parse(s, &e->uid, why, size);
    if (!s)
        return false;
    len = word_len(s);
    if (word_is(s, len, "on"))
        e->on = true;
    else if (!word_is(s, len, "off")) {
        say(why, size, "'%.*s': on or off expected", shown(len), s);
        return false;
    }
    s = skip_spaces(s + len);
    if (!*s) {
        say(why, size, "nothing to run");
        return false;
    }
    e->what = s;
    return true;
}

int cron_line_format(const cron_line_t *e, char *buf, size_t size) {
    char sched[40];
    cron_sched_format(&e->sched, sched, sizeof(sched));
    char limit[16] = "";
    if (e->limit != CRON_LIMIT_DEFAULT)
        snprintf(limit, sizeof(limit), " limit=%u", e->limit);
    char user[16] = "";                 // root's lines carry none
    if (e->uid)
        snprintf(user, sizeof(user), " user=%u", (unsigned)e->uid);
    return snprintf(buf, size, "%u %s%s%s %s %s", e->num, sched, limit, user,
                    e->on ? "on" : "off", e->what ? e->what : "");
}
