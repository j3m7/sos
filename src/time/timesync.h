// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Wall-clock time. The RTC is the source of truth: at boot the system clock (time(),
// gettimeofday()) is set from it. The network time comes from NTS (authenticated NTP, src/time/nts.c):
// when the RTC has no valid time (retried with backoff until it works), on `timectl sync`, and every
// ntp_sync_hours if that setting is on (default off). A successful sync sets the system clock and
// the RTC.
//
// There is no automatic fallback to plain SNTP: it's unauthenticated. `timectl sync sntp` uses it
// once on request, and accepts a reply only if it's after the firmware build time.
//
// Trust (docs/design/time-trust.md): only an NTS sync verifies the clock. With an unverified one
// (RTC, SNTP, `timectl set`), a key exchange refused on certificate dates is retried once with dates
// unchecked, bounded by the floor; and at boot an RTC time outside the floor's window starts a sync.

#ifndef SOS_TIMESYNC_H
#define SOS_TIMESYNC_H

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"
#include "time/timeconv.h"

// Set up the RTC and set the system clock from it; without its time, the clock goes on from before a
// warm restart, and counts as not set. Call early in main(), before the network.
void timesync_boot(void);

// The network is up: start an NTS sync if the clock isn't set or a periodic sync is due (and no
// retry delay is pending). Cheap; call from the main loop while the network is up.
void timesync_network_up(void);

// `timectl sync`: an NTS sync now, even if the clock is set (taking over a periodic one in
// progress). Returns false if another sync is running.
bool timesync_request_nts(void);

// The same for everyone but root, and for scripts: at most one started in TIMESYNC_GAP_S, whoever
// of them asked. NULL if it was started, otherwise why not.
#define TIMESYNC_GAP_S 300
const char *timesync_request_nts_limited(void);
// The same for `nts ke` with the default server, within the same interval.
const char *timesync_nts_ke_limited(void);

// `timectl sync sntp`: one unauthenticated SNTP sync now. NULL, or why not.
const char *timesync_request_sntp(void);

// True once the system clock holds a real time (RTC, NTS, SNTP or `timectl set`), so dates can be
// checked. Ask this, not the clock's value: after a warm restart gettimeofday() goes on from the time
// before it, which nothing has confirmed yet.
bool timesync_clock_set(void);

// True once an NTS sync has been accepted in this boot (docs/design/time-trust.md §3.1). A clock
// from the RTC, SNTP or `timectl set` is set but not verified: while it isn't, an NTS key exchange
// refused on certificate dates alone is tried once more with dates unchecked (§3.2), and the
// time that gives may not be more than a day before the floor (§3.3).
bool timesync_clock_verified(void);

// True when the clock is set and nothing asks for it to be checked (time/timetrust.h's
// timetrust_clock_checked()): an RTC time counts once the boot check has run (at the first
// network up) and found it inside its window (§3.4), or after the NTS sync it asked for was
// accepted; a sync or `timectl set` counts unless that sync is owed. False while unset, before the
// boot check has looked at an RTC time, and while its NTS sync is owed. On a board whose network
// can't come up (timesync_network_possible()), a set RTC counts. A healthy board's RTC time
// counts once checked, though NTS hasn't verified it yet this boot. cron's clock
// (docs/design/cron.md §5.2) and the LED's "clock" pattern (#709).
bool timesync_clock_checked(void);

// Whether the network can come up at all: the Wi-Fi chip started and a network is set (main.c,
// every pass). False: no boot check will ever run, so a set RTC counts as checked. A network
// that is set but unreachable (out of range, a wrong password) is still possible: it may come
// back and do the check, so an RTC time waits. True by default (an RTC time waits).
void timesync_network_possible(bool possible);

// The floor: the newest time a strict NTS sync verified (kept in the history sector), or this
// firmware's build time if there is none.
int64_t timesync_floor(void);
int64_t timesync_build_time(void);
// Forget it: the floor is this firmware's build time again, until the next strict sync that moves
// it. The clock stays. False if the record couldn't be written (nothing changed).
bool timesync_floor_reset(void);

// `timectl set` (root's): set the clock and the RTC to t (Unix s, UTC) by hand. The clock is
// then unverified (`set by hand`); the RTC's drift baseline ends; the floor doesn't move and
// doesn't refuse it. Logged at notice.
typedef enum {
    TIMESYNC_SET_OK,
    TIMESYNC_SET_NO_RTC,        // the clock is set, but the RTC didn't take it
    TIMESYNC_SET_BUSY,          // a sync is running: nothing changed
    TIMESYNC_SET_RANGE,         // before this firmware's build or after 2099: nothing changed
} timesync_set_t;
timesync_set_t timesync_set_by_hand(int64_t t);

// Put the saved RTC calibration (settings()->rtc_offset) into the RTC if it isn't there already.
// Call after settings_init(), and whenever the setting changes. False if the RTC didn't take it
// (or isn't there).
bool timesync_apply_cal(void);
// "off", "slowed by 91.1 ppm" or "sped up by 13.0 ppm": what the saved calibration does to the RTC.
void timesync_cal_str(char *buf, unsigned len);

#ifdef SOS_TEST_COMMANDS
// `timectl load 7|12.5` (test builds): set the RTC's crystal load (RTC_LOAD_*) until the next boot
// sets the build's again; the configuration is not touched. A change is logged and makes the
// drift measurement start again. False if the RTC didn't take it.
bool timesync_set_load(uint8_t load);
// `timectl rtc-set <time>` (test builds): write t into the RTC and nothing else (not the clock, not
// the history), for the board run of docs/design/time-trust.md §5. False if the RTC didn't
// take it.
bool timesync_rtc_set(int64_t t);
#endif

// Apply a sync result, if one arrived; stop a periodic sync that was turned off. Call from the
// main loop.
void timesync_poll(void);

// The `timectl` command output.
// The state `timectl` prints, as values (for Lua's sos.clock()). Strings point at static or settings
// storage and stay valid until the next sync starts or the configuration changes.
#define TIMESYNC_NEVER UINT32_MAX
typedef struct {
    const char *source;         // where the clock's time came from: "rtc", "nts", "sntp",
                                // "console" (`timectl set`); NULL: not set. Only "nts" is verified.
    const char *syncing;        // the server of a sync running now, NULL if none
    bool syncing_sntp;          // ...and that sync is plain SNTP
    uint32_t synced_ago_s;      // since the last accepted sync, TIMESYNC_NEVER: none since boot
    bool step_set;              // that sync set a clock that had no time (step_ms then means nothing)
    int64_t step_ms;            // how far it moved the clock
    int64_t delay_ms;           // its round trip (NTS)
    uint32_t failed_ago_s;      // since the last failed sync, TIMESYNC_NEVER: none since the last success
    const char *failed_why;
    uint32_t retry_in_s;        // until the next try after that failure, 0 if none is planned
    const char *server;         // the NTS server used
    bool server_default;        // ...the build's default, not one set with `timectl server`
    unsigned auto_hours;        // periodic sync interval, 0: off
} timesync_info_t;
void timesync_info(timesync_info_t *info);

// Drift (docs/design/health.md §9.5): what the last accepted sync measured of the RTC's rate
// against its baseline (the time it was set to at a sync before, kept in the history sector across
// restarts) and of the crystal's (the step, when the sync before was in this uptime). Before any
// sync since boot: whether a baseline is waiting. Read by the `rtc-drift` health check and `timectl`.
void timesync_drift(timeconv_drift_t *out);

void timesync_status(shell_t *sh);

#endif
