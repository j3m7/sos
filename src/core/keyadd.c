// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keyadd.h.

#include "core/keyadd.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/config.h"
#include "core/k256.h"

// SubjectPublicKeyInfo for an uncompressed secp256k1 point: always these bytes, then x and y.
static const uint8_t spki[] = {
    0x30, 0x56, 0x30, 0x10, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,   // id-ecPublicKey
    0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x0a,                                       // secp256k1
    0x03, 0x42, 0x00, 0x04,
};
#define SPKI_LEN (sizeof(spki) + BOOTKEY_PUBKEY_LEN)

static int decode(const char *line, uint8_t *out, size_t cap) {
    size_t n = strlen(line);
    while (n && line[n - 1] == ' ')
        n--;
    while (n && *line == ' ')
        line++, n--;
    return n && n <= KEYADD_LINE ? config_base64_decode(line, n, out, cap) : -1;
}

bool keyadd_pubkey(const char *line, uint8_t key[BOOTKEY_PUBKEY_LEN]) {
    uint8_t der[KEYADD_LINE];
    if (decode(line, der, sizeof(der)) != (int)SPKI_LEN || memcmp(der, spki, sizeof(spki)))
        return false;
    memcpy(key, der + sizeof(spki), BOOTKEY_PUBKEY_LEN);
    return true;
}

// One DER INTEGER, positive and in its shortest form, into 32 bytes. The bytes it took, or 0.
static size_t integer(const uint8_t *p, size_t len, uint8_t out[32]) {
    if (len < 3 || p[0] != 0x02 || p[1] < 1 || p[1] > 33 || p[1] > len - 2)
        return 0;
    size_t n = p[1];
    const uint8_t *v = p + 2;
    if (v[0] & 0x80)                    // negative
        return 0;
    if (v[0] == 0) {
        if (n == 1 || !(v[1] & 0x80))   // zero, or longer than it need be
            return 0;
        v++, n--;
    }
    if (n > 32)
        return 0;
    memset(out, 0, 32 - n);
    memcpy(out + 32 - n, v, n);
    return 2u + p[1];
}

bool keyadd_sig(const char *line, uint8_t sig[64]) {
    uint8_t der[KEYADD_LINE];
    int got = decode(line, der, sizeof(der));
    if (got < 8 || der[0] != 0x30 || der[1] != got - 2)
        return false;
    size_t len = (size_t)got - 2, r = integer(der + 2, len, sig);
    return r && r < len && integer(der + 2 + r, len - r, sig + 32) == len - r;
}

void keyadd_hex(const uint8_t hash[BOOTKEY_HASH_LEN], char hex[KEYADD_HEX]) {
    for (unsigned i = 0; i < BOOTKEY_HASH_LEN; i++)
        snprintf(hex + 2 * i, 3, "%02x", hash[i]);
}

size_t keyadd_text(const char *serial, const uint8_t hash[BOOTKEY_HASH_LEN], char out[KEYADD_TEXT]) {
    if (!*serial || strlen(serial) > KEYADD_SERIAL_MAX)
        return 0;
    char hex[KEYADD_HEX];
    keyadd_hex(hash, hex);
    int n = snprintf(out, KEYADD_TEXT, "SOS: board %s may trust boot key %s\n", serial, hex);
    return n > 0 && n < (int)KEYADD_TEXT ? (size_t)n : 0;
}

keyadd_result_t keyadd_check(const keyadd_t *in, const char *serial, const bootkey_otp_t *otp,
                             uint8_t hash[BOOTKEY_HASH_LEN]) {
    char text[KEYADD_TEXT];
    uint8_t digest[32], approver[BOOTKEY_HASH_LEN];
    if (wc_Sha256Hash(in->key, BOOTKEY_PUBKEY_LEN, hash) != 0 ||
        wc_Sha256Hash(in->approver, BOOTKEY_PUBKEY_LEN, approver) != 0)
        return KEYADD_FAILED;
    size_t n = keyadd_text(serial, hash, text);
    if (!n || wc_Sha256Hash((const uint8_t *)text, (word32)n, digest) != 0)
        return KEYADD_FAILED;
    int slot;
    if (bootkey_compare(otp, approver, &slot) != BOOTKEY_MATCH)
        return KEYADD_UNTRUSTED;
    k256_result_t r = k256_verify(in->approver, in->approval, digest);
    if (r != K256_GOOD)
        return r == K256_FAILED ? KEYADD_FAILED : KEYADD_BAD_APPROVAL;
    r = k256_verify(in->key, in->proof, digest);
    if (r != K256_GOOD)
        return r == K256_FAILED ? KEYADD_FAILED : KEYADD_BAD_PROOF;
    return KEYADD_OK;
}

keyadd_result_t keyadd_proof(const uint8_t key[BOOTKEY_PUBKEY_LEN], const uint8_t proof[64],
                             const char *serial) {
    char text[KEYADD_TEXT];
    uint8_t digest[32], hash[BOOTKEY_HASH_LEN];
    if (wc_Sha256Hash(key, BOOTKEY_PUBKEY_LEN, hash) != 0)
        return KEYADD_FAILED;
    size_t n = keyadd_text(serial, hash, text);
    if (!n || wc_Sha256Hash((const uint8_t *)text, (word32)n, digest) != 0)
        return KEYADD_FAILED;
    k256_result_t r = k256_verify(key, proof, digest);
    return r == K256_GOOD ? KEYADD_OK : r == K256_FAILED ? KEYADD_FAILED : KEYADD_BAD_PROOF;
}

const char *keyadd_result_text(keyadd_result_t r) {
    switch (r) {
    case KEYADD_OK:           return "both signatures are right";
    case KEYADD_BAD_PROOF:    return "the proof isn't a signature by the new key for this board";
    case KEYADD_UNTRUSTED:    return "the approving key isn't one this board trusts";
    case KEYADD_BAD_APPROVAL: return "the approval isn't a signature by that key for this board and new key";
    case KEYADD_FAILED:       return "the signatures couldn't be checked (memory?)";
    }
    return "?";
}
