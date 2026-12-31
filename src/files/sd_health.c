// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd health [--unstick] [<hex arg>]` (sd_health.h). A card job on core 1, though it is one 512-byte read:
// a card that doesn't answer makes the driver wait on its timeouts (seconds, more than the
// watchdog's 8 s in the worst case), which core 0 mustn't sit in, and the frame holds the card
// from mounts and the other `sd` commands meanwhile. The Raw-mode hold starts the card afresh,
// and ends unmounted by hand like every card job's.

#include "files/sd_health.h"

#include <stdio.h>
#include <string.h>

#include "files/card_job.h"
#include "files/cardhealth.h"
#include "files/sdcard.h"
#include "files/vendor_read.h"

#define HEALTH_DEFAULT_ARG 0x00000001u      // SanDisk's, and the one most cards that have it use

typedef struct {
    uint8_t block[CARDHEALTH_BLOCK];    // first: the DMA target, word aligned
    uint32_t arg;
    bool unstick;                       // `--unstick`: the last resort, after a missing data token
} health_work_t;

// --- core 1 ------------------------------------------------------------------------------------

static void decoded(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

static void run(card_job_t *job) {
    health_work_t *w = job->work;
    sdcard_vendor_info_t info;
    card_job_beat(job);
    // A stop asked before the read is not sent; the hold's own stop (`config reset`) is said by
    // the read's own result, in its words.
    if (card_job_stop_asked() && !sdcard_hold_stopped()) {
        snprintf(job->summary, sizeof(job->summary), "stopped before the read: nothing was sent");
        job->failed = true;
        return;
    }
    sdcard_vendor_t r = sdcard_hold_vendor_read(w->arg, w->block, w->unstick, &info);
    if (r != SDCARD_VENDOR_OK) {
        // What the last resort did is the card's answers, before the failure's own words.
        char line[CARDHEALTH_LINE_MAX];
        for (unsigned n = 0; sdvendor_unstick_line(&info, n, line, sizeof(line)); n++)
            card_job_say(job, "%s", line);
        sdvendor_text(r, &info, w->arg, job->summary, sizeof(job->summary), job->verdict,
                      sizeof(job->verdict));
        job->failed = true;
        return;
    }
    job->done = 1;
    card_job_say(job, "CMD56 argument 0x%08lx: R1 0x%02x, 512 bytes", (unsigned long)w->arg,
                 (unsigned)info.r1);
    for (unsigned n = 0; n < CARDHEALTH_DUMP_LINES; n++) {
        char line[CARDHEALTH_LINE_MAX];
        cardhealth_dump_line(w->block, n, line, sizeof(line));
        card_job_say(job, "%s", line);
        card_job_beat(job);
    }
    const char *layout = cardhealth_blank(w->block) ? NULL
                                                    : cardhealth_decode(w->block, decoded, job);
    if (layout)
        snprintf(job->summary, sizeof(job->summary), "read the %s health block", layout);
    else
        snprintf(job->summary, sizeof(job->summary), "read 512 bytes: no recognised health "
                 "format%s", cardhealth_blank(w->block) ? " (the block is all 0x00 or 0xFF)" : "");
}

static const card_job_ops_t health_ops = {
    .kind = CARD_JOB_KIND("sd health"),
    .name = "sd health",
    .mode = SDCARD_HOLD_RAW,
    .unit = "reads",
    .unit_bytes = 0,
    .run = run,
};

// --- core 0 ------------------------------------------------------------------------------------

void sd_health_command(shell_t *sh, const char *const *words, unsigned n) {
    uint32_t value = HEALTH_DEFAULT_ARG;
    bool unstick = false, have_arg = false, bad = n > 2;
    for (unsigned i = 0; i < n && !bad; i++) {
        if (!strcmp(words[i], "--unstick") && !unstick)
            unstick = true;
        else if (!have_arg && cardhealth_parse_arg(words[i], &value))
            have_arg = true;
        else
            bad = true;
    }
    if (bad) {
        shell_eprintf(sh, "usage: sd health [--unstick] [<hex argument, bit 0 set>]\n");
        shell_job_misused(sh);
        return;
    }
    // A clear bit 0 would be CMD56's write: never sent (the driver refuses it too).
    if (!(value & 1u)) {
        shell_eprintf(sh, "sd health: the argument's bit 0 must be 1 (CMD56 reads with it set, "
                          "and writes with it clear: only reads are sent)\n");
        shell_job_failed(sh);
        return;
    }
    card_job_t *job = card_job_begin(sh, &health_ops, sizeof(health_work_t));
    if (!job)
        return;
    health_work_t *w = job->work;
    w->arg = value;
    w->unstick = unstick;
    job->total = 1;
    shell_printf(sh, "sd health (experimental): reading the card's vendor health block with "
                     "CMD56\n");
    if (unstick)
        shell_printf(sh, "--unstick: if the card answers and sends no data, it is sent one block "
                         "with a wrong CRC16 (it should reject it: a risky last resort)\n");
    sdcard_say_held(sh);
    card_job_run(sh, job);
}
