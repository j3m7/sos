// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/setstore.h"

static void wipe(void *at, size_t len) {
    volatile uint8_t *p = at;
    while (len--)
        *p++ = 0;
}

setrec_status_t setstore_load(setstore_t *s, void *rec, bool *plain, uint8_t *buf) {
    size_t len;
    s->tag = 0;
    s->status = setrec_load(s->store, buf, &len, &s->info);
    bool unsealed = s->info.use >= 0 && s->info.copy[s->info.use] == SETREC_COPY_PLAIN;
    if (plain)
        *plain = unsealed;
    if (s->status == SETREC_OK) {
        settab_result_t r = settab_decode(s->table, buf, len, !unsealed, rec, &s->tag);
        if (r != SETTAB_OK)
            s->status = r == SETTAB_NEWER ? SETREC_NEWER : SETREC_DAMAGED;
    } else {
        wipe(rec, s->table->size);
    }
    wipe(buf, SETREC_SECTOR);
    return s->status;
}

typedef struct { const setstore_t *s; const void *rec; } making_t;

static bool make(void *arg, uint8_t *list, size_t cap, size_t *len) {
    const making_t *m = arg;
    if (m->s->status != SETREC_OK) {        // nothing of a damaged one is kept
        wipe(list, *len);
        *len = 0;
    }
    return settab_replace(m->s->table, m->rec, list, cap, len);
}

setrec_saved_t setstore_save(setstore_t *s, const void *rec, const setrec_save_t *how,
                             uint8_t *buf) {
    if (s->status == SETREC_NEWER || s->status == SETREC_UNTRIED ||
        (s->status == SETREC_DAMAGED && !how->replace_damaged) ||
        settab_check(s->table, rec, NULL) != SETTAB_OK)
        return SETREC_REFUSED;
    making_t m = {s, rec};
    setrec_saved_t r = setrec_save_made(s->store, make, &m, how, buf);
    wipe(buf, SETREC_SECTOR);
    if (r == SETREC_SAVED || r == SETREC_SAVED_ONE)
        s->status = SETREC_OK;
    return r;
}

bool setstore_erase(setstore_t *s) {
    bool ok = setrec_erase(s->store);
    if (ok)
        s->status = SETREC_NEVER;
    return ok;
}
