// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/keyadd.c: what is pasted for `bootkey add`, made here by OpenSSL as the commands in
// docs/security/keys-on-the-board.md §6 make it.

#include "core/keyadd.h"

#include <stdlib.h>
#include <string.h>

#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

#include "msan_openssl.h"
#include "test.h"

#define SERIAL "0123456789ABCDEF"
static EVP_PKEY *pk[3];                 // new, trusted, stranger
static char pub[3][200];

static void b64(const uint8_t *der, int len, char *out) {
    OPENSSL_BLOCK();
    OPENSSL_GAVE(der, (size_t)len);
    int n = EVP_EncodeBlock((unsigned char *)out, der, len);
    CHECK(n > 0);
    OPENSSL_GAVE(out, (size_t)n + 1);
}

static void sign(EVP_PKEY *k, const char *text, char out[200]) {
    OPENSSL_BLOCK();
    uint8_t der[100];
    size_t len = sizeof(der);
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    CHECK(EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, k) == 1);
    CHECK(EVP_DigestSign(c, der, &len, (const uint8_t *)text, strlen(text)) == 1);
    OPENSSL_GAVE(&len, sizeof(len));
    EVP_MD_CTX_free(c);
    b64(der, (int)len, out);
}

static EVP_PKEY *make_key(const char *curve, char out[200]) {
    OPENSSL_BLOCK();
    EVP_PKEY *k = EVP_EC_gen(curve);
    CHECK(k != NULL);
    uint8_t *der = NULL;
    int len = i2d_PUBKEY(k, &der);
    CHECK(len >= 88);
    b64(der, len, out);
    OPENSSL_free(der);
    return k;
}

static void make_keys(void) {
    for (unsigned i = 0; i < 3; i++)
        pk[i] = make_key("secp256k1", pub[i]);
}

static void hash_of(unsigned i, uint8_t h[32]) {
    uint8_t k[64];
    CHECK(keyadd_pubkey(pub[i], k));
    OPENSSL_BLOCK();
    CHECK(EVP_Digest(k, 64, h, NULL, EVP_sha256(), NULL) == 1);
    OPENSSL_GAVE(h, 32);
}

static void text_for(const char *serial, unsigned i, char out[KEYADD_TEXT]) {
    uint8_t h[32];
    hash_of(i, h);
    CHECK_EQ(keyadd_text(serial, h, out), strlen(out));
}

static bootkey_otp_t trusts(unsigned i, bool valid, bool invalid) {
    bootkey_otp_t o;
    memset(&o, 0, sizeof(o));
    hash_of(i, o.slot[1]);
    o.valid = valid ? 2 : 0;
    o.invalid = invalid ? 2 : 0;
    return o;
}

static void fill(keyadd_t *in, const char *proof, unsigned approver, const char *approval) {
    CHECK(keyadd_pubkey(pub[0], in->key) && keyadd_pubkey(pub[approver], in->approver));
    CHECK(keyadd_sig(proof, in->proof) && keyadd_sig(approval, in->approval));
}

TEST(the_text) {
    uint8_t h[32];
    char out[KEYADD_TEXT];
    for (unsigned i = 0; i < 32; i++)
        h[i] = (uint8_t)(i * 8 + 1);
    CHECK_EQ(keyadd_text(SERIAL, h, out), 112);
    CHECK(!strcmp(out, "SOS: board 0123456789ABCDEF may trust boot key "
                       "0109111921293139414951596169717981899199a1a9b1b9c1c9d1d9e1e9f1f9\n"));
    CHECK_EQ(keyadd_text("", h, out), 0);
    CHECK_EQ(keyadd_text("0123456789012345678901234567890123456789", h, out), 0);
}

TEST(right_signatures) {
    char text[KEYADD_TEXT], proof[200], approval[200];
    keyadd_t in;
    uint8_t got[32], want[32];
    text_for(SERIAL, 0, text);
    hash_of(0, want);
    bootkey_otp_t o = trusts(1, true, false);
    for (unsigned i = 0; i < 40; i++) { // r and s of every length that comes up
        sign(pk[0], text, proof);
        sign(pk[1], text, approval);
        fill(&in, proof, 1, approval);
        CHECK_EQ(keyadd_check(&in, SERIAL, &o, got), KEYADD_OK);
        CHECK_EQ(keyadd_proof(in.key, in.proof, SERIAL), KEYADD_OK);
        CHECK_EQ(keyadd_proof(in.key, in.proof, "0123456789ABCDEE"), KEYADD_BAD_PROOF);
        CHECK_EQ(keyadd_proof(in.key, in.approval, SERIAL), KEYADD_BAD_PROOF);
        CHECK(!memcmp(got, want, 32));
    }
}

TEST(wrong_ones) {
    char text[KEYADD_TEXT], other_board[KEYADD_TEXT], other_key[KEYADD_TEXT];
    char s[3][200], t[200];
    keyadd_t in;
    uint8_t h[32];
    text_for(SERIAL, 0, text);
    text_for("FEDCBA9876543210", 0, other_board);
    text_for(SERIAL, 2, other_key);
    for (unsigned i = 0; i < 3; i++)
        sign(pk[i], text, s[i]);
    bootkey_otp_t o = trusts(1, true, false);
    fill(&in, s[2], 1, s[1]);           // the proof by somebody else
    CHECK_EQ(keyadd_proof(in.key, in.proof, SERIAL), KEYADD_BAD_PROOF);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_BAD_PROOF);
    fill(&in, s[0], 1, s[0]);           // the new key approves itself in the other's name
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_BAD_APPROVAL);
    fill(&in, s[0], 0, s[0]);           // or in its own
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_UNTRUSTED);
    fill(&in, s[0], 2, s[2]);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_UNTRUSTED);
    sign(pk[1], other_board, t);
    fill(&in, s[0], 1, t);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_BAD_APPROVAL);
    sign(pk[1], other_key, t);
    fill(&in, s[0], 1, t);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_BAD_APPROVAL);
    sign(pk[0], other_board, t);
    fill(&in, t, 1, s[1]);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_BAD_PROOF);
    fill(&in, s[0], 1, s[1]);           // right, but the approver is revoked, or never was valid
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_OK);
    o = trusts(1, true, true);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_UNTRUSTED);
    o = trusts(1, false, false);
    CHECK_EQ(keyadd_check(&in, SERIAL, &o, h), KEYADD_UNTRUSTED);
}

TEST(lines_that_are_no_key) {
    uint8_t k[64], der[88];
    char line[300];
    CHECK(keyadd_pubkey(pub[0], k));
    snprintf(line, sizeof(line), "  %s ", pub[0]);  // spaces a paste brings along
    CHECK(keyadd_pubkey(line, k));
    CHECK(!keyadd_pubkey("", k) && !keyadd_pubkey("    ", k) && !keyadd_pubkey("AAAA", k));
    snprintf(line, sizeof(line), "%s", pub[0]);
    line[strlen(line) - 4] = '\0';
    CHECK(!keyadd_pubkey(line, k));
    snprintf(line, sizeof(line), "%sAAAA", pub[0]);
    CHECK(!keyadd_pubkey(line, k));
    // Any other byte in the header: another curve, a compressed point, another length.
    CHECK_EQ(EVP_DecodeBlock(der, (const uint8_t *)pub[0], (int)strlen(pub[0])) >= 88, 1);
    OPENSSL_GAVE(der, sizeof(der));
    for (unsigned i = 0; i < 24; i++) {
        der[i] ^= 1;
        b64(der, 88, line);
        CHECK(!keyadd_pubkey(line, k));
        der[i] ^= 1;
    }
    EVP_PKEY *p256 = make_key("P-256", line);
    CHECK(!keyadd_pubkey(line, k));
    EVP_PKEY_free(p256);
}

static bool sig_der(const uint8_t *der, int len) {
    char line[300];
    uint8_t s[64];
    b64(der, len, line);
    return keyadd_sig(line, s);
}

TEST(lines_that_are_no_signature) {
    static const uint8_t small[] = { 0x30, 6, 2, 1, 5, 2, 1, 7 };
    static const uint8_t bad[][12] = {
        { 9, 0x30, 7, 2, 1, 5, 2, 1, 7, 0 },            // a byte too many
        { 8, 0x30, 5, 2, 1, 5, 2, 1, 7 },               // a wrong length
        { 8, 0x31, 6, 2, 1, 5, 2, 1, 7 },
        { 8, 0x30, 6, 3, 1, 5, 2, 1, 7 },
        { 8, 0x30, 6, 2, 1, 0, 2, 1, 7 },               // zero
        { 8, 0x30, 6, 2, 1, 0x85, 2, 1, 7 },            // negative
        { 9, 0x30, 7, 2, 2, 0, 5, 2, 1, 7 },            // longer than it need be
        { 5, 0x30, 3, 2, 1, 5 },                        // one number
        { 8, 0x30, 6, 2, 4, 5, 2, 1, 7 },               // r takes it all
        { 8, 0x30, 6, 2, 0, 2, 2, 1, 7 },
    };
    CHECK(sig_der(small, sizeof(small)));
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!sig_der(bad[i] + 1, bad[i][0]));
    uint8_t s[64];
    CHECK(!keyadd_sig("", s) && !keyadd_sig("not base64!", s) && !keyadd_sig(pub[0], s));
}

TEST_MAIN(
    make_keys();
    RUN(the_text);
    RUN(right_signatures);
    RUN(wrong_ones);
    RUN(lines_that_are_no_key);
    RUN(lines_that_are_no_signature);
    for (unsigned i = 0; i < 3; i++)
        EVP_PKEY_free(pk[i]);
)
