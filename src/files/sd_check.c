// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd check [force]` on an unmounted card (sd_check.h): the ext4 volume checked on core 1, as a
// card job (files/card_job.h), through the Volume-mode hold (files/sdcard.h): the volume as the
// file system sees it, decrypted on an encrypted card.

#include "files/sd_check.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/fullcheck_board.h"
#include "files/card_job.h"
#include "files/fscheck.h"
#include "files/sdcard.h"
#include "shell/progline.h"

typedef struct {
    fscheck_buf_t buf;                // first: the DMA targets, word aligned
    fscheck_t check;
} check_work_t;

// Core 1 sets it before the task ends, core 0 reads it after (check_after()): the job's memory is
// gone by then.
static fullcheck_sd_t result;

// --- core 1 ------------------------------------------------------------------------------------

static bool read_vol(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    return sdcard_hold_read(lba, n, buf);
}

static bool stop(void *ctx) {
    (void)ctx;
    return card_job_stop_asked();
}

static void beat(void *ctx) {
    card_job_t *job = ctx;
    check_work_t *w = job->work;
    card_job_beat(job);
    job->total = w->check.inodes_expected;
    job->done = w->check.inodes_used;
}

static void say(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

static void run(card_job_t *job) {
    check_work_t *w = job->work;
    fscheck_t *c = &w->check;
    uint64_t t0 = time_us_64();
    fscheck_result_t r = fscheck_run(c);
    result.problems = c->problems;
    result.inodes = c->inodes_used;
    result.error_flag = c->error_flag;
    result.end_us = time_us_64();
    result.state = r == FSCHECK_DONE ? FULLCHECK_SD_DONE : FULLCHECK_SD_NONE;
    if (r == FSCHECK_REFUSED) {
        snprintf(job->summary, sizeof(job->summary), "not checked: %.140s", c->why);
        if (c->unclean)
            snprintf(job->verdict, sizeof(job->verdict),
                     "'sd mount' replays them, then 'sd unmount' and check again; if it can't be "
                     "mounted, 'sd check force'");
        job->failed = true;
        return;
    }
    if (c->unclean)
        card_job_say(job, "the journal has changes to replay: some of these problems may be only "
                          "those");
    if (c->problems > c->listed)
        card_job_say(job, "... and %u more", (unsigned)(c->problems - c->listed));
    char took[PROGLINE_FMT], found[40];
    progline_time(took, time_us_64() - t0);
    if (c->problems)
        snprintf(found, sizeof(found), "%u problem%s", (unsigned)c->problems,
                 c->problems == 1 ? "" : "s");
    else
        snprintf(found, sizeof(found), "no damage found");
    const char *how = r == FSCHECK_STOPPED      ? "stopped: "
                      : r == FSCHECK_UNREADABLE ? "the card stopped answering: "
                                                  : "";
    snprintf(job->summary, sizeof(job->summary), "light check: %s%s; %u inodes in use checked, %u "
             "of them directories, in %s", how, found, (unsigned)c->inodes_used,
             (unsigned)c->directories, took);
    if (c->problems)
        snprintf(job->verdict, sizeof(job->verdict),
                 "the board repairs nothing: e2fsck on a computer does ('man sd', REPAIRS AND "
                 "RECOVERY)");
    else if (c->error_flag)
        snprintf(job->verdict, sizeof(job->verdict),
                 "the volume's error flag is set (an earlier error): e2fsck on a computer clears "
                 "it");
    job->failed = r != FSCHECK_DONE || c->problems || c->error_flag;
}

// --- core 0 ------------------------------------------------------------------------------------

// The result for the health row, and the last line the frame would have said.
static void check_after(shell_t *sh, bool failed) {
    (void)failed;
    if (result.state != FULLCHECK_SD_NONE)      // a check that didn't finish leaves the last one's
        fullcheck_sd_set(&result);
    if (sh)
        shell_printf(sh, "the card stays unmounted: 'sd mount' mounts it again\n");
}

static const card_job_ops_t check_ops = {
    .kind = CARD_JOB_KIND("sd check"),
    .name = "sd check",
    .mode = SDCARD_HOLD_VOLUME,
    .unit = "inodes",
    .run = run,
    .after = check_after,
};

void sd_check_command(shell_t *sh, bool force) {
    card_job_t *job = card_job_begin(sh, &check_ops, sizeof(check_work_t));
    if (!job)
        return;
    sdcard_hold_card_t card;
    sdcard_hold_card(&card);
    memcpy(result.cid, card.cid, sizeof(result.cid));
    check_work_t *w = job->work;
    fscheck_t *c = &w->check;
    c->read = read_vol;
    c->stop = stop;
    c->beat = beat;
    c->line = say;
    c->ctx = job;
    c->buf = &w->buf;
    c->volume_sectors = job->sectors;
    c->force = force;
    shell_printf(sh, "checking the card's file system; nothing is written\n");
    card_job_run(sh, job);
}
