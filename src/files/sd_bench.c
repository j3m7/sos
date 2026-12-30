// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd bench` (sd_bench.h): the card's own speed, on core 1 as a card job (files/card_job.h)
// through the Volume-mode hold (files/sdcard.h). The free blocks are read as `sd trim` reads
// them (decrypted, on an encrypted card), then every pattern goes through the card's raw
// sectors, no decryption, and the erase is the driver's (CMD32, CMD33, CMD38).

#include "files/sd_bench.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/rand.h"
#include "pico/stdlib.h"

#include "core/version.h"
#include "files/bench.h"
#include "files/card_job.h"
#include "files/sdcard.h"
#include "files/sdfail.h"
#include "files/trim.h"
#include "shell/progline.h"

#define BENCH_DEFAULT_MB 64u
#define BENCH_MAX_MB (1u << 20)         // 1 TB
#define BENCH_CHUNK_SECTORS 8192u       // 4 MB, or the card's allocation unit if larger
#define BENCH_UNKNOWN_AU 8192u          // an allocation unit the card doesn't say: 4 MB
#define BENCH_LOG_LINE 140              // a line of the result line in the log

typedef struct {
    uint8_t buf[BENCH_BUF_BYTES];       // first: the DMA target, word aligned
    bench_t bench;
    trim_t trim;
    uint64_t want;                      // sectors asked for
    bool whole, erase, can_erase, au_known;
    char logbuf[BENCH_LOG_LINE + 8];    // a log line of the result line being put together
    bench_bound_t bound;                // where the run may write and erase (bench.h)
    bench_whole_t found;                // `whole`: what the card holds
} bench_work_t;

// --- core 1 ------------------------------------------------------------------------------------

static bool read_vol(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    return sdcard_hold_read(lba, n, buf);
}

// Writes and erases go through the bound: the region bench_region() chose, and nothing else. A
// write outside it is not sent (the run fails); an erase outside it is not sent either, and
// nothing more is sent to the card (ABORT, as for a card that stopped answering).
static bool write_raw(void *ctx, uint64_t lba, uint32_t n, const uint8_t *buf) {
    card_job_t *job = ctx;
    bench_work_t *w = job->work;
    if (!bench_bound_write(&w->bound, lba, n))
        return false;
    return sdcard_hold_write_raw(lba, n, buf);
}

static bool read_raw(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    return sdcard_hold_read_raw(lba, n, buf);
}

static bool sync_card(void *ctx) {
    (void)ctx;
    return sdcard_hold_sync();
}

static trim_erase_t erase_vol(void *ctx, uint64_t lba, uint32_t n) {
    card_job_t *job = ctx;
    bench_work_t *w = job->work;
    if (!bench_bound_erase(&w->bound, lba, n))
        return TRIM_ERASE_ABORT;
    switch (sdcard_hold_erase(lba, n, SDCARD_ERASE_PLAIN)) {
    case SDCARD_ERASE_OK:
        return TRIM_ERASE_OK;
    case SDCARD_ERASE_ABORT:
        return TRIM_ERASE_ABORT;
    default:
        return TRIM_ERASE_FAILED;
    }
}

static void pre_erase(void *ctx, uint32_t blocks) {
    (void)ctx;
    sdcard_hold_pre_erase(blocks);
}

static uint64_t now_us(void *ctx) {
    (void)ctx;
    return time_us_64();
}

static bool stop(void *ctx) {
    (void)ctx;
    return card_job_stop_asked();
}

// Every call and erase is a beat for the `core1` health check.
static void beat(void *ctx) {
    card_job_beat(ctx);
}

static void progress(void *ctx, uint64_t done) {
    card_job_t *job = ctx;
    job->done = done;
}

static void say(void *ctx, const char *text) {
    card_job_say(ctx, "%s", text);
}

// A piece of the result line: shown joined with the others (one line), and logged in lines of
// at most BENCH_LOG_LINE (a log line is 160 characters at most; the first begins "sd bench: ", the
// others "sd bench+ ").
static void flush_log(card_job_t *job, bench_work_t *w) {
    if (w->logbuf[0])
        card_job_log(job, w->logbuf);
    w->logbuf[0] = '\0';
}

static void emit(void *arg, const char *piece, bool first, bool last) {
    card_job_t *job = arg;
    bench_work_t *w = job->work;
    if (last)
        card_job_say(job, "%s", piece);
    else
        card_job_say_more(job, piece);
    if (first)
        w->logbuf[0] = '\0';
    else if (!w->logbuf[0])
        snprintf(w->logbuf, sizeof w->logbuf, "sd bench+ ");
    size_t have = strlen(w->logbuf);
    if (have && have + strlen(piece) > BENCH_LOG_LINE) {
        flush_log(job, w);
        snprintf(w->logbuf, sizeof w->logbuf, "sd bench+ ");
        have = strlen(w->logbuf);
    }
    snprintf(w->logbuf + have, sizeof w->logbuf - have, "%s", piece);
    if (last)
        flush_log(job, w);
}

static void fail(card_job_t *job, const char *what) {
    snprintf(job->summary, sizeof job->summary, "not benchmarked: %.130s", what);
    job->failed = true;
}

static void run(card_job_t *job) {
    bench_work_t *w = job->work;
    bench_t *b = &w->bench;
    trim_t *t = &w->trim;
    char a[PROGLINE_FMT], took[PROGLINE_FMT];
    uint64_t t0 = time_us_64();
    uint64_t a_first = 0, a_n = 0, raw_first = 0, raw_n = 0;

    if (w->whole) {
        // Asked again where it counts: it destroys what it overwrites.
        if (!bench_whole_look(read_raw, job, b->card_sectors, b->card_offset, w->buf, &w->found)) {
            fail(job, w->found.why);
            return;
        }
        if (w->found.refuse) {
            fail(job, w->found.why);
            return;
        }
        if (job->sectors <= BENCH_FIRST_SECTOR) {
            fail(job, "the card is too small");
            return;
        }
        raw_first = BENCH_FIRST_SECTOR;
        raw_n = job->sectors - BENCH_FIRST_SECTOR;
        trim_inward(t, raw_first, raw_n, &a_first, &a_n);
    } else {
        trim_result_t r = trim_check(t);
        if (r != TRIM_OK) {
            fail(job, t->why);
            return;
        }
        r = trim_survey(t);
        if (r != TRIM_OK) {
            if (r == TRIM_STOPPED)
                snprintf(job->summary, sizeof job->summary, "stopped before anything was written");
            else
                fail(job, t->why[0] ? t->why : "the volume's free map can't be read");
            job->failed = true;
            return;
        }
        a_first = t->best_first;
        a_n = t->best_n;
        raw_first = t->big_first;
        raw_n = t->big_n;
    }
    if (!bench_region(b, w->want, a_first, a_n, raw_first, raw_n)) {
        fail(job, w->whole ? "no room past sector 8192" : "the volume has no free space to use");
        return;
    }
    if (b->erase_first && !b->erase_len) {
        fail(job, "the free space holds no whole erase unit, so 'erase' can't be done");
        return;
    }
    bench_bound_set(&w->bound, b);
    job->total = bench_total(b);
    job->done = 0;
    char size[PROGLINE_FMT], unit[PROGLINE_FMT];
    card_job_say(job, "region: %s at card sector %llu (%s)", progline_size(size, b->region_len * BENCH_SECTOR),
                 (unsigned long long)(b->region_first + b->card_offset),
                 w->whole ? "the card past sector 8192" : "free blocks of the volume");
    card_job_say(job, "erase unit %s%s; written blocks %s at the end; memory %u KB (job and buffer)",
                 progline_size(unit, (uint64_t)b->align * BENCH_SECTOR),
                 w->au_known ? "" : " (assumed: the card gives none)",
                 b->erase_len ? "are erased" : "can't be erased (no whole unit, or no erase command)",
                 (unsigned)((sizeof(card_job_t) + sizeof(bench_work_t) + 1023) / 1024));
    card_job_say(job, "pattern                   cmds     rate         IOPS  latency per command "
                      "(1 MB = 32 calls of 32 KB)");
    bench_run_t r = bench_run(b);
    // Errors over 25 MHz put the card back to it (`clocks sd`), before this run or in the middle of
    // it: the result says so, with the clock the run ended at.
    sdcard_counters_t bus;
    sdcard_counters(&bus);
    b->khz = bus.khz;
    b->slowed = bus.slowed_from_khz != 0;
    progline_time(took, time_us_64() - t0);
    if (b->erased_first)
        card_job_say(job, "erase before the run: %s%s", progline_time(a, b->erase_us),
                     b->erase_failed ? " (some of it failed)" : "");
    if (b->cleaned == BENCH_CLEAN_OK)
        card_job_say(job, "erased what was written: %s", progline_time(a, b->cleanup_us));
    else if (b->cleaned == BENCH_CLEAN_FAILED)
        card_job_say(job, "the erase of what was written failed%s: those blocks are left as the "
                          "bench wrote them (free to the file system)",
                     sdcard_erase_stuck() ? "; the card is " SDCARD_ERASE_STUCK_WORDS : "");
    else if (b->cleaned == BENCH_CLEAN_SKIPPED)
        card_job_say(job, "what was written is not erased: the card can't erase this region");
    bench_summary(b, emit, job);

    if (w->bound.violated) {
        // The run asked for a write or an erase outside its region, and none was sent.
        snprintf(job->summary, sizeof job->summary, "the run left its region: a write or erase "
                 "outside it was not sent (a bug in sd bench)");
        job->failed = true;
        return;
    }
    const char *clean = b->cleaned == BENCH_CLEAN_OK ? "erased what it wrote"
                      : b->cleaned == BENCH_CLEAN_FAILED ? "its erase failed"
                      : b->cleaned == BENCH_CLEAN_SKIPPED ? "nothing erased" : "nothing written";
    if (r == BENCH_RUN_STOPPED) {
        snprintf(job->summary, sizeof job->summary, "stopped in %s, command %u of %u (%s)",
                 bench_patterns[b->pattern_at].label, (unsigned)b->cmd_at + 1,
                 (unsigned)b->res[b->pattern_at].ncmds, clean);
        job->failed = true;
        return;
    }
    if (r == BENCH_RUN_FAILED) {
        snprintf(job->summary, sizeof job->summary, "the card stopped answering in %s at command "
                 "%u (%s)", bench_patterns[b->pattern_at].label, (unsigned)b->cmd_at + 1, clean);
        job->failed = true;
        return;
    }
    snprintf(job->summary, sizeof job->summary, "benchmarked %s in %s (%s)",
             progline_size(size, b->region_len * BENCH_SECTOR), took, clean);
    if (b->bad_total) {
        snprintf(job->verdict, sizeof job->verdict, "%u sectors read back differently from what "
                 "was written: don't trust this card", (unsigned)b->bad_total);
        job->failed = true;
    } else if (b->cleaned == BENCH_CLEAN_FAILED) {
        job->failed = true;
    }
}

static const card_job_ops_t bench_ops = {
    .kind = CARD_JOB_KIND("sd bench"),
    .name = "sd bench",
    .mode = SDCARD_HOLD_VOLUME,
    .unit = "sectors",
    .unit_bytes = BENCH_SECTOR,
    .run = run,
};

// --- core 0 ------------------------------------------------------------------------------------

static bool parse(const char *const *w, unsigned n, uint32_t *mb, bool *erase, bool *whole) {
    bool have_mb = false;
    *erase = *whole = false;
    for (unsigned i = 0; i < n; i++) {
        if (!w[i])
            return false;
        if (!strcmp(w[i], "erase")) {
            if (*erase)
                return false;
            *erase = true;
        } else if (!strcmp(w[i], "whole")) {
            if (*whole)
                return false;
            *whole = true;
        } else {
            char *end;
            unsigned long v = strtoul(w[i], &end, 10);
            if (have_mb || !*w[i] || *end || v < 1 || v > BENCH_MAX_MB)
                return false;
            *mb = (uint32_t)v;
            have_mb = true;
        }
    }
    return true;
}

typedef struct {
    uint32_t mb;
    bool erase, whole;
} how_t;

// The job for one run (*arg, a how_t). NULL when it said why not.
static card_job_t *prepare(shell_t *sh, const void *arg) {
    const how_t *how = arg;
    bool erase = how->erase, whole = how->whole;
    card_job_t *job = card_job_begin(sh, &bench_ops, sizeof(bench_work_t));
    if (!job)
        return NULL;
    bench_work_t *w = job->work;
    bench_t *b = &w->bench;
    trim_t *t = &w->trim;
    // What the card says of its erase, and what it is.
    sdcard_erase_info_t info;
    sdcard_hold_card_t card;
    bool info_ok = sdcard_hold_erase_info(&info);
    if (!info_ok)
        info = (sdcard_erase_info_t){0};
    if (!sdcard_hold_card(&card)) {
        shell_eprintf(sh, "sd bench: the card can't be read\n");
        card_job_abandon(job);
        shell_job_failed(sh);
        return NULL;
    }
    // Where the volume starts on the card comes from what the card is, not from the erase info
    // (which is zero when the card can't give it, and an encrypted card's volume is not at 0).
    char why[160];
    if (!bench_offset_ok(card.encrypted, card.volume_offset, info_ok, info.volume_offset, why,
                         sizeof why)) {
        shell_eprintf(sh, "sd bench: %s\n", why);
        card_job_abandon(job);
        shell_job_failed(sh);
        return NULL;
    }
    if (erase && !info.has_erase) {
        shell_eprintf(sh, "sd bench: the card has no erase command, so 'erase' can't be done\n");
        card_job_abandon(job);
        shell_job_failed(sh);
        return NULL;
    }
    w->whole = whole;
    w->erase = erase;
    w->can_erase = info.has_erase;
    w->au_known = info.au_sectors != 0;
    w->want = (uint64_t)how->mb * 2048;
    if (w->want > job->sectors)
        w->want = job->sectors;
    b->write = write_raw;
    b->read = read_raw;
    b->sync = sync_card;
    b->erase = w->can_erase ? erase_vol : NULL;
    b->pre_erase = pre_erase;
    b->now_us = now_us;
    b->stop = stop;
    b->beat = beat;
    b->progress = progress;
    b->line = say;
    b->ctx = job;
    b->buf = w->buf;
    b->card_offset = card.volume_offset;
    b->align = info.au_sectors ? info.au_sectors : BENCH_UNKNOWN_AU;
    b->chunk = b->align > BENCH_CHUNK_SECTORS ? b->align
                                              : BENCH_CHUNK_SECTORS / b->align * b->align;
    b->erase_first = erase;
    b->seed = (uint32_t)get_rand_64() | 1;
    memcpy(b->cid, card.cid, sizeof b->cid);
    b->card_sectors = card.raw_sectors;
    b->khz = card.khz;
    b->fw = sos_version;
    b->encrypted = card.encrypted;
    b->whole = whole;
    t->read = read_vol;
    t->erase = erase_vol;
    t->stop = stop;
    t->beat = beat;
    t->line = NULL;                             // no run is listed
    t->ctx = job;
    t->buf = w->buf;
    t->volume_sectors = job->sectors;
    t->card_offset = card.volume_offset;
    t->align = b->align;
    t->chunk = b->chunk;
    if (whole) {
        // Looked at before the question: what is on the card is said, and an ext4 volume or an
        // encryption header refuses it. Anything else (a FAT or exFAT card as it is sold, a
        // table with nothing in it) is overwritten when the person says so.
        if (!bench_whole_look(read_raw, job, card.raw_sectors, card.volume_offset, w->buf,
                              &w->found) || w->found.refuse) {
            shell_eprintf(sh, "sd bench: %s\n", w->found.why);
            card_job_abandon(job);
            shell_job_failed(sh);
            return NULL;
        }
    }
    return job;
}

void sd_bench_command(shell_t *sh, const char *const *words, unsigned n) {
    how_t how = {.mb = BENCH_DEFAULT_MB};
    if (n > 3 || !parse(words, n, &how.mb, &how.erase, &how.whole)) {
        shell_eprintf(sh, "usage: sd bench [<MB>] [erase] [whole]\n");
        shell_job_failed(sh);
        return;
    }
    card_job_t *job = prepare(sh, &how);
    if (!job)
        return;
    const bench_work_t *w = job->work;
    static const char going[] = "benchmarking the card", not[] = "not benchmarked";
    if (how.whole) {
        sdcard_say_held(sh);
        shell_printf(sh, "EXPERIMENTAL. On the card:\n");
        for (unsigned i = 0; i < w->found.nfound; i++)
            shell_printf(sh, "  %s\n", w->found.found[i]);
        shell_printf(sh, "This writes test data over the card from sector %u on, then erases "
                         "it.\n", (unsigned)BENCH_FIRST_SECTOR);
        shell_printf(sh, "Everything in that part of the card is lost, a file system there "
                         "included.\n");
        static const card_job_ask_t ask = {.prepare = prepare, .going = going, .not = not,
                                           .question = "Overwrite the card? Type 'yes': "};
        card_job_ask(sh, job, &ask, &how, sizeof(how));
        return;
    }
    if (!w->bench.encrypted) {
        // A plain card's free blocks hold nothing a person needs: no question.
        shell_printf(sh, "benchmarking the card (experimental): test data in free blocks of "
                         "the volume\n");
        card_job_run(sh, job);
        return;
    }
    sdcard_say_held(sh);
    shell_printf(sh, "EXPERIMENTAL. This writes test data in the volume's free blocks and erases "
                     "them again.\n");
    shell_printf(sh, "Files and the file system are not touched: only blocks no file uses.\n");
    shell_printf(sh, "The card is encrypted. The test data is plain, and an erased block reads as "
                     "garbage:\n");
    shell_printf(sh, "anyone with the card can tell which blocks were used.\n");
    static const card_job_ask_t ask = {.prepare = prepare, .going = going, .not = not,
                                       .question = "Benchmark the card? Type 'yes': "};
    card_job_ask(sh, job, &ask, &how, sizeof(how));
}
