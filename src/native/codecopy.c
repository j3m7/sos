// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "native/codecopy.h"

#include <string.h>

#include "core/codeflash.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "pico/time.h"

#define FILES 32u                       // whose keys are remembered

typedef struct {
    uint32_t ino, gen;
    uint32_t used;                      // the higher, the later; 0: a free line
    uint8_t key[CODEAREA_HASH];
} seen_t;

// In PSRAM, from the first launch on.
typedef struct {
    codearea_t area;
    seen_t seen[FILES];
    uint32_t uses;
} copies_t;
static copies_t *all;

codearea_t *codecopy_area(void) { return all ? &all->area : NULL; }

void codecopy_forget(void) {
    heap_release(HEAP_NATIVE, all);
    all = NULL;
}

static bool begin(void) {
    if (all)
        return true;
    all = heap_alloc_from(HEAP_NATIVE, HEAP_POOL_PSRAM, sizeof *all);
    if (!all)
        return false;
    memset(all, 0, sizeof *all);
    codearea_scan(&all->area, &codeflash_chip, time_us_64() / 1000);
    return true;
}

static seen_t *seen(const fs_stat_t *st) {
    for (seen_t *s = all->seen; s < all->seen + FILES; s++)
        if (s->used && s->ino == st->id.ino && s->gen == st->id.gen)
            return s;
    return NULL;
}

codearea_copy_t *codecopy_take(const fs_stat_t *st, uint32_t code, uint32_t at, const uint8_t *key) {
    if (!begin())
        return NULL;
    const seen_t *s = key ? NULL : seen(st);
    codearea_copy_t *c = codearea_find(&all->area, st->size, at, code, s ? s->key : key);
    if (c)
        codearea_use(&all->area, c);
    return c;
}

void codecopy_unuse(codearea_copy_t *c) { codearea_unuse(&all->area, c); }

uint32_t codecopy_at(const codearea_copy_t *c) { return CODEFLASH_WINDOW + codearea_code(c); }

void codecopy_damaged(codearea_copy_t *c) {
    codearea_damaged(&all->area, c);
}

uint32_t codecopy_lost(void) { return codeflash_map(); }

void codecopy_remember(const fs_stat_t *st, const uint8_t key[CODEAREA_HASH]) {
    if (!all)
        return;
    seen_t *s = seen(st);
    if (!s) {                           // the line used longest ago, or a free one
        s = all->seen;
        for (seen_t *o = all->seen; o < all->seen + FILES; o++)
            if (o->used < s->used)
                s = o;
    }
    *s = (seen_t){ .ino = st->id.ino, .gen = st->id.gen, .used = ++all->uses };
    memcpy(s->key, key, sizeof s->key);
}
