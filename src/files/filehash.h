// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SHA-256 of something that comes in pieces, over several passes of the main loop: on the chip's block when that is free
// (files/sha256hw.h), else with wolfCrypt. Core 0 only.

#ifndef SOS_FILEHASH_H
#define SOS_FILEHASH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

typedef struct {                        // zero: none has begun
    enum { FILEHASH_NONE, FILEHASH_CHIP, FILEHASH_SOFT } with;
    wc_Sha256 soft;
} filehash_t;

bool filehash_begin(filehash_t *h);     // false: it can't
bool filehash_add(filehash_t *h, const uint8_t *data, size_t len);
bool filehash_end(filehash_t *h, uint8_t out[32]);
void filehash_drop(filehash_t *h);      // at any time, also after its end

#endif
