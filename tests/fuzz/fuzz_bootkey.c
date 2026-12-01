// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/bootkey.c: a flash image's metadata blocks (RP2350 datasheet 5.9), walked for the key
// the image is signed with and for its hash's load map (the `bootkey` command, tools/flash.sh's
// helper). The input is an image; F205 (#547).

#include "core/bootkey.h"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const uint8_t *pubkey = NULL;
    if (bootkey_image_pubkey(data, size, &pubkey) == BOOTKEY_IMAGE_SIGNED && pubkey) {
        volatile uint8_t sink = pubkey[0] ^ pubkey[63];     // the key is inside the image
        (void)sink;
    }
    bootkey_hash_t h;
    bootkey_image_hash(data, size, 0x10000000u, &h);
    return 0;
}
