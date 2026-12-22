// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd health [<hex arg>]` (sd_health.h). A card job on core 1, though it is one 512-byte read:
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

#define HEALTH_DEFAULT_ARG 0x00000001u      // SanDisk's, and the one most cards that have it use

typedef struct {
    uint8_t block[CARDHEALTH_BLOCK];    // first: the DMA target, word aligned
    uint32_t arg;
} health_work_t;

// --- core 1 ------------------------------------------------------------------------------------

static void decoded(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

// What the card did after a failed read, for the verdict line.
static const char *after(const sdcard_vendor_info_t *info) {
    if (info->usable && info->reinit)
        return "the card stopped reading, was started again, and reads again";
    if (info->usable)
        return "the card still reads";
    return "the card no longer reads: take it out and put it in";
}

static void run(card_job_t *job) {
    health_work_t *w = job->work;
    sdcard_vendor_info_t info;
    sdcard_vendor_t r = sdcard_hold_vendor_read(w->arg, w->block, &info);
    char why[96];
    switch (r) {
    case SDCARD_VENDOR_OK:
        break;
    case SDCARD_VENDOR_ILLEGAL:
        snprintf(why, sizeof(why), "answered illegal command (R1 0x%02x)", (unsigned)info.r1);
        goto failed;
    case SDCARD_VENDOR_NO_ANSWER:
        if (info.r1 == 0xFF)
            snprintf(why, sizeof(why), "gave no answer");
        else
            snprintf(why, sizeof(why), "answered (R1 0x%02x) but sent no data", (unsigned)info.r1);
        goto failed;
    case SDCARD_VENDOR_CRC:
        snprintf(why, sizeof(why), "sent data that failed its CRC (R1 0x%02x)", (unsigned)info.r1);
        goto failed;
    case SDCARD_VENDOR_REJECTED:
        snprintf(why, sizeof(why), "answered with an error (R1 0x%02x)", (unsigned)info.r1);
        goto failed;
    case SDCARD_VENDOR_REFUSED:
        snprintf(job->summary, sizeof(job->summary), "not sent: this bus can't read CMD56 with "
                 "argument 0x%08lx", (unsigned long)w->arg);
        job->failed = true;
        return;
    default:
        snprintf(job->summary, sizeof(job->summary), "the card isn't up");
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
    return;
failed:
    snprintf(job->summary, sizeof(job->summary), "the card doesn't answer CMD56 reads: it %s",
             why);
    snprintf(job->verdict, sizeof(job->verdict), "%s", after(&info));
    job->failed = true;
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

void sd_health_command(shell_t *sh, const char *arg, bool extra) {
    uint32_t value = HEALTH_DEFAULT_ARG;
    if (extra || (arg && !cardhealth_parse_arg(arg, &value))) {
        shell_eprintf(sh, "usage: sd health [<hex argument, bit 0 set>]\n");
        shell_job_failed(sh);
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
    job->total = 1;
    shell_printf(sh, "sd health (experimental): reading the card's vendor health block with "
                     "CMD56\n");
    sdcard_say_held(sh);
    card_job_run(sh, job);
}
