// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/probe.h (`sd probe`, docs/design/card-jobs.md §7), against a fake card
// that may be smaller than it says (wrapping its writes, or dropping those past its end), fail
// reads, or stop answering. It keeps only the sectors written, so it can say it is 128 GB.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "files/probe.h"
#include "test.h"

#define SLOTS 8192                      // sectors the fake card keeps (a power of two)
#define GB (1024ull * 1024 * 1024 / PROBE_SECTOR)

static struct {
    uint64_t says, real;                // sectors reported, sectors it has
    bool wraps;                         // past `real`: wraps (else: writes go nowhere)
    bool write_errs, read_errs;         // ...or writes, or reads, past `real` fail
    uint64_t bad_read;                  // this sector never reads (UINT64_MAX: none)
    uint64_t dead_from_io;              // every read and write fails from this many on
    unsigned stop_after;                // a stop asked after this many reads and writes
    bool even_lost;                     // even sectors read back as zeros
    unsigned io;
    bool multi_with_last;               // a read or write of several sectors took in the last
    struct {
        bool used;
        uint64_t lba;
        uint8_t data[PROBE_SECTOR];
    } slot[SLOTS];
    char lines[300][PROBE_LINE_MAX];
    unsigned nlines;
} fk;

static uint8_t buf[PROBE_BLOCK * PROBE_SECTOR];
static probe_t p;

static uint8_t *find(uint64_t phys, bool make) {
    uint32_t h = (uint32_t)((phys * 0x9e3779b97f4a7c15ull) >> 40) & (SLOTS - 1);
    for (uint32_t i = 0; i < SLOTS; i++) {
        uint32_t k = (h + i) & (SLOTS - 1);
        if (fk.slot[k].used && fk.slot[k].lba == phys)
            return fk.slot[k].data;
        if (!fk.slot[k].used) {
            if (!make)
                return NULL;
            fk.slot[k].used = true;
            fk.slot[k].lba = phys;
            return fk.slot[k].data;
        }
    }
    return NULL;
}

// Where `lba` lands, or false when nowhere (past the end of a card that drops those writes).
static bool phys(uint64_t lba, uint64_t *out) {
    if (lba < fk.real) {
        *out = lba;
        return true;
    }
    if (!fk.wraps)
        return false;
    *out = lba % fk.real;
    return true;
}

static bool io_ok(uint64_t lba, uint32_t n) {
    fk.io++;
    if (n > 1 && lba + n == fk.says)
        fk.multi_with_last = true;
    return fk.io < fk.dead_from_io && lba + n <= fk.says;
}

static bool wr(void *ctx, uint64_t lba, uint32_t n, const uint8_t *b) {
    (void)ctx;
    if (!io_ok(lba, n) || (fk.write_errs && lba + n > fk.real))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t at;
        if (phys(lba + i, &at))
            memcpy(find(at, true), b + i * PROBE_SECTOR, PROBE_SECTOR);
    }
    return true;
}

static bool rd(void *ctx, uint64_t lba, uint32_t n, uint8_t *b) {
    (void)ctx;
    if (!io_ok(lba, n) || (fk.read_errs && lba + n > fk.real))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        if (lba + i == fk.bad_read)
            return false;
        uint64_t at;
        uint8_t *d = phys(lba + i, &at) ? find(at, false) : NULL;
        if (fk.even_lost && (lba + i) % 2 == 0)
            d = NULL;
        if (d)
            memcpy(b + i * PROBE_SECTOR, d, PROBE_SECTOR);
        else
            memset(b + i * PROBE_SECTOR, 0, PROBE_SECTOR);
    }
    return true;
}

static bool sync_ok(void *ctx) {
    (void)ctx;
    return true;
}

static bool stp(void *ctx) {
    (void)ctx;
    return fk.stop_after && fk.io >= fk.stop_after;
}

static void line(void *ctx, const char *t) {
    (void)ctx;
    if (fk.nlines < sizeof(fk.lines) / sizeof(fk.lines[0]))
        snprintf(fk.lines[fk.nlines], PROBE_LINE_MAX, "%s", t);
    fk.nlines++;
}

static uint32_t last_pass;
static uint64_t last_done;
static void progress(void *ctx, uint32_t pass, uint64_t done) {
    (void)ctx;
    last_pass = pass;
    last_done = done;
}

static void fresh(uint64_t says, uint64_t real, bool wraps, bool full) {
    memset(&fk, 0, sizeof(fk));
    fk.says = says;
    fk.real = real;
    fk.wraps = wraps;
    fk.bad_read = UINT64_MAX;
    fk.dead_from_io = UINT64_MAX;
    memset(&p, 0, sizeof(p));
    p.write = wr;
    p.read = rd;
    p.sync = sync_ok;
    p.stop = stp;
    p.line = line;
    p.progress = progress;
    p.buf = buf;
    p.sectors = says;
    p.full = full;
    p.run = 0x1234567890abcdefull;
    probe_start(&p);
}

TEST(pattern_round_trip) {
    uint8_t s[PROBE_SECTOR];
    uint64_t from = 0;
    probe_fill(s, 7, 1000);
    CHECK_EQ(probe_judge(s, 7, 1000, 5000, &from), PROBE_GOOD);
    CHECK_EQ(probe_judge(s, 7, 10, 5000, &from), PROBE_OVERWRITTEN);
    CHECK_EQ(from, 1000u);
    CHECK_EQ(probe_judge(s, 8, 1000, 5000, &from), PROBE_LOST);    // an earlier run's
    CHECK_EQ(probe_judge(s, 7, 1000, 900, &from), PROBE_LOST);     // not a sector of this card
    s[300] ^= 1;
    CHECK_EQ(probe_judge(s, 7, 1000, 5000, &from), PROBE_LOST);    // one bit changed
    memset(s, 0, sizeof(s));
    CHECK_EQ(probe_judge(s, 7, 0, 5000, &from), PROBE_LOST);
}

TEST(a_true_card) {
    fresh(128 * GB, 128 * GB, false, false);
    CHECK(p.samples > PROBE_SPREAD && p.samples < PROBE_SPREAD + 40);
    CHECK(probe_run(&p));
    CHECK_EQ(p.good, p.samples);
    CHECK_EQ(p.overwritten + p.lost + p.failed, 0u);
    CHECK_EQ(fk.nlines, 0u);
    CHECK_EQ(probe_smaller(&p), 0u);
    CHECK_EQ(fk.io, 2 * p.samples);
    CHECK_EQ(last_pass, 2u);
    CHECK_EQ(last_done, p.samples);
}

TEST(a_small_card_with_many_samples) {
    fresh(100, 100, false, false);          // the spread repeats sectors: each sampled once
    CHECK_EQ(p.samples, 100u);
    CHECK(probe_run(&p));
    CHECK_EQ(p.good, 100u);
}

TEST(a_card_that_wraps) {
    fresh(128 * GB, 8 * GB, true, false);
    CHECK(probe_run(&p));
    CHECK(p.overwritten > 0);
    CHECK_EQ(p.lost + p.failed, 0u);
    CHECK_EQ(probe_smaller(&p), 8 * GB);
    CHECK(fk.nlines >= 1 && fk.nlines <= 4);
    // Sector 0 alone (the small powers of two after it read back: nothing lands on them), then
    // the samples from the spread's second on, each holding a later one's.
    CHECK(!strcmp(fk.lines[0], "  sector 0: holds what was written to sector 251658240"));
    CHECK(strstr(fk.lines[1], "sampled): hold what was written to sectors ") != NULL);
}

TEST(a_card_that_drops_writes_past_its_end) {
    uint64_t real = 7 * GB + 12345;
    fresh(64 * GB, real, false, false);
    CHECK(probe_run(&p));
    CHECK_EQ(p.overwritten, 0u);
    CHECK(p.lost > 3000);
    uint64_t size = probe_smaller(&p);
    CHECK(size >= real && size <= real + 64 * GB / PROBE_SPREAD);
    CHECK_EQ(fk.nlines, 1u);
    CHECK(strstr(fk.lines[0], "sampled): lost what was written") != NULL);
}

// Reported sizes as cards report them, not powers of two: the spread's step is one, so the
// samples still meet one wrap apart (the review of #1301: an evenly divided spread missed them).
TEST(a_card_of_an_odd_size_that_wraps) {
    fresh(62333952, 8388608, true, false);  // "32 GB", 4 GB real
    CHECK(p.samples <= PROBE_SPREAD + 40);
    CHECK(probe_run(&p));
    CHECK(p.overwritten > 1000);
    CHECK_EQ(probe_smaller(&p), 8388608u);
    CHECK(!probe_rough(&p));
    fresh(124735488, 16777216, true, false);    // "64 GB", 8 GB real
    CHECK(probe_run(&p));
    CHECK_EQ(probe_smaller(&p), 16777216u);
}

// A wrap at no power of two: few samples meet, and the size is a whole number of wraps, too big
// (probe.h); `full` gives it exactly (full_wraps_and_names_the_ranges, 600 of 1000).
TEST(a_wrap_at_no_power_of_two) {
    fresh(62333952, 8000000, true, false);
    CHECK(probe_run(&p));
    uint64_t size = probe_smaller(&p);
    CHECK(size > 0 && size < 62333952);
    CHECK_EQ(size % 8000000, 0u);
    CHECK(probe_rough(&p));                 // said as "at most"
}

TEST(a_card_whose_writes_fail_past_its_end) {
    fresh(64 * GB, 8 * GB, false, false);
    fk.write_errs = true;
    CHECK(!probe_run(&p));
    CHECK(p.gave_up);
    CHECK_EQ(p.pass, 1u);
    CHECK_EQ(p.fail_from, 8 * GB);          // the first sample past the end
}

TEST(a_card_whose_reads_fail_past_its_end) {
    fresh(64 * GB, 8 * GB, false, false);
    fk.read_errs = true;
    CHECK(!probe_run(&p));
    CHECK(p.gave_up);
    CHECK_EQ(p.pass, 2u);
    CHECK_EQ(p.fail_from, 8 * GB);
    CHECK_EQ(probe_smaller(&p), 8 * GB);
}

TEST(scattered_problems_say_no_size) {
    fresh(64 * GB, 64 * GB, false, false);
    fk.bad_read = 64 * GB / PROBE_SPREAD * 100;     // a sample in the middle
    CHECK(probe_run(&p));
    CHECK_EQ(p.failed, 1u);
    CHECK_EQ(probe_smaller(&p), 0u);
    CHECK_EQ(fk.nlines, 1u);
    char want[PROBE_LINE_MAX];
    snprintf(want, sizeof(want), "  failed: sector %llu, unreadable after the driver's retries",
             (unsigned long long)fk.bad_read);
    CHECK(!strcmp(fk.lines[0], want));
}

TEST(only_the_last_sector_bad_is_no_size) {
    fresh(64 * GB, 64 * GB, false, false);
    fk.bad_read = 64 * GB - 1;
    CHECK(probe_run(&p));
    CHECK_EQ(p.failed, 1u);
    CHECK_EQ(probe_smaller(&p), 0u);
}

TEST(gives_up_on_a_card_that_stops_answering) {
    fresh(64 * GB, 64 * GB, false, false);
    fk.dead_from_io = 100;
    CHECK(!probe_run(&p));
    CHECK(p.gave_up);
    CHECK_EQ(p.pass, 1u);
    CHECK_EQ(p.at, 99u + PROBE_GIVE_UP - 1);    // tried, the last 7 failing
    CHECK_EQ(fk.io, 99u + PROBE_GIVE_UP);
}

TEST(a_stop_while_reading) {
    fresh(64 * GB, 64 * GB, false, false);
    fk.stop_after = (unsigned)p.samples + 10;
    CHECK(!probe_run(&p));
    CHECK(p.stopped);
    CHECK(!p.gave_up);
    CHECK_EQ(p.pass, 2u);
    CHECK_EQ(p.at, 10u);
}

TEST(full_wraps_and_names_the_ranges) {
    fresh(1000, 600, true, true);
    CHECK_EQ(p.samples, 1000u);
    CHECK(probe_run(&p));
    CHECK_EQ(p.overwritten, 400u);          // 0-399 hold 600-999's
    CHECK_EQ(p.good, 600u);
    CHECK_EQ(probe_smaller(&p), 600u);
    CHECK_EQ(fk.nlines, 1u);
    CHECK(!strcmp(fk.lines[0], "  sectors 0-399 (400): hold what was written to sectors 600-999"));
    CHECK(!fk.multi_with_last);             // the last sector written and read alone
}

TEST(full_names_one_failed_sector_in_a_block) {
    fresh(1000, 1000, false, true);
    fk.bad_read = 130;
    CHECK(probe_run(&p));
    CHECK_EQ(p.failed, 1u);
    CHECK_EQ(p.good, 999u);
    CHECK_EQ(fk.nlines, 1u);
    CHECK(!strcmp(fk.lines[0], "  failed: sector 130, unreadable after the driver's retries"));
}

TEST(lines_stop_at_the_cap) {
    fresh(4096, 4096, false, true);
    fk.even_lost = true;                    // 2048 separate ranges
    CHECK(probe_run(&p));
    CHECK_EQ(p.lost, 2048u);
    CHECK_EQ(p.ranges, 2048u);
    CHECK_EQ(fk.nlines, (unsigned)PROBE_LINES_MAX + 1);
    CHECK(!strcmp(fk.lines[0], "  sector 0: lost what was written"));
    CHECK(!strcmp(fk.lines[PROBE_LINES_MAX],
                  "  (more problems are not listed; the totals count them)"));
    CHECK_EQ(probe_smaller(&p), 0u);        // first bad is sector 0: not a size
}

TEST_MAIN(
    RUN(pattern_round_trip);
    RUN(a_true_card);
    RUN(a_small_card_with_many_samples);
    RUN(a_card_that_wraps);
    RUN(a_card_that_drops_writes_past_its_end);
    RUN(a_card_of_an_odd_size_that_wraps);
    RUN(a_wrap_at_no_power_of_two);
    RUN(a_card_whose_writes_fail_past_its_end);
    RUN(a_card_whose_reads_fail_past_its_end);
    RUN(scattered_problems_say_no_size);
    RUN(only_the_last_sector_bad_is_no_size);
    RUN(gives_up_on_a_card_that_stops_answering);
    RUN(a_stop_while_reading);
    RUN(full_wraps_and_names_the_ranges);
    RUN(full_names_one_failed_sector_in_a_block);
    RUN(lines_stop_at_the_cap);
)
