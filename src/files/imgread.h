// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A firmware image on the card read through, a sector per call, for `verify` and `sign`
// (docs/design/signing.md §6, §7): its shape, its hash, its version and the board it is for. The rules
// are updimg.h's, updrules.h's and updboard.h's. No signature is checked here: that is one long call,
// for the caller to make in a step of its own.

#ifndef SOS_IMGREAD_H
#define SOS_IMGREAD_H

#include <stdbool.h>
#include <stdint.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/updimg.h"
#include "core/updrules.h"
#include "fs/fs.h"

typedef enum {
    IMGREAD_MORE,
    IMGREAD_OK,                         // an image of ours, for a board we know, and its hash is right
    IMGREAD_DAMAGED,                    // all of that, but the hash is wrong
    IMGREAD_REFUSED,                    // imgread_why() says why
} imgread_result_t;

typedef struct {
    fs_file_t *f;                       // the caller's, open for reading
    updimg_t img;                       // once `started`
    updrules_find_t record, version;    // complete at IMGREAD_OK and IMGREAD_DAMAGED
    uint32_t size, at;
    bool started;
    const char *why;
    bool hashing, hw;                   // a hash is open; on the SHA-256 block, not `sha`
    wc_Sha256 sha;
    _Alignas(4) uint8_t head[UPDIMG_HEAD], buf[UPDIMG_HEAD];
} imgread_t;

void imgread_start(imgread_t *r, fs_file_t *f);
imgread_result_t imgread_step(imgread_t *r);
// After any end but IMGREAD_MORE this has nothing left to do; for a stop on the way it must be called.
void imgread_stop(imgread_t *r);
const char *imgread_why(const imgread_t *r);
// For a progress line.
unsigned imgread_percent(const imgread_t *r);
// The board, for people; an image without a record gets words for that.
const char *imgread_board(const imgread_t *r);

#endif
