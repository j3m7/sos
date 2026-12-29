// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/k1key.c with the firmware's wolfSSL (tests/wolfssh_host): keys and signatures against
// k256.c and OpenSSL, and what keeps the curve out of TLS (docs/design/signing.md §4): no OID, no
// encoded key and no certificate reaches it. TLS's client names its
// groups itself (src/tls/tls.c), so its hello can't show it.

#include "core/k1key.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/x509.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssl/wolfcrypt/wc_port.h>

#include "core/k256.h"
#include "msan_openssl.h"
#include "test.h"

static const uint8_t ORDER[32] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
    0xba, 0xae, 0xdc, 0xe6, 0xaf, 0x48, 0xa0, 0x3b, 0xbf, 0xd2, 0x5e, 0x8c, 0xd0, 0x36, 0x41, 0x41};

// The public half, by OpenSSL.
static void their_public(const uint8_t priv[32], uint8_t pub[64]) {
    OPENSSL_BEGINS();
    EC_GROUP *g = EC_GROUP_new_by_curve_name(NID_secp256k1);
    EC_POINT *q = EC_POINT_new(g);
    BIGNUM *d = BN_bin2bn(priv, 32, NULL);
    uint8_t point[65];
    CHECK(EC_POINT_mul(g, q, d, NULL, NULL, NULL) == 1);
    CHECK_EQ(EC_POINT_point2oct(g, q, POINT_CONVERSION_UNCOMPRESSED, point, 65, NULL), 65);
    memcpy(pub, point + 1, 64);
    OPENSSL_GAVE(pub, 64);
    BN_free(d);
    EC_POINT_free(q);
    EC_GROUP_free(g);
    OPENSSL_ENDS();
}

TEST(keys_and_signatures) {
    for (int i = 0; i < 20; i++) {
        uint8_t priv[32], pub[64], again[64], theirs[64], hash[32], sig[64];
        CHECK_EQ(k1key_make(priv, pub), K1KEY_OK);
        CHECK_EQ(k1key_public(priv, again), K1KEY_OK);
        their_public(priv, theirs);
        CHECK(!memcmp(pub, again, 64) && !memcmp(pub, theirs, 64));
        memset(hash, i * 13 + 1, 32);
        CHECK_EQ(k1key_sign(priv, hash, sig), K1KEY_OK);
        CHECK_EQ(k256_verify(pub, sig, hash), K256_GOOD);
        hash[i] ^= 1;
        CHECK_EQ(k256_verify(pub, sig, hash), K256_BAD);
    }
}

// The same key and hash twice: another nonce, so another r.
TEST(a_nonce_is_never_used_twice) {
    uint8_t priv[32], pub[64], hash[32] = {1}, a[64], b[64];
    CHECK_EQ(k1key_make(priv, pub), K1KEY_OK);
    CHECK_EQ(k1key_sign(priv, hash, a), K1KEY_OK);
    CHECK_EQ(k1key_sign(priv, hash, b), K1KEY_OK);
    CHECK(memcmp(a, b, 32) != 0);
}

TEST(private_numbers_at_the_edges) {
    static const uint8_t none[64];
    uint8_t priv[32] = {0}, pub[64], theirs[64], hash[32] = {7}, sig[64];
    for (int i = 0; i < 4; i++) {               // 0, the order, one more, all ones
        if (i == 3)
            memset(priv, 0xff, 32);
        else if (i)
            memcpy(priv, ORDER, 32);
        if (i == 2)
            priv[31]++;
        memset(pub, 1, 64);
        memset(sig, 1, 64);
        CHECK_EQ(k1key_public(priv, pub), K1KEY_BAD);
        CHECK_EQ(k1key_sign(priv, hash, sig), K1KEY_BAD);
        CHECK(!memcmp(pub, none, 64) && !memcmp(sig, none, 64));
    }
    for (int i = 0; i < 4; i++) {               // 1, 2, and the order less 1 and 2
        memset(priv, 0, 32);
        if (i < 2)
            priv[31] = (uint8_t)(i + 1);
        else {
            memcpy(priv, ORDER, 32);
            priv[31] = (uint8_t)(priv[31] - i + 1);
        }
        their_public(priv, theirs);
        CHECK_EQ(k1key_public(priv, pub), K1KEY_OK);
        CHECK(!memcmp(pub, theirs, 64));
        CHECK_EQ(k1key_sign(priv, hash, sig), K1KEY_OK);
        CHECK_EQ(k256_verify(pub, sig, hash), K256_GOOD);
    }
}

static long allocs, fail_at;
static void *take(size_t len) {
    return ++allocs == fail_at ? NULL : malloc(len);
}
static void give(void *at) {
    free(at);
}
static void *again(void *at, size_t len) {
    return ++allocs == fail_at ? NULL : realloc(at, len);
}

TEST(without_memory) {
    static const uint8_t none[64];
    uint8_t priv[32], pub[64], out[64], hash[32] = {9};
    CHECK_EQ(k1key_make(priv, pub), K1KEY_OK);
    CHECK_EQ(wolfSSL_SetAllocators(take, give, again), 0);
    for (int op = 0; op < 2; op++) {
        allocs = fail_at = 0;
        CHECK_EQ(op ? k1key_sign(priv, hash, out) : k1key_public(priv, out), K1KEY_OK);
        long all = allocs;
        for (long at = 1; at <= all; at++) {
            if (at > 40 && at <= all - 40 && at % 97)
                continue;                       // the first and last 40, and some between
            fail_at = at;
            allocs = 0;
            k1key_result_t r = op ? k1key_sign(priv, hash, out) : k1key_public(priv, out);
            // A signature may draw another nonce, and so fewer blocks than `all`.
            CHECK(r == K1KEY_FAILED ? !memcmp(out, none, 64) : r == K1KEY_OK && allocs < at);
        }
    }
    allocs = fail_at = 0;
    CHECK_EQ(k1key_make(priv, pub), K1KEY_OK);
    for (long at = 1, all = allocs; at <= all; at++) {
        if (at > 40 && at <= all - 40 && at % 97)
            continue;
        fail_at = at;
        allocs = 0;
        k1key_result_t r = k1key_make(priv, pub);
        CHECK(r == K1KEY_FAILED ? !memcmp(priv, none, 32) && !memcmp(pub, none, 64)
                                : r == K1KEY_OK && allocs < at);
    }
    fail_at = 0;
    CHECK_EQ(wolfSSL_SetAllocators(NULL, NULL, NULL), 0);
}

// --- the curve can't be reached from outside -----------------------------------------------------

TEST(no_oid_finds_the_curve) {
    static const uint8_t oid[] = {0x2b, 0x81, 0x04, 0x00, 0x0a};
    const byte *found = NULL;
    word32 len = 0;
    CHECK(wc_ecc_get_curve_id_from_oid(oid, sizeof(oid)) < 0);
    CHECK(wc_ecc_get_curve_id_from_oid(oid, 0) < 0);
    CHECK(wc_ecc_get_oid(0, &found, &len) < 0);
    CHECK(wc_ecc_get_oid(ECC_SECP256K1_OID, &found, &len) < 0);
    // 32 bytes without a curve named: still P-256.
    ecc_key key;
    CHECK_EQ(wc_ecc_init(&key), 0);
    CHECK_EQ(wc_ecc_set_curve(&key, 32, ECC_CURVE_DEF), 0);
    CHECK_EQ(key.dp->id, ECC_SECP256R1);
    wc_ecc_free(&key);
}

static EVP_PKEY *their_key(int nid, bool explicit_curve) {
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    EVP_PKEY *key = NULL;
    CHECK(EVP_PKEY_keygen_init(c) == 1 && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(c, nid) == 1);
    CHECK(EVP_PKEY_CTX_set_ec_param_enc(c, explicit_curve ? OPENSSL_EC_EXPLICIT_CURVE
                                                          : OPENSSL_EC_NAMED_CURVE) == 1);
    CHECK(EVP_PKEY_keygen(c, &key) == 1);
    EVP_PKEY_CTX_free(c);
    return key;
}

static int their_certificate(EVP_PKEY *key, uint8_t **der) {
    X509 *x = X509_new();
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 86400);
    X509_NAME *name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"k1", -1, -1, 0);
    CHECK(X509_set_subject_name(x, name) == 1 && X509_set_issuer_name(x, name) == 1);
    X509_NAME_free(name);
    CHECK(X509_set_pubkey(x, key) == 1 && X509_sign(x, key, EVP_sha256()) > 0);
    int len = i2d_X509(x, der);
    X509_free(x);
    return len;
}

static bool public_key_taken(const uint8_t *der, int len) {
    ecc_key key;
    word32 at = 0;
    CHECK_EQ(wc_ecc_init(&key), 0);
    int err = wc_EccPublicKeyDecode(der, &at, &key, (word32)len);
    wc_ecc_free(&key);
    return err == 0;
}

// Its signature checked with the key inside it, as a root's would be.
static bool certificate_taken(const uint8_t *der, int len) {
    static DecodedCert cert;
    wc_InitDecodedCert(&cert, der, (word32)len, NULL);
    int err = wc_ParseCert(&cert, CERT_TYPE, NO_VERIFY, NULL);
    bool ok = err == 0 && public_key_taken(cert.publicKey, (int)cert.pubKeySize);
    wc_FreeDecodedCert(&cert);
    return ok;
}

TEST(no_encoded_key_or_certificate_reaches_the_curve) {
    static const struct {
        int nid;
        bool explicit_curve, taken;
    } cases[] = {
        {NID_X9_62_prime256v1, false, true},    // so the others aren't refused for another reason
        {NID_X9_62_prime256v1, true, false},
        {NID_secp256k1, false, false},
        {NID_secp256k1, true, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        OPENSSL_BEGINS();
        EVP_PKEY *key = their_key(cases[i].nid, cases[i].explicit_curve);
        uint8_t *pub = NULL, *cert = NULL;
        int pub_len = i2d_PUBKEY(key, &pub), cert_len = their_certificate(key, &cert);
        CHECK(pub_len > 0 && cert_len > 0);
        OPENSSL_GAVE(pub, (size_t)pub_len);
        OPENSSL_GAVE(cert, (size_t)cert_len);
        OPENSSL_ENDS();
        CHECK_EQ(public_key_taken(pub, pub_len), cases[i].taken);
        CHECK_EQ(certificate_taken(cert, cert_len), cases[i].taken);
        OPENSSL_free(pub);
        OPENSSL_free(cert);
        EVP_PKEY_free(key);
    }
}

TEST_MAIN(wolfCrypt_Init(); RUN(keys_and_signatures); RUN(a_nonce_is_never_used_twice);
          RUN(private_numbers_at_the_edges); RUN(without_memory); RUN(no_oid_finds_the_curve);
          RUN(no_encoded_key_or_certificate_reaches_the_curve); wolfCrypt_Cleanup();)
