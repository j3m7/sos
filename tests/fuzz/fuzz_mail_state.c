// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/state.c with any bytes as a state file (the directory is writable from any shell).
// Checked: a file that parses writes back to exactly its bytes, its records are in strict UID
// order, and every record can be found.

#include <stdlib.h>
#include <string.h>

#include "mail/state.h"

#include "fuzz.h"

static mail_rec_t recs[MAIL_STATE_MAX];
static uint8_t out[MAIL_STATE_FILE_MAX];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    if (mail_fstate_parse(data, size, &st) != NULL) {
        if (st.n != 0)
            abort();
        return 0;
    }
    size_t n = mail_fstate_write(&st, out, sizeof(out));
    if (n != size || memcmp(out, data, size) != 0)
        abort();
    for (uint32_t i = 0; i < st.n; i++) {
        if (i && st.r[i].uid <= st.r[i - 1].uid)
            abort();
        if (mail_fstate_find(&st, st.r[i].uid) != &st.r[i])
            abort();
    }
    return 0;
}
