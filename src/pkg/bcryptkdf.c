// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/bcryptkdf.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>

#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "pkg/blowfish_pi.h"

#define TURNS          64       // of the costly key setup, in one hash (bcrypt's cost 6)
#define TURNS_PER_STEP 4

// --- Blowfish -------------------------------------------------------------------------------------

static void encipher(const bcryptkdf_t *k, uint32_t *left, uint32_t *right) {
    uint32_t l = *left, r = *right;
    for (unsigned i = 0; i < 16; i++) {
        l ^= k->p[i];
        r ^= ((k->s[0][l >> 24] + k->s[1][l >> 16 & 255]) ^ k->s[2][l >> 8 & 255]) + k->s[3][l & 255];
        uint32_t t = l;
        l = r;
        r = t;
    }
    *left = r ^ k->p[17];
    *right = l ^ k->p[16];
}

// The next four bytes of 64, over and over.
static uint32_t next_word(const uint8_t b[64], unsigned *at) {
    const uint8_t *p = b + *at;
    *at = (*at + 4) % 64;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// Blowfish's key setup, with `data` mixed in (NULL: none).
static void expand(bcryptkdf_t *k, const uint8_t key[64], const uint8_t *data) {
    unsigned at = 0;
    for (unsigned i = 0; i < 18; i++)
        k->p[i] ^= next_word(key, &at);
    uint32_t l = 0, r = 0;
    at = 0;
    for (unsigned i = 0; i < 18 + 4 * 256; i += 2) {
        if (data) {
            l ^= next_word(data, &at);
            r ^= next_word(data, &at);
        }
        encipher(k, &l, &r);
        uint32_t *to = i < 18 ? &k->p[i] : &k->s[(i - 18) / 256][(i - 18) % 256];
        to[0] = l;
        to[1] = r;
    }
}

// --- bcrypt's hash, and the rounds over it --------------------------------------------------------

static void hash_begin(bcryptkdf_t *k) {
    memcpy(k->p, blowfish_pi, sizeof(k->p));
    memcpy(k->s, blowfish_pi + 18, sizeof(k->s));
    expand(k, k->pass, k->salt);
    k->turn = 0;
}

static void hash_end(const bcryptkdf_t *k, uint8_t out[32]) {
    static const char text[] = "OxychromaticBlowfishSwatDynamite";
    unsigned at = 0;
    uint32_t w[8];
    uint8_t in[64] = {0};
    memcpy(in, text, 32);
    for (unsigned i = 0; i < 8; i++)
        w[i] = next_word(in, &at);
    for (unsigned n = 0; n < 64; n++)
        for (unsigned i = 0; i < 8; i += 2)
            encipher(k, &w[i], &w[i + 1]);
    for (unsigned i = 0; i < 32; i++)
        out[i] = (uint8_t)(w[i / 4] >> 8 * (i % 4));
    wc_ForceZero(w, sizeof(w));
}

static bool block_begin(bcryptkdf_t *k) {
    k->first[k->salt_len + 3] = (uint8_t)(k->block + 1);        // a number of four bytes
    k->round = 0;
    memset(k->sum, 0, sizeof(k->sum));
    if (wc_Sha512Hash(k->first, (word32)k->salt_len + 4, k->salt) != 0)
        return false;
    hash_begin(k);
    return true;
}

bool bcryptkdf_start(bcryptkdf_t *k, const void *pass, size_t pass_len, const uint8_t *salt, size_t salt_len,
                     uint32_t rounds, size_t out_len) {
    memset(k, 0, sizeof(*k));
    if (!pass_len || !salt_len || salt_len > BCRYPTKDF_SALT_MAX || !rounds || !out_len || out_len > sizeof(k->out))
        return false;
    memcpy(k->first, salt, salt_len);
    k->salt_len = salt_len;
    k->out_len = out_len;
    k->rounds = rounds;
    k->blocks = (unsigned)(out_len + 31) / 32;
    return wc_Sha512Hash(pass, (word32)pass_len, k->pass) == 0 && block_begin(k);
}

bool bcryptkdf_step(bcryptkdf_t *k, bool *failed) {
    *failed = false;
    if (k->block == k->blocks)
        return false;
    for (unsigned i = 0; i < TURNS_PER_STEP; i++, k->turn++) {
        expand(k, k->salt, NULL);
        expand(k, k->pass, NULL);
    }
    if (k->turn < TURNS)
        return true;
    uint8_t hash[32];
    hash_end(k, hash);
    for (unsigned i = 0; i < 32; i++)
        k->sum[i] ^= hash[i];
    bool more = ++k->round < k->rounds;
    if (more)
        *failed = wc_Sha512Hash(hash, sizeof(hash), k->salt) != 0;
    wc_ForceZero(hash, sizeof(hash));
    if (more) {
        if (!*failed)
            hash_begin(k);
        return !*failed;
    }
    // The blocks' bytes go into the key in turn, not one block behind the other.
    for (unsigned i = 0; i < 32 && i * k->blocks + k->block < k->out_len; i++)
        k->out[i * k->blocks + k->block] = k->sum[i];
    if (++k->block == k->blocks)
        return false;
    *failed = !block_begin(k);
    return !*failed;
}
