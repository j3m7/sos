// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs removal trace's board side (files/fsops.h). Test builds only.
//
// The log file is made once, before a soak, by `sd fsops prealloc <MB>`: that many MB of zeros,
// written in the background. The records then overwrite it in place, from its first zero byte:
// the file never grows, so writing the trace allocates no clusters while the soak runs (and
// nothing is ever renamed or removed for it). A boot finds where the text ends again by a
// binary search for the first zero byte (the records hold none).

#if !SOS_HAVE_FSOPS || !defined(SOS_TEST_COMMANDS)
#error "fsops.c is a test tool: only with -DSOS_FSOPS_LOG=ON, which needs -DSOS_TEST_COMMANDS=ON"
#endif

#include "files/fsops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "core/loopwake.h"
#include "files/sdcard.h"
#include "fs/fat/fsops_ff.h"
#include "time/timesync.h"

#define LOG_PATH "/sys/log/fsops.log"
#define PREALLOC_MAX_MB 1024u
#define SHOW_DEFAULT 20
#define FLUSH_US 1000000u               // at most once a second...
#define FLUSH_SOON (FSOPS_RING / 2)     // ...unless half the ring waits
#define FLUSH_BUDGET_US 50000u          // a flush's time in one pass; the rest waits a pass
#define FILL_CHUNKS 8                   // 2 KB writes of zeros per pass while preallocating

typedef enum {
    LOG_UNKNOWN,                        // not looked at since boot (or since the card came back)
    LOG_NONE,                           // no file: the records stay in RAM only
    LOG_FILLING,                        // `sd fsops prealloc` writing its zeros
    LOG_READY,
    LOG_FULL,                           // written to its end: RAM only from here
    LOG_ERROR,
} log_state_t;

static const char *const state_names[] = {"not looked at yet", "none", "being preallocated",
                                          "ready", "FULL", "error"};

static log_state_t state;
static uint32_t size, wpos;             // the file's size, and where its text ends
static uint32_t flushed;                // the last record written to the file
static uint32_t lost;                   // records gone from RAM before they were written
static uint32_t write_fails;
static uint64_t next_us;
static FIL fill;                        // open while LOG_FILLING
static uint32_t fill_target;
static char buf[2048];

uint64_t fsops_port_now_us(void) {
    return time_us_64();
}

void fsops_port_mismatch(const fsops_rec_t *r) {
    // Inside a FatFs call: log_msg() only stores the lines (LOG_LINE_MAX each); the main loop
    // prints and writes them, and the card takes no more writes, so the console and `sd fsops`
    // are where they are seen.
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
            "fsops: MISMATCH (%s) record %lu, cluster %lu: card writes refused from now on "
            "(sd fsops)", fsops_why_name(r->why), (unsigned long)r->seq, (unsigned long)r->clst);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "fsops: %s [%s]", r->text, r->ctx);
}

// The record's UTC time, from its microseconds since boot; "-" while the clock isn't set.
static void wall(const fsops_rec_t *r, char *out, size_t n) {
    if (!timesync_clock_set()) {
        snprintf(out, n, "-");
        return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t at = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec - (int64_t)(time_us_64() - r->us);
    time_t s = (time_t)(at / 1000000);
    struct tm tm;
    gmtime_r(&s, &tm);
    snprintf(out, n, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(at % 1000000 / 1000));
}

// One record as a line (ending in '\n'); its length.
static int format(const fsops_rec_t *r, char *out, size_t n) {
    char t[32];
    wall(r, t, sizeof t);
    int k = snprintf(out, n, "%lu %s %llu %s%s%s dir=%lu set=%lu..%lu clst=%lu pclst=%lu "
                     "size=%lu stat=%u res=%u ctx=\"%s\" %s\n", (unsigned long)r->seq, t,
                     (unsigned long long)r->us, fsops_kind_name(r->kind), r->why ? ":" : "",
                     fsops_why_name(r->why), (unsigned long)r->dir, (unsigned long)r->ofs,
                     (unsigned long)r->last, (unsigned long)r->clst, (unsigned long)r->pclst,
                     (unsigned long)r->size, r->stat, r->res, r->ctx, r->text);
    return k < 0 ? 0 : k >= (int)n ? (int)n - 1 : k;
}

// Records not written and no longer in RAM, counted and passed over.
static void skip_lost(uint32_t seq) {
    while (flushed < seq && !fsops_ff_rec(flushed + 1)) {
        lost++;
        flushed++;
    }
}

// From now on every record is to be written (older ones aren't counted as lost).
static void start_ready(void) {
    state = wpos >= size ? LOG_FULL : LOG_READY;
    flushed = fsops_ff_stats().seq;
    lost = 0;
}

// After a boot: is there a file, and where does its text end?
static void find_end(void) {
    FIL f;
    FRESULT fr = f_open(&f, LOG_PATH, FA_READ);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        state = LOG_NONE;
        return;
    }
    if (fr != FR_OK) {
        state = LOG_ERROR;
        return;
    }
    size = (uint32_t)f_size(&f);
    uint32_t lo = 0, hi = size;         // bytes before lo aren't zero; the byte at hi is (or end)
    while (lo < hi && fr == FR_OK) {
        uint32_t mid = lo + (hi - lo) / 2;
        BYTE b = 0;
        UINT got = 0;
        fr = f_lseek(&f, mid);
        if (fr == FR_OK)
            fr = f_read(&f, &b, 1, &got);
        if (b)
            lo = mid + 1;
        else
            hi = mid;
    }
    f_close(&f);
    if (fr != FR_OK) {
        state = LOG_ERROR;
        return;
    }
    wpos = lo;
    start_ready();
}

static void fill_step(void) {
    memset(buf, 0, sizeof buf);
    FRESULT fr = FR_OK;
    for (int i = 0; i < FILL_CHUNKS && size < fill_target && fr == FR_OK; i++) {
        UINT n = fill_target - size < sizeof buf ? fill_target - size : sizeof buf, done = 0;
        fr = f_write(&fill, buf, n, &done);
        if (fr == FR_OK && done != n)
            fr = FR_DENIED;             // the card is full
        size += done;
    }
    if (fr == FR_OK && size < fill_target)
        return;
    FRESULT cr = f_close(&fill);
    if (fr == FR_OK)
        fr = cr;
    if (fr != FR_OK) {
        state = LOG_ERROR;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "fsops: preallocating " LOG_PATH " failed "
                "(%d) at %lu bytes", (int)fr, (unsigned long)size);
        return;
    }
    wpos = 0;
    start_ready();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "fsops: " LOG_PATH " ready (%lu MB)",
            (unsigned long)(size >> 20));
}

// Whole lines into buf, from the record after `flushed`: their length; *upto the last one in.
static size_t gather(uint32_t seq, uint32_t *upto) {
    size_t len = 0;
    uint32_t q = flushed;
    while (q < seq) {
        const fsops_rec_t *r = fsops_ff_rec(q + 1);
        if (!r)
            break;                      // gone meanwhile: skip_lost() takes it next time
        char line[320];
        int k = format(r, line, sizeof line);
        if (len + (size_t)k > sizeof buf || wpos + len + (size_t)k > size)
            break;
        memcpy(buf + len, line, (size_t)k);
        len += (size_t)k;
        q++;
    }
    *upto = q;
    return len;
}

static void flush(void) {
    fsops_stats_t s = fsops_ff_stats();
    uint64_t t0 = time_us_64();
    FSOPS_OWNER("fsops-flush");
    FIL f;
    FRESULT fr = f_open(&f, LOG_PATH, FA_WRITE);
    if (fr != FR_OK) {
        if (!write_fails++)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "fsops: opening " LOG_PATH " failed (%d)",
                    (int)fr);
        return;
    }
    while (fr == FR_OK && time_us_64() - t0 < FLUSH_BUDGET_US) {
        skip_lost(s.seq);
        if (flushed >= s.seq)
            break;
        uint32_t upto;
        size_t len = gather(s.seq, &upto);
        if (!len) {
            state = LOG_FULL;           // the next line doesn't fit
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "fsops: " LOG_PATH " is full: records "
                    "stay in RAM only (sd fsops)");
            break;
        }
        UINT done = 0;
        fr = f_lseek(&f, wpos);
        if (fr == FR_OK)
            fr = f_write(&f, buf, (UINT)len, &done);
        if (fr == FR_OK && done != len)
            fr = FR_INT_ERR;            // can't be: the file is long enough
        if (fr == FR_OK) {              // a failed write is redone at the same place
            wpos += (uint32_t)len;
            flushed = upto;
        }
    }
    FRESULT cr = f_close(&f);
    if (fr == FR_OK)
        fr = cr;
    if (fr != FR_OK && !write_fails++)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "fsops: writing " LOG_PATH " failed (%d)",
                (int)fr);
}

void fsops_poll(void) {
    if (!sdcard_mounted()) {
        if (state == LOG_FILLING)
            state = LOG_ERROR;          // its FIL went with the card
        else if (state != LOG_ERROR)
            state = LOG_UNKNOWN;        // looked at again when it's back
        return;
    }
    fsops_stats_t s = fsops_ff_stats();
    if (s.latched)
        return;                         // the card takes no writes; the RAM keeps the records
    if (state == LOG_UNKNOWN) {
        FSOPS_OWNER("fsops-flush");
        find_end();
    }
    if (state == LOG_FILLING) {
        FSOPS_OWNER("fsops-flush");
        fill_step();
        if (state == LOG_FILLING)
            loop_due_now();             // its next fill step: card work, no event
        return;
    }
    if (state != LOG_READY || s.seq == flushed)
        return;
    uint64_t now = time_us_64();
    if (now < next_us && s.seq - flushed < FLUSH_SOON) {
        loop_due(next_us);              // a record put in sooner than half full waits for this
        return;
    }
    next_us = now + FLUSH_US;
    flush();
}

static void prealloc(shell_t *sh, const char *mb_text) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd fsops prealloc");
        return;
    }
    char *end;
    unsigned long mb = mb_text ? strtoul(mb_text, &end, 10) : 0;
    if (!mb_text || *end || mb == 0 || mb > PREALLOC_MAX_MB) {
        shell_eprintf(sh, "usage: sd fsops prealloc <MB, 1 to %u>\n", PREALLOC_MAX_MB);
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mounted() || state == LOG_FILLING) {
        shell_eprintf(sh, "sd fsops prealloc: %s\n", state == LOG_FILLING ? "already running"
                      : "no card");
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "sd: fsops prealloc %lu MB asked (a test file on the card)", mb);
    FRESULT fr = f_open(&fill, LOG_PATH, FA_CREATE_NEW | FA_WRITE);
    if (fr != FR_OK) {
        shell_eprintf(sh, "sd fsops prealloc: %s (%d)\n", fr == FR_EXIST ? LOG_PATH " exists: "
                      "remove it first (before the soak's directories are made)" : "can't "
                      "create " LOG_PATH, (int)fr);
        shell_job_failed(sh);
        return;
    }
    size = 0;
    fill_target = (uint32_t)mb << 20;
    state = LOG_FILLING;
    shell_printf(sh, "fsops: writing %lu MB of zeros to " LOG_PATH " in the background; "
                 "`sd fsops` says when it's ready\n", mb);
}

void fsops_command(shell_t *sh, const char *arg, const char *arg2) {
    if (arg && !strcmp(arg, "prealloc")) {
        prealloc(sh, arg2);
        return;
    }
    bool all = arg && !strcmp(arg, "all");
    if (arg && !all) {
        shell_eprintf(sh, "usage: sd fsops [all | prealloc <MB>]\n");
        shell_job_failed(sh);
        return;
    }
    fsops_stats_t s = fsops_ff_stats();
    // Not yet written and gone from RAM since the last flush: lost too.
    uint32_t waiting = s.seq - flushed;
    uint32_t gone = state == LOG_READY && waiting > FSOPS_RING ? waiting - FSOPS_RING : 0;
    shell_printf(sh, "fsops: unlinks %lu, renames %lu, truncs %lu; removes %lu, chains %lu "
                 "(alone %lu), ftruncs %lu\n", (unsigned long)s.unlinks,
                 (unsigned long)s.renames, (unsigned long)s.truncs, (unsigned long)s.removes,
                 (unsigned long)s.chains, (unsigned long)s.chains_alone,
                 (unsigned long)s.ftruncs);
    shell_printf(sh, "fsops: mismatches %lu, refused %lu, latched %s; records %lu, written %lu, "
                 "lost %lu, write failures %lu\n", (unsigned long)s.mismatches,
                 (unsigned long)s.refused, s.latched ? "YES" : "no", (unsigned long)s.seq,
                 (unsigned long)flushed, (unsigned long)(lost + gone),
                 (unsigned long)write_fails);
    if (state == LOG_FILLING)
        shell_printf(sh, "fsops: log " LOG_PATH ": being preallocated, %lu of %lu MB\n",
                     (unsigned long)(size >> 20), (unsigned long)(fill_target >> 20));
    else
        shell_printf(sh, "fsops: log " LOG_PATH ": %s, %lu of %lu bytes used\n",
                     state_names[state], (unsigned long)wpos, (unsigned long)size);
    uint32_t n = all ? FSOPS_RING : SHOW_DEFAULT;
    uint32_t from = s.seq > n ? s.seq - n + 1 : 1;
    for (uint32_t q = from; q <= s.seq; q++) {
        const fsops_rec_t *r = fsops_ff_rec(q);
        if (!r)
            continue;
        char line[320];
        int k = format(r, line, sizeof line);
        // shell_printf() takes up to 255 bytes a call
        for (int at = 0; at < k; at += 200)
            shell_printf(sh, "%.*s", k - at < 200 ? k - at : 200, line + at);
    }
}
