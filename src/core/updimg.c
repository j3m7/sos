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

// The words of the last block, in order. Past its end they are 0, which is no item, and `at` stays.
typedef struct {
    const uint8_t *b;
    uint32_t words, at;
} reader_t;

static uint32_t next(reader_t *r) {
    if (r->at >= r->words)
        return 0;
    uint32_t v = word(r->b + 4 * (size_t)r->at);
    r->at++;
    return v;
}

static const uint8_t *skip(reader_t *r, uint32_t n) {       // NULL: not so many are left
    if (r->words - r->at < n)
        return NULL;
    const uint8_t *p = r->b + 4 * (size_t)r->at;
    r->at += n;
    return p;
}

// The first block's place: at the first start marker, so that the ROM can't find another before it.
static bool first_block(const uint8_t *head, uint32_t *at) {
    uint32_t first = 0;
    while (first < UPDIMG_HEAD && word(head + first) != MARKER_START)
        first += 4;
    *at = first;
    return first + 20 <= UPDIMG_HEAD && (word(head + first + 4) & ~TRIAL) == IMAGE_DEF &&
           word(head + first + 8) == (LAST | 1u << 8) && word(head + first + 16) == MARKER_END;
}

uint32_t updimg_last_block(const uint8_t *head, uint32_t limit) {
    uint32_t first;
    if (!first_block(head, &first))
        return 0;
    uint32_t def = first + word(head + first + 12);
    return def % 4 || def < UPDIMG_HEAD || def > limit - UPDIMG_TAIL ? 0 : def;
}

uint32_t updimg_block_len(const uint8_t *block, uint32_t have) {
    if (have < 16 || word(block) != MARKER_START)
        return 0;
    for (uint32_t at = 4; at + 12 <= have;) {
        uint32_t item = word(block + at);
        // An item's size: one byte, or two if its type has the top bit set.
        uint32_t words = item & 0x80u ? item >> 8 & 0xffffu : item >> 8 & 0xffu;
        if ((item & 0xffu) == LAST)
            return word(block + at + 8) == MARKER_END ? at + 12 : 0;
        if (!words || words > (have - at) / 4)
            return 0;
        at += 4 * words;
    }
    return 0;
}

bool updimg_sealed_again(const uint8_t *block, uint32_t have) {
    uint32_t len = updimg_block_len(block, have);
    return len && have - len >= 4 && word(block + len) == MARKER_START;
}

updimg_result_t updimg_parse(const uint8_t *head, const uint8_t *tail, uint32_t size,
                             uint32_t limit, updimg_t *out) {
    if (size < UPDIMG_MIN || size > limit || size % 4)
        return UPDIMG_SIZE;

    uint32_t first;
    if (!first_block(head, &first))
        return UPDIMG_NOT_IMAGE;
    if (word(head + first + 4) & TRIAL)
        return UPDIMG_SHAPE;            // the flag counts in the last definition only

    // The second: where the first one links to, near the end, and nothing after it.
    uint32_t def = first + word(head + first + 12);     // wraps for a link backwards
    if (def % 4 || def < UPDIMG_HEAD || def >= size || size - def > UPDIMG_TAIL || size - def < 28)
        return UPDIMG_SHAPE;
    reader_t r = {tail + (UPDIMG_TAIL - (size - def)), (size - def) / 4, 0};
    if (next(&r) != MARKER_START)
        return UPDIMG_NOT_IMAGE;
    uint32_t type = next(&r);
    bool is_signed = (type & ~TRIAL) == IMAGE_DEF_SIGNED;
    if (!is_signed && (type & ~TRIAL) != IMAGE_DEF)
        return UPDIMG_NOT_IMAGE;
    if (is_signed && (next(&r) != VECTOR_TABLE || next(&r) != FLASH_BASE ||
                      next(&r) != ENTRY_POINT || next(&r) != word(head + 4) ||
                      next(&r) != word(head)))
        return UPDIMG_SHAPE;

    // The load map: each entry's bytes start where the one before ended. Offsets count from the
    // item itself.
    uint32_t map = def + 4 * r.at, item = next(&r), loads = item >> 24, covered = 0;
    if (loads < 1 || loads > LOADS_MAX || item != (0x06u | (1 + 3 * loads) << 8 | loads << 24))
        return UPDIMG_SHAPE;
    for (uint32_t i = 0; i < loads; i++) {
        uint32_t from = next(&r), to = next(&r), len = next(&r);
        // (From 0 would be "fill with zeros", and is no offset of a byte in the file.)
        if (!from || map + from != covered || len % 4 || !len || len > def - covered ||
            (i == 0 && to != FLASH_BASE))
            return UPDIMG_SHAPE;
        covered += len;
    }
    if (covered != def)
        return UPDIMG_SHAPE;

    uint32_t hash_def = next(&r), counted = next(&r);
    if (hash_def != HASH_DEF || counted != r.at)        // every word up to here, its own too
        return UPDIMG_SHAPE;
    uint32_t hashed = def + 4 * r.at;
    const uint8_t *keys = NULL;
    if (is_signed && (next(&r) != SIGNATURE || !(keys = skip(&r, 32))))
        return UPDIMG_SHAPE;
    if (next(&r) != HASH_VALUE)
        return UPDIMG_SHAPE;
    const uint8_t *value = skip(&r, 8);
    uint32_t items = r.at - 1;
    if (!value || next(&r) != (LAST | items << 8) || next(&r) != first - def ||
        next(&r) != MARKER_END || r.at != r.words)
        return UPDIMG_SHAPE;
    if (type & TRIAL)
        return UPDIMG_ON_TRIAL;

    memset(out, 0, sizeof(*out));
    out->size = size;
    out->hashed = hashed;
    out->flag_at = def + UPDIMG_FLAG_IN;
    memcpy(out->hash, value, sizeof(out->hash));
    out->is_signed = is_signed;
    if (keys) {
        memcpy(out->pubkey, keys, sizeof(out->pubkey));
        memcpy(out->sig, keys + 64, sizeof(out->sig));
    }
    return UPDIMG_OK;
}

static void put(updimg_signed_t *o, uint32_t v) {
    for (unsigned i = 0; i < 4; i++)
        o->block[o->len++] = (uint8_t)(v >> 8 * i);
}

static void put_bytes(updimg_signed_t *o, const uint8_t *p, uint32_t n) {
    memcpy(o->block + o->len, p, n);
    o->len += n;
}

void updimg_sign_start(const uint8_t *head, const uint8_t *old, const updimg_t *img,
                       const uint8_t pubkey[64], updimg_signed_t *out) {
    const uint32_t moved = img->is_signed ? 0 : 20;     // the load map comes that much later
    const uint8_t *map = old + (img->is_signed ? 28 : 8);
    uint32_t loads = map[3] <= LOADS_MAX ? map[3] : LOADS_MAX;
    memset(out, 0, sizeof(*out));
    out->at = img->flag_at - UPDIMG_FLAG_IN;
    put(out, MARKER_START);
    put(out, IMAGE_DEF_SIGNED);
    put(out, VECTOR_TABLE);
    put(out, FLASH_BASE);
    put(out, ENTRY_POINT);
    put_bytes(out, head + 4, 4);
    put_bytes(out, head, 4);
    put_bytes(out, map, 4);
    for (uint32_t i = 0; i < loads; i++) {
        const uint8_t *entry = map + 4 + 12 * i;
        put(out, word(entry) - moved);
        put_bytes(out, entry + 4, 8);
    }
    put(out, HASH_DEF);
    put(out, out->len / 4 + 1);
    out->hashed = out->len;
    put(out, SIGNATURE);
    put_bytes(out, pubkey, 64);
    out->len += 64;
    put(out, HASH_VALUE);
    out->len += 32;
    put(out, LAST | (out->len / 4 - 1) << 8);
    // The first block links to this one, and this one back: by as much.
    uint32_t first = 0;
    first_block(head, &first);
    put(out, first - out->at);
    put(out, MARKER_END);
}

void updimg_sign_finish(updimg_signed_t *out, const uint8_t hash[32], const uint8_t sig[64]) {
    memcpy(out->block + out->hashed + 4 + 64, sig, 64);
    memcpy(out->block + out->hashed + 4 + 64 + 64 + 4, hash, 32);
}
