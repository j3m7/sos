// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/scan.h (`sd scan`, docs/design/card-jobs.md §6), against a fake card
// whose sectors can fail, need the driver's retries, or read slowly; and a clock the reads move.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "files/scan.h"
#include "test.h"

#define CARD 4096                       // sectors

static struct {
    bool bad[CARD];                     // fails, alone or in a block
    uint8_t retry[CARD];                // retries the driver needs for it
    uint32_t slow_us[CARD];             // added to a read that covers it
    uint32_t dead_from;                 // every read from here fails (a pulled card)
    bool end_quirk;                     // a read of several sectors with the last fails, and
    bool wedged;                        // ...then every read fails (dev-3's card)
    int64_t flaky;                      // a block read from here fails once (-1: none)
    unsigned stop_after;                // a stop is asked after this many reads (0: never)
    uint64_t now;
    uint32_t retries;
    unsigned reads;
    char lines[300][SCAN_LINE_MAX];
    unsigned nlines;
} fk;

static uint8_t buf[SCAN_BLOCK * SCAN_SECTOR];

static bool rd(void *ctx, uint64_t lba, uint32_t n, uint8_t *b) {
    (void)ctx;
    (void)b;
    fk.reads++;
    fk.now += 1000;                     // 1 ms a read
    if (fk.end_quirk && n > 1 && lba + n == CARD)
        fk.wedged = true;
    bool ok = lba + n <= CARD && lba + n <= fk.dead_from && !fk.wedged;
    if (n > 1 && (int64_t)lba == fk.flaky) {
        fk.flaky = -1;
        ok = false;
    }
    for (uint64_t s = lba; s < lba + n && s < CARD; s++) {
        fk.now += fk.slow_us[s];
        fk.retries += fk.retry[s];
        if (fk.bad[s])
            ok = false;
    }
    return ok;
}

static uint32_t retries(void *ctx) {
    (void)ctx;
    return fk.retries;
}

static uint64_t now_us(void *ctx) {
    (void)ctx;
    return fk.now;
}

static bool stp(void *ctx) {
    (void)ctx;
    return fk.stop_after && fk.reads >= fk.stop_after;
}

static void line(void *ctx, const char *t) {
    (void)ctx;
    if (fk.nlines < sizeof(fk.lines) / sizeof(fk.lines[0]))
        snprintf(fk.lines[fk.nlines], SCAN_LINE_MAX, "%s", t);
    fk.nlines++;
}

static scan_t s;

static void fresh(void) {
    memset(&fk, 0, sizeof(fk));
    fk.dead_from = UINT32_MAX;
    fk.flaky = -1;
    memset(&s, 0, sizeof(s));
    s.read = rd;
    s.retries = retries;
    s.now_us = now_us;
    s.line = line;
    s.stop = stp;
    s.buf = buf;
    scan_start(&s);
}

// Scan the whole fake card, as sd scan's loop does: false if it gave up.
static bool scan_all(void) {
    for (uint64_t lba = 0; lba < CARD; lba += SCAN_BLOCK) {
        uint32_t n = CARD - lba < SCAN_BLOCK ? (uint32_t)(CARD - lba) : SCAN_BLOCK;
        if (!scan_block(&s, lba, n)) {
            scan_finish(&s);
            return false;
        }
    }
    scan_finish(&s);
    return true;
}

TEST(clean_card) {
    fresh();
    CHECK(scan_all());
    CHECK_EQ(fk.nlines, 0u);
    CHECK_EQ(s.failed + s.retried + s.slow, 0u);
    CHECK_EQ(fk.reads, CARD / SCAN_BLOCK);
    CHECK_EQ(scan_median_us(&s), 896u);     // 1000 µs: the quarter octave from 896 to 1023
}

TEST(failed_sectors_named_and_merged) {
    fresh();
    fk.bad[100] = fk.bad[101] = fk.bad[102] = true;
    fk.bad[2000] = true;
    CHECK(scan_all());
    CHECK_EQ(s.failed, 4u);
    CHECK_EQ(s.ranges, 2u);
    CHECK_EQ(fk.nlines, 2u);
    CHECK(!strcmp(fk.lines[0], "  failed: sectors 100-102 (3), unreadable after the driver's "
                               "retries"));
    CHECK(!strcmp(fk.lines[1], "  failed: sector 2000, unreadable after the driver's retries"));
    // The two bad blocks were each read again sector by sector.
    CHECK_EQ(fk.reads, CARD / SCAN_BLOCK + 2 * SCAN_BLOCK);
}

TEST(retried_block_and_sector) {
    fresh();
    fk.retry[640] = 2;                      // block 10: read, after 2 retries
    fk.retry[700] = 1;                      // block 10 too: 3 in all for the block
    fk.bad[1290] = true;                    // block 20 fails; sector 1291 alone needs a retry
    fk.retry[1291] = 1;
    CHECK(scan_all());
    CHECK_EQ(fk.nlines, 3u);
    CHECK(!strcmp(fk.lines[0], "  retried: sectors 640-703 (64), read after 3 retries"));
    CHECK(!strcmp(fk.lines[1], "  failed: sector 1290, unreadable after the driver's retries"));
    // The failed block's own read counted sector 1291's retry too; alone it needs one more.
    CHECK(!strcmp(fk.lines[2], "  retried: sector 1291, read after 1 retry"));
    CHECK_EQ(s.retried, 65u);
    CHECK_EQ(s.failed, 1u);
}

TEST(slow_block) {
    fresh();
    fk.slow_us[3000] = 40000;               // block 46: 41 ms against a median of 1 ms
    fk.slow_us[3100] = 15000;               // block 48: 16 ms, over 10x too
    fk.slow_us[3200] = 5000;                // block 50: 6 ms, under
    CHECK(scan_all());
    CHECK_EQ(fk.nlines, 2u);
    CHECK(!strncmp(fk.lines[0], "  slow: sectors 2944-3007 (64), 41 ms (median 1 ms)", 60));
    CHECK(!strncmp(fk.lines[1], "  slow: sectors 3072-3135 (64), 16 ms (median 1 ms)", 60));
    CHECK_EQ(s.slow, 128u);
}

TEST(slow_needs_enough_reads) {
    fresh();
    fk.slow_us[5] = 40000;                  // the very first block: no median yet
    CHECK(scan_all());
    CHECK_EQ(s.slow, 0u);
    CHECK_EQ(fk.nlines, 0u);
}

TEST(adjacent_slow_blocks_merge_with_the_slowest) {
    fresh();
    fk.slow_us[2000] = 20000;               // block 31
    fk.slow_us[2050] = 30000;               // block 32
    CHECK(scan_all());
    CHECK_EQ(fk.nlines, 1u);
    CHECK(!strcmp(fk.lines[0], "  slow: sectors 1984-2111 (128), 31 ms (median 1 ms)"));
}

TEST(gives_up_after_failed_reads_in_a_row) {
    fresh();
    fk.dead_from = 1000;                    // pulled partway
    CHECK(!scan_all());
    CHECK(s.gave_up);
    // Block 15 (960-1023) fails; alone, 960-999 read (which resets the count), and then
    // 1000-1007 fail: SCAN_GIVE_UP in a row.
    CHECK_EQ(s.failed, (uint64_t)SCAN_GIVE_UP);
    CHECK_EQ(fk.nlines, 1u);
    CHECK(!strcmp(fk.lines[0], "  failed: sectors 1000-1007 (8), unreadable after the driver's "
                               "retries"));
    CHECK_EQ(s.next, 1008u);                // going on from there passes the bad run
    CHECK(!scan_block(&s, 2000, SCAN_BLOCK));    // and it stays stopped
}

TEST(a_success_resets_the_count) {
    fresh();
    for (int i = 0; i < 4096; i += 2)
        fk.bad[i] = true;                   // every other sector: never 8 in a row
    CHECK(scan_all());
    CHECK(!s.gave_up);
    CHECK_EQ(s.failed, 2048u);
}

TEST(the_last_sector_is_read_alone) {
    fresh();
    fk.end_quirk = true;
    CHECK(!scan_all());                     // without card_sectors: the card wedges, as dev-3's
    CHECK(s.gave_up);                       // did, and the scan gives up before the end
    fresh();
    fk.end_quirk = true;
    s.card_sectors = CARD;
    CHECK(scan_all());
    CHECK(!fk.wedged);
    CHECK_EQ(s.failed, 0u);
    CHECK_EQ(fk.nlines, 0u);
    CHECK_EQ(fk.reads, CARD / SCAN_BLOCK + 1);
}

TEST(a_passing_block_failure_is_retried) {
    fresh();
    fk.flaky = 640;                         // block 10 fails once; its sectors all read alone
    CHECK(scan_all());
    CHECK_EQ(fk.nlines, 1u);
    CHECK(!strcmp(fk.lines[0], "  retried: sectors 640-703 (64), read after 1 retry"));
    CHECK_EQ(s.retried, 64u);
    CHECK_EQ(s.failed, 0u);
}

TEST(a_retried_block_is_not_also_slow) {
    fresh();
    fk.retry[3000] = 1;
    fk.slow_us[3000] = 40000;
    CHECK(scan_all());
    CHECK_EQ(fk.nlines, 1u);
    CHECK(!strcmp(fk.lines[0], "  retried: sectors 2944-3007 (64), read after 1 retry"));
    CHECK_EQ(s.slow, 0u);
}

TEST(a_stop_is_seen_between_sector_reads) {
    fresh();
    fk.dead_from = 0;                       // nothing answers: each read would be a timeout
    fk.stop_after = 3;                      // the block, then sectors 0 and 1
    CHECK(!scan_all());
    CHECK(s.stopped);
    CHECK(!s.gave_up);
    CHECK_EQ(fk.reads, 3u);
    CHECK_EQ(s.next, 2u);                   // sectors 0 and 1 judged (failed)
    CHECK_EQ(s.failed, 2u);
}

TEST(a_stop_between_the_last_sectors_reads) {
    fresh();
    fk.end_quirk = true;
    s.card_sectors = CARD;
    fk.stop_after = 1;                      // asked after the end's first read: 63 sectors
    CHECK(!scan_block(&s, CARD - SCAN_BLOCK, SCAN_BLOCK));
    CHECK(s.stopped);
    CHECK_EQ(fk.reads, 1u);
    CHECK_EQ(s.next, (uint64_t)CARD - 1);   // the last sector, not yet read
}

TEST(lines_stop_at_the_cap) {
    fresh();
    for (int i = 0; i < 4096; i += 2)
        fk.bad[i] = true;                   // 2048 separate ranges
    CHECK(scan_all());
    CHECK_EQ(s.ranges, 2048u);
    CHECK_EQ(fk.nlines, (unsigned)SCAN_LINES_MAX + 1);
    CHECK(!strcmp(fk.lines[SCAN_LINES_MAX],
                  "  (more problems are not listed; the totals count them)"));
}

TEST(median_quarter_octaves) {
    fresh();
    for (unsigned i = 0; i < 9; i++) {
        s.hist[40]++;                       // 2^10 to 2^10 * 5/4: from 1024 µs
        s.timed++;
    }
    for (unsigned i = 0; i < 8; i++) {
        s.hist[60]++;
        s.timed++;
    }
    CHECK_EQ(scan_median_us(&s), 1024u);
}

TEST_MAIN(
    RUN(clean_card);
    RUN(failed_sectors_named_and_merged);
    RUN(retried_block_and_sector);
    RUN(slow_block);
    RUN(slow_needs_enough_reads);
    RUN(adjacent_slow_blocks_merge_with_the_slowest);
    RUN(gives_up_after_failed_reads_in_a_row);
    RUN(a_success_resets_the_count);
    RUN(the_last_sector_is_read_alone);
    RUN(a_passing_block_failure_is_retried);
    RUN(a_retried_block_is_not_also_slow);
    RUN(a_stop_is_seen_between_sector_reads);
    RUN(a_stop_between_the_last_sectors_reads);
    RUN(lines_stop_at_the_cap);
    RUN(median_quarter_octaves);
)
