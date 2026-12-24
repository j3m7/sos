// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/featrec.h"

#include <string.h>

#include "core/config_priv.h"

// A slot: magic (u32), format (u16), zero (u16), sequence number (u32), the sealed list's length
// (u32), CRC-32 of all that and the sealed list (u32); then the sealed list, with the header up to
// the CRC as its associated data. Little-endian. Every later format keeps this header, so that
// this firmware can tell a whole record of a newer one from a save that was cut short.
#define MAGIC       0x52464f53u                     // "SOFR"
#define FORMAT      1
#define OFF_FORMAT  4
#define OFF_SEQ     8
#define OFF_LEN     12
#define OFF_CRC     16
#define FIELD       FEATREC_FIELD

static uint32_t get(const uint8_t *p, unsigned n) {
    uint32_t v = 0;
    while (n--)
        v = v << 8 | p[n];
    return v;
}

static void put(uint8_t *p, unsigned n, uint32_t v) {
    for (unsigned i = 0; i < n; i++, v >>= 8)
        p[i] = (uint8_t)v;
}

static void wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

static uint32_t record_crc(const uint8_t *slot, size_t sealed_len) {
    return config_crc_update(config_crc_update(0, slot, OFF_CRC), slot + FEATREC_HEADER, sealed_len);
}

typedef enum { SLOT_EMPTY, SLOT_WHOLE, SLOT_NEWER } slot_t;

static slot_t inspect(const uint8_t *slot, uint32_t *seq, size_t *sealed_len) {
    *seq = 0;
    *sealed_len = 0;
    if (get(slot, 4) != MAGIC)
        return SLOT_EMPTY;
    size_t n = get(slot + OFF_LEN, 4);
    if (n < SEALER_OVERHEAD || n > FEATREC_SLOT - FEATREC_HEADER ||
        record_crc(slot, n) != get(slot + OFF_CRC, 4))
        return SLOT_EMPTY;                          // a save that was cut short
    *seq = get(slot + OFF_SEQ, 4);
    *sealed_len = n;
    // Only now: a save cut short in the middle of the number isn't a newer format.
    return get(slot + OFF_FORMAT, 2) == FORMAT ? SLOT_WHOLE : SLOT_NEWER;
}

static bool newer(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

static bool well_formed(const uint8_t *list, size_t len) {
    size_t at = 0;
    while (len - at >= FIELD) {
        size_t n = get(list + at + 2, 2);
        if (n > len - at - FIELD)
            return false;
        at += FIELD + n;
    }
    return at == len;
}

featrec_status_t featrec_load(const featrec_store_t *store, uint8_t *list, size_t cap,
                              size_t *len) {
    const uint8_t *slot[2];
    slot_t kind[2];
    uint32_t seq[2];
    size_t n[2];
    *len = 0;
    for (unsigned i = 0; i < 2; i++) {
        slot[i] = store->read(store->ctx, i);
        kind[i] = inspect(slot[i], &seq[i], &n[i]);
    }
    if (kind[0] == SLOT_NEWER || kind[1] == SLOT_NEWER)
        return FEATREC_NEWER;
    unsigned first = kind[0] != SLOT_WHOLE || (kind[1] == SLOT_WHOLE && newer(seq[1], seq[0]));
    // The newest only. An older one that opens where it doesn't would bring back settings that
    // were replaced, keys among them.
    if (kind[first] != SLOT_WHOLE)
        return FEATREC_NONE;
    size_t plain = n[first] - SEALER_OVERHEAD;
    if (plain > cap)
        return FEATREC_TOO_LONG;
    if (!store->sealer->open(store->sealer->ctx, slot[first], OFF_CRC,
                             slot[first] + FEATREC_HEADER, n[first], list))
        return FEATREC_UNOPENED;
    if (!well_formed(list, plain)) {
        wipe(list, plain);
        return FEATREC_UNOPENED;
    }
    featrec_put(list, &plain, cap, FEATREC_NOTHING, NULL, 0);
    *len = plain;
    return FEATREC_OK;
}

bool featrec_save(const featrec_store_t *store, const uint8_t *list, size_t len, uint8_t *work,
                  size_t work_len) {
    // Something to seal: a sealer takes no empty text. Firmware that doesn't know this field keeps it
    // as it does any other, and it is taken out when the list is loaded here.
    static const uint8_t nothing[FIELD] = {FEATREC_NOTHING};
    if (len > FEATREC_MAX || work_len < FEATREC_WORK(len) || !well_formed(list, len))
        return false;
    if (!len) {
        list = nothing;
        len = sizeof(nothing);
    }
    slot_t kind[2];
    uint32_t seq[2];
    size_t n[2];
    for (unsigned i = 0; i < 2; i++) {
        kind[i] = inspect(store->read(store->ctx, i), &seq[i], &n[i]);
        if (kind[i] == SLOT_NEWER)
            return false;
    }
    // Over the slot that isn't whole, else the older one.
    unsigned newest = kind[0] != SLOT_WHOLE || (kind[1] == SLOT_WHOLE && newer(seq[1], seq[0]));
    unsigned target = kind[newest] == SLOT_WHOLE ? !newest : 0;
    size_t sealed_len = len + SEALER_OVERHEAD, total = FEATREC_HEADER + sealed_len;
    memset(work, 0, FEATREC_HEADER);
    put(work, 4, MAGIC);
    put(work + OFF_FORMAT, 2, FORMAT);
    put(work + OFF_SEQ, 4, kind[newest] == SLOT_WHOLE ? seq[newest] + 1 : 1);
    put(work + OFF_LEN, 4, (uint32_t)sealed_len);
    if (!store->sealer->seal(store->sealer->ctx, work, OFF_CRC, list, len, work + FEATREC_HEADER))
        return false;
    put(work + OFF_CRC, 4, record_crc(work, sealed_len));
    return store->write(store->ctx, target, work, total) &&
           !memcmp(store->read(store->ctx, target), work, total);
}

bool featrec_erase(const featrec_store_t *store) {
    bool a = store->write(store->ctx, 0, NULL, 0), b = store->write(store->ctx, 1, NULL, 0);
    return a && b;
}

const uint8_t *featrec_get(const uint8_t *list, size_t len, uint16_t tag, size_t *n) {
    *n = 0;
    if (!well_formed(list, len))
        return NULL;
    for (size_t at = 0; at < len; at += FIELD + get(list + at + 2, 2)) {
        if (get(list + at, 2) == tag) {
            *n = get(list + at + 2, 2);
            return list + at + FIELD;
        }
    }
    return NULL;
}

bool featrec_put(uint8_t *list, size_t *len, size_t cap, uint16_t tag, const void *value,
                 size_t n) {
    size_t old_n;
    if (!well_formed(list, *len))
        return false;
    const uint8_t *old = featrec_get(list, *len, tag, &old_n);
    size_t rest = *len - (old ? FIELD + old_n : 0);
    if (n > UINT16_MAX || rest > cap || (n && (cap - rest < FIELD || n > cap - rest - FIELD)))
        return false;
    if (old) {
        uint8_t *at = list + (old - list) - FIELD;
        memmove(at, at + FIELD + old_n, *len - (size_t)(at - list) - FIELD - old_n);
        wipe(list + rest, *len - rest);
    }
    if (n) {
        put(list + rest, 2, tag);
        put(list + rest + 2, 2, (uint32_t)n);
        memcpy(list + rest + FIELD, value, n);
        rest += FIELD + n;
    }
    *len = rest;
    return true;
}
