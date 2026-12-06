// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Times shown to a person, in the saved time zone (#672). The board keeps UTC everywhere (the
// clock, the RTC, file times, logs, the configuration); only text printed for a person is
// local. Every time shown names its zone: "2026-11-27 17:42 CET", or "... UTC" with no zone set.
//
// The rule comes from a getter the firmware registers once (main.c: the saved tz_rule, or ""
// with no zone set), parsed again only when its text changes, so a `timectl zone`, `config reset`
// or provisioning shows at once and the card isn't needed. With no getter, or a rule that
// doesn't parse, times are UTC and say so. Called from core 0 only (Lua on core 1 keeps the
// zone its script started with, lua_core1.c).
//
// Pure C: no Pico SDK dependency, so it runs in the host tests.

#ifndef SOS_TZSHOW_H
#define SOS_TZSHOW_H

#include <stdint.h>

#include "time/tzrule.h"

typedef enum {
    TZSHOW_DATE_TIME,       // "2026-11-27 17:42 CET"
    TZSHOW_DATE_TIME_SEC,   // "2026-11-27 17:42:05 CET"
    TZSHOW_TIME,            // "17:42 CET"
    TZSHOW_DATE,            // "2026-11-27 CET"
} tzshow_form_t;

// Or'ed into a form: pad the abbreviation to TZSHOW_ABBR_COLUMN, so columns line up whether
// the zone is "CET" or "+0530" (a longer one, up to TZRULE_ABBR_MAX, pushes the line along).
#define TZSHOW_PAD          0x100
#define TZSHOW_ABBR_COLUMN  6

// Room for any form, padded or not, the longest abbreviation included.
#define TZSHOW_LEN          48

// The width of a padded form ("2026-11-27 17:42 " plus the column): for headings and blanks.
#define TZSHOW_DATE_TIME_WIDTH     (17 + TZSHOW_ABBR_COLUMN)
#define TZSHOW_DATE_TIME_SEC_WIDTH (20 + TZSHOW_ABBR_COLUMN)

// t (seconds since 1970, UTC) as local time under r, in a form (or'ed with TZSHOW_PAD), into buf.
// A local year outside 0-9999 is shown in UTC instead, labelled; a t beyond even that, as the
// first or last second four digits of year hold, labelled UTC.
void tzshow_format(const tzrule_t *r, int64_t t, int form, char *buf, unsigned len);

// Where the saved rule comes from: a function giving its text, "" for none (UTC). NULL: UTC.
// The one definition of the saved zone: everything shown, mail's Date: included, goes by it.
void tzshow_source(const char *(*rule)(void));

// The longest rule text kept for comparing (main.c asserts CONFIG_TZ_RULE_MAX fits).
#define TZSHOW_RULE_MAX 63

// How many times the rule has been parsed (tests: an unchanged rule isn't parsed again).
unsigned tzshow_parses(void);

// The saved rule, parsed (UTC when none is saved or it doesn't parse); valid until the next call.
const tzrule_t *tzshow_rule(void);

// tzshow_format() under the saved rule.
void tzshow(int64_t t, int form, char *buf, unsigned len);

// A FAT entry's date and time (UTC, as the card keeps them) under the saved rule. A date FAT
// holds that isn't a real day (February 30) is shown as it is, marked UTC.
void tzshow_fat(uint16_t fdate, uint16_t ftime, int form, char *buf, unsigned len);

#endif
