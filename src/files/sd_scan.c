// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd scan [<from> [<count>]]` (docs/design/card-jobs.md §6): every sector of the card read raw
// on core 1, as a card job (files/card_job.h). The reading and judging are files/scan.c's.

#include "files/sd_scan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/card_job.h"
#include "files/scan.h"
#include "files/sdcard.h"
#include "files/sdstat.h"
#include "shell/progline.h"

typedef struct {
    uint8_t buf[SCAN_BLOCK * SCAN_SECTOR];      // first: the DMA target, word aligned
    scan_t scan;
    uint64_t from, count;
} scan_work_t;

// --- core 1 ------------------------------------------------------------------------------------

// Each read is a beat for the `core1` health check: a failed block's sectors, read one at a time
// on a card that times out (6 s each), must not look like one long call.
static bool read_raw(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    card_job_beat(ctx);
    return sdcard_hold_read_raw(lba, n, buf);
}

// The driver's retried errors: written by the card's holder, which is this core now.
static uint32_t retries(void *ctx) {
    (void)ctx;
    const sdcard_ctr_t *c = &sdstat.since_boot;
    return c->crc + c->cmd + c->write + c->timeout;
}

static uint64_t now_us(void *ctx) {
    (void)ctx;
    return time_us_64();
}

static bool stop(void *ctx) {
    (void)ctx;
    return card_job_stop_asked();
}

static void say(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

static void run(card_job_t *job) {
    scan_work_t *w = job->work;
    scan_t *s = &w->scan;
    s->read = read_raw;
    s->retries = retries;
    s->now_us = now_us;
    s->line = say;
    s->stop = stop;
    s->ctx = job;
    s->buf = w->buf;
    s->card_sectors = job->sectors;
    scan_start(s);
    uint64_t lba = w->from, end = w->from + w->count;
    uint64_t t0 = time_us_64();
    while (lba < end) {
        uint32_t n = end - lba < SCAN_BLOCK ? (uint32_t)(end - lba) : SCAN_BLOCK;
        bool on = scan_block(s, lba, n);
        lba = s->next;                          // past what was judged, if it stopped mid-block
        job->done = lba - w->from;
        if (!on)
            break;                              // stopped, or the card stopped answering
    }
    scan_finish(s);
    uint64_t us = time_us_64() - t0;
    uint64_t scanned = lba - w->from;
    if (lba < end) {
        unsigned pct = (unsigned)(scanned * 100 / w->count);
        char more[24] = "";                     // a range given: the rest of it, not the card
        if (end < job->sectors)
            snprintf(more, sizeof(more), " %llu", (unsigned long long)(end - lba));
        card_job_say(job, "%s at sector %llu (%u%%): 'sd scan %llu%s' goes on from there",
                     s->gave_up ? "the card stopped answering" : "stopped",
                     (unsigned long long)lba, pct, (unsigned long long)lba, more);
    }
    char size[PROGLINE_FMT], took[PROGLINE_FMT], rate[PROGLINE_FMT], problems[96];
    if (s->failed || s->retried || s->slow)
        snprintf(problems, sizeof(problems), "%llu failed, %llu retried, %llu slow",
                 (unsigned long long)s->failed, (unsigned long long)s->retried,
                 (unsigned long long)s->slow);
    else
        snprintf(problems, sizeof(problems), "no failed, retried or slow reads");
    uint64_t bytes = scanned * SCAN_SECTOR;
    snprintf(job->summary, sizeof(job->summary), "scanned %llu sectors (%s) in %s, %s/s: %s",
             (unsigned long long)scanned, progline_size(size, bytes), progline_time(took, us),
             progline_size(rate, (uint64_t)progline_rate_kbs(bytes, us) * 1024), problems);
    job->failed = s->failed || lba < end;
}

static const card_job_ops_t scan_ops = {
    .kind = CARD_JOB_KIND("sd scan"),
    .name = "sd scan",
    .mode = SDCARD_HOLD_RAW,
    .unit = "sectors",
    .unit_bytes = SCAN_SECTOR,
    .run = run,
};

// --- core 0 ------------------------------------------------------------------------------------

// A whole number of sectors, or false.
static bool parse(const char *s, uint64_t *out) {
    if (!s || !*s)
        return false;
    char *end;
    unsigned long long v = strtoull(s, &end, 10);
    if (*end || s[0] == '-' || s[0] == '+')
        return false;
    *out = v;
    return true;
}

void sd_scan_command(shell_t *sh, const char *from_arg, const char *count_arg, bool extra) {
    uint64_t from = 0, count = 0;
    if (extra || (from_arg && !parse(from_arg, &from)) || (count_arg && !parse(count_arg, &count)) ||
        (count_arg && count == 0)) {
        shell_eprintf(sh, "usage: sd scan [<from> [<count>]]\n");
        shell_job_misused(sh);
        return;
    }
    card_job_t *job = card_job_begin(sh, &scan_ops, sizeof(scan_work_t));
    if (!job)
        return;
    uint64_t sectors = job->sectors;
    if (from >= sectors || (count_arg && count > sectors - from)) {
        shell_eprintf(sh, "sd scan: the card's sectors are 0 to %llu\n",
                      (unsigned long long)(sectors - 1));
        card_job_abandon(job);
        shell_job_failed(sh);
        return;
    }
    if (!count_arg)
        count = sectors - from;
    scan_work_t *w = job->work;
    w->from = from;
    w->count = count;
    job->total = count;
    char size[PROGLINE_FMT];
    shell_printf(sh, "scanning the card raw: sectors %llu to %llu (%s)\n",
                 (unsigned long long)from, (unsigned long long)(from + count - 1),
                 progline_size(size, count * SCAN_SECTOR));
    card_job_run(sh, job);
}
