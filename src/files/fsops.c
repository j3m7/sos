// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs removal trace's board side (files/fsops.h). Test builds only.

#if !SOS_HAVE_FSOPS || !defined(SOS_TEST_COMMANDS)
#error "fsops.c is a test tool: only with -DSOS_FSOPS_LOG=ON, which needs -DSOS_TEST_COMMANDS=ON"
#endif

#include "files/fsops.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "files/sdcard.h"
#include "time/timesync.h"

#define LOG_PATH "/sys/log/fsops.log"
#define LOG_CAP (16u << 20)             // no rotation (it would remove files): stop at 16 MB
#define SHOW_DEFAULT 20

static uint32_t flushed;                // the last record written to the file
static uint32_t lost;                   // records overwritten in RAM before they were written
static uint32_t write_fails;
static bool capped;
static uint64_t next_us;

uint64_t fsops_port_now_us(void) {
    return time_us_64();
}

void fsops_port_mismatch(const fsops_rec_t *r) {
    // Inside a FatFs call: log_msg() only stores the line; the main loop prints and writes it.
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
            "fsops: MISMATCH (%s) record %lu: dir %lu, set %lu..%lu, cluster %lu: %s [%s]; card "
            "writes refused from now on", fsops_why_name(r->why), (unsigned long)r->seq,
            (unsigned long)r->dir, (unsigned long)r->ofs, (unsigned long)r->last,
            (unsigned long)r->clst, r->text, r->ctx);
}

// The record's UTC time, from its microseconds since boot; "-" while the clock isn't set.
static void wall(const fsops_rec_t *r, char *buf, size_t n) {
    if (!timesync_clock_set()) {
        snprintf(buf, n, "-");
        return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t at = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec - (int64_t)(time_us_64() - r->us);
    time_t s = (time_t)(at / 1000000);
    struct tm tm;
    gmtime_r(&s, &tm);
    snprintf(buf, n, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(at % 1000000 / 1000));
}

// One record as a line (ending in '\n'); its length.
static int format(const fsops_rec_t *r, char *buf, size_t n) {
    char t[32];
    wall(r, t, sizeof t);
    int k = snprintf(buf, n, "%lu %s %llu %s%s%s dir=%lu set=%lu..%lu clst=%lu pclst=%lu "
                     "size=%lu stat=%u res=%u ctx=\"%s\" %s\n", (unsigned long)r->seq, t,
                     (unsigned long long)r->us, fsops_kind_name(r->kind), r->why ? ":" : "",
                     fsops_why_name(r->why), (unsigned long)r->dir, (unsigned long)r->ofs,
                     (unsigned long)r->last, (unsigned long)r->clst, (unsigned long)r->pclst,
                     (unsigned long)r->size, r->stat, r->res, r->ctx, r->text);
    return k < 0 ? 0 : k >= (int)n ? (int)n - 1 : k;
}

void fsops_poll(void) {
    fsops_stats_t s = fsops_ff_stats();
    if (s.seq == flushed || capped || s.latched || !sdcard_mounted())
        return;                         // latched: the card takes no writes, the RAM keeps them
    uint64_t now = time_us_64();
    if (now < next_us)
        return;
    next_us = now + 1000000;
    static char buf[2048];
    size_t len = 0;
    uint32_t seq = flushed;
    while (seq < s.seq) {
        const fsops_rec_t *r = fsops_ff_rec(seq + 1);
        if (!r) {                       // overwritten before this flush
            lost++;
            seq++;
            continue;
        }
        char line[320];
        int k = format(r, line, sizeof line);
        if (len + (size_t)k > sizeof buf)
            break;
        memcpy(buf + len, line, (size_t)k);
        len += (size_t)k;
        seq++;
    }
    if (!len) {
        flushed = seq;
        return;
    }
    FSOPS_OWNER("fsops-flush");
    FIL f;
    UINT done = 0;
    FRESULT fr = f_open(&f, LOG_PATH, FA_OPEN_APPEND | FA_WRITE);
    if (fr == FR_OK) {
        fr = f_write(&f, buf, (UINT)len, &done);
        if (f_size(&f) >= LOG_CAP)
            capped = true;
        FRESULT cr = f_close(&f);
        if (fr == FR_OK)
            fr = cr;
    }
    if (fr == FR_OK && done == len) {
        flushed = seq;
        if (capped)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "fsops: " LOG_PATH " reached %u MB: "
                    "records stay in RAM only (sd fsops)", LOG_CAP >> 20);
    } else if (!write_fails++) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "fsops: writing " LOG_PATH " failed (%d)",
                (int)fr);
    }
}

void fsops_command(shell_t *sh, const char *arg) {
    bool all = arg && !strcmp(arg, "all");
    if (arg && !all) {
        shell_eprintf(sh, "usage: sd fsops [all]\n");
        shell_job_failed(sh);
        return;
    }
    fsops_stats_t s = fsops_ff_stats();
    shell_printf(sh, "fsops: unlinks %lu, renames %lu, truncs %lu, removes %lu, chains %lu "
                 "(alone %lu)\n", (unsigned long)s.unlinks, (unsigned long)s.renames,
                 (unsigned long)s.truncs, (unsigned long)s.removes, (unsigned long)s.chains,
                 (unsigned long)s.chains_alone);
    shell_printf(sh, "fsops: mismatches %lu, refused %lu, latched %s; records %lu, written %lu, "
                 "lost %lu, write failures %lu%s\n", (unsigned long)s.mismatches,
                 (unsigned long)s.refused, s.latched ? "YES" : "no", (unsigned long)s.seq,
                 (unsigned long)flushed, (unsigned long)lost, (unsigned long)write_fails,
                 capped ? ", file capped" : "");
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
