// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/featrec.c, the feature record: its field list, its two slots, power cuts, and real
// sealing (core/seal.c).

#include "test.h"

#include "core/config_priv.h"
#include "core/featrec.h"
#include "core/seal.h"

static uint8_t flash[2][FEATREC_SLOT];
static size_t cut_after;                    // bytes a write programs before the power goes
static unsigned writes;

static const uint8_t *slot_read(void *ctx, unsigned slot) {
    (void)ctx;
    return flash[slot];
}

static bool slot_write(void *ctx, unsigned slot, const void *data, size_t len) {
    (void)ctx;
    writes++;
    memset(flash[slot], 0xff, FEATREC_SLOT);
    if (len)
        memcpy(flash[slot], data, len < cut_after ? len : cut_after);
    return true;
}

static bool counting_random(void *ctx, uint8_t *out, size_t len) {
    static uint8_t n;
    (void)ctx;
    memset(out, ++n, len);
    return true;
}

static seal_ctx_t seal;
static sealer_t sealer;
static featrec_store_t store = {slot_read, slot_write, NULL, &sealer};
static uint8_t list[FEATREC_MAX + 1], work[FEATREC_SLOT];
static size_t len;

static void setup(void) {
    memset(flash, 0xff, sizeof(flash));
    memset(&seal, 0, sizeof(seal));
    memset(seal.key, 0x42, sizeof(seal.key));
    seal.have_key = true;
    seal.random = counting_random;
    sealer = seal_sealer(&seal);
    cut_after = FEATREC_SLOT;
    writes = 0;
    len = 0;
}

// The CRC of a record changed by hand.
static void fix_crc(uint8_t *slot) {
    size_t n = slot[12] | (size_t)slot[13] << 8;
    uint32_t crc = config_crc_update(config_crc_update(0, slot, 16), slot + FEATREC_HEADER, n);
    for (unsigned i = 0; i < 4; i++)
        slot[16 + i] = (uint8_t)(crc >> 8 * i);
}

static bool save_one(uint16_t tag, const char *text) {
    len = 0;
    return featrec_put(list, &len, sizeof(list), tag, text, strlen(text)) &&
           featrec_save(&store, list, len, work, sizeof(work));
}

static bool holds(uint16_t tag, const char *text) {
    size_t n;
    memset(list, 0xee, sizeof(list));
    if (featrec_load(&store, list, sizeof(list), &len) != FEATREC_OK)
        return false;
    const uint8_t *v = featrec_get(list, len, tag, &n);
    return v && n == strlen(text) && !memcmp(v, text, n);
}

TEST(fields) {
    size_t n;
    setup();
    CHECK(!featrec_get(list, 0, 1, &n));
    CHECK(featrec_put(list, &len, 30, 1, "one", 3));
    CHECK(featrec_put(list, &len, 30, 2, "two2", 4));
    CHECK(featrec_put(list, &len, 30, 0xfffe, "three", 5));
    CHECK_EQ(len, 24);
    CHECK_MEM(featrec_get(list, len, 2, &n), "two2", 4);
    CHECK_EQ(n, 4);
    CHECK(!featrec_put(list, &len, 30, 3, "xyz", 3));       // 7 bytes where 6 are left
    CHECK_EQ(len, 24);
    CHECK(!featrec_put(list, &len, 30, 1, "0123456789", 10));       // too long: the old one stays
    CHECK_MEM(featrec_get(list, len, 1, &n), "one", 3);
    CHECK(featrec_put(list, &len, 30, 1, "012345678", 9));          // exactly full
    CHECK_EQ(len, 30);
    CHECK_MEM(featrec_get(list, len, 1, &n), "012345678", 9);
    CHECK_MEM(featrec_get(list, len, 0xfffe, &n), "three", 5);
    CHECK(featrec_put(list, &len, 30, 2, NULL, 0));
    CHECK(!featrec_get(list, len, 2, &n));
    CHECK_EQ(len, 22);
    CHECK_EQ(list[22] | list[23] | list[29], 0);            // what was there is wiped
    CHECK(featrec_put(list, &len, 30, 2, NULL, 0));         // already gone
    list[2] = 200;                                          // a length past the end
    CHECK(!featrec_get(list, len, 1, &n));
    CHECK(!featrec_put(list, &len, 30, 5, "a", 1));
    CHECK(!featrec_save(&store, list, len, work, sizeof(work)));
    CHECK_EQ(writes, 0);
}

TEST(save_and_load) {
    setup();
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_NONE);
    CHECK(save_one(1, "a secret of ours"));
    CHECK(holds(1, "a secret of ours"));
    CHECK(!memmem(flash, sizeof(flash), "secret", 6));
    CHECK(!memmem(work, sizeof(work), "secret", 6));
    for (int i = 0; i < 5; i++) {
        char text[16];
        snprintf(text, sizeof(text), "v%d", i);
        CHECK(save_one(1, text));
        CHECK(holds(1, text));
    }
    CHECK(featrec_erase(&store));
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_NONE);
    CHECK_EQ(len, 0);
}

TEST(longest_list) {
    setup();
    static uint8_t big[FEATREC_MAX];
    memset(big, 7, sizeof(big));
    CHECK(featrec_put(list, &len, FEATREC_MAX, 1, big, FEATREC_MAX - 4));
    CHECK(!featrec_save(&store, list, len, work, sizeof(work) - 1));
    CHECK(featrec_save(&store, list, len, work, sizeof(work)));
    CHECK_EQ(featrec_load(&store, list, FEATREC_MAX - 1, &len), FEATREC_TOO_LONG);
    CHECK_EQ(featrec_load(&store, list, FEATREC_MAX, &len), FEATREC_OK);
    CHECK_EQ(len, FEATREC_MAX);
    CHECK(!featrec_save(&store, list, FEATREC_MAX + 1, work, sizeof(work)));
}

TEST(power_cuts) {
    setup();
    CHECK(save_one(1, "first"));
    CHECK(save_one(1, "old"));
    static uint8_t before[2][FEATREC_SLOT];
    memcpy(before, flash, sizeof(flash));
    size_t total = FEATREC_HEADER + SEALER_OVERHEAD + 4 + 3;
    for (size_t at = 0; at <= total; at++) {
        memcpy(flash, before, sizeof(flash));
        cut_after = at;
        CHECK_EQ(save_one(1, "new"), at == total);
        CHECK(holds(1, at == total ? "new" : "old"));
        cut_after = FEATREC_SLOT;
        CHECK(save_one(1, "next"));             // and the board goes on saving
        CHECK(holds(1, "next"));
    }
}

// The last field taken out: an empty list is a record like any other, and never the older one.
TEST(nothing_left) {
    setup();
    CHECK(save_one(1, "older"));
    CHECK(save_one(1, "on"));
    static uint8_t before[2][FEATREC_SLOT];
    memcpy(before, flash, sizeof(flash));
    size_t total = FEATREC_WORK(0);
    for (size_t at = 0; at <= total; at++) {
        memcpy(flash, before, sizeof(flash));
        cut_after = at;
        CHECK_EQ(featrec_save(&store, list, 0, work, FEATREC_WORK(0)), at == total);
        if (at == total) {
            memset(list, 0xee, sizeof(list));
            CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_OK);
            CHECK_EQ(len, 0);
        } else {
            CHECK(holds(1, "on"));
        }
        cut_after = FEATREC_SLOT;
        CHECK(save_one(1, "next"));             // and the board goes on saving
        CHECK(holds(1, "next"));
        CHECK_EQ(len, 4 + 4);                   // nothing of the empty list is left in it
    }
    // On an erased flash, twice, and with a buffer that is too small.
    setup();
    CHECK(!featrec_save(&store, list, 0, work, FEATREC_WORK(0) - 1));
    CHECK_EQ(writes, 0);
    for (int i = 0; i < 2; i++) {
        CHECK(featrec_save(&store, list, 0, work, sizeof(work)));
        CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_OK);
        CHECK_EQ(len, 0);
    }
}

// Older firmware keeps the empty list's field beside what it adds; here it goes at the next load.
TEST(nothing_beside_a_field) {
    size_t n;
    setup();
    static const uint8_t saved[] = {0, 0, 0, 0, 1, 0, 3, 0, 'k', 'e', 'y'};
    CHECK(featrec_save(&store, saved, sizeof(saved), work, sizeof(work)));
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_OK);
    CHECK_EQ(len, sizeof(saved) - 4);
    CHECK_MEM(featrec_get(list, len, 1, &n), "key", 3);
    CHECK_EQ(n, 3);
}

TEST(changed_or_not_ours) {
    setup();
    CHECK(save_one(1, "mine"));
    CHECK(save_one(1, "mine too"));
    seal.key[0] ^= 1;                           // another owner
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_UNOPENED);
    CHECK(save_one(1, "theirs"));
    CHECK(holds(1, "theirs"));
    seal.key[0] ^= 1;
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_UNOPENED);  // not the older

    setup();
    CHECK(save_one(1, "mine"));
    size_t total = FEATREC_HEADER + SEALER_OVERHEAD + 4 + 4;
    for (size_t i = 0; i < total; i++) {
        flash[0][i] ^= 1;
        CHECK(featrec_load(&store, list, sizeof(list), &len) != FEATREC_OK);
        CHECK_EQ(len, 0);
        flash[0][i] ^= 1;
    }
    CHECK(holds(1, "mine"));
    seal.have_key = false;
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_UNOPENED);
    CHECK(!save_one(1, "x"));
    seal.have_key = true;
    CHECK(holds(1, "mine"));
}

TEST(newer_format_is_kept) {
    setup();
    CHECK(save_one(1, "mine"));
    flash[0][4] = 2;
    fix_crc(flash[0]);
    CHECK_EQ(featrec_load(&store, list, sizeof(list), &len), FEATREC_NEWER);
    writes = 0;
    CHECK(!save_one(1, "x"));
    CHECK_EQ(writes, 0);
}

TEST(sequence_wraps) {
    setup();
    CHECK(save_one(1, "a"));
    // The same record with the highest number, made by hand: through the sealer, as a save.
    for (unsigned i = 0; i < 4; i++)
        work[8 + i] = 0xff;
    len = 0;
    CHECK(featrec_put(list, &len, sizeof(list), 1, "last", 4));
    work[12] = (uint8_t)(len + SEALER_OVERHEAD);
    CHECK(seal_seal(&seal, work, 16, list, len, work + FEATREC_HEADER));
    fix_crc(work);
    memset(flash, 0xff, sizeof(flash));
    memcpy(flash[0], work, FEATREC_HEADER + len + SEALER_OVERHEAD);
    CHECK(holds(1, "last"));
    CHECK(save_one(1, "after"));
    CHECK(holds(1, "after"));
}

TEST_MAIN(RUN(fields); RUN(save_and_load); RUN(longest_list); RUN(power_cuts);
          RUN(nothing_left); RUN(nothing_beside_a_field);
          RUN(changed_or_not_ours); RUN(newer_format_is_kept); RUN(sequence_wraps);)
