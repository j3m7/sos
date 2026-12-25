// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A user's own SSH key (docs/design/ssh-client.md §5.2): an Ed25519 pair made on the board, its
// private half sealed, in one file. Pure C over wolfCrypt, host tested; the board's keys come
// through ssh/sshc_keybase.h.
//
//   SOS sealed SSH key 1
//   public ssh-ed25519 <base64> <comment>
//   sealed <base64 of the nonce, the sealed 32 bytes and the tag>
//
//   sealing key = HKDF-SHA256(ikm  = the base for secrets on the card (KEYPROV_MAIL_SEAL_BASE),
//                             salt = the owner secret (core/config.h),
//                             info = "SOS v1 ssh user key")
//
// The associated data is the format's line, the user's uid and the public key: a file given to
// another user, or whose public line was changed, doesn't open. The comment isn't bound.

#ifndef SOS_SSHC_KEY_H
#define SOS_SSHC_KEY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/sealer.h"

#define SSHC_KEY_LEN     32
#define SSHC_SEALED_LEN  (SSHC_KEY_LEN + SEALER_OVERHEAD)
#define SSHC_COMMENT_MAX 80
#define SSHC_BLOB_LEN    51             // string "ssh-ed25519", string <32 bytes>
#define SSHC_PUB_MAX     (12 + 68 + 1 + SSHC_COMMENT_MAX + 1)   // the public line, with a NUL
#define SSHC_FILE_MAX    512            // the whole file, with a NUL

typedef struct {
    uint8_t pub[SSHC_KEY_LEN];
    uint8_t sealed[SSHC_SEALED_LEN];
    char comment[SSHC_COMMENT_MAX + 1];
} sshc_key_t;

// Make a pair for `uid` with randomness from rnd, its private half sealed. NULL, or what's wrong.
const char *sshc_key_make(const uint8_t sealing[SSHC_KEY_LEN],
                          bool (*rnd)(void *ctx, uint8_t *out, size_t len), void *rctx,
                          uint16_t uid, const char *comment, sshc_key_t *k);

// The private half (the seed) into `seed`. NULL, or what's wrong (seed zeroed). The caller wipes it.
const char *sshc_key_open(const uint8_t sealing[SSHC_KEY_LEN], uint16_t uid, const sshc_key_t *k,
                          uint8_t seed[SSHC_KEY_LEN]);

void sshc_key_blob(const uint8_t pub[SSHC_KEY_LEN], uint8_t out[SSHC_BLOB_LEN]);
// "ssh-ed25519 <base64> <comment>", for a server's authorized_keys.
void sshc_key_public(const sshc_key_t *k, char out[SSHC_PUB_MAX]);

// The file's text. Its length.
size_t sshc_key_format(const sshc_key_t *k, char out[SSHC_FILE_MAX]);
// NULL, or what's wrong with the file.
const char *sshc_key_parse(const char *text, size_t len, sshc_key_t *k);

#endif
