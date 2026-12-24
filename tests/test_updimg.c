// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/updimg.c: which files `update install` takes for an image. The images here are built as
// picotool builds them; tests/fuzz/fuzz_updimg.c compares the parser with bootkey.c's.

#include "core/updimg.h"

#include <string.h>

#include "test.h"

#define SIZE  12000u                    // before the last block
#define FIRST 0x138u
#define LIMIT 0x400000u

static uint8_t img[SIZE + UPDIMG_TAIL + 64];
static uint32_t len, def;

static void put(uint32_t v) {
    for (int i = 0; i < 4; i++)
        img[len++] = (uint8_t)(v >> 8 * i);
}

static void put_at(uint32_t at, uint32_t v) {
    uint32_t was = len;
    len = at;
    put(v);
    len = was;
}

static uint32_t get(uint32_t at) {
    return img[at] | (uint32_t)img[at + 1] << 8 | (uint32_t)img[at + 2] << 16 |
           (uint32_t)img[at + 3] << 24;
}

// An image of `loads` pieces.
static void build(bool sign, unsigned loads) {
    for (uint32_t i = 0; i < SIZE; i++)
        img[i] = (uint8_t)(i * 7 + 1);
    len = 0;
    put(0x20082000);                    // the vector table: stack, then entry
    put(0x1000015b);
    def = SIZE;
    len = FIRST;
    put(0xffffded3); put(0x10210142); put(0x000001ff); put(def - FIRST); put(0xab123579);
    len = def;
    put(0xffffded3);
    put(sign ? 0x18210142 : 0x10210142);
    if (sign) {
        put(0x00000203); put(0x10000000);
        put(0x00000344); put(0x1000015b); put(0x20082000);
    }
    uint32_t map = len, one = loads == 1 ? SIZE : SIZE - 400;
    put(0x06u | (1 + 3 * loads) << 8 | loads << 24);
    put(0u - map); put(0x10000000); put(one);
    for (unsigned i = 1; i < loads; i++) {
        uint32_t n = 400 / (loads - 1);
        put(one + (i - 1) * n - map); put(0x20000120 + i * 1024); put(n);
    }
    put(0x01000247);
    put((len - def) / 4 + 1);
    if (sign) {
        put(0x01002109);
        for (uint32_t i = 0; i < 32; i++)
            put(0x01010101u * (i + 1));
    }
    put(0x0000094b);
    for (uint32_t i = 0; i < 8; i++)
        put(0xa0a0a0a0u + i);
    put(0xffu | ((len - def) / 4 - 1) << 8);
    put(FIRST - def);
    put(0xab123579);
}

static updimg_t out;

static updimg_result_t parse(void) {
    return updimg_parse(img, img + len - UPDIMG_TAIL, len, LIMIT, &out);
}

TEST(what_our_build_makes) {
    for (int sign = 0; sign < 2; sign++)
        for (unsigned loads = 1; loads <= 2; loads++) {
            build(sign, loads);
            CHECK_EQ(parse(), UPDIMG_OK);
            CHECK_EQ(out.size, len);
            CHECK_EQ(out.is_signed, sign);
            CHECK_EQ(out.hashed, def + 4 * ((sign ? 13 : 8) + 3 * (loads - 1)));
            CHECK_EQ(out.flag_at, def + 7);
            CHECK(out.flag_at < out.hashed && !(img[out.flag_at] & UPDIMG_FLAG));
            CHECK_EQ(out.hash[0], 0xa0);
            CHECK_EQ(out.hash[28], 0xa7);
            CHECK_EQ(out.pubkey[0], sign ? 1 : 0);
            CHECK_EQ(out.sig[0], sign ? 17 : 0);
        }
}

TEST(sizes) {
    build(true, 2);
    CHECK_EQ(updimg_parse(img, img + len - UPDIMG_TAIL, len, len, &out), UPDIMG_OK);
    CHECK_EQ(updimg_parse(img, img + len - UPDIMG_TAIL, len, len - 4, &out), UPDIMG_SIZE);
    CHECK_EQ(updimg_parse(img, img + len - UPDIMG_TAIL, len + 2, LIMIT, &out), UPDIMG_SIZE);
    CHECK_EQ(updimg_parse(img, img, UPDIMG_MIN - 4, LIMIT, &out), UPDIMG_SIZE);
    CHECK_EQ(updimg_parse(img, img, 0, LIMIT, &out), UPDIMG_SIZE);
    put(0);                             // something after the last block
    CHECK(parse() != UPDIMG_OK);
}

// Every bit of both blocks counts, but for what the hash or the signature check decides.
TEST(any_bit_changed) {
    for (int sign = 0; sign < 2; sign++) {
        build(sign, 2);
        uint32_t map = def + (sign ? 28 : 8), value = len - 12 - 32;
        uint32_t keys = sign ? value - 4 - 128 : 0;
        for (uint32_t at = FIRST; at < len; at++) {
            if (at == FIRST + 20)
                at = def;
            bool free_byte = (at >= value && at < value + 32) || (keys && at >= keys && at < keys + 128) ||
                             (at >= map + 20 && at < map + 24);     // where the data goes in RAM: hashed
            for (int bit = 0; bit < 8; bit++) {
                img[at] ^= (uint8_t)(1u << bit);
                updimg_result_t r = parse();
                CHECK_EQ(r == UPDIMG_OK, free_byte);
                if (at == def + 7 && bit == 7)
                    CHECK_EQ(r, UPDIMG_ON_TRIAL);
                img[at] ^= (uint8_t)(1u << bit);
            }
        }
        CHECK_EQ(parse(), UPDIMG_OK);
    }
}

TEST(what_it_refuses) {
    // A start marker before the first block: the ROM might take that one.
    build(true, 2);
    put_at(0x40, 0xffffded3);
    CHECK_EQ(parse(), UPDIMG_NOT_IMAGE);
    // No block in the first 4 KB, and one that would end past it.
    build(true, 2);
    put_at(FIRST, 0);
    CHECK_EQ(parse(), UPDIMG_NOT_IMAGE);
    build(true, 2);
    put_at(FIRST, 0);
    put_at(UPDIMG_HEAD - 4, 0xffffded3);
    CHECK_EQ(parse(), UPDIMG_NOT_IMAGE);
    // The stack or the entry isn't the vector table's.
    build(true, 2);
    put_at(4, 0x1000015d);
    CHECK_EQ(parse(), UPDIMG_SHAPE);
    // A gap in what is hashed; the same byte twice; a piece past the block; three pieces.
    build(true, 2);
    uint32_t map = def + 28, second = get(map + 16);
    put_at(map + 16, second + 4);
    CHECK_EQ(parse(), UPDIMG_SHAPE);
    put_at(map + 16, second - 4);
    CHECK_EQ(parse(), UPDIMG_SHAPE);
    put_at(map + 16, second);
    put_at(map + 24, 404);
    CHECK_EQ(parse(), UPDIMG_SHAPE);
    put_at(map + 24, 0xfffffffc);
    CHECK_EQ(parse(), UPDIMG_SHAPE);
    build(true, 3);
    CHECK_EQ(parse(), UPDIMG_SHAPE);
    // The first block's link to itself, backwards, to the middle, and past the end.
    static const uint32_t links[] = {0, 0xfffffff0u, 5000, 0x7ffffffc, 0x80000000u, SIZE + 4096};
    for (unsigned i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
        build(true, 2);
        put_at(FIRST + 12, links[i]);
        CHECK(parse() != UPDIMG_OK);
    }
}

TEST_MAIN(RUN(what_our_build_makes); RUN(sizes); RUN(any_bit_changed); RUN(what_it_refuses);)
