// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/imgcheck.c: an image of the shape picotool makes, hashed and signed here by OpenSSL.
// `test_imgcheck <sos.bin>` checks a real one instead.

#include "core/imgcheck.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

#include "core/updimg.h"
#include "msan_openssl.h"
#include "test.h"
#include "updimg_make.h"

#define BASE 0x10000000u
static uint8_t key_hash[32];
static uint32_t sig_at, hashed;
static unsigned ticks;
static void tick(void) { ticks++; }

static void sha(const void *p, size_t n, uint8_t out[32]) {
    OPENSSL_BLOCK();
    CHECK(EVP_Digest(p, n, out, NULL, EVP_sha256(), NULL) == 1);
    OPENSSL_GAVE(out, 32);
}

static void make_signed(uint32_t at, unsigned loads) {
    make_image(at, 1, loads);
    updimg_t u;
    CHECK_EQ(updimg_parse(img, img + len - UPDIMG_TAIL, len, sizeof(img), &u), UPDIMG_OK);
    hashed = u.hashed;
    const uint8_t *k;
    CHECK_EQ(bootkey_image_pubkey(img, len, &k), BOOTKEY_IMAGE_SIGNED);
    sig_at = (uint32_t)(k - img);

    uint8_t digest[32], der[100], *spki = NULL;
    sha(img, hashed, digest);
    memcpy(img + sig_at + 128 + 4, digest, 32);     // HASH_VALUE is the next item

    OPENSSL_BLOCK();
    EVP_PKEY *pk = EVP_EC_gen("secp256k1");
    CHECK_EQ(i2d_PUBKEY(pk, &spki), 88);
    OPENSSL_GAVE(spki, 88);
    memcpy(img + sig_at, spki + 24, 64);
    OPENSSL_free(spki);
    sha(img + sig_at, 64, key_hash);
    size_t n = sizeof(der);
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new(pk, NULL);
    CHECK(EVP_PKEY_sign_init(c) == 1 && EVP_PKEY_sign(c, der, &n, digest, 32) == 1);
    OPENSSL_GAVE(der, n);
    const uint8_t *p = der;
    ECDSA_SIG *s = d2i_ECDSA_SIG(NULL, &p, (long)n);
    CHECK(BN_bn2binpad(ECDSA_SIG_get0_r(s), img + sig_at + 64, 32) == 32);
    CHECK(BN_bn2binpad(ECDSA_SIG_get0_s(s), img + sig_at + 96, 32) == 32);
    OPENSSL_GAVE(img + sig_at + 64, 64);
    ECDSA_SIG_free(s);
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(pk);
}

TEST(good_ones) {
    for (unsigned loads = 1; loads <= 2; loads++)
        for (uint32_t at = 8192; at <= 28672; at += 10240) {
            uint8_t h[32];
            make_signed(at, loads);
            ticks = 0;
            CHECK_EQ(imgcheck(img, len, BASE, tick, h), IMGCHECK_OK);
            CHECK(!memcmp(h, key_hash, 32));
            CHECK(ticks > 1);
        }
}

TEST(any_byte_changed) {
    uint8_t h[32];
    make_signed(8192, 2);
    for (uint32_t i = 0; i < len; i += i > 8100 || i < 8 ? 1 : 97) {
        img[i] ^= 0x10;
        imgcheck_t r = imgcheck(img, len, BASE, NULL, h);
        // Padding in the headers of the last three items, after what is hashed: nothing reads it.
        bool padding = i == sig_at - 2 || i == sig_at + 130 || i == sig_at + 131 || i == sig_at + 167;
        CHECK_EQ(r == IMGCHECK_OK, padding);
        CHECK(r != IMGCHECK_FAILED);
        if (i >= sig_at && i < sig_at + 128)
            CHECK_EQ(r, IMGCHECK_SIGNATURE);
        if (i > 400 && i < def)
            CHECK_EQ(r, IMGCHECK_HASH);
        img[i] ^= 0x10;
    }
    CHECK_EQ(imgcheck(img, len, BASE, NULL, h), IMGCHECK_OK);
}

TEST(unsigned_ones) {
    uint8_t h[32];
    make_image(8192, 0, 1);
    CHECK_EQ(imgcheck(img, len, BASE, NULL, h), IMGCHECK_UNSIGNED);
    memset(img, 0, sizeof(img));
    CHECK_EQ(imgcheck(img, sizeof(img), BASE, NULL, h), IMGCHECK_UNSIGNED);
}

static int real(const char *path) {
    static _Alignas(4) uint8_t b[8u << 20];
    FILE *f = fopen(path, "rb");
    if (!f)
        return 2;
    size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    uint8_t h[32] = { 0 };
    imgcheck_t r = imgcheck(b, n, BASE, NULL, h);
    printf("%d, key ", r);
    for (unsigned i = 0; i < 32; i++)
        printf("%02x", h[i]);
    b[n / 2] ^= 1;
    printf("; one bit changed: %d\n", imgcheck(b, n, BASE, NULL, h));
    return r != IMGCHECK_OK;
}

TEST_MAIN(
    if (argc == 2 && strchr(argv[1], '.'))
        return real(argv[1]);
    RUN(good_ones);
    RUN(any_byte_changed);
    RUN(unsigned_ones);
)
