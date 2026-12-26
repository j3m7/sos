// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/k256.c against OpenSSL: signatures it makes, the same changed, and the numbers at the
// edges, where a check of one's own goes wrong.

#include "core/k256.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "msan_openssl.h"
#include "test.h"

static EC_GROUP *group;
static BIGNUM *n, *p;
static BN_CTX *bn;

static void random_bytes(uint8_t *b, size_t len) {
    CHECK(RAND_bytes(b, (int)len) == 1);
    OPENSSL_GAVE(b, len);
}

static void put(const BIGNUM *a, uint8_t *to) {
    CHECK(BN_bn2binpad(a, to, 32) == 32);
    OPENSSL_GAVE(to, 32);
}

static void point_bytes(const EC_POINT *q, uint8_t pub[64]) {
    BIGNUM *x = BN_new(), *y = BN_new();
    CHECK(EC_POINT_get_affine_coordinates(group, q, x, y, bn) == 1);
    put(x, pub);
    put(y, pub + 32);
    BN_free(x);
    BN_free(y);
}

// d times G.
static void key_of(const BIGNUM *d, uint8_t pub[64]) {
    EC_POINT *q = EC_POINT_new(group);
    CHECK(EC_POINT_mul(group, q, d, NULL, NULL, bn) == 1);
    point_bytes(q, pub);
    EC_POINT_free(q);
}

// What OpenSSL says of the same key, signature and hash.
static bool theirs(const uint8_t pub[64], const uint8_t sig[64], const uint8_t hash[32]) {
    uint8_t point[65] = {4};
    memcpy(point + 1, pub, 64);
    char name[] = "secp256k1";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, name, 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, point, sizeof(point)),
        OSSL_PARAM_construct_end(),
    };
    EVP_PKEY *key = NULL;
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
    bool ok = EVP_PKEY_fromdata_init(c) == 1 &&
              EVP_PKEY_fromdata(c, &key, EVP_PKEY_PUBLIC_KEY, params) == 1;
    EVP_PKEY_CTX_free(c);
    if (!ok)
        return false;
    ECDSA_SIG *s = ECDSA_SIG_new();
    ECDSA_SIG_set0(s, BN_bin2bn(sig, 32, NULL), BN_bin2bn(sig + 32, 32, NULL));
    uint8_t *der = NULL;
    int len = i2d_ECDSA_SIG(s, &der);
    c = EVP_PKEY_CTX_new(key, NULL);
    ok = EVP_PKEY_verify_init(c) == 1 && EVP_PKEY_verify(c, der, (size_t)len, hash, 32) == 1;
    EVP_PKEY_CTX_free(c);
    OPENSSL_free(der);
    ECDSA_SIG_free(s);
    EVP_PKEY_free(key);
    return ok;
}

// r = (k G).x, s = (e + r d) / k: k and d are ours, so that they can be at the edges.
static void sign(const BIGNUM *d, const BIGNUM *k, const uint8_t hash[32], uint8_t sig[64]) {
    BIGNUM *r = BN_new(), *s = BN_bin2bn(hash, 32, NULL), *t = BN_new();
    uint8_t point[64];
    key_of(k, point);
    BN_bin2bn(point, 32, r);
    CHECK(BN_nnmod(r, r, n, bn) == 1);
    CHECK(BN_mod_mul(t, r, d, n, bn) == 1 && BN_mod_add(s, s, t, n, bn) == 1);
    CHECK(BN_mod_inverse(t, k, n, bn) != NULL && BN_mod_mul(s, s, t, n, bn) == 1);
    put(r, sig);
    put(s, sig + 32);
    BN_free(r);
    BN_free(s);
    BN_free(t);
}

static BIGNUM *random_scalar(void) {
    BIGNUM *a = BN_new();
    do
        CHECK(BN_priv_rand_range(a, n) == 1);
    while (BN_is_zero(a));
    return a;
}

// All else in this file is OpenSSL's work (open_curve()).
static k256_result_t ours(const uint8_t pub[64], const uint8_t sig[64], const uint8_t hash[32]) {
    OPENSSL_ENDS();
    k256_result_t got = k256_verify(pub, sig, hash);
    OPENSSL_BEGINS();
    return got;
}

static void both(const uint8_t pub[64], const uint8_t sig[64], const uint8_t hash[32], bool want) {
    CHECK_EQ(ours(pub, sig, hash), want ? K256_GOOD : K256_BAD);
    CHECK_EQ(theirs(pub, sig, hash), want);
}

TEST(signatures) {
    for (int i = 0; i < 30; i++) {
        BIGNUM *d = random_scalar(), *k = random_scalar();
        uint8_t pub[64], sig[64], hash[32];
        random_bytes(hash, 32);
        key_of(d, pub);
        sign(d, k, hash, sig);
        both(pub, sig, hash, true);
        uint8_t at, bit;                        // any bit of any of the three
        random_bytes(&at, 1);
        random_bytes(&bit, 1);
        uint8_t *b = at < 64 ? pub + at : at < 128 ? sig + at - 64 : hash + at % 32;
        *b ^= (uint8_t)(1u << bit % 8);
        both(pub, sig, hash, false);
        BN_free(d);
        BN_free(k);
    }
}

// Keys and nonces next to 0 and n: there the sums meet the same point twice, or its opposite.
TEST(small_numbers) {
    for (int i = -2; i <= 2; i++)
        for (int j = -3; j <= 3; j++) {
            if (!i || !j)
                continue;
            BIGNUM *d = BN_new(), *k = BN_new();
            BN_set_word(d, (BN_ULONG)(i < 0 ? -i : i));
            BN_set_word(k, (BN_ULONG)(j < 0 ? -j : j));
            if (i < 0)
                BN_sub(d, n, d);
            if (j < 0)
                BN_sub(k, n, k);
            uint8_t pub[64], sig[64], hash[32];
            key_of(d, pub);
            for (int e = 0; e < 4; e++) {
                memset(hash, e == 3 ? 0xff : 0, 32);    // 3: more than n
                if (e < 3)
                    hash[31] = (uint8_t)e;
                sign(d, k, hash, sig);
                bool zero = true;
                for (int b = 32; b < 64; b++)
                    zero = zero && !sig[b];
                both(pub, sig, hash, !zero);
            }
            BN_free(d);
            BN_free(k);
        }
}

TEST(numbers_out_of_range) {
    BIGNUM *d = random_scalar(), *k = random_scalar(), *t = BN_new();
    uint8_t pub[64], sig[64], hash[32], bad[64];
    random_bytes(hash, 32);
    key_of(d, pub);
    sign(d, k, hash, sig);
    both(pub, sig, hash, true);
    for (int half = 0; half < 64; half += 32) {
        memcpy(bad, sig, 64);
        memset(bad + half, 0, 32);              // 0
        both(pub, bad, hash, false);
        put(n, bad + half);                     // n
        both(pub, bad, hash, false);
        memset(bad + half, 0xff, 32);
        both(pub, bad, hash, false);
        put(p, bad + half);
        both(pub, bad, hash, false);
    }
    memset(bad, 0, 64);
    both(pub, bad, hash, false);
    // (r, n - s) is as good as (r, s), here and in the boot ROM.
    memcpy(bad, sig, 64);
    BN_bin2bn(sig + 32, 32, t);
    BN_sub(t, n, t);
    put(t, bad + 32);
    both(pub, bad, hash, true);
    // Keys that are no point: 0, y off by one, x or y + p, p itself.
    memset(bad, 0, 64);
    both(bad, sig, hash, false);
    memcpy(bad, pub, 64);
    bad[63] ^= 1;
    both(bad, sig, hash, false);
    memcpy(bad, pub, 64);
    put(p, bad);
    both(bad, sig, hash, false);
    memcpy(bad, pub, 64);
    put(p, bad + 32);
    both(bad, sig, hash, false);
    // The point with the smallest x, 1, and the same x written as 1 + p.
    EC_POINT *q = EC_POINT_new(group);
    BN_one(t);
    CHECK(EC_POINT_set_compressed_coordinates(group, q, t, 0, bn) == 1);
    point_bytes(q, bad);
    CHECK_EQ(ours(bad, sig, hash), K256_BAD);
    BN_add(t, t, p);
    put(t, bad);
    both(bad, sig, hash, false);
    EC_POINT_free(q);
    BN_free(d);
    BN_free(k);
    BN_free(t);
}

// Forgeries that only the checks before the arithmetic stop. For a hash of 0 and r = s the sum is
// the key itself, so (x, x) is a signature by the "key" (x, y), whatever y is.
TEST(forged) {
    uint8_t pub[64], sig[64], hash[32] = {0};
    EC_POINT *q = EC_POINT_new(group);
    BIGNUM *x = BN_new(), *s5 = BN_new(), *r = BN_new(), *i = BN_new();
    BN_one(x);
    CHECK(EC_POINT_set_compressed_coordinates(group, q, x, 0, bn) == 1);
    point_bytes(q, pub);
    put(x, sig);
    put(x, sig + 32);
    both(pub, sig, hash, true);                 // a real point: a real, if useless, signature
    pub[63] ^= 1;
    both(pub, sig, hash, false);                // not on the curve
    pub[63] ^= 1;
    BN_add(x, x, p);
    put(x, pub);
    both(pub, sig, hash, false);                // the point again, its x written as 1 + p

    // s + n is s, if nobody looks: a signature with s = 5, and a key made to fit it, Q = (5 / r) R.
    BIGNUM *k = random_scalar();
    uint8_t point[64];
    key_of(k, point);
    BN_bin2bn(point, 32, r);
    BN_nnmod(r, r, n, bn);
    BN_set_word(s5, 5);
    CHECK(BN_mod_inverse(i, r, n, bn) != NULL && BN_mod_mul(i, i, s5, n, bn) == 1 &&
          BN_mod_mul(i, i, k, n, bn) == 1);
    key_of(i, pub);
    put(r, sig);
    put(s5, sig + 32);
    both(pub, sig, hash, true);
    BN_add(s5, s5, n);
    put(s5, sig + 32);
    both(pub, sig, hash, false);
    EC_POINT_free(q);
    BN_free(x);
    BN_free(s5);
    BN_free(r);
    BN_free(i);
    BN_free(k);
}

// An r whose point has an x of n or more: x mod n is what counts. Such a point is too rare to find,
// so the key is made to fit: Q = (s R - e G) / r.
TEST(x_above_n) {
    BIGNUM *x = BN_dup(n), *r = BN_new(), *s = random_scalar(), *e = BN_new(), *i = BN_new();
    EC_POINT *point = EC_POINT_new(group), *q = EC_POINT_new(group);
    while (EC_POINT_set_compressed_coordinates(group, point, x, 0, bn) != 1)
        BN_add_word(x, 1);
    CHECK(BN_cmp(x, n) >= 0 && BN_cmp(x, p) < 0);
    BN_sub(r, x, n);
    if (BN_is_zero(r)) {                        // r = 0 is no signature: the next one
        do
            BN_add_word(x, 1);
        while (EC_POINT_set_compressed_coordinates(group, point, x, 0, bn) != 1);
        BN_sub(r, x, n);
    }
    uint8_t hash[32], pub[64], sig[64];
    random_bytes(hash, 32);
    BN_bin2bn(hash, 32, e);
    CHECK(BN_mod_inverse(i, r, n, bn) != NULL);
    BN_nnmod(e, e, n, bn);
    BN_sub(e, n, e);
    BN_mod_mul(e, e, i, n, bn);                 // -e / r
    BN_mod_mul(i, s, i, n, bn);                 // s / r
    CHECK(EC_POINT_mul(group, q, e, point, i, bn) == 1);
    point_bytes(q, pub);
    put(r, sig);
    put(s, sig + 32);
    both(pub, sig, hash, true);
    sig[31] ^= 1;
    both(pub, sig, hash, false);
    EC_POINT_free(point);
    EC_POINT_free(q);
    BN_free(x);
    BN_free(r);
    BN_free(s);
    BN_free(e);
    BN_free(i);
}

// Memory runs out at any of wolfCrypt's allocations: never an answer about the signature.
static long allocs, fail_at;
static void *take(size_t len) { return ++allocs == fail_at ? NULL : malloc(len); }
static void give(void *at) { free(at); }
static void *again(void *at, size_t len) {
    return ++allocs == fail_at ? NULL : realloc(at, len);
}

TEST(without_memory) {
    BIGNUM *d = random_scalar(), *k = random_scalar();
    uint8_t pub[64], sig[64], hash[32];
    random_bytes(hash, 32);
    key_of(d, pub);
    sign(d, k, hash, sig);
    CHECK_EQ(wolfSSL_SetAllocators(take, give, again), 0);
    for (int bad = 0; bad < 2; bad++) {
        hash[0] ^= (uint8_t)bad;
        allocs = fail_at = 0;
        CHECK_EQ(ours(pub, sig, hash), bad ? K256_BAD : K256_GOOD);
        long all = allocs;
        CHECK(all > 100);                       // as on the board, with WOLFSSL_SMALL_STACK
        for (long at = 1; at <= all; at++) {
            if (at > 60 && at <= all - 60 && at % 211)
                continue;                       // the first and last 60, and some between
            fail_at = at;
            allocs = 0;
            CHECK_EQ(ours(pub, sig, hash), K256_FAILED);
        }
    }
    CHECK_EQ(wolfSSL_SetAllocators(NULL, NULL, NULL), 0);
    BN_free(d);
    BN_free(k);
}

static void open_curve(void) {
    OPENSSL_BEGINS();
    group = EC_GROUP_new_by_curve_name(NID_secp256k1);
    n = BN_dup(EC_GROUP_get0_order(group));
    p = BN_dup(EC_GROUP_get0_field(group));
    bn = BN_CTX_new();
}

TEST_MAIN(open_curve(); RUN(signatures); RUN(small_numbers); RUN(numbers_out_of_range);
          RUN(forged); RUN(x_above_n); RUN(without_memory); BN_free(n); BN_free(p); BN_CTX_free(bn); EC_GROUP_free(group);)
