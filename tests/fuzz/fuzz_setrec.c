// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/setrec.c: a settings record in two copies of flash. Anyone who can write the flash
// chooses what is there, and power can go at any byte.
//
// The input builds both copies (random bytes would almost never pass the CRC or open: a header of
// its choice around a list of its choice, sealed with a stand-in sealer or not, then perhaps
// changed), then saves, repairs, erases and loads, with cuts, sectors that take no write and a
// sealer that can't try. After each step what counts must be what counted before, or what the
// step was to leave.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config_priv.h"
#include "core/setrec.h"
#include "fuzz.h"

static uint8_t flash[2][SETREC_SECTOR];
static size_t budget;
static int stuck;
static bool can_try, opened_last;

static void must(bool ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_setrec: %s\n", what);
    abort();
}

static const uint8_t *fz_read(void *ctx, unsigned copy) {
    (void)ctx;
    return flash[copy];
}

static bool fz_write(void *ctx, unsigned copy, const void *data, size_t len) {
    (void)ctx;
    must(len <= SETREC_SECTOR, "a write longer than a sector");
    if ((int)copy == stuck)
        return true;                                // and says it worked
    size_t n = budget < SETREC_SECTOR ? budget : SETREC_SECTOR;
    memset(flash[copy], 0xff, n);
    budget -= n;
    n = budget < len ? budget : len;
    if (n)
        memcpy(flash[copy], data, n);
    budget -= n;
    return true;
}

// Not cryptography: the tag is a CRC of the header and the contents.
static uint32_t fz_tag(const uint8_t *aad, size_t aad_len, const uint8_t *p, size_t len) {
    return config_crc_update(config_crc_update(0x5a5a, aad, aad_len), p, len);
}

static bool fz_seal(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *plain, size_t len,
                    uint8_t *out) {
    (void)ctx;
    if (!can_try || !len) {
        memset(out, 0, len + SEALER_OVERHEAD);
        return false;
    }
    uint32_t tag = fz_tag(aad, aad_len, plain, len);
    for (size_t i = 0; i < len; i++)                // plain may be where this goes (sealer.h)
        out[SEALER_NONCE_LEN + i] = plain[i] ^ 0x5a;
    memset(out, 0, SEALER_NONCE_LEN);
    memset(out + SEALER_NONCE_LEN + len, 0, SEALER_TAG_LEN);
    memcpy(out + SEALER_NONCE_LEN + len, &tag, 4);
    return true;
}

static bool fz_open(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *sealed,
                    size_t sealed_len, uint8_t *plain) {
    (void)ctx;
    must(sealed_len > SEALER_OVERHEAD && sealed_len - SEALER_OVERHEAD <= SETREC_MAX,
         "open's length");
    size_t len = sealed_len - SEALER_OVERHEAD;
    for (size_t i = 0; i < len; i++)
        plain[i] = can_try ? sealed[SEALER_NONCE_LEN + i] ^ 0x5a : 0;
    uint32_t tag = fz_tag(aad, aad_len, plain, len);
    bool ok = can_try && !memcmp(sealed + SEALER_NONCE_LEN + len, &tag, 4);
    if (!ok)
        memset(plain, 0, len);
    opened_last = ok;
    return ok;
}

static bool fz_tried(void *ctx) {
    (void)ctx;
    must(!opened_last, "asked about an open that worked");
    return can_try;
}

static const sealer_t sealer = {fz_seal, fz_open, NULL};
static setrec_store_t store = {fz_read, fz_write, fz_tried, NULL, &sealer, 2, false};

static void put(uint8_t *p, unsigned n, uint32_t v) {
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void build(unsigned copy, const uint8_t **data, size_t *size) {
    static uint8_t list[SETREC_MAX];
    uint8_t *p = flash[copy];
    memset(p, 0xff, SETREC_SECTOR);
    uint8_t kind = fuzz_byte(data, size);
    if (kind & 1)                                   // left erased
        return;
    size_t len = fuzz_byte(data, size);
    if (kind & 2)
        len = len * 16 < SETREC_MAX ? len * 16 : SETREC_MAX;
    size_t n = *size < len ? *size : len;
    memset(list, 0, sizeof(list));
    memcpy(list, *data, n);
    *data += n;
    *size -= n;
    bool sealed = !(kind & 4);
    memcpy(p, "SOSR", 4);
    p[SETREC_OFF_FORMAT] = kind & 8 ? fuzz_byte(data, size) : SETREC_FORMAT;
    p[SETREC_OFF_ID] = kind & 16 ? fuzz_byte(data, size) : store.id;
    p[SETREC_OFF_FLAGS] = sealed;
    p[SETREC_OFF_FLAGS + 1] = 0;
    put(p + SETREC_OFF_SEQ, 4, (uint32_t)(int8_t)fuzz_byte(data, size));
    size_t stored = sealed ? len + SEALER_OVERHEAD : len;
    put(p + SETREC_OFF_LEN, 2, (uint32_t)stored);
    memset(p + SETREC_OFF_TIME, 0, SETREC_OFF_CRC - SETREC_OFF_TIME);
    if (sealed)
        fz_seal(NULL, p, SETREC_OFF_CRC, list, len, p + SETREC_HEADER);
    else
        memcpy(p + SETREC_HEADER, list, len);
    if (kind & 32) {                                // changed afterwards, before the CRC
        unsigned at = (unsigned)fuzz_byte(data, size) << 4;
        p[at + (fuzz_byte(data, size) & 15)] ^= fuzz_byte(data, size);
        stored = p[SETREC_OFF_LEN] | (size_t)p[SETREC_OFF_LEN + 1] << 8;
        if (stored > SETREC_SECTOR - SETREC_HEADER)
            stored = 0;
    }
    uint32_t crc = config_crc_update(0, p, SETREC_OFF_CRC);
    put(p + SETREC_OFF_CRC, 4, config_crc_update(crc, p + SETREC_HEADER, stored));
    if (kind & 64)                                  // damage
        p[fuzz_byte(data, size)] ^= fuzz_byte(data, size);
}

typedef struct {
    setrec_info_t info;
    size_t len;
    uint8_t list[SETREC_MAX];
} what_t;

static uint8_t work[SETREC_SECTOR];

static void look(what_t *w) {
    setrec_status_t st = setrec_load(&store, w->list, &w->len, &w->info);
    must(st == w->info.status, "two answers");
    must((st == SETREC_OK) == (w->info.use == 0 || w->info.use == 1), "which copy counts");
    must(st == SETREC_OK || w->len == 0, "a list without a record");
    must(w->len <= SETREC_MAX && setrec_list_ok(w->list, w->len), "a malformed list");
    for (size_t i = w->len; i < SETREC_MAX; i++)
        must(w->list[i] == 0, "something left behind the list");
    must(st == SETREC_OK || !w->info.unequal, "a repair without a record");
    size_t pos = 0;
    setrec_field_t f;
    uint8_t sum = 0;
    while (setrec_next(w->list, w->len, &pos, &f)) {
        must(f.tag != 0, "tag 0");
        for (size_t i = 0; i < f.len; i++)
            sum ^= f.value[i];
    }
    must(pos == w->len, "fields that don't add up");
    static volatile uint8_t sink;
    sink = sum;
    (void)sink;
    setrec_info_t i = setrec_inspect(&store, work);
    must(i.status == st && i.use == w->info.use && i.copy[0] == w->info.copy[0] &&
         i.copy[1] == w->info.copy[1] && i.unequal == w->info.unequal, "inspect and load differ");
}

static bool same_state(const what_t *a, const what_t *b) {
    return a->info.status == b->info.status && a->len == b->len &&
           !memcmp(a->list, b->list, a->len);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static what_t before, after;
    static uint8_t list[SETREC_MAX], kept[2][SETREC_SECTOR];
    stuck = -1;
    can_try = true;
    budget = 1u << 30;
    store.plain = fuzz_byte(&data, &size) & 1;
    build(0, &data, &size);
    build(1, &data, &size);
    look(&before);
    for (unsigned steps = 0; size && steps < 12; steps++) {
        uint8_t op = fuzz_byte(&data, &size);
        // Where the power goes: anywhere in what two copies take.
        budget = 1u << 30;
        if (op & 0x10) {
            budget = fuzz_byte(&data, &size);
            budget = budget << 6 | (fuzz_byte(&data, &size) & 63);
        }
        stuck = op & 0x20 ? (op >> 6) & 1 : -1;
        bool whole_op = !(op & 0x30);
        memcpy(kept, flash, sizeof(flash));
        switch (op & 7) {
        case 0: case 1: case 2: {
            size_t len = 0;
            for (unsigned fields = fuzz_byte(&data, &size) & 3; fields; fields--) {
                uint16_t tag = (uint16_t)(1 + fuzz_byte(&data, &size));
                size_t n = fuzz_byte(&data, &size);
                if (tag & 0x40)
                    n *= 14;
                memset(work, tag, n < sizeof(work) ? n : sizeof(work));
                must(setrec_add(list, &len, sizeof(list), tag, work, n) || len + 4 + n > SETREC_MAX,
                     "a field that fits is refused");
            }
            setrec_save_t how = {.writer = "fuzz", .replace_damaged = (op & 7) == 2};
            setrec_saved_t r = setrec_save(&store, list, len, &how, work);
            bool gone = budget == 0;
            must(whole_op || gone || stuck >= 0 || r != SETREC_NOT_SAVED,
                 "not saved for no reason");
            budget = 1u << 30;
            stuck = -1;
            look(&after);
            bool is_new = after.info.status == SETREC_OK && after.len == len &&
                          !memcmp(after.list, list, len);
            setrec_status_t was = before.info.status;
            bool refuse = was == SETREC_NEWER || was == SETREC_UNTRIED ||
                          (was == SETREC_DAMAGED && !how.replace_damaged);
            must(refuse == (r == SETREC_REFUSED), "refused, or not, against the rules");
            if (refuse)
                must(!memcmp(kept, flash, sizeof(flash)), "a refused save wrote");
            must(is_new || same_state(&before, &after), "a save left a third state");
            if (r == SETREC_SAVED || r == SETREC_SAVED_ONE)
                must(is_new, "saved, and it isn't there");
            if (r == SETREC_SAVED)
                must(!memcmp(flash[0], flash[1], SETREC_HEADER + len) && !after.info.unequal,
                     "saved, and the copies differ");
            if (r == SETREC_NOT_SAVED && !gone)
                must(same_state(&before, &after), "not saved, and something changed");
            must(!whole_op || refuse || r == SETREC_SAVED, "a save that nothing stopped");
            break;
        }
        case 3: {
            bool ok = setrec_repair(&store, work);
            budget = 1u << 30;
            stuck = -1;
            look(&after);
            must(same_state(&before, &after), "a repair changed the state");
            must(!ok || !after.info.unequal, "repaired, and the copies differ");
            must(ok || !whole_op || before.info.status != SETREC_OK ||
                 before.info.copy[before.info.use] == SETREC_COPY_PLAIN, "a repair that failed");
            break;
        }
        case 4: {
            bool ok = setrec_erase(&store);
            budget = 1u << 30;
            stuck = -1;
            look(&after);
            must(ok || !whole_op, "an erase that failed");
            if (!(op & 0x20))                       // a dead sector's copy may come back
                must(same_state(&before, &after) || after.info.status == SETREC_NEVER ||
                     after.info.status == SETREC_DAMAGED, "an erase left a third state");
            must(!ok || after.info.status == SETREC_NEVER, "erased, and something is there");
            break;
        }
        default: {                                  // a key or memory missing for a moment
            can_try = false;
            look(&after);
            for (unsigned i = 0; i < 2; i++)
                must(after.info.copy[i] != SETREC_COPY_GOOD &&
                     after.info.copy[i] != SETREC_COPY_UNOPENED, "opened without a key");
            setrec_save_t how = {.replace_damaged = true};
            if (after.info.status == SETREC_UNTRIED)
                must(setrec_save(&store, NULL, 0, &how, work) == SETREC_REFUSED &&
                     !setrec_repair(&store, work), "written over what wasn't known");
            must(!memcmp(kept, flash, sizeof(flash)), "written without a key");
            can_try = true;
            budget = 1u << 30;
            stuck = -1;
            look(&after);
            must(same_state(&before, &after), "a look changed the state");
            break;
        }
        }
        before = after;
    }
    return 0;
}
