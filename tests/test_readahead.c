// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/readahead.h (#1007): the card layer's read-ahead, against a fake card
// that counts its commands and can fail chosen sectors.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "files/readahead.h"
#include "test.h"

#define CARD_SECTORS 200

static uint8_t card[CARD_SECTORS][READAHEAD_SECTOR];
static struct {
    unsigned commands, sectors;     // fetches made, sectors they read
    uint32_t bad;                   // a sector that fails to read (UINT32_MAX: none)
    uint32_t last_count;            // the last fetch's count
} fake;

static void card_fill(void) {
    for (uint32_t s = 0; s < CARD_SECTORS; s++)
        for (uint32_t i = 0; i < READAHEAD_SECTOR; i++)
            card[s][i] = (uint8_t)(s * 7 + i);
    memset(&fake, 0, sizeof(fake));
    fake.bad = UINT32_MAX;
}

static bool fetch(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count) {
    (void)ctx;
    fake.commands++;
    fake.last_count = count;
    if (sector + count > CARD_SECTORS || (fake.bad >= sector && fake.bad < sector + count))
        return false;
    memcpy(buf, card[sector], (size_t)count * READAHEAD_SECTOR);
    fake.sectors += count;
    return true;
}

static uint8_t ra_buf[READAHEAD_BYTES];

static void setup(readahead_t *ra, uint32_t limit) {
    card_fill();
    readahead_init(ra);
    ra->buf = ra_buf;
    ra->limit = limit;
}

static bool read1(readahead_t *ra, uint32_t sector, uint8_t *out) {
    return readahead_read(ra, out, sector, 1, fetch, NULL);
}

// A directory scan: 64 sectors, one at a time, as FatFs read them.
TEST(a_scan_reads_eight_sectors_per_command_after_the_first) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    uint8_t out[READAHEAD_SECTOR];
    for (uint32_t s = 100; s < 164; s++) {
        CHECK(read1(&ra, s, out));
        CHECK(!memcmp(out, card[s], READAHEAD_SECTOR));
    }
    // The first read alone (nothing to follow on from), then 63 sectors in 8 read-aheads.
    CHECK_EQ(fake.commands, 1u + 8u);
    CHECK_EQ(ra.fetches, 8u);
    CHECK_EQ(ra.hits, 55u);                // 63 reads, 8 of them answered by the read-ahead itself
}

TEST(random_single_reads_read_one_sector_each) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    uint8_t out[READAHEAD_SECTOR];
    static const uint32_t order[] = {50, 10, 90, 30, 70, 11, 150, 5};
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        CHECK(read1(&ra, order[i], out));
        CHECK(!memcmp(out, card[order[i]], READAHEAD_SECTOR));
    }
    // 11 follows 10, but 70 came between: no read-ahead, one sector a command.
    CHECK_EQ(fake.commands, 8u);
    CHECK_EQ(fake.sectors, 8u);
    CHECK_EQ(ra.fetches, 0u);
}

// A lookup elsewhere (FatFs's FAT or bitmap) between two of a scan's sectors doesn't end the
// scan's run.
TEST(a_lookup_inside_a_scan_keeps_the_run) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    uint8_t out[READAHEAD_SECTOR];
    CHECK(read1(&ra, 20, out));
    CHECK(read1(&ra, 21, out));             // read-ahead: 21-28
    CHECK_EQ(fake.commands, 2u);
    CHECK(read1(&ra, 3, out));              // the lookup: one sector
    CHECK_EQ(fake.last_count, 1u);
    CHECK(read1(&ra, 22, out));             // held
    CHECK(!memcmp(out, card[22], READAHEAD_SECTOR));
    CHECK_EQ(fake.commands, 3u);
    for (uint32_t s = 23; s <= 28; s++)
        CHECK(read1(&ra, s, out));
    CHECK(read1(&ra, 3, out));              // another lookup
    CHECK(read1(&ra, 29, out));             // just past the held run: the next read-ahead
    CHECK_EQ(fake.last_count, (uint32_t)READAHEAD_SECTORS);
    CHECK(!memcmp(out, card[29], READAHEAD_SECTOR));
}

TEST(multi_sector_reads_go_through_and_are_not_held) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    uint8_t out[4 * READAHEAD_SECTOR];
    CHECK(readahead_read(&ra, out, 40, 4, fetch, NULL));
    CHECK(!memcmp(out, card[40], 4 * READAHEAD_SECTOR));
    CHECK_EQ(fake.last_count, 4u);
    CHECK_EQ(ra.count, 0u);
    CHECK(read1(&ra, 44, out));             // a multi-sector read isn't a run to follow
    CHECK_EQ(fake.last_count, 1u);
}

TEST(no_read_ahead_past_the_volume) {
    readahead_t ra;
    setup(&ra, 103);                        // the volume ends at sector 103
    uint8_t out[READAHEAD_SECTOR];
    CHECK(read1(&ra, 99, out));
    CHECK(read1(&ra, 100, out));            // 100, 101, 102: the 3 left
    CHECK_EQ(fake.last_count, 3u);
    CHECK(read1(&ra, 101, out));
    CHECK(read1(&ra, 102, out));
    CHECK(!memcmp(out, card[102], READAHEAD_SECTOR));
    CHECK_EQ(fake.commands, 2u);
    // The last sector alone isn't worth a read-ahead.
    setup(&ra, 103);
    CHECK(read1(&ra, 101, out));
    CHECK(read1(&ra, 102, out));
    CHECK_EQ(fake.last_count, 1u);
    CHECK(!readahead_would_fetch(&ra, 103));
}

// A bad sector inside the read-ahead: the sector asked for still reads, and no read-ahead is
// tried again (the card isn't asked for the bad sector at every read that follows).
TEST(a_failed_read_ahead_falls_back_and_stops_reading_ahead) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    fake.bad = 64;
    uint8_t out[READAHEAD_SECTOR];
    CHECK(read1(&ra, 60, out));
    CHECK(read1(&ra, 61, out));             // read-ahead 61-68 fails at 64; 61 alone reads
    CHECK(!memcmp(out, card[61], READAHEAD_SECTOR));
    CHECK(ra.failed);
    unsigned before = fake.commands;
    CHECK(read1(&ra, 62, out));
    CHECK(read1(&ra, 63, out));
    CHECK_EQ(fake.commands, before + 2);    // a sector a command now
    CHECK_EQ(fake.last_count, 1u);
    CHECK(!read1(&ra, 64, out));            // the bad sector itself still fails
    // The failed fetch left nothing behind: the buffer may have held decrypted sectors.
    static const uint8_t zero[READAHEAD_BYTES];
    CHECK(!memcmp(ra_buf, zero, sizeof(zero)));
    readahead_drop(&ra);
    CHECK(ra.failed);                       // a drop doesn't clear it; the next mount does
    readahead_init(&ra);
    CHECK(!ra.failed);
}

TEST(a_failed_read_holds_nothing) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    uint8_t out[READAHEAD_SECTOR];
    CHECK(read1(&ra, 10, out));
    CHECK(read1(&ra, 11, out));             // holds 11-18
    fake.bad = 150;
    CHECK(!read1(&ra, 150, out));
    CHECK_EQ(ra.count, 0u);
    unsigned before = fake.commands;
    CHECK(read1(&ra, 12, out));             // read from the card again
    CHECK_EQ(fake.commands, before + 1);
}

TEST(writes_update_what_is_held) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    uint8_t out[READAHEAD_SECTOR], data[3 * READAHEAD_SECTOR];
    CHECK(read1(&ra, 30, out));
    CHECK(read1(&ra, 31, out));             // holds 31-38
    memset(data, 0xa5, sizeof(data));
    // Three sectors from 37: 37 and 38 are held, 39 isn't.
    memcpy(card[37], data, sizeof(data));   // what the layer wrote to the card
    readahead_wrote(&ra, data, 37, 3);
    unsigned before = fake.commands;
    for (uint32_t s = 32; s <= 38; s++) {
        CHECK(read1(&ra, s, out));
        CHECK(!memcmp(out, card[s], READAHEAD_SECTOR));
    }
    CHECK_EQ(fake.commands, before);        // all held
    // A write that starts before the held run.
    setup(&ra, CARD_SECTORS);
    CHECK(read1(&ra, 50, out));
    CHECK(read1(&ra, 51, out));             // holds 51-58
    memset(data, 0x3c, sizeof(data));
    memcpy(card[49], data, sizeof(data));   // 49-51
    readahead_wrote(&ra, data, 49, 3);
    CHECK(read1(&ra, 51, out));
    CHECK(!memcmp(out, card[51], READAHEAD_SECTOR));
}

TEST(without_a_buffer_every_read_goes_to_the_card) {
    readahead_t ra;
    setup(&ra, CARD_SECTORS);
    ra.buf = NULL;
    uint8_t out[READAHEAD_SECTOR];
    for (uint32_t s = 0; s < 20; s++) {
        CHECK(read1(&ra, s, out));
        CHECK(!memcmp(out, card[s], READAHEAD_SECTOR));
    }
    CHECK_EQ(fake.commands, 20u);
    CHECK_EQ(fake.last_count, 1u);
    CHECK(readahead_would_fetch(&ra, 20));  // the layer would take the memory now
}

// Random reads (runs and jumps, single and multi-sector) and writes, with the card as the truth:
// every read must give what the card holds at that moment.
TEST(random_reads_and_writes_always_read_what_the_card_holds) {
    readahead_t ra;
    uint32_t seed = 12345;
    for (int round = 0; round < 50; round++) {
        setup(&ra, CARD_SECTORS - (uint32_t)(round % 5));
        uint32_t at = 0;
        for (int op = 0; op < 2000; op++) {
            seed = seed * 1103515245u + 12345u;
            uint32_t r = seed >> 8;
            uint32_t kind = r % 10;
            if (kind < 6) {                         // the next sector, as a scan reads
                at = (at + 1) % ra.limit;
            } else if (kind < 8) {                  // a jump
                at = (r >> 4) % ra.limit;
            }
            if (kind == 8) {                        // a write of 1-4 sectors
                uint32_t n = 1 + (r >> 4) % 4;
                uint32_t s = (r >> 8) % (ra.limit - n);
                uint8_t data[4 * READAHEAD_SECTOR];
                for (size_t i = 0; i < (size_t)n * READAHEAD_SECTOR; i++)
                    data[i] = (uint8_t)(seed >> (i % 24));
                memcpy(card[s], data, (size_t)n * READAHEAD_SECTOR);
                readahead_wrote(&ra, data, s, n);
                continue;
            }
            if (kind == 9) {                        // a multi-sector read
                uint32_t n = 2 + (r >> 4) % 6;
                uint32_t s = (r >> 8) % (ra.limit - n);
                uint8_t out[7 * READAHEAD_SECTOR];
                CHECK(readahead_read(&ra, out, s, n, fetch, NULL));
                CHECK(!memcmp(out, card[s], (size_t)n * READAHEAD_SECTOR));
                continue;
            }
            uint8_t out[READAHEAD_SECTOR];
            CHECK(read1(&ra, at, out));
            if (memcmp(out, card[at], READAHEAD_SECTOR)) {
                fprintf(stderr, "round %d op %d: sector %u read stale\n", round, op, at);
                CHECK(0);
                return;
            }
        }
        CHECK(ra.hits > 0);                         // the runs did use the buffer
    }
}

// After Reviewer's stress test for #1009: small volumes (down to 2 sectors), writes of 1-20
// sectors over and around the held run, writes that fail part-way (the card has part of the new
// data; the layer drops), fetches that fail at random after scribbling on the buffer, and drops.
// Every read that succeeds must give what the card holds; nothing is ever read past the volume.
static struct {
    uint32_t seed, limit;
    unsigned failp;                         // a fetch fails 1 in failp times (0: never)
    bool past_limit;
} st;

static uint32_t st_rnd(void) {
    st.seed = st.seed * 1103515245u + 12345u;
    return st.seed >> 8;
}

static bool st_fetch(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count) {
    (void)ctx;
    if ((uint64_t)sector + count > st.limit) {
        st.past_limit = true;
        return false;
    }
    if (st.failp && st_rnd() % st.failp == 0) {
        memset(buf, 0xee, (size_t)count * READAHEAD_SECTOR / 2);   // a transfer cut short
        return false;
    }
    memcpy(buf, card[sector], (size_t)count * READAHEAD_SECTOR);
    return true;
}

TEST(stress_writes_across_the_run_failed_writes_and_failed_fetches) {
    readahead_t ra;
    st.seed = 1;
    for (int round = 0; round < 4000; round++) {   // Reviewer ran 20,000 under ASan/UBSan
        readahead_init(&ra);
        ra.buf = ra_buf;
        st.limit = 2 + st_rnd() % 62;       // sectors 0-63 of the fake card
        ra.limit = st.limit;
        st.failp = st_rnd() % 4 ? 0 : 3 + st_rnd() % 10;
        for (uint32_t s = 0; s < 64; s++)
            memset(card[s], (int)st_rnd(), READAHEAD_SECTOR);
        uint32_t at = 0;
        for (int op = 0; op < 300; op++) {
            uint32_t k = st_rnd() % 10;
            if (k < 5)
                at = (at + 1) % st.limit;
            else if (k < 7)
                at = st_rnd() % st.limit;
            if (k == 7) {                   // a write, maybe failing part-way
                uint32_t n = 1 + st_rnd() % 20;
                if (n > st.limit)
                    n = st.limit;
                uint32_t s = st_rnd() % (st.limit - n + 1);
                uint8_t d[20 * READAHEAD_SECTOR];
                for (size_t i = 0; i < (size_t)n * READAHEAD_SECTOR; i++)
                    d[i] = (uint8_t)st_rnd();
                if (st.failp && st_rnd() % 3 == 0) {
                    memcpy(card[s], d, (size_t)(st_rnd() % n) * READAHEAD_SECTOR);
                    readahead_drop(&ra);
                } else {
                    memcpy(card[s], d, (size_t)n * READAHEAD_SECTOR);
                    readahead_wrote(&ra, d, s, n);
                }
                continue;
            }
            if (k == 8) {                   // a multi-sector read
                uint32_t n = 1 + st_rnd() % 8;
                if (n > st.limit)
                    n = st.limit;
                uint32_t s = st_rnd() % (st.limit - n + 1);
                uint8_t o[8 * READAHEAD_SECTOR];
                if (readahead_read(&ra, o, s, n, st_fetch, NULL) &&
                    memcmp(o, card[s], (size_t)n * READAHEAD_SECTOR)) {
                    fprintf(stderr, "round %d op %d: %u sectors at %u read stale\n", round, op,
                            n, s);
                    CHECK(0);
                    return;
                }
                continue;
            }
            if (k == 9) {
                readahead_drop(&ra);
                continue;
            }
            uint8_t o[READAHEAD_SECTOR];
            if (readahead_read(&ra, o, at, 1, st_fetch, NULL) &&
                memcmp(o, card[at], READAHEAD_SECTOR)) {
                fprintf(stderr, "round %d op %d: sector %u read stale\n", round, op, at);
                CHECK(0);
                return;
            }
        }
        if (st.past_limit) {
            fprintf(stderr, "round %d: a fetch went past the volume\n", round);
            CHECK(0);
            return;
        }
    }
    CHECK(1);
}

TEST_MAIN(
    RUN(a_scan_reads_eight_sectors_per_command_after_the_first);
    RUN(random_single_reads_read_one_sector_each);
    RUN(a_lookup_inside_a_scan_keeps_the_run);
    RUN(multi_sector_reads_go_through_and_are_not_held);
    RUN(no_read_ahead_past_the_volume);
    RUN(a_failed_read_ahead_falls_back_and_stops_reading_ahead);
    RUN(a_failed_read_holds_nothing);
    RUN(writes_update_what_is_held);
    RUN(without_a_buffer_every_read_goes_to_the_card);
    RUN(random_reads_and_writes_always_read_what_the_card_holds);
    RUN(stress_writes_across_the_run_failed_writes_and_failed_fetches);
)
