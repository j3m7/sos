// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/seal.c (AES-256-GCM sealing, with wolfCrypt built for the host and
// cross-checked against OpenSSL's libcrypto).

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "core/seal.h"
#include "test.h"

// --- a seal context with a known key and predictable "random" nonces ------------------------------

static uint8_t next_random;
static bool random_fails;
static int random_calls;

static bool f_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    random_calls++;
    if (random_fails)
        return false;
    for (size_t i = 0; i < len; i++)
        out[i] = next_random++;
    return true;
}

static seal_ctx_t ctx;
static sealer_t sealer;

static void start(void) {
    memset(&ctx, 0, sizeof(ctx));
    for (unsigned i = 0; i < SEAL_KEY_LEN; i++)
        ctx.key[i] = (uint8_t)(0xa0 + i);
    ctx.have_key = true;
    ctx.random = f_random;
    next_random = 0x10;
    random_fails = false;
    random_calls = 0;
    sealer = seal_sealer(&ctx);
}

static void unhex(const char *hex, uint8_t *out, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

// AES-256-GCM with OpenSSL: an implementation that shares nothing with the code under test.
static void openssl_gcm(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                        size_t aad_len, const uint8_t *plain, size_t len, uint8_t *cipher,
                        uint8_t tag[16]) {
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int n = 0, m = 0;
    CHECK(c != NULL);
    CHECK(EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1);
    CHECK(EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 12, NULL) == 1);
    CHECK(EVP_EncryptInit_ex(c, NULL, NULL, key, nonce) == 1);
    CHECK(EVP_EncryptUpdate(c, NULL, &n, aad, (int)aad_len) == 1);
    CHECK(EVP_EncryptUpdate(c, cipher, &n, plain, (int)len) == 1);
    CHECK(EVP_EncryptFinal_ex(c, cipher + n, &m) == 1);
    CHECK_EQ((size_t)(n + m), len);
    CHECK(EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1);
    EVP_CIPHER_CTX_free(c);
}

// --- seal.c -------------------------------------------------------------------------------------------

// The blob's layout: the nonce the random source gave, the ciphertext, the tag; AES-256-GCM
// with the associated data authenticated and not stored. Checked against OpenSSL.
TEST(blob_layout_matches_openssl) {
    start();
    static const uint8_t aad[12] = { 'S', 'O', 'S', 'C', 2, 0, 0x6c, 0x06, 9, 0, 0, 0 };
    uint8_t plain[100], blob[100 + SEALER_OVERHEAD], want[100], want_tag[16], nonce[12];
    for (unsigned i = 0; i < sizeof(plain); i++)
        plain[i] = (uint8_t)(i * 7);
    for (unsigned i = 0; i < 12; i++)
        nonce[i] = (uint8_t)(0x10 + i);
    CHECK(seal_seal(&ctx, aad, sizeof(aad), plain, sizeof(plain), blob));
    CHECK_EQ(random_calls, 1);
    openssl_gcm(ctx.key, nonce, aad, sizeof(aad), plain, sizeof(plain), want, want_tag);
    CHECK_MEM(blob, nonce, 12);
    CHECK_MEM(blob + 12, want, sizeof(want));
    CHECK_MEM(blob + 12 + sizeof(plain), want_tag, 16);
}

// The same, as fixed bytes: key a0..bf, nonce 10..1b, associated data "header", data "sealed
// by SOS". A change to the cipher, the nonce's place or what is authenticated changes these.
// Computed with OpenSSL alone (EVP_aes_256_gcm), outside this test.
#define KNOWN_ANSWER \
    "101112131415161718191a1be7d31462bb2395d0e3593f5ecaf224a5bcf464831b151bf0dafbcae869"

TEST(known_answer) {
    start();
    static const uint8_t aad[6] = { 'h', 'e', 'a', 'd', 'e', 'r' };
    static const uint8_t plain[13] = { 's', 'e', 'a', 'l', 'e', 'd', ' ', 'b', 'y', ' ', 'S', 'O', 'S' };
    uint8_t blob[13 + SEALER_OVERHEAD], want[13 + SEALER_OVERHEAD];
    unhex(KNOWN_ANSWER, want, sizeof(want));
    CHECK(seal_seal(&ctx, aad, sizeof(aad), plain, sizeof(plain), blob));
    CHECK_MEM(blob, want, sizeof(want));
}

TEST(round_trip) {
    start();
    uint8_t plain[300], blob[300 + SEALER_OVERHEAD], back[300];
    for (unsigned i = 0; i < sizeof(plain); i++)
        plain[i] = (uint8_t)(i ^ 0x33);
    CHECK(seal_seal(&ctx, (const uint8_t *)"aad", 3, plain, sizeof(plain), blob));
    memset(back, 0xaa, sizeof(back));
    CHECK(seal_open(&ctx, (const uint8_t *)"aad", 3, blob, sizeof(blob), back));
    CHECK_MEM(back, plain, sizeof(plain));
    CHECK(seal_seal(&ctx, NULL, 0, plain, 1, blob));            // no associated data, one byte
    CHECK(seal_open(&ctx, NULL, 0, blob, 1 + SEALER_OVERHEAD, back));
    CHECK_EQ(back[0], plain[0]);
}

TEST(every_seal_takes_a_fresh_nonce) {
    start();
    uint8_t plain[16] = { 0 }, a[16 + SEALER_OVERHEAD], b[16 + SEALER_OVERHEAD];
    CHECK(seal_seal(&ctx, NULL, 0, plain, sizeof(plain), a));
    CHECK(seal_seal(&ctx, NULL, 0, plain, sizeof(plain), b));
    CHECK_EQ(random_calls, 2);
    CHECK(memcmp(a, b, 12) != 0);                               // the nonces
    CHECK(memcmp(a + 12, b + 12, 16) != 0);                     // so the ciphertexts too
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

// Every single bit of the blob matters, and so does every bit of the associated data.
TEST(any_change_fails_to_open) {
    start();
    uint8_t aad[12] = { 'h', 'e', 'a', 'd', 'e', 'r', ' ', 'b', 'y', 't', 'e', 's' }, plain[40], blob[40 + SEALER_OVERHEAD], back[40];
    memset(plain, 0x42, sizeof(plain));
    CHECK(seal_seal(&ctx, aad, sizeof(aad), plain, sizeof(plain), blob));
    for (size_t i = 0; i < sizeof(blob); i++)
        for (unsigned bit = 0; bit < 8; bit++) {
            blob[i] ^= (uint8_t)(1u << bit);
            memset(back, 0xaa, sizeof(back));
            CHECK(!seal_open(&ctx, aad, sizeof(aad), blob, sizeof(blob), back));
            CHECK(all_zero(back, sizeof(back)));                // nothing unauthenticated is left
            blob[i] ^= (uint8_t)(1u << bit);
        }
    for (size_t i = 0; i < sizeof(aad); i++) {
        aad[i] ^= 1;
        CHECK(!seal_open(&ctx, aad, sizeof(aad), blob, sizeof(blob), back));
        aad[i] ^= 1;
    }
    CHECK(!seal_open(&ctx, aad, sizeof(aad) - 1, blob, sizeof(blob), back));    // shorter
    CHECK(!seal_open(&ctx, NULL, 0, blob, sizeof(blob), back));                 // none
    CHECK(!seal_open(&ctx, aad, sizeof(aad), blob, sizeof(blob) - 1, back));    // cut short
    CHECK(seal_open(&ctx, aad, sizeof(aad), blob, sizeof(blob), back));         // unchanged
    CHECK_MEM(back, plain, sizeof(plain));
}

TEST(another_key_fails_to_open) {
    start();
    uint8_t plain[40], blob[40 + SEALER_OVERHEAD], back[40];
    memset(plain, 0x42, sizeof(plain));
    CHECK(seal_seal(&ctx, NULL, 0, plain, sizeof(plain), blob));
    CHECK(seal_open(&ctx, NULL, 0, blob, sizeof(blob), back) && ctx.tried);
    ctx.key[31] ^= 1;
    CHECK(!seal_open(&ctx, NULL, 0, blob, sizeof(blob), back) && ctx.tried);
    CHECK(all_zero(back, sizeof(back)));
}

TEST(no_key_or_no_random_numbers) {
    start();
    uint8_t plain[40], blob[40 + SEALER_OVERHEAD], good[40 + SEALER_OVERHEAD], back[40];
    memset(plain, 0x42, sizeof(plain));
    CHECK(seal_seal(&ctx, NULL, 0, plain, sizeof(plain), good));
    random_fails = true;
    memset(blob, 0xaa, sizeof(blob));
    CHECK(!seal_seal(&ctx, NULL, 0, plain, sizeof(plain), blob));
    CHECK(all_zero(blob, sizeof(blob)));
    random_fails = false;
    seal_wipe(&ctx);
    CHECK(!ctx.have_key);
    CHECK(all_zero(ctx.key, sizeof(ctx.key)));
    CHECK(!seal_seal(&ctx, NULL, 0, plain, sizeof(plain), blob));
    CHECK(!seal_open(&ctx, NULL, 0, good, sizeof(good), back) && !ctx.tried);
    CHECK(!seal_open(&ctx, NULL, 0, good, SEALER_OVERHEAD, back));      // nothing sealed in it
}

TEST_MAIN(
    RUN(blob_layout_matches_openssl);
    RUN(known_answer);
    RUN(round_trip);
    RUN(every_seal_takes_a_fresh_nonce);
    RUN(any_change_fails_to_open);
    RUN(another_key_fails_to_open);
    RUN(no_key_or_no_random_numbers);
)
