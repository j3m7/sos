// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See imgcheck.h.

#include "core/imgcheck.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/fullcheck.h"
#include "core/k256.h"

imgcheck_t imgcheck(const uint8_t *image, size_t len, uint32_t base, void (*tick)(void),
                    uint8_t key[BOOTKEY_HASH_LEN]) {
    const uint8_t *found;
    bootkey_hash_t def;
    if (bootkey_image_pubkey(image, len, &found) != BOOTKEY_IMAGE_SIGNED ||
        bootkey_image_hash(image, len, base, &def) != BOOTKEY_HASH_OK || !def.signed_image)
        return IMGCHECK_UNSIGNED;
    uint8_t pubkey[BOOTKEY_PUBKEY_LEN], sig[64], digest[32];
    memcpy(pubkey, found, sizeof(pubkey));
    memcpy(sig, found + BOOTKEY_PUBKEY_LEN, sizeof(sig));       // the item holds it next

    wc_Sha256 sha;
    if (wc_InitSha256(&sha) != 0)
        return IMGCHECK_FAILED;
    fullcheck_hash_cursor_t cur = { 0 };
    fullcheck_piece_t p;
    int err = 0;
    while (!err && fullcheck_hash_next(&def, &cur, 16384, &p)) {
        if (tick)
            tick();
        if (p.size_word) {
            uint8_t w[4] = { (uint8_t)p.size, (uint8_t)(p.size >> 8), (uint8_t)(p.size >> 16),
                             (uint8_t)(p.size >> 24) };
            err = wc_Sha256Update(&sha, w, sizeof(w));
        } else {
            err = wc_Sha256Update(&sha, image + p.off, p.len);
        }
    }
    if (!err)
        err = wc_Sha256Final(&sha, digest);
    wc_Sha256Free(&sha);
    if (err)
        return IMGCHECK_FAILED;
    for (unsigned i = 0; i < 4 * def.value_words; i++)
        if (digest[i] != (uint8_t)(def.value[i / 4] >> (8 * (i % 4))))
            return IMGCHECK_HASH;
    if (tick)
        tick();
    k256_result_t r = k256_verify(pubkey, sig, digest);
    if (r != K256_GOOD)
        return r == K256_FAILED ? IMGCHECK_FAILED : IMGCHECK_SIGNATURE;
    return wc_Sha256Hash(pubkey, sizeof(pubkey), key) == 0 ? IMGCHECK_OK : IMGCHECK_FAILED;
}
