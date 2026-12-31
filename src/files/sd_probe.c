// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd probe [full]` (docs/design/card-jobs.md §7): sectors written with their own patterns and
// read back on core 1, as a card job (files/card_job.h), to find a card smaller than it says.
// The writing, reading and judging are files/probe.c's. The question and its `yes` are on core
// 0, with the card already held, so the card asked about is the card probed.

#include "files/sd_probe.h"

#include <stdio.h>
#include <string.h>

#include "pico/rand.h"
#include "pico/stdlib.h"

#include "files/card_job.h"
#include "files/probe.h"
#include "files/sdcard.h"
#include "shell/progline.h"

typedef struct {
    uint8_t buf[PROBE_BLOCK * PROBE_SECTOR];    // first: the DMA target, word aligned
    probe_t probe;
} probe_work_t;

// --- core 1 ------------------------------------------------------------------------------------

// Each read and write is a beat for the `core1` health check, as `sd scan`'s reads are.
static bool write_raw(void *ctx, uint64_t lba, uint32_t n, const uint8_t *buf) {
    card_job_beat(ctx);
    return sdcard_hold_write_raw(lba, n, buf);
}

static bool read_raw(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    card_job_beat(ctx);
    return sdcard_hold_read_raw(lba, n, buf);
}

static bool sync_card(void *ctx) {
    (void)ctx;
    return sdcard_hold_sync();
}

static bool stop(void *ctx) {
    (void)ctx;
    return card_job_stop_asked();
}

static void say(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

static void progress(void *ctx, uint32_t pass, uint64_t done) {
    card_job_t *job = ctx;
    job->pass = pass;
    job->done = done;
}

static void run(card_job_t *job) {
    probe_work_t *w = job->work;
    probe_t *p = &w->probe;
    uint64_t t0 = time_us_64();
    bool finished = probe_run(p);
    uint64_t us = time_us_64() - t0;
    char size[PROGLINE_FMT], took[PROGLINE_FMT], real[PROGLINE_FMT], what[64];
    progline_size(size, job->sectors * PROBE_SECTOR);
    if (!finished && p->gave_up) {
        // Failing from some sector on is how a card that errors past its real end looks; so does
        // a card taken out, which the verdict allows for.
        snprintf(job->summary, sizeof(job->summary),
                 "the card stopped answering while %s, at sector %llu (%llu of %llu sectors)",
                 p->pass == 1 ? "writing" : "reading", (unsigned long long)p->fail_from,
                 (unsigned long long)p->at, (unsigned long long)p->samples);
        uint64_t holds = p->pass == 2 ? probe_smaller(p) : 0;
        if (!holds)
            holds = p->fail_from < job->sectors ? p->fail_from : 0;
        if (holds)
            snprintf(job->verdict, sizeof(job->verdict),
                     "the card seems smaller than it says: about %s, not %s, unless it was taken "
                     "out", progline_size(real, holds * PROBE_SECTOR), size);
        job->failed = true;
        return;
    }
    if (!finished) {
        if (p->pass == 1)
            snprintf(job->summary, sizeof(job->summary),
                     "stopped while writing (%llu of %llu sectors): the card is partly "
                     "overwritten; 'sd probe' starts again from the start",
                     (unsigned long long)p->at, (unsigned long long)p->samples);
        else
            snprintf(job->summary, sizeof(job->summary),
                     "stopped while reading (%llu of %llu sectors): 'sd probe' starts again from "
                     "the start", (unsigned long long)p->at, (unsigned long long)p->samples);
        job->failed = true;
        return;
    }
    if (p->full)
        snprintf(what, sizeof(what), "every sector of the card, %s,", size);
    else
        snprintf(what, sizeof(what), "%llu sectors spread over %s", (unsigned long long)p->samples,
                 size);
    progline_time(took, us);
    uint64_t wrong = p->overwritten + p->lost + p->failed;
    if (!wrong) {
        snprintf(job->summary, sizeof(job->summary),
                 "probed %s in %s: every one read back what was written", what, took);
        return;
    }
    snprintf(job->summary, sizeof(job->summary),
             "probed %s in %s: %llu wrong (%llu overwritten, %llu lost, %llu failed)", what, took,
             (unsigned long long)wrong, (unsigned long long)p->overwritten,
             (unsigned long long)p->lost, (unsigned long long)p->failed);
    uint64_t holds = probe_smaller(p);
    if (holds && probe_rough(p))
        snprintf(job->verdict, sizeof(job->verdict),
                 "the card is smaller than it says: it seems to hold at most about %s, not %s; "
                 "'sd probe full' gives its size", progline_size(real, holds * PROBE_SECTOR), size);
    else if (holds)
        snprintf(job->verdict, sizeof(job->verdict),
                 "the card is smaller than it says: it seems to hold about %s, not %s",
                 progline_size(real, holds * PROBE_SECTOR), size);
    else
        snprintf(job->verdict, sizeof(job->verdict),
                 "the card didn't keep all that was written to it: don't trust it with data");
    job->failed = true;
}

static const char *const pass_names[] = {"writing", "reading"};

static const card_job_ops_t probe_ops = {
    .kind = CARD_JOB_KIND("sd probe"),
    .name = "sd probe",
    .mode = SDCARD_HOLD_RAW,
    .unit = "sectors",
    .unit_bytes = 0,                    // the samples are spread: their bytes say nothing
    .pass_names = pass_names,
    .last = "format the card next: 'sd format'",
    .run = run,
};

static const card_job_ops_t full_ops = {
    .kind = CARD_JOB_KIND("sd probe"),
    .name = "sd probe",
    .mode = SDCARD_HOLD_RAW,
    .unit = "sectors",
    .unit_bytes = PROBE_SECTOR,
    .pass_names = pass_names,
    .last = "format the card next: 'sd format'",
    .run = run,
};

// --- core 0 ------------------------------------------------------------------------------------

// The job for `sd probe`, or `sd probe full` (*how, a bool). NULL when it said why not.
static card_job_t *prepare(shell_t *sh, const void *how) {
    bool full = *(const bool *)how;
    card_job_t *job = card_job_begin(sh, full ? &full_ops : &probe_ops, sizeof(probe_work_t));
    if (!job)
        return NULL;
    probe_work_t *w = job->work;
    probe_t *p = &w->probe;
    p->write = write_raw;
    p->read = read_raw;
    p->sync = sync_card;
    p->stop = stop;
    p->line = say;
    p->progress = progress;
    p->ctx = job;
    p->buf = w->buf;
    p->sectors = job->sectors;
    p->full = full;
    p->run = get_rand_64() | 1;
    probe_start(p);
    job->total = p->samples;
    job->passes = 2;
    job->pass = 1;
    return job;
}

void sd_probe_command(shell_t *sh, const char *arg, bool extra) {
    if (extra || (arg && strcmp(arg, "full"))) {
        shell_eprintf(sh, "usage: sd probe [full]\n");
        shell_job_misused(sh);
        return;
    }
    bool full = arg != NULL;
    card_job_t *job = prepare(sh, &full);
    if (!job)
        return;
    // One line per shell_printf (its buffer is 256 bytes), as `sd format` asks.
    sdcard_say_held(sh);
    if (full) {
        shell_printf(sh, "This writes test data over every sector of the card and reads it "
                         "back,\n");
        shell_printf(sh, "to find a card that is smaller than it says (a counterfeit).\n");
    } else {
        shell_printf(sh, "This writes test data over %llu sectors spread across the whole card\n",
                     (unsigned long long)((const probe_work_t *)job->work)->probe.samples);
        shell_printf(sh, "and reads it back, to find a card that is smaller than it says (a "
                         "counterfeit).\n");
    }
    shell_printf(sh, "Everything on the card is lost, its encryption header too: format it "
                     "afterwards.\n");
    static const card_job_ask_t every = {.prepare = prepare, .question = "Erase the card? Type 'yes': ",
                                         .going = "probing every sector of the card",
                                         .not = "not probed"};
    static const card_job_ask_t spread = {.prepare = prepare, .question = "Erase the card? Type 'yes': ",
                                          .going = "probing sectors spread over the card",
                                          .not = "not probed"};
    card_job_ask(sh, job, full ? &every : &spread, &full, sizeof(full));
}
