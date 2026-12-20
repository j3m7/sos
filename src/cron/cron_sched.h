// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks (#673, docs/design/cron.md): the schedule words, when an entry is due, when it
// next runs, and one line of /var/conf/cron.tab.
//
// Times here are LOCAL seconds: UTC seconds plus the zone's offset at that moment (tzrule_at),
// so local minute L = floor(local / 60) has its day floor(L / 1440) since 1970-01-01 and its
// minute of the day L mod 1440. Local time can go backwards (a DST change back), and the due
// rule handles that: an entry is due when one of its minutes falls in (previous, now].
//
// Pure C: no Pico SDK dependency, so it runs in the host tests and the fuzzer.
#ifndef SOS_CRON_SCHED_H
#define SOS_CRON_SCHED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CRON_MAX 16                 // entries in the table, numbered 1 to CRON_MAX
#define CRON_LIMIT_DEFAULT 10       // minutes a task may run unless limit=<m> says otherwise
#define CRON_LIMIT_MAX 1440

typedef enum {
    CRON_EVERY,                     // every <n>m / <n>h: minutes since midnight a multiple of n
    CRON_EVERY_DAYS,                // every <n>d: 00:00 on days since 1970 a multiple of n
    CRON_AT,                        // at HH:MM on the days in the mask
    CRON_BOOT,                      // at boot: once per boot, decided by cron.c
} cron_kind_t;

#define CRON_DAYS_ALL 0x7f          // the weekday mask: bit 0 Sunday ... bit 6 Saturday

typedef struct {
    uint8_t kind;                   // cron_kind_t
    char unit;                      // CRON_EVERY: 'm' or 'h' (as written); else 0
    uint8_t days;                   // CRON_AT: the weekday mask
    uint16_t n;                     // EVERY: period in minutes; EVERY_DAYS: days; AT: minute of day
} cron_sched_t;

// Parses the schedule at the start of s ("every 15m", "at 03:15 mon,thu", "at boot"). Returns
// where the words after it start (spaces skipped), or NULL with *why set (a phrase such as
// "unknown schedule 'weekly'" written into why, at most `size` bytes).
const char *cron_sched_parse(const char *s, cron_sched_t *out, char *why, size_t size);

// The schedule as cron_sched_parse reads it back ("every 15m", "at 03:15", "at 03:15 mon,thu",
// "every 2d", "at boot"). Returns the length snprintf would; buf may be cut.
int cron_sched_format(const cron_sched_t *s, char *buf, size_t size);

// Whether s has a due minute in (prev_local, now_local], both local seconds (see the top). False
// when now isn't after prev (time went back: nothing runs until it passes prev again), and always
// false for CRON_BOOT. A span longer than a day is looked at for its last day only.
bool cron_due(const cron_sched_t *s, int64_t prev_local, int64_t now_local);

// The first due minute after now_local, as local seconds (a multiple of 60), into *next. False
// for CRON_BOOT. A time inside a DST gap is given as written (it runs at the jump, §5.3).
bool cron_next(const cron_sched_t *s, int64_t now_local, int64_t *next);

// The once-a-minute tick (§5.3). It keeps the UTC time of the last tick and the highest local
// time ticked so far. Each tick gives the span (*from, *to] of local time to check entries in:
// - UTC moved back by at most CRON_STEP_MAX seconds (a sync correcting a fast clock): no span,
//   and the highest local time ticked is kept, so a minute ticked just before isn't due again;
// - UTC moved back further, or forward by more than CRON_STEP_MAX seconds (a clock step, a pause,
//   the clock just checked): no span; the tick only starts again from now (missed runs aren't
//   caught up);
// - local time went back (a DST change back): no span until it passes the highest local time
//   again, so a repeated hour runs nothing twice;
// - else (*from, *to] = (the highest local time, now], one minute normally, more across a DST jump.
#define CRON_STEP_MAX 120

typedef struct {
    bool set;
    int64_t utc;                    // the last tick
    int64_t local;                  // the highest local time ticked
} cron_clock_t;

bool cron_tick(cron_clock_t *c, int64_t utc, int64_t local, int64_t *from, int64_t *to);

// One line of cron.tab: "3 every 15m limit=20 user=1001 on sh /var/conf/x.sh". A line without
// user= is root's (docs/design/permissions.md §8.1), and root's are written without it.
#define CRON_UID_MAX 65534          // a user's number is below nobody's
typedef struct {
    unsigned num;                   // 1-CRON_MAX
    cron_sched_t sched;
    unsigned limit;                 // minutes, 1-CRON_LIMIT_MAX
    uint16_t uid;                   // whose entry: 0 root's (or no user= on the line)
    bool on;
    const char *what;               // points into the parsed line, to its end
} cron_line_t;

// Parses a line (no newline). False with why set as for cron_sched_parse.
bool cron_line_parse(const char *line, cron_line_t *e, char *why, size_t size);

// Writes e as a cron.tab line (no newline). Returns the length snprintf would.
int cron_line_format(const cron_line_t *e, char *buf, size_t size);

// "limit=<m>" at the start of s: sets *limit and returns the text after it (spaces skipped);
// returns s unchanged when s doesn't start with "limit="; NULL with why set for a bad value.
const char *cron_limit_parse(const char *s, unsigned *limit, char *why, size_t size);

// "user=<uid>" at the start of s: sets *uid and returns the text after it (spaces skipped);
// returns s unchanged when s doesn't start with "user="; NULL with why set for a bad number.
const char *cron_user_parse(const char *s, uint16_t *uid, char *why, size_t size);

#endif
