// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Trusting the clock (docs/design/time-trust.md, #488): the decisions timesync.c makes about a
// clock that is set but not verified, as pure functions for the host tests (tests/test_timetrust.c).
//
// - The floor: the newest time a strict NTS sync (certificate dates checked) verified, kept in the
//   history sector; the build time if there is none. No NTS sync may take the clock more than a
//   day (TIMETRUST_SLACK_S) before it, nor outside the dates of its server's certificates.
// - The boot check: an RTC time before the floor, or too long after it, starts an NTS sync at boot.
// - The relaxed retry: an NTS key exchange refused only on certificate dates, with the clock set
//   but not verified, is tried once more with dates unchecked.
// - `timectl set`'s value: "YYYY-MM-DD HH:MM[:SS]" (UTC) or Unix seconds.
//
// Integers only: no floating point (core/decimal.h says why).

#ifndef SOS_TIMETRUST_H
#define SOS_TIMETRUST_H

#include <stdbool.h>
#include <stdint.h>

#define TIMETRUST_LATEST    4102444799LL    // 2099-12-31 23:59:59 UTC, the RTC's last second
#define TIMETRUST_SLACK_S   86400           // the floor's slack, and the step it is written in
#define TIMETRUST_IDLE_WINDOW_S (7 * 86400) // the boot check's window with periodic sync off

// A time the clock may take: from `earliest` (the firmware's build time) to TIMETRUST_LATEST.
bool timetrust_plausible(int64_t t, int64_t earliest);

// The floor: the stored record (if `have_record`), but never earlier than `earliest` (the build
// time, which is also the floor of a board that has had no strict sync).
int64_t timetrust_floor(bool have_record, int64_t record, int64_t earliest);

typedef enum {
    TIMETRUST_RTC_OK,           // inside the window: no sync at boot
    TIMETRUST_RTC_BEFORE,       // before the floor
    TIMETRUST_RTC_AFTER,        // more than the window after it
} timetrust_rtc_t;

// The boot check's window after the floor: ntp_sync_hours, or TIMETRUST_IDLE_WINDOW_S with
// periodic sync off (sync_hours 0), plus TIMETRUST_SLACK_S, since the floor is written only when
// it moves a day or more and so may be up to a day behind the last strict sync.
int64_t timetrust_window_s(unsigned sync_hours);

// The boot check (§3.4): whether the RTC's time at boot is before the floor or more than the
// window after it.
timetrust_rtc_t timetrust_boot_check(int64_t rtc, int64_t floor, unsigned sync_hours);

// What decides whether the clock counts as checked (timesync_clock_checked(): cron's clock, the
// LED's "clock" pattern).
typedef struct {
    bool set;               // the clock holds a time
    bool from_rtc;          // ...read from the RTC at boot (not a sync, nor `timectl set`)
    bool boot_checked;      // the boot check has run (at the first network up)
    bool check_owed;        // ...and asked for an NTS sync not yet accepted
    bool network_possible;  // the network can come up: the Wi-Fi chip started and a network is
                            // set; one that's set but unreachable (out of range, a wrong
                            // password) still can: it may come back and do the check
} timetrust_clock_t;

// Checked: set, and no NTS check of it owed. An RTC time counts only once the boot check has run
// and found it in its window, since until the network is up nothing has looked (cron's `at boot`
// ran 2.8 s after boot, on an RTC nothing had checked); so does a board whose network is set but
// unreachable. On a board whose network can't come up at all (the chip didn't start, no Wi-Fi
// network set), a set RTC counts: there is no check to wait for. A sync or `timectl set` counts
// unless a check is owed.
bool timetrust_clock_checked(const timetrust_clock_t *c);

// Whether a failed NTS sync is tried once more with certificate dates unchecked (§3.2): only when
// its key exchange was refused on certificate dates alone, the clock is set (while it isn't,
// dates are never checked) and not verified, and this attempt hasn't been relaxed already.
bool timetrust_retry_relaxed(bool dates_refused, bool clock_set, bool verified, bool relaxed);

// Whether a time from a sync is accepted (§3.3), strict or not: no earlier than the floor less
// TIMETRUST_SLACK_S.
bool timetrust_floor_accepts(int64_t t, int64_t floor);

// Whether `t` is inside the dates (from, until) of the certificates that vouch for it. Unknown
// dates (both 0) hold no time.
bool timetrust_in_dates(int64_t t, int64_t from, int64_t until);

// Narrow the dates (*from, *until), the server's own certificate's, by another one it sent, valid
// from a to b, in an exchange that checked dates at `clock`. One that wasn't valid then vouches for
// nothing: a server may send certificates nobody needs (an old cross-signed root), and TLS passed
// them over. Unknown dates (0) are such a one's.
void timetrust_narrow(int64_t *from, int64_t *until, int64_t a, int64_t b, int64_t clock);

// Whether a strict sync's time `t` is written as a new floor record: a day or more after the
// one stored (`stored`, or the build time if there is none).
bool timetrust_floor_write(int64_t t, int64_t stored);

// Whether `timectl set` to t warns (§3.6): it is before the floor. The floor never refuses it.
bool timetrust_set_warns(int64_t t, int64_t floor);

// `timectl set`'s value, UTC: "YYYY-MM-DD HH:MM" or "YYYY-MM-DD HH:MM:SS" (a 'T' may stand for the
// space), or Unix seconds (digits only). False if it isn't one of those or names no real date.
// The range is checked separately (timetrust_plausible()).
bool timetrust_parse(const char *s, int64_t *t);

// The RTC is off by more than any crystal drifts (TIMETRUST_DRIFT_MAX_PPM over `interval_s`,
// with 2 s of reading slack): it was set wrong (`timectl rtc-set`, a bad backup cell), and isn't
// measured as drift.
#define TIMETRUST_DRIFT_MAX_PPM 1000
bool timetrust_rtc_way_off(int64_t err_s, int64_t interval_s);

#endif
