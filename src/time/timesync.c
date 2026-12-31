// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "time/timesync.h"
#include "core/board.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "hardware/sync.h"
#include "pico/aon_timer.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "lwip/apps/sntp.h"

#include "core/history.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "net/route_out.h"
#include "time/nts.h"
#include "time/rtc.h"
#include "time/timeconv.h"
#include "time/timetrust.h"
#include "time/tzzone.h"

// Set by CMake: the configure time (or SOURCE_DATE_EPOCH). No valid time can be earlier.
#ifndef SOS_BUILD_EPOCH
#error "SOS_BUILD_EPOCH must be defined"
#endif

// NTS time is authenticated, so a periodic sync may step a set clock any distance; steps larger
// than this (an uncalibrated RTC drifts up to ~10 s a day) are logged as warnings.
#define LARGE_STEP_S        300
// Retry delays after a failed automatic NTS sync: doubling from the first to the last.
#define RETRY_FIRST_MS      30000
#define RETRY_MAX_MS        (30 * 60 * 1000)
#define SNTP_TIMEOUT_MS     30000

// Only SRC_NTS is verified (docs/design/time-trust.md §3.1): it is set only by an NTS sync
// accepted in this boot.
typedef enum { SRC_NONE, SRC_RTC, SRC_NTS, SRC_SNTP, SRC_CONSOLE } time_source_t;
// WHY_RTC_CHECK: the RTC's time at boot disagreed with the floor (§3.4).
// WHY_DATES: the clock was set with certificate dates unchecked; once more with them checked (§3.3).
typedef enum { WHY_UNSET, WHY_MANUAL, WHY_PERIODIC, WHY_RTC_CHECK, WHY_DATES } sync_reason_t;

static time_source_t source;
static rtc_status_t rtc_boot_status;
static int64_t rtc_boot_t;              // the RTC's time at boot, if rtc_boot_status is RTC_OK

// Trust (docs/design/time-trust.md, time/timetrust.h).
static bool boot_checked;               // the boot check ran (at the first network_up)
static bool rtc_check;                  // ...and asks for an NTS sync, retried until one is accepted
static bool network_possible = true;    // the network can come up (timesync_network_possible())
static bool floor_loaded;
static int64_t floor_stored;            // the newest NTS floor record's time; 0: none
static int64_t floor_t;                 // the floor: that, the build time, strict syncs this boot
static bool by_hand;                    // `timectl set` since the last accepted sync

// NTS sync.
static bool nts_running;
static sync_reason_t nts_reason;
static bool nts_cancelled;              // periodic sync turned off while running: ignore result
static bool dates_owed;                 // a WHY_DATES sync is to follow, once
static bool nts_relaxed;                // the running sync is the retry with dates unchecked
static uint64_t nts_started_us;
static char nts_server_used[CONFIG_NTP_SERVER_MAX + 1];
static uint64_t retry_at_us;            // boot timer; 0 = no retry delay pending
static uint32_t retry_delay_ms;         // nts_done()'s
static uint64_t failed_us;              // boot timer, last failed sync (0 = none since success)
static char failed_why[160];

// Last accepted sync (NTS or SNTP).
static uint64_t synced_us;              // boot timer (0 = never)
static time_source_t synced_src;        // SRC_NTS or SRC_SNTP
// Boot timer, start of the current periodic interval: the last accepted sync, or 0 (boot) if
// none since. Starting at boot means a restart doesn't sync when the RTC had the time: it has
// kept it, and its drift is what the interval is for.
static uint64_t periodic_us;
static int64_t step_ms;
static bool step_was_unset;             // ...which set a clock that had no time
static int64_t synced_delay_us;         // round trip of the NTS sample used

// Drift (docs/design/health.md §9.5): what the last sync measured, for timesync_drift().
#define SNTP_DELAY_MS 50                // SNTP gives no round trip: take a typical one
static timeconv_drift_t drift;
static bool drift_measured;             // a sync since boot filled `drift`
static uint32_t last_delay_ms;          // the round trip of the sync before

// SNTP, only on `timectl sync sntp`.
static bool sntp_running;
static uint64_t sntp_started_us;
static char sntp_server[CONFIG_NTP_SERVER_MAX + 1];

// Written from lwIP's context (an interrupt with pico_cyw43_arch_lwip_threadsafe_background),
// consumed by timesync_poll() with interrupts off.
static volatile struct {
    bool ready;
    uint32_t sec, us;
    uint64_t at_us;                     // boot timer when the reply was processed
} sntp_reply;

static int64_t now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

// The one clock is gettimeofday()'s; the C library's time() gives its seconds. The always-on timer
// is its copy that outlives a warm restart (clock_restore()): set with it, read only at boot. Both
// count the crystal.
static void set_clock_us(int64_t t_us) {
    struct timeval tv = {.tv_sec = (time_t)(t_us / 1000000), .tv_usec = (suseconds_t)(t_us % 1000000)};
    settimeofday(&tv, NULL);
    struct timespec ts = {.tv_sec = tv.tv_sec, .tv_nsec = (long)tv.tv_usec * 1000};
    if (aon_timer_is_running())
        aon_timer_set_time(&ts);
    else
        aon_timer_start(&ts);
}

static bool plausible(int64_t t) {
    return timetrust_plausible(t, SOS_BUILD_EPOCH);         // up to 2099-12-31, the RTC's limit
}

// At boot: the time from before a warm restart, if the always-on timer still has it, so that files
// get a sensible date before the first sync. Nothing has confirmed it in this boot, so the clock
// still counts as not set (`source` stays SRC_NONE).
static void clock_restore(void) {
    struct timespec ts;
    if (!aon_timer_is_running() || !aon_timer_get_time(&ts) || !plausible(ts.tv_sec))
        return;
    struct timeval tv = {.tv_sec = ts.tv_sec, .tv_usec = (suseconds_t)(ts.tv_nsec / 1000)};
    settimeofday(&tv, NULL);
}

// The floor (§3.3), read from the history sector once.
static void floor_load(void) {
    if (floor_loaded)
        return;
    floor_loaded = true;
    history_rec_t r;
    bool have = history_list(history_sector(), HISTORY_KIND_NTS, &r, 1) == 1 &&
                r.wall != HISTORY_NONE;
    floor_stored = have ? (int64_t)r.wall : 0;
    floor_t = timetrust_floor(have, floor_stored, SOS_BUILD_EPOCH);
}

static int64_t floor_now(void) {
    floor_load();
    return floor_t;
}

// A strict NTS sync verified `t`: the floor moves to it, and a record is written when it moved a
// day or more past the stored one.
static void floor_advance(int64_t t) {
    floor_load();
    if (t > floor_t)
        floor_t = t;
    if (timetrust_floor_write(t, timetrust_floor(floor_stored != 0, floor_stored, SOS_BUILD_EPOCH))
        && history_nts_floor((uint32_t)t, false))
        floor_stored = t;
}

// "2026-11-30": the date of t (UTC).
static void format_date(int64_t t, char *buf, unsigned len) {
    char full[24];
    timeconv_format(t, full, sizeof(full));
    snprintf(buf, len, "%.10s", full);
}

static const char *source_name(time_source_t src) {
    static const char *const names[] = {NULL, "rtc", "nts", "sntp", "console"};
    return names[src];
}

static uint64_t periodic_interval_us(void) {
    return (uint64_t)settings()->ntp_sync_hours * 3600 * 1000000;
}

static const char *configured_server(void) {
    return settings()->ntp_server[0] ? settings()->ntp_server : SOS_NTS_SERVER;   // NTS_DEFAULT_SERVER
}

// "clock set" or "clock stepped +23 ms", for the last accepted sync.
static void format_step(char *buf, size_t len) {
    if (step_was_unset)
        snprintf(buf, len, "clock set");
    else
        snprintf(buf, len, "clock stepped %+lld ms", (long long)step_ms);
}

// The newest record of the RTC being set (core/history.h), if it can be a baseline: confirmed
// (the RTC took the time). False if there is none.
static bool rtc_baseline(history_rec_t *rec) {
    return history_list(history_sector(), HISTORY_KIND_RTC, rec, 1) == 1 && rec->confirmed;
}

// A sync to apply: NTS, or SNTP on request.
// The RTC's drift since its baseline, read at the second `next` (Unix s) that the RTC is about to
// be set to; the XOSC's since the sync before, if that was in this uptime.
static void measure(int64_t next, int64_t step, uint64_t prev_sync_us, bool prev_set,
                    uint32_t delay_ms) {
    timeconv_drift_t d = {0};
    d.cal_steps = settings()->rtc_offset;
    d.load = rtc_load();
    // A step beyond LARGE_STEP_S is a clock that was wrong (an RTC far off, a time set by hand),
    // not a crystal's drift: measured as drift it gave nonsense rates (+1.6e12 ppm on dev-1
    // after an RTC at 2031, #488's board run). Neither clock is measured then.
    bool large = step > LARGE_STEP_S * 1000LL || step < -LARGE_STEP_S * 1000LL;
    if (prev_sync_us && prev_set && !large) {
        // The clock ran on the crystal since the last sync: the step is its error.
        d.xosc = true;
        d.xosc_err_ms = -step;
        d.xosc_unc_ms = (last_delay_ms + delay_ms) / 2;
        d.xosc_interval_s = (uint32_t)((time_us_64() - prev_sync_us) / 1000000);
    }
    int64_t rtc_t;
    rtc_status_t st = rtc_read(&rtc_t);
    d.rtc_present = st != RTC_ABSENT;
    d.rtc = TIMECONV_DRIFT_NO_BASELINE;
    history_rec_t base;
    if (st == RTC_OK && rtc_baseline(&base) && base.wall != HISTORY_NONE && next > base.wall &&
        !timetrust_rtc_way_off(rtc_t - next, next - (int64_t)base.wall)) {
        d.rtc = timeconv_baseline(base.cal_steps, base.rtc_load, d.cal_steps, d.load);
        if (d.rtc == TIMECONV_DRIFT_BASELINE) {
            d.rtc = TIMECONV_DRIFT_MEASURED;
            d.rtc_err_ms = (rtc_t - next) * 1000;
            d.rtc_unc_ms = timeconv_rtc_unc_ms(d.cal_steps, delay_ms);
            d.rtc_interval_s = (uint32_t)(next - base.wall);
        }
    }
    drift = d;
    drift_measured = true;
    last_delay_ms = delay_ms;
}

// Set the system clock and the RTC to t_us (microseconds since 1970).
static void apply_time(int64_t t_us, time_source_t src) {
    // After `timectl set` the clock's error since the last sync is the person's, not the crystal's.
    uint64_t prev_sync_us = by_hand ? 0 : synced_us;
    bool prev_set = source != SRC_NONE;
    by_hand = false;
    dates_owed = false;
    synced_src = src;
    step_was_unset = source == SRC_NONE;        // a step from 1970 means nothing
    step_ms = step_was_unset ? 0 : (t_us - now_us()) / 1000;
    // A large correction is worth a warning whichever source made it: SNTP's is unauthenticated
    // (#513, audit F133; it was NTS's alone).
    if (!step_was_unset && (step_ms > LARGE_STEP_S * 1000LL || step_ms < -LARGE_STEP_S * 1000LL))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "%s: large correction (%+lld s); the RTC was off",
                src == SRC_NTS ? "nts" : "sntp", (long long)(step_ms / 1000));
    set_clock_us(t_us);
    source = src;
    synced_us = periodic_us = time_us_64();     // any accepted sync restarts the interval
    failed_us = 0;

    // Write the RTC on a second boundary so it keeps the sub-second phase (the PCF8523 restarts
    // its divider when the seconds register is written). Waiting is < 1 s. Just before, read it
    // for the drift measurement (one I2C read, about 1 ms); after, record the time it was set to,
    // the next measurement's baseline, confirmed only if the RTC took it.
    int64_t next = (t_us / 1000000 + 1) * 1000000;
    // Without an RTC there's nothing to keep in phase: no wait (up to 1 s with the main loop
    // stopped; #513, audit F156).
    if (rtc_boot_status != RTC_ABSENT)
        busy_wait_us((uint64_t)(next - t_us));
    uint32_t delay_ms = src == SRC_NTS ? (uint32_t)(synced_delay_us / 1000) : SNTP_DELAY_MS;
    // The sync that follows another at once (WHY_DATES) has seconds to go by: no drift shows in them.
    if (src == SRC_NTS && nts_reason == WHY_DATES)
        last_delay_ms = delay_ms;
    else
        measure(next / 1000000, step_ms, prev_sync_us, prev_set, delay_ms);
    bool rtc_ok = rtc_write(next / 1000000);
    // A flash write: usually one page (about 1 ms), but once every 240 records the history sector
    // is full and this erases it first, up to about 400 ms with XIP stalled on both cores. So a
    // sync now and then pauses core 1 (a running Lua script) for that long; nothing is wrong.
    int slot = history_rtc_begin((uint32_t)(next / 1000000), settings()->rtc_offset, rtc_load());
    if (rtc_ok)
        history_rtc_done(slot);
    // Nothing measured this time (no baseline, or one under another calibration or crystal
    // load): this sync is the baseline the next one measures from, under the settings now.
    if (drift.rtc != TIMECONV_DRIFT_MEASURED && rtc_ok && slot >= 0)
        drift.rtc = TIMECONV_DRIFT_BASELINE;

    char buf[24], step[40];
    timeconv_format(next / 1000000, buf, sizeof(buf));
    format_step(step, sizeof(step));
    log_msg(SOS_LOG_DAEMON | (rtc_ok ? SOS_LOG_NOTICE : SOS_LOG_WARNING), "%s: %s UTC, %s, rtc %s",
            src == SRC_NTS ? "nts" : "sntp", buf, step, rtc_ok ? "updated" : "not updated");
}

// --- NTS -----------------------------------------------------------------------------------------

static bool start_nts(sync_reason_t reason) {
    snprintf(nts_server_used, sizeof(nts_server_used), "%s", configured_server());
    if (!nts_sync_start(nts_server_used, false))   // strict first (§3.2)
        return false;                           // busy (e.g. an `nts ke` in progress)
    nts_running = true;
    nts_cancelled = false;
    nts_relaxed = false;
    nts_reason = reason;
    nts_started_us = time_us_64();
    log_msg(SOS_LOG_DAEMON | (reason == WHY_PERIODIC ? SOS_LOG_INFO : SOS_LOG_NOTICE),
            "nts: getting the time from %s%s", nts_server_used,
            reason == WHY_PERIODIC ? " (periodic sync)"
            : reason == WHY_RTC_CHECK ? " (checking the RTC)"
            : reason == WHY_DATES ? " (again, with certificate dates checked)" : "");
    return true;
}

static void nts_done(void) {
    int64_t offset_us = 0, delay_us = 0;
    const char *err = NULL;
    unsigned flags = 0;
    nts_sync_state_t st = nts_sync_result(&offset_us, &delay_us, &err, &flags);
    if (st == NTS_SYNC_RUNNING || st == NTS_SYNC_IDLE)
        return;
    nts_running = false;
    if (nts_cancelled)
        return;

    char why[96];
    if (st == NTS_SYNC_OK) {
        int64_t t_us = now_us() + offset_us;
        // Strict: the keys came from an exchange that checked certificate dates against the clock.
        // The floor bounds how far back any NTS sync may go (§3.3).
        bool strict = !(flags & NTS_SYNC_DATES_UNCHECKED);
        if (!plausible(t_us / 1000000)) {
            err = "server time earlier than this firmware's build";
        } else if (!timetrust_floor_accepts(t_us / 1000000, floor_now())) {
            char t[12], f[12];
            format_date(t_us / 1000000, t, sizeof(t));
            format_date(floor_now(), f, sizeof(f));
            snprintf(why, sizeof(why), "time %s refused: more than a day before the last "
                     "verified time (%s)", t, f);
            err = why;
        } else {
            synced_delay_us = delay_us;
            retry_at_us = 0;
            retry_delay_ms = 0;
            rtc_check = false;
            apply_time(t_us, SRC_NTS);
            if (strict)                         // only a strict sync moves the floor
                floor_advance(t_us / 1000000);
            else                                // the clock is set now: dates can be checked
                dates_owed = step_was_unset;
            return;
        }
    } else if (timetrust_retry_relaxed(flags & NTS_SYNC_DATES_REFUSED, source != SRC_NONE,
                                       timesync_clock_verified(), nts_relaxed)) {
        // Refused on certificate dates alone, with a clock nothing has verified this boot: the
        // clock may be what is wrong. Once more at once, dates unchecked (§3.2).
        // Logged once the retry has started, so the log never claims one that didn't run.
        char d[12];
        format_date(now_us() / 1000000, d, sizeof(d));
        bool started = nts_sync_start(nts_server_used, true);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "nts: certificate dates refused with the clock "
                "unverified (from %s, %s); %s", source_name(source), d,
                started ? "retrying with dates unchecked"
                        : "not retried with dates unchecked: busy (an nts command is running)");
        if (started) {
            nts_running = true;
            nts_relaxed = true;
            return;
        }
    }

    // Failed. Retry automatically while the clock has no time, while the boot check's sync hasn't
    // worked, or for a periodic sync; a manual `timectl sync` on a set clock just reports.
    failed_us = time_us_64();
    snprintf(failed_why, sizeof(failed_why), "%s", err ? err : "?");
    if (source == SRC_NONE || rtc_check || nts_reason == WHY_PERIODIC) {
        retry_delay_ms = retry_delay_ms ? retry_delay_ms * 2 : RETRY_FIRST_MS;
        if (retry_delay_ms > RETRY_MAX_MS)
            retry_delay_ms = RETRY_MAX_MS;
        retry_at_us = time_us_64() + (uint64_t)retry_delay_ms * 1000;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "nts: sync with %s failed: %s; retrying in %lu s",
                nts_server_used, failed_why, (unsigned long)(retry_delay_ms / 1000));
    } else {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "nts: sync with %s failed: %s", nts_server_used, failed_why);
    }
}

// --- SNTP (only on request) ----------------------------------------------------------------------

// lwIP SNTP hooks (lwipopts.h); lwIP context.
void sos_sntp_set_time(unsigned int sec, unsigned int us) {
    sntp_reply.sec = sec;
    sntp_reply.us = us;
    sntp_reply.at_us = time_us_64();
    __dmb();
    sntp_reply.ready = true;
    loop_wake(WAKE_NET);
}

// The local clock, used for the request's transmit timestamp (which the reply must echo) and
// for round-trip compensation.
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    *sec = (unsigned int)tv.tv_sec;
    *us = (unsigned int)tv.tv_usec;
}

static void sntp_begin(void) {
    // lwIP keeps the pointer: copied here so it stays valid for the whole sync.
    snprintf(sntp_server, sizeof(sntp_server), "%s", SOS_NTP_SERVER);
    cyw43_arch_lwip_begin();
    if (!sntp_enabled()) {
        sntp_setoperatingmode(SNTP_OPMODE_POLL);
        sntp_setservername(0, sntp_server);
        sntp_init();
    }
    cyw43_arch_lwip_end();
    sntp_running = true;
    sntp_started_us = time_us_64();
    sntp_reply.ready = false;               // a reply left over from an earlier run doesn't count
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "sntp: requesting time from %s (unauthenticated)", sntp_server);
}

static void sntp_end(void) {
    cyw43_arch_lwip_begin();
    sntp_stop();
    cyw43_arch_lwip_end();
    sntp_running = false;
}

static void sntp_done(void) {
    if (time_us_64() - sntp_started_us > (uint64_t)SNTP_TIMEOUT_MS * 1000) {
        sntp_end();
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sntp: no reply from %s within %d s", sntp_server,
                SNTP_TIMEOUT_MS / 1000);
        return;
    }
    if (!sntp_reply.ready)
        return;
    uint32_t irq = save_and_disable_interrupts();
    int64_t reply_us = (int64_t)sntp_reply.sec * 1000000 + sntp_reply.us;
    uint64_t at_us = sntp_reply.at_us;
    sntp_reply.ready = false;
    restore_interrupts(irq);

    int64_t t_us = reply_us + (int64_t)(time_us_64() - at_us);
    if (!plausible(t_us / 1000000)) {
        char buf[24];
        timeconv_format(t_us / 1000000, buf, sizeof(buf));
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sntp: rejected implausible time %s UTC", buf);
        return;                                 // lwIP asks again after SNTP_UPDATE_DELAY
    }
    sntp_end();
    apply_time(t_us, SRC_SNTP);
}

// --- public --------------------------------------------------------------------------------------

// What rtc_init() did to the crystal load: logged once, when it changed it (CAP_SEL is kept by
// the coin cell, so the next boot finds it set), or when the chip didn't take it.
static void log_load(void) {
    char was[24], now[24], want[24];
    timeconv_format_load(was, sizeof(was), rtc_load_found());
    timeconv_format_load(now, sizeof(now), rtc_load());
    timeconv_format_load(want, sizeof(want), rtc_load_board());
    if (rtc_load() != rtc_load_board())
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "rtc: setting the crystal load to %s failed "
                "(it is %s)", want, now);
    else if (rtc_load_found() != rtc_load())
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "rtc: crystal load set to %s (was %s)", now, was);
}

void timesync_boot(void) {
    clock_restore();
#if !SOS_CARRIER_ADALOGGER
    // No carrier, no RTC: GP4/5 stay the user's (core/pins.c), and the time comes from NTS.
    rtc_boot_status = RTC_ABSENT;
    return;
#endif
    if (!rtc_init()) {
        rtc_boot_status = RTC_ABSENT;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, rtc_bus_pulled_up()
                ? "rtc: no answer on I2C (GP4/GP5, 0x68); the time will come from NTS"
                : "rtc: not found (no I2C pull-ups on GP4/GP5: Adalogger not attached?); "
                  "the time will come from NTS");
        return;
    }
    int64_t t;
    rtc_boot_status = rtc_read(&t);
    if (rtc_boot_status == RTC_OK && !plausible(t))
        rtc_boot_status = RTC_INVALID;
    if (rtc_boot_status != RTC_OK) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "rtc: %s; the time will come from NTS",
                rtc_status_str(rtc_boot_status));
        log_load();
        return;
    }
    set_clock_us(t * 1000000);
    source = SRC_RTC;
    rtc_boot_t = t;
    char buf[24];
    timeconv_format(t, buf, sizeof(buf));
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "rtc: %s UTC", buf);
    log_load();
    if (rtc_battery_low())
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "rtc: backup battery low; replace the CR1220");
}

_Static_assert(CONFIG_RTC_OFFSET_MIN == TIMECONV_CAL_STEPS_MIN &&
               CONFIG_RTC_OFFSET_MAX == TIMECONV_CAL_STEPS_MAX, "the setting holds register steps");

void timesync_cal_str(char *buf, unsigned len) {
    int steps = settings()->rtc_offset;
    if (!steps) {
        snprintf(buf, len, "off");
        return;
    }
    long mppm = (long)(steps < 0 ? -steps : steps) * TIMECONV_CAL_STEP_MPPM;
    snprintf(buf, len, "%s by %ld.%ld ppm", steps > 0 ? "slowed" : "sped up", mppm / 1000,
             mppm % 1000 / 100);
}

bool timesync_apply_cal(void) {
    int want = settings()->rtc_offset, have;
    if (rtc_read_offset(&have) && have == want)
        return true;
    if (rtc_boot_status == RTC_ABSENT)
        return false;                           // already reported at boot
    char cal[40];
    timesync_cal_str(cal, sizeof(cal));
    if (!rtc_write_offset(want)) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "rtc: setting the calibration failed");
        return false;
    }
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "rtc: calibration %s", cal);
    if (drift_measured) {                   // the rate measured was under the old calibration
        drift.rtc = TIMECONV_DRIFT_CAL_CHANGED;
        drift.cal_steps = want;
    }
    return true;
}

#ifdef SOS_TEST_COMMANDS
bool timesync_set_load(uint8_t load) {
    uint8_t was = rtc_load();
    bool ok = rtc_set_load(load);
    char from[24], to[24];
    timeconv_format_load(from, sizeof(from), was);
    timeconv_format_load(to, sizeof(to), rtc_load());
    if (rtc_load() != was) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "rtc: crystal load set to %s (was %s), by test "
                "command", to, from);
        if (drift_measured) {               // the rate measured was under the old load
            drift.rtc = TIMECONV_DRIFT_LOAD_CHANGED;
            drift.load = rtc_load();
        }
    }
    return ok;
}
#endif

void timesync_drift(timeconv_drift_t *out) {
    if (drift_measured) {
        *out = drift;
        if (drift.rtc == TIMECONV_DRIFT_BASELINE)       // set at the last sync: its age
            out->rtc_interval_s = (uint32_t)((time_us_64() - synced_us) / 1000000);
        return;
    }
    // No sync since boot: what the history sector says about the RTC's baseline.
    timeconv_drift_t d = {0};
    d.cal_steps = settings()->rtc_offset;
    d.load = rtc_load();
    d.rtc_present = rtc_boot_status != RTC_ABSENT;
    d.rtc = TIMECONV_DRIFT_NO_BASELINE;
    history_rec_t base;
    if (rtc_boot_status == RTC_OK && rtc_baseline(&base)) {
        d.rtc = timeconv_baseline(base.cal_steps, base.rtc_load, d.cal_steps, d.load);
        int64_t now = now_us() / 1000000;
        if (source != SRC_NONE && base.wall != HISTORY_NONE && now > base.wall)
            d.rtc_interval_s = (uint32_t)(now - base.wall);
    }
    *out = d;
}

bool timesync_clock_set(void) {
    return source != SRC_NONE;
}

bool timesync_clock_verified(void) {
    return source == SRC_NTS;
}

bool timesync_clock_checked(void) {
    timetrust_clock_t c = {
        .set = source != SRC_NONE,
        .from_rtc = source == SRC_RTC,
        .boot_checked = boot_checked,
        .check_owed = rtc_check,
        .network_possible = network_possible,
    };
    return timetrust_clock_checked(&c);
}

void timesync_network_possible(bool possible) {
    network_possible = possible;
}

// The boot check (§3.4), once, when the network first comes up (the setting it needs is loaded
// after timesync_boot()): an RTC time before the floor, or more than the window after it, asks
// for an NTS sync, retried until one is accepted. A healthy board's RTC is inside the window.
static void boot_check(void) {
    if (source != SRC_RTC || synced_us)
        return;
    unsigned hours = settings()->ntp_sync_hours;
    int64_t fl = floor_now();
    timetrust_rtc_t r = timetrust_boot_check(rtc_boot_t, fl, hours);
    if (r == TIMETRUST_RTC_OK)
        return;
    rtc_check = true;
    char rtc[24], date[12], what[48], win[12];
    timeconv_format(rtc_boot_t, rtc, sizeof(rtc));
    format_date(fl, date, sizeof(date));
    snprintf(what, sizeof(what), "%s (%s)",
             fl > SOS_BUILD_EPOCH ? "the last verified time" : "this firmware's build", date);
    if (r == TIMETRUST_RTC_BEFORE) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "time: the RTC's %s UTC is before %s; "
                "checking it with NTS", rtc, what);
    } else {
        timeconv_format_span(win, sizeof(win), (uint32_t)timetrust_window_s(hours));
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "time: the RTC's %s UTC is more than %s after %s; "
                "checking it with NTS", rtc, win, what);
    }
}

void timesync_network_up(void) {
    if (!boot_checked) {
        boot_checked = true;
        boot_check();
    }
    if (nts_running || sntp_running)
        return;                                 // timesync_poll() and nts_poll() say when
    if (retry_at_us && time_us_64() < retry_at_us) {
        loop_due(retry_at_us);
        return;
    }
    if (source == SRC_NONE) {
        start_nts(WHY_UNSET);
        return;
    }
    if (rtc_check) {
        start_nts(WHY_RTC_CHECK);
        return;
    }
    // Without this a board with no RTC and no periodic sync would never move its floor. Tried once:
    // the clock is set already.
    if (dates_owed) {
        if (start_nts(WHY_DATES))
            dates_owed = false;
        return;
    }
    // Periodic sync: one interval after the last accepted sync, or after boot if there was none
    // (the clock then came from the RTC). Not at boot: restarts would each ask the server for a
    // time the RTC already has.
    uint64_t interval = periodic_interval_us();
    if (interval && time_us_64() - periodic_us >= interval)
        start_nts(WHY_PERIODIC);
    else if (interval)
        loop_due(periodic_us + interval);
}

bool timesync_request_nts(void) {
    if (sntp_running)
        return false;
    if (nts_running) {
        if (nts_reason != WHY_PERIODIC && nts_reason != WHY_DATES)
            return false;
        nts_reason = WHY_MANUAL;                // take over a sync in progress that nobody asked for
        nts_cancelled = false;
        return true;
    }
    retry_at_us = 0;                            // a manual request skips any retry delay
    return start_nts(WHY_MANUAL);
}

// `start`, unless one was started less than TIMESYNC_GAP_S ago. `busy`: why it wouldn't start.
static const char *limited(bool (*start)(void), const char *busy) {
    static uint64_t last_us;                    // 0: none yet
    static char why[100];
    uint64_t now = time_us_64();
    if (last_us && now - last_us < (uint64_t)TIMESYNC_GAP_S * 1000000) {
        snprintf(why, sizeof(why), "the server was asked %u s ago (without root, and for scripts, "
                 "once in %u s at most)", (unsigned)((now - last_us) / 1000000), (unsigned)TIMESYNC_GAP_S);
        return why;
    }
    if (!start())
        return busy;
    last_us = now;
    return NULL;
}

const char *timesync_request_nts_limited(void) {
    return limited(timesync_request_nts, "a sync is already running");
}

static bool start_ke(void) {
    return nts_ke_start(NULL);
}

const char *timesync_nts_ke_limited(void) {
    return limited(start_ke, "a key exchange or query is already running");
}

static bool default_is_wifi(void) {
    cyw43_arch_lwip_begin();
    bool yes = route_out_default() == FW_WIFI;
    cyw43_arch_lwip_end();
    return yes;
}

const char *timesync_request_sntp(void) {
    if (!board_radio_ok())                      // no lwIP without the chip (#546)
        return "no network: the Wi-Fi chip didn't start at boot";
    if (nts_running || sntp_running)
        return "a sync is already running";
    // lwIP's client, whose socket and lookup can't be tied to Wi-Fi (docs/design/routing.md §5).
    if (!default_is_wifi())
        return "it can't be done while the default route isn't Wi-Fi's ('route'); 'timectl sync' can";
    sntp_begin();
    return NULL;
}

int64_t timesync_floor(void) {
    return floor_now();
}

int64_t timesync_build_time(void) {
    return SOS_BUILD_EPOCH;
}

bool timesync_floor_reset(void) {
    floor_load();
    // The newest record counts: one with the build time stands for none.
    if (floor_stored > SOS_BUILD_EPOCH && !history_nts_floor((uint32_t)SOS_BUILD_EPOCH, true))
        return false;
    floor_stored = 0;
    floor_t = SOS_BUILD_EPOCH;
    return true;
}

timesync_set_t timesync_set_by_hand(int64_t t) {
    // A sync's result is an offset from the clock as it was: setting the clock under it would
    // make that sync step it wrong.
    if (nts_running || sntp_running)
        return TIMESYNC_SET_BUSY;
    if (!plausible(t))
        return TIMESYNC_SET_RANGE;
    char was[32] = "not set", to[24];
    if (source != SRC_NONE) {
        timeconv_format(now_us() / 1000000, was, sizeof(was));
        snprintf(was + strlen(was), sizeof(was) - strlen(was), " UTC");
    }
    set_clock_us(t * 1000000);
    source = SRC_CONSOLE;                       // unverified: the next NTS sync may correct it
    by_hand = true;
    dates_owed = false;                         // not over the person's time at once
    // No drift measurement spans it: the record below, never confirmed, ends the RTC's baseline,
    // and the next sync starts a new one.
    drift_measured = false;
    bool rtc_ok = rtc_write(t);
    history_rtc_by_hand((uint32_t)t, settings()->rtc_offset, rtc_load());
    timeconv_format(t, to, sizeof(to));
    log_msg(SOS_LOG_DAEMON | (rtc_ok ? SOS_LOG_NOTICE : SOS_LOG_WARNING),
            "time: set by hand to %s UTC (was %s)%s", to, was, rtc_ok ? "" : "; rtc not updated");
    return rtc_ok ? TIMESYNC_SET_OK : TIMESYNC_SET_NO_RTC;
}

#ifdef SOS_TEST_COMMANDS
bool timesync_rtc_set(int64_t t) {
    bool ok = rtc_write(t);
    // The RTC no longer runs from the last sync's time: end the drift baseline, as time set does.
    if (ok)
        history_rtc_by_hand((uint32_t)t, settings()->rtc_offset, rtc_load());
    char buf[24];
    timeconv_format(t, buf, sizeof(buf));
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "rtc: set to %s UTC by test command%s (the clock "
            "is unchanged)", buf, ok ? "" : " failed");
    return ok;
}
#endif

// Whether another sync will come by itself and can use the keys of the last one. (The second one,
// WHY_DATES, makes its own exchange: those keys came from one with dates unchecked.)
static bool keys_wanted(void) {
    return source == SRC_NONE || rtc_check || periodic_interval_us();
}

void timesync_poll(void) {
    static bool were_wanted;
    bool ended = false;
    if (nts_running) {
        // Periodic sync turned off while it runs: let it finish, but don't use the result.
        if (nts_reason == WHY_PERIODIC && !settings()->ntp_sync_hours)
            nts_cancelled = true;
        nts_done();
        ended = !nts_running;
    }
    // Forgotten after a sync, and once `timectl auto off` or `timectl set` ends the wait for the next.
    // Not at any time: `nts query` uses those of an `nts ke`.
    bool wanted = keys_wanted();
    if (!wanted && (ended || (were_wanted && !nts_running)))
        nts_forget_keys();
    were_wanted = wanted;
    if (sntp_running)
        sntp_done();
    if (sntp_running)                           // its reply wakes the loop; else its timeout
        loop_due(sntp_started_us + (uint64_t)SNTP_TIMEOUT_MS * 1000);
}

static void print_duration(shell_t *sh, uint64_t us) {
    uint64_t s = us / 1000000;
    if (s < 120)
        shell_printf(sh, "%llus", (unsigned long long)s);
    else if (s < 7200)
        shell_printf(sh, "%llum", (unsigned long long)(s / 60));
    else if (s < 172800)
        shell_printf(sh, "%lluh", (unsigned long long)(s / 3600));
    else
        shell_printf(sh, "%llud", (unsigned long long)(s / 86400));
}

// A countdown: rounded up, in two units from 2 h up, so "next in" doesn't read 23h for
// the first hour of a 24 h interval.
static void print_countdown(shell_t *sh, uint64_t us) {
    char buf[24];
    timeconv_format_countdown(buf, sizeof(buf), (us + 999999) / 1000000);
    shell_printf(sh, "%s", buf);
}

static uint32_t seconds_since(uint64_t then_us, uint64_t now) {
    uint64_t s = (now - then_us) / 1000000;
    return s >= TIMESYNC_NEVER ? TIMESYNC_NEVER - 1 : (uint32_t)s;
}

void timesync_info(timesync_info_t *info) {
    uint64_t now = time_us_64();
    *info = (timesync_info_t){
        .source = source_name(source),
        .syncing = nts_running ? nts_server_used : sntp_running ? sntp_server : NULL,
        .syncing_sntp = !nts_running && sntp_running,
        .synced_ago_s = synced_us ? seconds_since(synced_us, now) : TIMESYNC_NEVER,
        .step_set = step_was_unset,
        .step_ms = step_ms,
        .delay_ms = synced_delay_us / 1000,
        .failed_ago_s = failed_us ? seconds_since(failed_us, now) : TIMESYNC_NEVER,
        .failed_why = failed_us ? failed_why : NULL,
        .retry_in_s = failed_us && retry_at_us > now ? (uint32_t)((retry_at_us - now) / 1000000) : 0,
        .server = configured_server(),
        .server_default = !settings()->ntp_server[0],
        .auto_hours = settings()->ntp_sync_hours,
    };
}

// "drift:  rtc +92.0+-13 ppm in 22 h (no cal); xosc -1.8+-0.6 ppm in 24 h": the rates the last
// sync measured (positive: running fast), or what is still needed for them.
static void print_drift(shell_t *sh) {
    timeconv_drift_t d;
    timesync_drift(&d);
    char cal[40], rate[24], span[12];
    timeconv_format_setup(cal, sizeof(cal), d.cal_steps, d.load);
    shell_printf(sh, "drift:  ");
    if (!d.rtc_present) {
        shell_printf(sh, "no rtc");
    } else if (d.rtc == TIMECONV_DRIFT_MEASURED) {
        timeconv_format_rate(rate, sizeof(rate), timeconv_rate_mppm(d.rtc_err_ms, d.rtc_interval_s),
                             timeconv_rate_mppm(d.rtc_unc_ms, d.rtc_interval_s));
        timeconv_format_span(span, sizeof(span), d.rtc_interval_s);
        shell_printf(sh, "rtc %s in %s (%s)", rate, span, cal);
    } else if (d.rtc == TIMECONV_DRIFT_BASELINE) {
        shell_printf(sh, "rtc measured at the next sync (%s)", cal);
    } else if (d.rtc == TIMECONV_DRIFT_CAL_CHANGED) {
        shell_printf(sh, "rtc measured after the next sync (calibration changed)");
    } else if (d.rtc == TIMECONV_DRIFT_LOAD_CHANGED) {
        shell_printf(sh, "rtc measured after the next sync (crystal load changed)");
    } else {
        shell_printf(sh, "rtc measured after two syncs");
    }
    if (d.xosc) {
        timeconv_format_rate(rate, sizeof(rate), timeconv_rate_mppm(d.xosc_err_ms, d.xosc_interval_s),
                             timeconv_rate_mppm(d.xosc_unc_ms, d.xosc_interval_s));
        timeconv_format_span(span, sizeof(span), d.xosc_interval_s);
        shell_printf(sh, "; xosc %s in %s", rate, span);
    }
    shell_printf(sh, "\n");
}

void timesync_status(shell_t *sh) {
    char buf[24];
    static const char *const names[] = {"not set", "from rtc, not verified since boot",
                                         "from nts, authenticated", "from sntp, unauthenticated",
                                         "set by hand, not verified since boot"};
    if (source == SRC_NONE) {
        shell_printf(sh, "time:   not set\n");
    } else {
        timeconv_format(now_us() / 1000000, buf, sizeof(buf));
        shell_printf(sh, "time:   %s UTC (%s)\n", buf, names[source]);
        tzzone_print_local(sh, now_us() / 1000000);
    }

    int64_t t;
    rtc_status_t st = rtc_read(&t);
    if (st == RTC_OK) {
        timeconv_format(t, buf, sizeof(buf));
        shell_printf(sh, "rtc:    %s UTC%s", buf, rtc_battery_low() ? ", backup battery low" : "");
    } else {
        shell_printf(sh, "rtc:    %s", rtc_status_str(st));
    }
    if (rtc_load()) {
        char load[24], want[24];
        timeconv_format_load(load, sizeof(load), rtc_load());
        timeconv_format_load(want, sizeof(want), rtc_load_board());
        shell_printf(sh, "; crystal load %s", load);
        if (rtc_load() != rtc_load_board())
            shell_printf(sh, " (the board's is %s)", want);
    }
    shell_printf(sh, "\n");

    // The saved calibration, and whether the RTC has it (it can't if the chip is absent).
    char cal[40];
    int steps, want = settings()->rtc_offset;
    timesync_cal_str(cal, sizeof(cal));
    bool applied = rtc_read_offset(&steps) ? steps == want : want == 0;
    shell_printf(sh, "cal:    %s%s\n", cal, applied ? "" : " (not in the RTC)");

    print_drift(sh);

    uint64_t now = time_us_64();
    shell_printf(sh, "sync:   ");
    if (nts_running) {
        shell_printf(sh, "running with %s (", nts_server_used);
        print_duration(sh, now - nts_started_us);
        shell_printf(sh, ")");
    } else if (sntp_running) {
        shell_printf(sh, "sntp running with %s (", sntp_server);
        print_duration(sh, now - sntp_started_us);
        shell_printf(sh, ")");
    } else if (synced_us) {
        shell_printf(sh, "%s ", synced_src == SRC_SNTP ? "sntp" : "nts");
        print_duration(sh, now - synced_us);
        char step[40];
        format_step(step, sizeof(step));
        shell_printf(sh, " ago, %s", step);
        if (synced_src == SRC_NTS)
            shell_printf(sh, ", delay %lld ms", (long long)(synced_delay_us / 1000));
    } else {
        shell_printf(sh, "not synced since boot");
    }
    shell_printf(sh, "\n");
    if (failed_us) {
        shell_printf(sh, "failed: ");
        print_duration(sh, now - failed_us);
        shell_printf(sh, " ago: %s", failed_why);
        if (retry_at_us && retry_at_us > now) {
            shell_printf(sh, "; retry in ");
            print_countdown(sh, retry_at_us - now);
        }
        shell_printf(sh, "\n");
    }
    shell_printf(sh, "server: %s (NTS)%s%s\n", configured_server(),
                 settings()->ntp_server[0] ? "" : ", build default",
                 !board_radio_ok() || default_is_wifi() ? "" : ", asked over Wi-Fi whatever the routes");

    uint64_t interval = periodic_interval_us();
    if (!interval) {
        shell_printf(sh, "auto:   off\n");
    } else {
        shell_printf(sh, "auto:   every %u h", (unsigned)settings()->ntp_sync_hours);
        if (!nts_running) {
            uint64_t elapsed = now - periodic_us;
            shell_printf(sh, ", next in ");
            print_countdown(sh, elapsed < interval ? interval - elapsed : 0);
        }
        shell_printf(sh, "\n");
    }
}
