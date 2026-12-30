// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// bcrypt_pbkdf: the key OpenSSH makes from a passphrase for its private key files (docs/design/packages.md §7).
// Slow by design, so it is done in steps. Pure: no files, no allocation.

#ifndef SOS_BCRYPTKDF_H
#define SOS_BCRYPTKDF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BCRYPTKDF_SALT_MAX 64
#define BCRYPTKDF_OUT_MAX  64

typedef struct {
    uint32_t p[18], s[4][256];              // Blowfish's state
    uint8_t pass[64], salt[64];             // SHA-512 of the passphrase, and of this round's salt
    uint8_t first[BCRYPTKDF_SALT_MAX + 4];  // the salt and the block's number
    uint8_t sum[32], out[BCRYPTKDF_OUT_MAX];
    size_t salt_len, out_len;
    uint32_t rounds, round;
    unsigned block, blocks, turn;           // turn: of the 64 in one hash
} bcryptkdf_t;                              // about 4.5 KB; secret: the caller wipes it

// False: an argument is out of range, or the hash failed.
bool bcryptkdf_start(bcryptkdf_t *k, const void *pass, size_t pass_len, const uint8_t *salt, size_t salt_len,
                     uint32_t rounds, size_t out_len);

// A few milliseconds of it on a board. True while there is more; then k->out is the key. False with *failed
// set if a hash failed.
bool bcryptkdf_step(bcryptkdf_t *k, bool *failed);

#endif
