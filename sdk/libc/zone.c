// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Local time, in place of musl's src/time/__tz.c: TZ, which SOS sets to the board's zone, a POSIX rule. Without one, or with
// one that isn't a rule, it is UTC. The rules are the firmware's source (src/time/tzrule.c). musl's localtime(), mktime() and
// strftime() call these functions.

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "musl/src/include/features.h"
#include "musl/src/include/time.h"
#include "musl/time/time_impl.h"
#include "time/tzrule.h"

long timezone;
int daylight;
char *tzname[2];

static tzrule_t zone;               // tm_zone and tzname point into it

void tzset(void) {
    static char of[72];             // the rule it was made from
    static int made;
    const char *tz = getenv("TZ");
    if (!tz || strlen(tz) >= sizeof of)
        tz = "";
    if (made && !strcmp(of, tz))
        return;
    tzrule_parse(tz, &zone, NULL);  // UTC if it isn't one
    strcpy(of, tz);
    made = 1;
    timezone = -zone.std_off;
    daylight = zone.dst[0] != 0;
    tzname[0] = zone.std;
    tzname[1] = daylight ? zone.dst : zone.std;
}

// The zone at `t`, UTC or, with `local`, what a clock there showed. *other: the offset at the zone's other time.
void __secs_to_zone(long long t, int local, int *dst, long *offset, long *other, const char **name) {
    tzset();
    // A local time is daylight saving time if it is so read as such. With clocks put forward for it: the hour that is there
    // twice is the first one, and one the clock skips goes on into the next. Where they are put back for it (Ireland), the other.
    tzrule_local_t l = tzrule_at(&zone, local && daylight ? t - zone.dst_off : t);
    if (local && !l.dst)
        l.offset = zone.std_off, l.abbr = zone.std;
    *dst = l.dst;
    *offset = l.offset;
    *name = l.abbr;
    if (other)
        *other = !daylight ? l.offset : l.dst ? zone.std_off : zone.dst_off;
}

// strftime()'s %Z: only a name of ours, as the program may have filled in the rest of a struct tm alone.
const char *__tm_to_tzname(const struct tm *tm) {
    const char *name = tm->tm_zone;
    tzset();
    return name == __utc || name == zone.std || name == zone.dst ? name : "";
}

// strptime()'s %Z.
int __tzname_to_isdst(const char *restrict *s) {
    tzset();
    for (int dst = 0; dst <= daylight; dst++) {
        size_t n = strlen(tzname[dst]);
        if (!strncmp(*s, tzname[dst], n)) {
            *s += n;
            return dst;
        }
    }
    while (isalpha((unsigned char)**s))
        ++*s;
    return -1;
}

// In the firmware's two files there are functions that write times and offsets as text, which nothing here calls. Their snprintf()
// is this one (tools/libc.sh), as the real one would bring printf() into every program that asks for the local time.
__attribute__((visibility("hidden"))) int __zone_no_text(char *to, size_t n, const char *format, ...) {
    (void)format;
    if (n)
        *to = '\0';
    return 0;
}
