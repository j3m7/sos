// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/updimg.c: the images `update install` takes, against bootkey.c's reading of the same
// bytes. What updimg.c accepts, bootkey.c must read the same way: that definition, that key, that
// hash, over all of the file before the signature. The input is the image's first HEAD bytes and
// then its last ones; what lies between is zeros.

#include "core/updimg.h"

#include <string.h>

#include "core/bootkey.h"
#include "fuzz.h"

#define HEAD 512u
#define SIZE 8192u

#define MUST(x) do { if (!(x)) __builtin_trap(); } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static _Alignas(4) uint8_t img[SIZE];
    if (size < HEAD || size > HEAD + UPDIMG_TAIL)
        return 0;
    memset(img, 0, sizeof(img));
    memcpy(img, data, HEAD);
    memcpy(img + SIZE - (size - HEAD), data + HEAD, size - HEAD);
    updimg_t u;
    if (updimg_parse(img, img + SIZE - UPDIMG_TAIL, SIZE, SIZE, &u) != UPDIMG_OK)
        return 0;
    const uint8_t *pubkey;
    MUST(bootkey_image_pubkey(img, SIZE, &pubkey) ==
         (u.is_signed ? BOOTKEY_IMAGE_SIGNED : BOOTKEY_IMAGE_UNSIGNED));
    MUST(!u.is_signed || !memcmp(pubkey, u.pubkey, sizeof(u.pubkey)));
    bootkey_hash_t h;
    MUST(bootkey_image_hash(img, SIZE, 0x10000000u, &h) == BOOTKEY_HASH_OK);
    MUST(h.value_words == 8 && !memcmp(h.value, u.hash, sizeof(u.hash)));   // both little-endian
    uint32_t at = 0;
    for (unsigned i = 0; i < h.loads; i++) {
        MUST(h.load[i].storage == at);
        at += h.load[i].size;
    }
    MUST(at == h.block && at + 4 * h.block_words == u.hashed && u.hashed < SIZE);
    MUST(u.flag_at == h.block + 7 && !(img[u.flag_at] & UPDIMG_FLAG));
    return 0;
}
