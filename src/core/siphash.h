// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SipHash-2-4 (Aumasson and Bernstein, 2012): a 64-bit hash with a 128-bit key. For a table keyed
// by something that comes from outside: with a key drawn at random, nobody who doesn't know it can
// choose two inputs with the same hash. Not a signature and not for passwords.

#ifndef SOS_SIPHASH_H
#define SOS_SIPHASH_H

#include <stddef.h>
#include <stdint.h>

static inline uint64_t siphash_rotl(uint64_t x, unsigned n) { return x << n | x >> (64 - n); }

static inline void siphash_rounds(uint64_t v[4], unsigned n) {
    while (n--) {
        v[0] += v[1];
        v[1] = siphash_rotl(v[1], 13) ^ v[0];
        v[0] = siphash_rotl(v[0], 32);
        v[2] += v[3];
        v[3] = siphash_rotl(v[3], 16) ^ v[2];
        v[0] += v[3];
        v[3] = siphash_rotl(v[3], 21) ^ v[0];
        v[2] += v[1];
        v[1] = siphash_rotl(v[1], 17) ^ v[2];
        v[2] = siphash_rotl(v[2], 32);
    }
}

// The key's two halves are its bytes 0-7 and 8-15, little-endian, as the paper takes them.
static inline uint64_t siphash24(const uint64_t key[2], const void *data, size_t len) {
    const uint8_t *p = data;
    uint64_t v[4] = {key[0] ^ 0x736f6d6570736575ull, key[1] ^ 0x646f72616e646f6dull,
                     key[0] ^ 0x6c7967656e657261ull, key[1] ^ 0x7465646279746573ull};
    uint64_t m = 0;
    for (size_t i = 0; i < len; i++) {
        m |= (uint64_t)p[i] << 8 * (i % 8);
        if (i % 8 == 7) {
            v[3] ^= m;
            siphash_rounds(v, 2);
            v[0] ^= m;
            m = 0;
        }
    }
    m |= (uint64_t)(len & 0xFF) << 56;
    v[3] ^= m;
    siphash_rounds(v, 2);
    v[0] ^= m;
    v[2] ^= 0xFF;
    siphash_rounds(v, 4);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

#endif
