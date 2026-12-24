// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See updimg.h. The block format is the RP2350 datasheet's section 5.9.

#include "core/updimg.h"

#include <string.h>

#define MARKER_START 0xffffded3u
#define MARKER_END   0xab123579u
// Items' header words, whole: type, size in words, and what else the word holds.
#define IMAGE_DEF        0x10210142u    // an executable, Secure, Arm, RP2350
#define IMAGE_DEF_SIGNED 0x18210142u    // ... with what picotool adds when it signs (extra security)
#define TRIAL            0x80000000u
#define VECTOR_TABLE     0x00000203u
#define ENTRY_POINT      0x00000344u
#define HASH_DEF         0x01000247u    // SHA-256
#define SIGNATURE        0x01002109u    // secp256k1, 16 words of key and 16 of signature
#define HASH_VALUE       0x0000094bu    // all eight words
#define LAST             0x000000ffu    // | the words of the items before it << 8
#define FLASH_BASE       0x10000000u
#define LOADS_MAX        2u             // flash, and the initialised data after it

static uint32_t word(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

updimg_result_t updimg_parse(const uint8_t *head, const uint8_t *tail, uint32_t size,
                             uint32_t limit, updimg_t *out) {
    if (size < UPDIMG_MIN || size > limit || size % 4)
        return UPDIMG_SIZE;

    // The first block: at the first start marker, so that the ROM can't find another before it.
    uint32_t first = 0;
    while (first < UPDIMG_HEAD && word(head + first) != MARKER_START)
        first += 4;
    if (first + 20 > UPDIMG_HEAD || (word(head + first + 4) & ~TRIAL) != IMAGE_DEF ||
        word(head + first + 8) != (LAST | 1u << 8) || word(head + first + 16) != MARKER_END)
        return UPDIMG_NOT_IMAGE;
    if (word(head + first + 4) & TRIAL)
        return UPDIMG_SHAPE;            // the flag counts in the last definition only

    // The second: where the first one links to, near the end, and nothing after it.
    uint32_t def = first + word(head + first + 12);     // wraps for a link backwards
    if (def % 4 || def < UPDIMG_HEAD || def >= size || size - def > UPDIMG_TAIL || size - def < 28)
        return UPDIMG_SHAPE;
    const uint8_t *b = tail + (UPDIMG_TAIL - (size - def));
    uint32_t words = (size - def) / 4, at = 0;
#define NEXT() word(b + 4 * at++)
#define ROOM(n) (words - at >= (n))     // at never passes words
    if (NEXT() != MARKER_START)
        return UPDIMG_NOT_IMAGE;
    uint32_t type = NEXT();
    bool is_signed = (type & ~TRIAL) == IMAGE_DEF_SIGNED;
    if (!is_signed && (type & ~TRIAL) != IMAGE_DEF)
        return UPDIMG_NOT_IMAGE;
    if (is_signed) {
        if (!ROOM(5) || NEXT() != VECTOR_TABLE || NEXT() != FLASH_BASE || NEXT() != ENTRY_POINT)
            return UPDIMG_SHAPE;
        uint32_t pc = NEXT(), sp = NEXT();
        if (sp != word(head) || pc != word(head + 4))
            return UPDIMG_SHAPE;
    }

    // The load map: each entry's bytes start where the one before ended. Offsets count from the
    // item itself.
    if (!ROOM(1))
        return UPDIMG_SHAPE;
    uint32_t map = def + 4 * at, item = NEXT(), loads = item >> 24, covered = 0;
    if (loads < 1 || loads > LOADS_MAX || item != (0x06u | (1 + 3 * loads) << 8 | loads << 24) ||
        !ROOM(3 * loads))
        return UPDIMG_SHAPE;
    for (uint32_t i = 0; i < loads; i++) {
        uint32_t from = NEXT(), to = NEXT(), len = NEXT();
        // (From 0 would be "fill with zeros", and is no offset of a byte in the file.)
        if (!from || map + from != covered || len % 4 || !len || len > def - covered ||
            (i == 0 && to != FLASH_BASE))
            return UPDIMG_SHAPE;
        covered += len;
    }
    if (covered != def)
        return UPDIMG_SHAPE;

    if (!ROOM(2) || NEXT() != HASH_DEF)
        return UPDIMG_SHAPE;
    uint32_t counted = NEXT();
    if (counted != at)                  // every word up to here, itself included
        return UPDIMG_SHAPE;
    uint32_t hashed = def + 4 * at, keys = 0;
    if (is_signed) {
        if (!ROOM(33) || NEXT() != SIGNATURE)
            return UPDIMG_SHAPE;
        keys = at;
        at += 32;
    }
    if (!ROOM(9) || NEXT() != HASH_VALUE)
        return UPDIMG_SHAPE;
    uint32_t value = at;
    at += 8;
    uint32_t items = at - 1;
    if (words - at != 3 || NEXT() != (LAST | items << 8) || NEXT() != first - def ||
        NEXT() != MARKER_END)
        return UPDIMG_SHAPE;
#undef NEXT
#undef ROOM
    if (type & TRIAL)
        return UPDIMG_ON_TRIAL;

    memset(out, 0, sizeof(*out));
    out->size = size;
    out->hashed = hashed;
    out->flag_at = def + 7;
    memcpy(out->hash, b + 4 * value, sizeof(out->hash));
    out->is_signed = is_signed;
    if (is_signed) {
        memcpy(out->pubkey, b + 4 * keys, sizeof(out->pubkey));
        memcpy(out->sig, b + 4 * keys + 64, sizeof(out->sig));
    }
    return UPDIMG_OK;
}
