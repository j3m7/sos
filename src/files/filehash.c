// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "files/filehash.h"

#include "files/sha256hw.h"

bool filehash_begin(filehash_t *h) {
    filehash_drop(h);
    if (sha256hw_begin())
        h->with = FILEHASH_CHIP;
    else if (wc_InitSha256(&h->soft) == 0)
        h->with = FILEHASH_SOFT;
    return h->with != FILEHASH_NONE;
}

bool filehash_add(filehash_t *h, const uint8_t *data, size_t len) {
    if (h->with == FILEHASH_CHIP)
        sha256hw_update(data, len);
    return h->with == FILEHASH_CHIP || (h->with == FILEHASH_SOFT && wc_Sha256Update(&h->soft, data, (word32)len) == 0);
}

bool filehash_end(filehash_t *h, uint8_t out[32]) {
    bool ok = h->with == FILEHASH_CHIP;
    if (ok) {
        sha256hw_finish(out);
        h->with = FILEHASH_NONE;
    } else if (h->with == FILEHASH_SOFT) {
        ok = wc_Sha256Final(&h->soft, out) == 0;
        filehash_drop(h);
    }
    return ok;
}

void filehash_drop(filehash_t *h) {
    if (h->with == FILEHASH_CHIP)
        sha256hw_abort();
    else if (h->with == FILEHASH_SOFT)
        wc_Sha256Free(&h->soft);
    h->with = FILEHASH_NONE;
}
