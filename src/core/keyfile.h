// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Firmware signing keys in PEM files, as openssl and picotool have them (docs/design/signing.md §5):
// secp256k1 only, in the forms below and no other.
//
//   EC PRIVATE KEY   `openssl ecparam -genkey`, with or without its EC PARAMETERS block
//   PRIVATE KEY      `openssl genpkey` (PKCS#8)
//   PUBLIC KEY       `openssl ec -pubout`
//
// A parser of our own: wolfCrypt's takes a secp256k1 key in PKCS#8 for a P-256 one. Pure: tested
// against OpenSSL, and fuzzed.

#ifndef SOS_KEYFILE_H
#define SOS_KEYFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KEYFILE_MAX 4096u               // the longest file read: a key is some 230 bytes

typedef struct {
    bool has_private, has_public;       // a private key's file may lack its public half
    uint8_t priv[32];
    uint8_t pub[64];                    // x, y: not checked to be on the curve, nor to belong to priv
} keyfile_t;

typedef enum {
    KEYFILE_OK,
    KEYFILE_NONE,                       // no key in it
    KEYFILE_PASSWORD,                   // encrypted
    KEYFILE_CURVE,                      // a key, but not one of secp256k1 by name
    KEYFILE_COMPRESSED,                 // its public half is in the short form
    KEYFILE_BAD,                        // damaged, or cut short
} keyfile_result_t;

// The first key in `text`. The text is used up: decoded in place. Wipe it afterwards, whatever this
// answers, and *out too. On anything but KEYFILE_OK *out is zeroed.
keyfile_result_t keyfile_parse(uint8_t *text, size_t len, keyfile_t *out);
const char *keyfile_result_text(keyfile_result_t r);

// The same bytes that `openssl ecparam -name secp256k1 -genkey -noout` and `openssl ec -pubout` write for
// this key, made here from a template (wolfCrypt's encoder writes one that nothing can read). The
// length; the text has no NUL.
#define KEYFILE_PRIVATE_LEN 223u
#define KEYFILE_PUBLIC_LEN  174u
size_t keyfile_write_private(const uint8_t priv[32], const uint8_t pub[64], char out[KEYFILE_PRIVATE_LEN]);
size_t keyfile_write_public(const uint8_t pub[64], char out[KEYFILE_PUBLIC_LEN]);

#endif
