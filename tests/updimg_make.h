// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An image as picotool builds it, for test_updimg.c and test_updwrite.c: make_image() fills img[],
// whose last block starts at `def` (any multiple of 4 from 4096 on).

#ifndef UPDIMG_MAKE_H
#define UPDIMG_MAKE_H

#include <stdint.h>

#define FIRST 0x138u

#ifndef IMG_MAX
#define IMG_MAX 32768
#endif
static _Alignas(4) uint8_t img[IMG_MAX];
static uint32_t len, def;

static void put(uint32_t v) {
    for (int i = 0; i < 4; i++)
        img[len++] = (uint8_t)(v >> 8 * i);
}

// In `loads` pieces, the ones after the first 400 bytes in all.
static void make_image(uint32_t at, int sign, unsigned loads) {
    for (uint32_t i = 0; i < sizeof(img); i++)
        img[i] = (uint8_t)(i * 7 + 1);
    len = 0;
    put(0x20082000);                    // the vector table: stack, then entry
    put(0x1000015b);
    def = at;
    len = FIRST;
    put(0xffffded3); put(0x10210142); put(0x000001ff); put(def - FIRST); put(0xab123579);
    len = def;
    put(0xffffded3);
    put(sign ? 0x18210142 : 0x10210142);
    if (sign) {
        put(0x00000203); put(0x10000000);
        put(0x00000344); put(0x1000015b); put(0x20082000);
    }
    uint32_t map = len, one = loads == 1 ? def : def - 400;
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

#endif
