// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A date as text by a format, as strftime() makes it in the C locale: the `date` command and Lua's
// os.date (lua/lua_date.c). Pure computation on timeconv.c and tzrule.c, on either core, host tested.

#ifndef SOS_DATEFMT_H
#define SOS_DATEFMT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "time/timeconv.h"
#include "time/tzrule.h"

// A time taken apart: its calendar fields (local, when a zone is given), the UTC seconds (%s), and
// the offset and abbreviation in force (%z, %Z), which points into the zone's rule.
typedef struct {
    timeconv_cal_t cal;
    int64_t t;
    int32_t offset;
    const char *abbr;
    bool dst;
} datefmt_when_t;

// t (seconds since 1970, UTC) in a time zone (NULL: UTC).
datefmt_when_t datefmt_when(int64_t t, const tzrule_t *zone);
// The day of the year, from 1.
int datefmt_yday(const timeconv_cal_t *c);

// Format t in a time zone (NULL: UTC) into out. The conversions are those of C99's strftime, plus
// %s (the seconds): the fields are local time, %z the offset ("+0100"), %Z the abbreviation
// ("CET"); %s is still the UTC seconds. Returns the length, or -1 with *bad pointing at the
// conversion that isn't known (or at the end, for a text that doesn't fit in cap - 1 bytes).
int datefmt(char *out, size_t cap, const char *fmt, int64_t t, const tzrule_t *zone, const char **bad);

#endif
