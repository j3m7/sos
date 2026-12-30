// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/keyfile.c: keys as OpenSSL writes them, in every form of docs/design/signing.md §5, and
// what must be refused. No key is in this file: each run makes its own.

#include "core/keyfile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>

#include "msan_openssl.h"
#include "test.h"

#define PARAMS "-----BEGIN EC PARAMETERS-----\nBgUrgQQACg==\n-----END EC PARAMETERS-----\n"

typedef enum { SEC1, PKCS8, PUBLIC, SEC1_PASSWORD, PKCS8_PASSWORD } form_t;

static uint8_t priv[32], pub[64];       // of the last key made
static char text[KEYFILE_MAX + 1];
static size_t len;

static void set_text(EVP_PKEY *key, const char *param, const char *value) {
    OPENSSL_BLOCK();
    CHECK(EVP_PKEY_set_utf8_string_param(key, param, value) == 1);
}

static EVP_PKEY *make(int nid) {
    OPENSSL_BLOCK();
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    EVP_PKEY *key = NULL;
    CHECK(EVP_PKEY_keygen_init(c) == 1 && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(c, nid) == 1);
    CHECK(EVP_PKEY_keygen(c, &key) == 1);
    EVP_PKEY_CTX_free(c);
    BIGNUM *d = NULL;
    uint8_t point[133];
    size_t n = 0;
    CHECK(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_PRIV_KEY, &d) == 1);
    if (BN_num_bytes(d) <= 32)
        CHECK_EQ(BN_bn2binpad(d, priv, 32), 32);
    BN_free(d);
    CHECK(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, point, sizeof(point), &n) == 1);
    memcpy(pub, point + 1, 64);
    OPENSSL_GAVE(priv, 32);
    OPENSSL_GAVE(pub, 64);
    return key;
}

static void write_key(EVP_PKEY *key, form_t form) {
    OPENSSL_BLOCK();
    BIO *b = BIO_new(BIO_s_mem());
    char *at, word[] = "word";
    int ok = form == SEC1 ? PEM_write_bio_PrivateKey_traditional(b, key, NULL, NULL, 0, NULL, NULL)
           : form == PKCS8 ? PEM_write_bio_PKCS8PrivateKey(b, key, NULL, NULL, 0, NULL, NULL)
           : form == PUBLIC ? PEM_write_bio_PUBKEY(b, key)
           : form == SEC1_PASSWORD
                 ? PEM_write_bio_PrivateKey_traditional(b, key, EVP_aes_256_cbc(), (uint8_t *)word, 4, NULL, NULL)
                 : PEM_write_bio_PKCS8PrivateKey(b, key, EVP_aes_256_cbc(), word, 4, NULL, NULL);
    CHECK(ok == 1);
    len = (size_t)BIO_get_mem_data(b, &at);
    CHECK(len < sizeof(text));
    memcpy(text, at, len);
    text[len] = '\0';
    OPENSSL_GAVE(text, len + 1);
    BIO_free(b);
}

// `in` in a block of its own size, so that a read past its end is caught.
static keyfile_result_t parse(const char *in, size_t n, keyfile_t *out) {
    uint8_t *copy = malloc(n ? n : 1);
    memcpy(copy, in, n);
    memset(out, 0xa5, sizeof(*out));
    keyfile_result_t r = keyfile_parse(copy, n, out);
    free(copy);
    static const keyfile_t none;
    CHECK(r == KEYFILE_OK || !memcmp(out, &none, sizeof(none)));
    return r;
}

static void taken(const char *in, bool has_private, bool has_public) {
    keyfile_t k;
    CHECK_EQ(parse(in, strlen(in), &k), KEYFILE_OK);
    CHECK_EQ(k.has_private, has_private);
    CHECK_EQ(k.has_public, has_public);
    CHECK(!has_private || !memcmp(k.priv, priv, 32));
    CHECK(!has_public || !memcmp(k.pub, pub, 64));
}

static void refused(keyfile_result_t want) {
    keyfile_t k;
    CHECK_EQ(parse(text, len, &k), want);
}

static void with_crlf(char *to) {
    for (const char *p = text; *p; p++) {
        if (*p == '\n')
            *to++ = '\r';
        *to++ = *p;
    }
    *to = '\0';
}

TEST(every_form) {
    static char other[2 * sizeof(text)];
    for (int i = 0; i < 20; i++) {
        EVP_PKEY *key = make(NID_secp256k1);
        for (form_t f = SEC1; f <= PUBLIC; f++) {
            write_key(key, f);
            taken(text, f != PUBLIC, true);
            with_crlf(other);
            taken(other, f != PUBLIC, true);
            snprintf(other, sizeof(other), "some words\n%s%s", PARAMS, text);
            taken(other, f != PUBLIC, true);
            text[len - 1] = '\0';               // no line end after the last line
            taken(text, f != PUBLIC, true);
        }
        OPENSSL_BEGINS();
        CHECK(EVP_PKEY_set_int_param(key, OSSL_PKEY_PARAM_EC_INCLUDE_PUBLIC, 0) == 1);
        OPENSSL_ENDS();
        for (form_t f = SEC1; f <= PKCS8; f++) {
            write_key(key, f);
            taken(text, true, false);
        }
        EVP_PKEY_free(key);
    }
}

TEST(written_as_openssl_writes_them) {
    for (int i = 0; i < 50; i++) {
        EVP_PKEY *key = make(NID_secp256k1);
        char ours[KEYFILE_PRIVATE_LEN];
        write_key(key, SEC1);
        CHECK_EQ(keyfile_write_private(priv, pub, ours), len);
        CHECK_EQ(len, KEYFILE_PRIVATE_LEN);
        CHECK(!memcmp(ours, text, len));
        write_key(key, PUBLIC);
        CHECK_EQ(keyfile_write_public(pub, ours), len);
        CHECK_EQ(len, KEYFILE_PUBLIC_LEN);
        CHECK(!memcmp(ours, text, len));
        EVP_PKEY_free(key);
    }
}

TEST(refused_for_what_they_are) {
    EVP_PKEY *key = make(NID_secp256k1);
    write_key(key, SEC1_PASSWORD);
    refused(KEYFILE_PASSWORD);
    write_key(key, PKCS8_PASSWORD);
    refused(KEYFILE_PASSWORD);
    set_text(key, OSSL_PKEY_PARAM_EC_POINT_CONVERSION_FORMAT, "compressed");
    for (form_t f = SEC1; f <= PUBLIC; f++) {
        write_key(key, f);
        refused(KEYFILE_COMPRESSED);
    }
    EVP_PKEY_free(key);

    static const int others[] = {NID_X9_62_prime256v1, NID_secp384r1, NID_brainpoolP256r1};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        key = make(others[i]);
        for (form_t f = SEC1; f <= PUBLIC; f++) {
            write_key(key, f);
            refused(KEYFILE_CURVE);
        }
        EVP_PKEY_free(key);
    }
    key = make(NID_secp256k1);                  // our curve, but written out
    set_text(key, OSSL_PKEY_PARAM_EC_ENCODING, "explicit");
    for (form_t f = SEC1; f <= PUBLIC; f++) {
        write_key(key, f);
        refused(KEYFILE_CURVE);
    }
    EVP_PKEY_free(key);
    OPENSSL_BEGINS();
    key = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
    OPENSSL_ENDS();
    write_key(key, PKCS8);
    refused(KEYFILE_CURVE);
    write_key(key, PUBLIC);
    refused(KEYFILE_CURVE);
    EVP_PKEY_free(key);

    len = (size_t)snprintf(text, sizeof(text), "%s", PARAMS);
    refused(KEYFILE_NONE);
    len = 0;
    refused(KEYFILE_NONE);
}

TEST(cut_short_or_changed) {
    EVP_PKEY *key = make(NID_secp256k1);
    keyfile_t k;
    for (form_t f = SEC1; f <= PUBLIC; f++) {
        write_key(key, f);
        for (size_t n = 0; n < len - 1; n++) {
            keyfile_result_t r = parse(text, n, &k);
            CHECK(r == KEYFILE_BAD || r == KEYFILE_NONE);
        }
        // A character changed: another key at most, never one of another shape.
        for (size_t at = 0; at < len; at++) {
            char was = text[at];
            text[at] = was == 'A' ? 'B' : 'A';
            if (parse(text, len, &k) == KEYFILE_OK)
                CHECK(k.has_private == (f != PUBLIC) && k.has_public);
            text[at] = was;
        }
    }
    EVP_PKEY_free(key);
}

TEST_MAIN(RUN(every_form); RUN(written_as_openssl_writes_them); RUN(refused_for_what_they_are); RUN(cut_short_or_changed);)
