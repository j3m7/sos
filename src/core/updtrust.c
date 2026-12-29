// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See updtrust.h.

#include "core/updtrust.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "hardware/regs/addressmap.h"

#include "core/otpread.h"
#include "core/slot.h"
#include "core/statecheck.h"

static bootkey_image_t running_key(const uint8_t **own) {
    size_t len;
    const uint8_t *image = slot_running_image(XIP_BASE, &len);
    *own = NULL;
    return bootkey_image_pubkey(image, len, own);
}

updrules_key_t updtrust_key(const updimg_t *img) {
    otpread_status_t st;
    bootkey_otp_t otp;
    uint8_t hash[BOOTKEY_HASH_LEN];
    const uint8_t *own;
    bootkey_image_t running = running_key(&own);
    otpread_status(&st);
    bool keys = otpread_bootkeys(&otp) && wc_Sha256Hash(img->pubkey, sizeof(img->pubkey), hash) == 0;
    return updrules_key(img, st.secure_boot, keys ? &otp : NULL, hash, running, own);
}

bool updtrust_whose(const uint8_t pubkey[BOOTKEY_PUBKEY_LEN], uint8_t hash[BOOTKEY_HASH_LEN],
                    updtrust_t *out) {
    bootkey_otp_t otp;
    const uint8_t *own;
    memset(out, 0, sizeof(*out));
    out->slot = -1;
    out->in_slot = BOOTKEY_NO_MATCH;
    if (wc_Sha256Hash(pubkey, BOOTKEY_PUBKEY_LEN, hash) != 0)
        return false;
    out->running = running_key(&own) == BOOTKEY_IMAGE_SIGNED && !memcmp(own, pubkey, BOOTKEY_PUBKEY_LEN);
    if (otpread_bootkeys(&otp))
        out->in_slot = bootkey_compare(&otp, hash, &out->slot);
    out->dev = statecheck_dev_key(hash);
    return true;
}

bool updtrust_trusted(const updtrust_t *t) {
    return t->running || t->in_slot == BOOTKEY_MATCH;
}

void updtrust_hex(const uint8_t hash[BOOTKEY_HASH_LEN], char hex[UPDTRUST_HEX]) {
    for (unsigned i = 0; i < BOOTKEY_HASH_LEN; i++)
        snprintf(hex + 2 * i, 3, "%02x", hash[i]);
}

void updtrust_text(const updtrust_t *t, char out[UPDTRUST_TEXT]) {
    const char *state = t->in_slot == BOOTKEY_MATCH_INVALIDATED ? ", revoked"
                      : t->in_slot == BOOTKEY_MATCH_NOT_VALID ? ", not marked valid" : "";
    const char *who = t->running ? "the running firmware's" : "";
    if (t->in_slot != BOOTKEY_NO_MATCH)
        snprintf(out, UPDTRUST_TEXT, "%s%sin boot key slot %d%s", who, *who ? ", " : "", t->slot, state);
    else
        snprintf(out, UPDTRUST_TEXT, "%s", *who ? who : "not one this board knows");
}
