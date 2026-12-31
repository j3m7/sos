// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd trim [dry]` (sd_trim.h): the free blocks of the unmounted ext4 volume erased on core 1, as a
// card job (files/card_job.h), through the Volume-mode hold (files/sdcard.h): the volume as the
// file system sees it, decrypted on an encrypted card. The reading, the free map and the erase
// loop are files/trim.c's; the erase itself is the driver's (CMD32, CMD33, CMD38).

#include "files/sd_trim.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/card_job.h"
#include "files/sdcard.h"
#include "files/sdfail.h"
#include "files/trim.h"
#include "shell/progline.h"

#define TRIM_CHUNK_SECTORS 8192u        // 4 MB, or the card's allocation unit if larger
#define TRIM_UNKNOWN_AU 8192u           // an allocation unit the card doesn't say: 4 MB

typedef struct {
    uint8_t buf[TRIM_BUF_BYTES];        // first: the DMA target, word aligned
    trim_t trim;
    bool dry;
    bool encrypted;
    bool au_known;
    const char *advertises;             // what the card says of discard and FULE (the SSR)
} trim_work_t;

// --- core 1 ------------------------------------------------------------------------------------

static bool read_vol(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    return sdcard_hold_read(lba, n, buf);
}

static trim_erase_t erase_vol(void *ctx, uint64_t lba, uint32_t n) {
    (void)ctx;
    // PLAIN: the SPI driver does nothing else. When there is an SD-mode (4-bit) driver, ask for
    // DISCARD instead if the bus supports it and the card advertises it (info.discard).
    switch (sdcard_hold_erase(lba, n, SDCARD_ERASE_PLAIN)) {
    case SDCARD_ERASE_OK:
        return TRIM_ERASE_OK;
    case SDCARD_ERASE_ABORT:
        return TRIM_ERASE_ABORT;
    default:
        return TRIM_ERASE_FAILED;
    }
}

static bool stop(void *ctx) {
    (void)ctx;
    return card_job_stop_asked();
}

// Each read and erase is a beat for the `core1` health check, and the erased so far is the
// progress.
static void beat(void *ctx) {
    card_job_t *job = ctx;
    card_job_beat(job);
    trim_work_t *w = job->work;
    job->done = w->trim.done_sectors;
}

static void say(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

static void run(card_job_t *job) {
    trim_work_t *w = job->work;
    trim_t *t = &w->trim;
    char a[PROGLINE_FMT], b[PROGLINE_FMT], took[PROGLINE_FMT];
    uint64_t t0 = time_us_64();
    trim_result_t r = trim_check(t);
    if (r != TRIM_OK) {
        snprintf(job->summary, sizeof(job->summary), "not trimmed: %.140s", t->why);
        job->failed = true;
        return;
    }
    card_job_say(job, "volume: partition from sector %llu, %llu blocks in %u groups",
                 (unsigned long long)(t->part_start + t->card_offset),
                 (unsigned long long)t->blocks, (unsigned)t->groups);
    r = trim_survey(t);
    if (r != TRIM_OK) {
        if (r == TRIM_STOPPED)
            snprintf(job->summary, sizeof(job->summary), "stopped before anything was erased");
        else
            snprintf(job->summary, sizeof(job->summary), "not trimmed: %.140s",
                     t->why[0] ? t->why : "the volume's free map can't be read");
        job->failed = true;
        return;
    }
    char unit[40];
    if (w->au_known)
        snprintf(unit, sizeof(unit), "the card's erase unit is %s",
                 progline_size(a, (uint64_t)t->align * TRIM_SECTOR));
    else
        snprintf(unit, sizeof(unit), "the card gives no erase unit: %s taken",
                 progline_size(a, (uint64_t)t->align * TRIM_SECTOR));
    card_job_say(job, "the card advertises %s; over SPI the erase is the plain one (CMD38 "
                      "argument 0)", w->advertises);
    card_job_say(job, "%u free runs, %s free; %s can be erased (%s)%s", (unsigned)t->runs,
                 progline_size(a, t->free_sectors * TRIM_SECTOR),
                 progline_size(b, t->erasable_sectors * TRIM_SECTOR), unit,
                 t->uninit_groups ? "; groups marked as never used are left alone" : "");
    if (w->dry) {
        snprintf(job->summary, sizeof(job->summary), "dry run: nothing erased; %s of %s free "
                 "would be", progline_size(a, t->erasable_sectors * TRIM_SECTOR),
                 progline_size(b, t->free_sectors * TRIM_SECTOR));
        return;
    }
    job->total = t->erasable_sectors;
    job->done = 0;
    r = trim_erase(t);
    job->done = t->done_sectors;
    progline_time(took, time_us_64() - t0);
    char what[80];
    snprintf(what, sizeof(what), "erased %s in %s", progline_size(a, t->erased_sectors * TRIM_SECTOR),
             took);
    if (r == TRIM_STOPPED) {
        snprintf(job->summary, sizeof(job->summary), "stopped at sector %llu (%llu of %llu MB): %s",
                 (unsigned long long)(t->next + t->card_offset),
                 (unsigned long long)(t->done_sectors * TRIM_SECTOR >> 20),
                 (unsigned long long)(t->erasable_sectors * TRIM_SECTOR >> 20), what);
        job->failed = true;
        return;
    }
    if (t->aborted) {
        snprintf(job->summary, sizeof(job->summary), "stopped at once at sector %llu: the card "
                 "outlasted its erase time; %s", (unsigned long long)(t->next + t->card_offset),
                 sdcard_erase_stuck() ? "it is " SDCARD_ERASE_STUCK_WORDS
                                      : what);
        job->failed = true;
        return;
    }
    if (r != TRIM_OK) {
        snprintf(job->summary, sizeof(job->summary), "the card stopped erasing at sector %llu "
                 "(%u chunks failed): %s", (unsigned long long)(t->next + t->card_offset),
                 (unsigned)t->failed_chunks, what);
        job->failed = true;
        return;
    }
    snprintf(job->summary, sizeof(job->summary), "%s%s", what,
             t->failed_chunks ? "; some chunks failed" : "");
    if (t->failed_chunks) {
        snprintf(job->verdict, sizeof(job->verdict), "%u of %u chunks failed",
                 (unsigned)t->failed_chunks, (unsigned)(t->failed_chunks + t->erased_chunks));
        job->failed = true;
    }
}

static const card_job_ops_t trim_ops = {
    .kind = CARD_JOB_KIND("sd trim"),
    .name = "sd trim",
    .mode = SDCARD_HOLD_VOLUME,
    .unit = "sectors",
    .unit_bytes = TRIM_SECTOR,
    .run = run,
};

// --- core 0 ------------------------------------------------------------------------------------

// The job for `sd trim`, or `sd trim dry` (*how, a bool). NULL when it said why not.
static card_job_t *prepare(shell_t *sh, const void *how) {
    card_job_t *job = card_job_begin(sh, &trim_ops, sizeof(trim_work_t));
    if (!job)
        return NULL;
    trim_work_t *w = job->work;
    trim_t *t = &w->trim;
    // What the card says of its erase.
    sdcard_erase_info_t info;
    if (!sdcard_hold_erase_info(&info) || !info.has_erase) {
        shell_eprintf(sh, "sd trim: the card has no erase command\n");
        card_job_abandon(job);
        shell_job_failed(sh);
        return NULL;
    }
    w->dry = *(const bool *)how;
    w->encrypted = info.volume_offset != 0;
    w->au_known = info.au_sectors != 0;
    w->advertises = info.ssr_ok ? (info.discard ? (info.fule ? "discard and FULE" : "discard")
                                                : (info.fule ? "FULE" : "neither discard nor FULE"))
                                : "nothing readable";
    t->read = read_vol;
    t->erase = erase_vol;
    t->stop = stop;
    t->beat = beat;
    t->line = say;
    t->ctx = job;
    t->buf = w->buf;
    t->volume_sectors = job->sectors;
    t->card_offset = info.volume_offset;
    t->align = info.au_sectors ? info.au_sectors : TRIM_UNKNOWN_AU;
    t->chunk = t->align > TRIM_CHUNK_SECTORS ? t->align : TRIM_CHUNK_SECTORS / t->align * t->align;
    return job;
}

void sd_trim_command(shell_t *sh, const char *arg, bool extra) {
    if (extra || (arg && strcmp(arg, "dry"))) {
        shell_eprintf(sh, "usage: sd trim [dry]\n");
        shell_job_misused(sh);
        return;
    }
    bool dry = arg != NULL;
    card_job_t *job = prepare(sh, &dry);
    if (!job)
        return;
    trim_work_t *w = job->work;
    if (w->dry) {
        shell_printf(sh, "listing the free blocks of the volume; nothing is erased\n");
        card_job_run(sh, job);
        return;
    }
    if (!w->encrypted) {
        // A plain card's free blocks hold nothing a person needs: no question.
        shell_printf(sh, "trimming the free blocks (experimental)\n");
        card_job_run(sh, job);
        return;
    }
    // One line per shell_printf (its buffer is 256 bytes), as `sd format` asks.
    sdcard_say_held(sh);
    shell_printf(sh, "EXPERIMENTAL. This erases the volume's free blocks with the card's own "
                     "erase command (CMD38).\n");
    shell_printf(sh, "Files and the file system are not touched: only blocks no file uses.\n");
    shell_printf(sh, "The card is encrypted. A trim shows which blocks are in use: the erased "
                     "ones read as\n");
    shell_printf(sh, "garbage, the used ones as data. Anyone with the card can tell.\n");
    static const card_job_ask_t ask = {.prepare = prepare, .question = "Trim the card? Type 'yes': ",
                                       .going = "trimming the free blocks", .not = "not trimmed"};
    card_job_ask(sh, job, &ask, &dry, sizeof(dry));
}
