// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/namehash.h: FNV-1a over up-cased UTF-16 units, low byte first.

#include <stdint.h>

#include "files/namehash.h"
#include "test.h"

// FNV-1a 32 over plain bytes, written out, to compare with.
static uint32_t fnv1a(const uint8_t *b, unsigned n) {
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

TEST(the_empty_name_is_the_offset_basis) {
    CHECK_EQ(namehash(NULL, 0), 2166136261u);
}

TEST(each_unit_is_hashed_low_byte_then_high_byte) {
    // ASCII, Latin-1, a BMP character and a surrogate pair (U+1F600: D83D DE00), each unit as
    // its two bytes in UTF-16LE order.
    const uint16_t name[] = {'A', 0x00C9, 0x4E2D, 0xD83D, 0xDE00};
    const uint8_t bytes[] = {'A', 0, 0xC9, 0, 0x2D, 0x4E, 0x3D, 0xD8, 0x00, 0xDE};
    CHECK_EQ(namehash(name, 5), fnv1a(bytes, sizeof bytes));
    uint32_t h = NAMEHASH_INIT;
    for (int i = 0; i < 5; i++) h = namehash_step(h, name[i]);
    CHECK_EQ(h, namehash(name, 5));
    // High byte first would differ.
    const uint8_t swapped[] = {0, 'A', 0, 0xC9, 0x4E, 0x2D, 0xD8, 0x3D, 0xDE, 0x00};
    CHECK(namehash(name, 5) != fnv1a(swapped, sizeof swapped));
}

TEST(a_known_value) {
    // "a" as UTF-16LE (0x61 0x00): FNV-1a 32 of those two bytes.
    const uint16_t a[] = {'a'};
    CHECK_EQ(namehash(a, 1), 0x2B24D044u);
}

TEST(numbered_names_spread) {
    // 2,000 counter names: NameHash gives 380 distinct values (§6); FNV-1a nearly 2,000.
    static uint8_t seen[1u << 16];
    unsigned distinct = 0;
    for (unsigned i = 0; i < 2000; i++) {
        uint16_t name[14] = {'f', 'i', 'l', 'e', '0', '0', '0', '0', '0', '0', '.', 't', 'x', 't'};
        for (unsigned d = 0, v = i; d < 6; d++, v /= 10) name[9 - d] = (uint16_t)('0' + v % 10);
        uint32_t h = namehash(name, 14);
        uint16_t k = (uint16_t)(h ^ (h >> 16));
        if (!seen[k]++) distinct++;
    }
    CHECK(distinct > 1950);
}

TEST_MAIN(
    RUN(the_empty_name_is_the_offset_basis);
    RUN(each_unit_is_hashed_low_byte_then_high_byte);
    RUN(a_known_value);
    RUN(numbered_names_spread);
)
