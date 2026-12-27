// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/card_erase.c: a whole card erased and looked at, over a card that is one byte a sector.
// The same over the driver, for `sd format erase` and `shred`: tests/sd_mount/test_sd_mount.c.

#include <stdint.h>
#include <string.h>

#include "files/card_erase.h"
#include "test.h"

#define SECTORS (100u * 8192u + 77u)
#define OLD     0x5a

static uint8_t card[SECTORS];
static unsigned calls, fail_from, fail_n;       // the calls that fail: fail_n of them from fail_from
static unsigned late_at;                        // the call the card outlasts (0: none)
static uint32_t biggest;
static uint64_t last_done, unreadable;
static uint8_t erased_as;

static card_erased_t erase(void *ctx, uint64_t first, uint32_t count) {
    (void)ctx;
    calls++;
    CHECK(first + count <= SECTORS);
    biggest = count > biggest ? count : biggest;
    if (calls == late_at)
        return CARD_ERASE_LATE;
    if (calls >= fail_from && calls < fail_from + fail_n)
        return CARD_ERASE_FAILED;
    memset(card + first, erased_as, count);
    return CARD_ERASED;
}
static bool read_one(void *ctx, uint64_t sector, uint8_t *buf) {
    (void)ctx;
    CHECK(sector < SECTORS);
    memset(buf, card[sector], 512);
    return sector != unreadable;
}
static void beat(void *ctx, uint64_t done) {
    (void)ctx;
    CHECK(done >= last_done && done <= SECTORS);
    last_done = done;
}
static const card_erase_io_t io = {.erase = erase, .read = read_one, .beat = beat};

static void fresh(void) {
    memset(card, OLD, sizeof(card));
    calls = fail_from = fail_n = late_at = 0;
    biggest = 0;
    last_done = 0;
    unreadable = UINT64_MAX;
    erased_as = 0xff;
}
static unsigned old_left(void) {
    unsigned n = 0;
    for (uint32_t s = 0; s < SECTORS; s++)
        n += card[s] == OLD;
    return n;
}

static void every_sector_is_erased(void) {
    static const uint32_t units[] = {0, 128, 8192, 24576, 131072};
    for (unsigned i = 0; i < 5; i++) {
        fresh();
        erased_as = i & 1 ? 0 : 0xff;
        CHECK_EQ(card_erase_all(&io, SECTORS, units[i]), CARD_ERASED);
        CHECK_EQ(old_left(), 0);
        CHECK_EQ(biggest, units[i] > 8192 ? units[i] : 8192);
        CHECK_EQ(last_done, SECTORS);
        uint8_t buf[512];
        uint64_t where;
        CHECK_EQ(card_erase_check(&io, SECTORS, 4096, buf, &where), CARD_EMPTY);
    }
}

static void a_failed_piece_is_told_and_the_rest_erased(void) {
    fresh();
    fail_from = 5;
    fail_n = 7;
    CHECK_EQ(card_erase_all(&io, SECTORS, 0), CARD_ERASE_FAILED);
    CHECK_EQ(calls, 101);
    CHECK_EQ(old_left(), 7 * 8192);
}

static void eight_failures_in_a_row_end_it(void) {
    fresh();
    fail_from = 5;
    fail_n = 1000;
    CHECK_EQ(card_erase_all(&io, SECTORS, 0), CARD_ERASE_FAILED);
    CHECK_EQ(calls, 12);
}

static void a_late_card_is_sent_nothing_more(void) {
    fresh();
    late_at = 3;
    CHECK_EQ(card_erase_all(&io, SECTORS, 0), CARD_ERASE_LATE);
    CHECK_EQ(calls, 3);
}

static void old_data_is_found(void) {
    uint8_t buf[512];
    uint64_t where;
    static const uint64_t at[] = {0, 4096, SECTORS - 1, SECTORS * 100ull / 256};
    for (unsigned i = 0; i < 4; i++) {
        fresh();
        CHECK_EQ(card_erase_all(&io, SECTORS, 0), CARD_ERASED);
        card[at[i]] = OLD;
        CHECK_EQ(card_erase_check(&io, SECTORS, 4096, buf, &where), CARD_NOT_EMPTY);
        CHECK_EQ(where, at[i]);
        card[at[i]] = 0;
        CHECK_EQ(card_erase_check(&io, SECTORS, 4096, buf, &where), CARD_EMPTY);
        unreadable = at[i];             // one that can't be read isn't known to be empty
        CHECK_EQ(card_erase_check(&io, SECTORS, 4096, buf, &where), CARD_UNREADABLE);
        CHECK_EQ(where, at[i]);
    }
}

TEST_MAIN(
    RUN(every_sector_is_erased);
    RUN(a_failed_piece_is_told_and_the_rest_erased);
    RUN(eight_failures_in_a_row_end_it);
    RUN(a_late_card_is_sent_nothing_more);
    RUN(old_data_is_found);
)
