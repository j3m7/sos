// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Would the boot ROM start this image with secure boot on? Its hash is computed over what is stored
// and compared with the one it carries, and its signature is checked against that (datasheet §5.9,
// §5.1.8). Whether the key is trusted is not asked here (core/bootkey.h).

#ifndef SOS_IMGCHECK_H
#define SOS_IMGCHECK_H

#include <stddef.h>
#include <stdint.h>

#include "core/bootkey.h"

typedef enum {
    IMGCHECK_OK,
    IMGCHECK_UNSIGNED,                  // no signature, or not an image this code can follow
    IMGCHECK_HASH,                      // what is stored isn't what was hashed
    IMGCHECK_SIGNATURE,
    IMGCHECK_FAILED,                    // out of memory: nothing was found out
} imgcheck_t;

// `base`: where the load map says the image is, as for bootkey_image_hash(). `tick`, which may be NULL, is
// called every 16 KB. On IMGCHECK_OK, `key` is the hash of the key it is signed with.
imgcheck_t imgcheck(const uint8_t *image, size_t len, uint32_t base, void (*tick)(void),
                    uint8_t key[BOOTKEY_HASH_LEN]);

#endif
