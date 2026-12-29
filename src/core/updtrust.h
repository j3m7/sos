// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What this board, as it is now, makes of a firmware signing key: the running image and the boot key
// slots in OTP, asked for `update install`, `verify`, `signkey` and `sign`.

#ifndef SOS_UPDTRUST_H
#define SOS_UPDTRUST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/bootkey.h"
#include "core/updrules.h"

// Is an image with this key, or with none, one that `update install` takes?
updrules_key_t updtrust_key(const updimg_t *img);

typedef struct {
    bool running;                       // the running firmware is signed with it
    int slot;                           // the boot key slot that holds it, or -1
    bootkey_verdict_t in_slot;          // that slot's state
    unsigned dev;                       // a public development key: its number, else 0
} updtrust_t;
// `hash`: SHA-256 of the key, as the boot ROM and tools/make-sign-key.sh have it. False: it couldn't
// be made. Slots that can't be read count as blank.
bool updtrust_whose(const uint8_t pubkey[BOOTKEY_PUBKEY_LEN], uint8_t hash[BOOTKEY_HASH_LEN],
                    updtrust_t *out);
// This board runs what the key signs: `sign` and `signkey` warn (docs/design/signing.md §8).
bool updtrust_trusted(const updtrust_t *t);
#define UPDTRUST_HEX (2 * BOOTKEY_HASH_LEN + 1)
void updtrust_hex(const uint8_t hash[BOOTKEY_HASH_LEN], char hex[UPDTRUST_HEX]);
#define UPDTRUST_TEXT 80u
// "the running firmware's, in boot key slot 0".
void updtrust_text(const updtrust_t *t, char out[UPDTRUST_TEXT]);

#endif
