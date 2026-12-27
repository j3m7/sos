// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What is pasted for `bootkey add` (docs/security/keys-on-the-board.md §6): the new public key, the
// proof that somebody holds its private half, the approving public key and its approval. Both
// signatures are over one line of text that names the board and the new key:
//
//   SOS: board <serial> may trust boot key <hash of the new key>\n
//
// The lines are base64 of what openssl writes: a key as `openssl ec -pubout -outform DER`, a
// signature as `openssl dgst -sha256 -sign`. Only that exact form is taken.
//
// No hardware here: unit tested against OpenSSL, and fuzzed.

#ifndef SOS_KEYADD_H
#define SOS_KEYADD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/bootkey.h"

#define KEYADD_LINE 128u                // the longest line that can be right: 120 for a key
#define KEYADD_TEXT 160u
#define KEYADD_SERIAL_MAX 32u
#define KEYADD_HEX (2 * BOOTKEY_HASH_LEN + 1)

// secp256k1 only, uncompressed. False for anything else.
bool keyadd_pubkey(const char *line, uint8_t key[BOOTKEY_PUBKEY_LEN]);
// r and s, 32 bytes each.
bool keyadd_sig(const char *line, uint8_t sig[64]);

void keyadd_hex(const uint8_t hash[BOOTKEY_HASH_LEN], char hex[KEYADD_HEX]);
// The signed line. Its length, 0 if the serial is too long.
size_t keyadd_text(const char *serial, const uint8_t hash[BOOTKEY_HASH_LEN], char out[KEYADD_TEXT]);

typedef struct {
    uint8_t key[BOOTKEY_PUBKEY_LEN], proof[64], approver[BOOTKEY_PUBKEY_LEN], approval[64];
} keyadd_t;

typedef enum {
    KEYADD_OK,
    KEYADD_BAD_PROOF,                   // not by the new key, or for another board or key
    KEYADD_UNTRUSTED,                   // the approving key isn't one this board trusts now
    KEYADD_BAD_APPROVAL,
    KEYADD_FAILED,                      // no memory, or no hash: nothing can be said
} keyadd_result_t;

// The proof alone, for a key that needs no approval (`secure`): KEYADD_OK, _BAD_PROOF or _FAILED.
keyadd_result_t keyadd_proof(const uint8_t key[BOOTKEY_PUBKEY_LEN], const uint8_t proof[64],
                             const char *serial);

// Both signatures and the approver's slot. `otp` is what the board trusts. *hash is the new key's.
keyadd_result_t keyadd_check(const keyadd_t *in, const char *serial, const bootkey_otp_t *otp,
                             uint8_t hash[BOOTKEY_HASH_LEN]);
const char *keyadd_result_text(keyadd_result_t r);

#endif
