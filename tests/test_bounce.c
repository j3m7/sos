// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/bounce.h (docs/design/ext4.md §5.3, §10): card sectors through an
// SRAM buffer, against a fake card that records which buffer each command was given and can
// fail a chosen sector.

#include <stdint.h>
#include <string.h>

#include "files/bounce.h"
#include "test.h"

#define CARD_SECTORS 64
#define SRAM_SECTORS 8

static uint8_t card[CARD_SECTORS][BOUNCE_SECTOR];
static uint8_t sram[SRAM_SECTORS * BOUNCE_SECTOR + 1];     // one byte past it: never touched
static struct {
    unsigned commands;
    uint32_t bad;                   // a sector that fails (UINT32_MAX: none)
    bool other_buffer;              // a command was given a buffer that isn't `sram`
    uint32_t most;                  // the most sectors one command moved
} fake;

static void card_fill(void) {
    for (uint32_t s = 0; s < CARD_SECTORS; s++)
        for (uint32_t i = 0; i < BOUNCE_SECTOR; i++)
            card[s][i] = (uint8_t)(s * 13 + i);
    memset(&fake, 0, sizeof fake);
    fake.bad = UINT32_MAX;
    memset(sram, 0xA5, sizeof sram);
}

static bool command(const uint8_t *buf, uint32_t sector, uint32_t count) {
    fake.commands++;
    if (buf != sram)
        fake.other_buffer = true;
    if (count > fake.most)
        fake.most = count;
    return sector + count <= CARD_SECTORS && !(fake.bad >= sector && fake.bad < sector + count);
}

static bool card_read(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count) {
    CHECK(ctx == &fake);
    if (!command(buf, sector, count))
        return false;
    memcpy(buf, card[sector], (size_t)count * BOUNCE_SECTOR);
    return true;
}

static bool card_write(void *ctx, const uint8_t *buf, uint32_t sector, uint32_t count) {
    CHECK(ctx == &fake);
    if (!command(buf, sector, count))
        return false;
    memcpy(card[sector], buf, (size_t)count * BOUNCE_SECTOR);
    return true;
}

// Every length from 1 to 3 chunks and a bit, read: the card's bytes arrive, the card sees only
// the SRAM buffer, in commands no longer than it, as few as can carry them.
static void reads_go_through_sram_in_chunks(void) {
    static uint8_t out[CARD_SECTORS * BOUNCE_SECTOR];
    for (uint32_t count = 1; count <= 3 * SRAM_SECTORS + 1; count++) {
        card_fill();
        memset(out, 0, sizeof out);
        CHECK(bounce_read(out, 5, count, sram, SRAM_SECTORS, card_read, &fake));
        CHECK_MEM(out, card[5], (size_t)count * BOUNCE_SECTOR);
        CHECK_EQ(out[count * BOUNCE_SECTOR], 0);        // nothing past the end
        CHECK(!fake.other_buffer);
        CHECK(fake.most <= SRAM_SECTORS);
        CHECK_EQ(fake.commands, (count + SRAM_SECTORS - 1) / SRAM_SECTORS);
        CHECK_EQ(sram[SRAM_SECTORS * BOUNCE_SECTOR], 0xA5);
    }
}

static void writes_go_through_sram_in_chunks(void) {
    static uint8_t in[CARD_SECTORS * BOUNCE_SECTOR];
    for (uint32_t count = 1; count <= 3 * SRAM_SECTORS + 1; count++) {
        card_fill();
        for (size_t i = 0; i < sizeof in; i++)
            in[i] = (uint8_t)(i * 31 + count);
        CHECK(bounce_write(in, 9, count, sram, SRAM_SECTORS, card_write, &fake));
        CHECK_MEM(card[9], in, (size_t)count * BOUNCE_SECTOR);
        CHECK_EQ(card[9 + count][0], (uint8_t)((9 + count) * 13));   // the next sector as it was
        CHECK(!fake.other_buffer);
        CHECK(fake.most <= SRAM_SECTORS);
        CHECK_EQ(fake.commands, (count + SRAM_SECTORS - 1) / SRAM_SECTORS);
        CHECK_EQ(sram[SRAM_SECTORS * BOUNCE_SECTOR], 0xA5);
    }
}

// A chunk that fails stops the call: no command after it, and what came before it stays.
static void a_failed_chunk_stops_the_call(void) {
    static uint8_t out[CARD_SECTORS * BOUNCE_SECTOR];
    card_fill();
    fake.bad = 5 + SRAM_SECTORS + 2;                    // in the second chunk
    memset(out, 0, sizeof out);
    CHECK(!bounce_read(out, 5, 3 * SRAM_SECTORS, sram, SRAM_SECTORS, card_read, &fake));
    CHECK_EQ(fake.commands, 2);
    CHECK_MEM(out, card[5], SRAM_SECTORS * BOUNCE_SECTOR);
    CHECK_EQ(out[SRAM_SECTORS * BOUNCE_SECTOR], 0);

    static uint8_t in[CARD_SECTORS * BOUNCE_SECTOR];
    memset(in, 0x3C, sizeof in);
    card_fill();
    fake.bad = 20 + SRAM_SECTORS;                       // the second chunk's first sector
    CHECK(!bounce_write(in, 20, 3 * SRAM_SECTORS, sram, SRAM_SECTORS, card_write, &fake));
    CHECK_EQ(fake.commands, 2);
    CHECK_EQ(card[20 + SRAM_SECTORS - 1][0], 0x3C);
    CHECK_EQ(card[20 + 2 * SRAM_SECTORS][0], (uint8_t)((20 + 2 * SRAM_SECTORS) * 13));
}

// No SRAM buffer: refused, the card not asked.
static void no_buffer_is_refused(void) {
    uint8_t out[BOUNCE_SECTOR];
    card_fill();
    CHECK(!bounce_read(out, 0, 1, sram, 0, card_read, &fake));
    CHECK(!bounce_write(out, 0, 1, sram, 0, card_write, &fake));
    CHECK_EQ(fake.commands, 0);
}

TEST_MAIN(
    RUN(reads_go_through_sram_in_chunks);
    RUN(writes_go_through_sram_in_chunks);
    RUN(a_failed_chunk_stops_the_call);
    RUN(no_buffer_is_refused);
)
