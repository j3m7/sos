// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See shredrec.h. Layout: magic (8), flags (4, little-endian), zeros up to 32, SHA-256 of those 32 bytes
// (32), HMAC-SHA256 of them (32), 0xff to the end.

#include "core/shredrec.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/hmac.h>

#include "core/statecheck.h"

#define HEAD 32u
#define SUM  32u
static const uint8_t magic[8] = { 'S', 'O', 'S', 's', 'h', 'r', 'd', '1' };

static bool mac(const uint8_t *head, const uint8_t *key, uint8_t out[SUM]) {
    Hmac h;
    if (wc_HmacInit(&h, NULL, INVALID_DEVID) != 0)
        return false;
    bool ok = wc_HmacSetKey(&h, WC_SHA256, key, SHREDREC_KEY_LEN) == 0 &&
              wc_HmacUpdate(&h, head, HEAD) == 0 && wc_HmacFinal(&h, out) == 0;
    wc_HmacFree(&h);
    return ok;
}

bool shredrec_make(uint8_t out[SHREDREC_LEN], unsigned flags, const uint8_t key[SHREDREC_KEY_LEN]) {
    memset(out, 0xff, SHREDREC_LEN);
    memset(out, 0, HEAD);
    memcpy(out, magic, sizeof(magic));
    out[8] = (uint8_t)flags;
    return !(flags & ~(SHRED_LOCK | SHRED_FULL)) && wc_Sha256Hash(out, HEAD, out + HEAD) == 0 &&
           mac(out, key, out + HEAD + SUM);
}

bool shredrec_looks(const uint8_t *rec, unsigned *flags) {
    *flags = rec[8];
    return !memcmp(rec, magic, sizeof(magic)) && !(rec[8] & ~(SHRED_LOCK | SHRED_FULL));
}

bool shredrec_whole(const uint8_t rec[SHREDREC_LEN], unsigned *flags) {
    uint8_t sum[SUM];
    *flags = 0;
    if (memcmp(rec, magic, sizeof(magic)) || rec[8] & ~(SHRED_LOCK | SHRED_FULL) ||
        wc_Sha256Hash(rec, HEAD, sum) != 0 || memcmp(sum, rec + HEAD, SUM))
        return false;
    *flags = rec[8];
    return true;
}

static bool mac_right(const uint8_t *rec, const uint8_t *key) {
    uint8_t want[SUM], diff = 0;
    if (!key || !mac(rec, key, want))
        return false;
    for (unsigned i = 0; i < SUM; i++)
        diff |= (uint8_t)(want[i] ^ rec[HEAD + SUM + i]);
    return !diff;
}

// The state a shred leaves behind, and nothing else does on a board that had a secret.
static bool otp_says_so(const roototp_reader_t *r) {
    const uint32_t marker = statecheck_otp_ecc(ROOTOTP_MARKER);
    for (unsigned i = ROOTOTP_PAGES; i-- > 0;) {
        bool written = false;
        for (unsigned row = 0; row < ROOTOTP_PAGE_ROWS; row++)
            written = written || r->raw(r->ctx, ROOTOTP_ROW(i, row)) != 0;
        if (!written)
            continue;
        switch (roototp_page(r, i)) {
        case ROOTOTP_SHREDDED:
        case ROOTOTP_SPENT:             // the new secret's marker isn't there yet
            return true;
        case ROOTOTP_DAMAGED: {         // bits are only ever added to a marker
            uint32_t v = r->raw(r->ctx, ROOTOTP_ROW(i, ROOTOTP_MARKER_ROW));
            return (v & marker) == marker || !(v & ~marker);
        }
        case ROOTOTP_COMPLETE:          // the new secret, cut short before its page was locked
            return roototp_bootloader_can_read(r->lock1(r->ctx, ROOTOTP_FIRST_PAGE + i));
        default:
            return false;
        }
    }
    return false;
}

bool shredrec_counts(const uint8_t rec[SHREDREC_LEN], const shredrec_board_t *b,
                     const roototp_reader_t *otp) {
    unsigned flags;
    if (!shredrec_whole(rec, &flags))
        return false;
    if (b->otp_secret)
        return mac_right(rec, b->key);
    return !b->console_only || otp_says_so(otp);
}
