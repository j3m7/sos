// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// load_fix() (src/native/load_fix.c) with any tables, over memory of exactly the sizes it was told. The
// sanitizers see a step outside; an address it puts in must be the program's.

#include <stdlib.h>
#include <string.h>

#include "native/load.h"

#include "fuzz.h"

static uint32_t *words(uint32_t n, const uint8_t **data, size_t *size) {
    uint32_t *w = malloc(n ? n * sizeof *w : 1);
    if (!w)
        abort();
    for (uint32_t i = 0; i < n; i++) {
        // Small numbers mostly: the ones that are places and offsets.
        uint8_t how = fuzz_byte(data, size);
        w[i] = how < 0xF0 ? how : (uint32_t)fuzz_byte(data, size) << (how - 0xF0) * 2;
    }
    return w;
}

static void ours(const load_fix_t *f, uint32_t v) {
    if (!(v >= f->text_at && v < f->text_at + f->text) && !(v >= f->data_at && v <= f->data_at + f->region))
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    load_fix_t f = { .text_at = 0x10000000, .data_at = 0x10200000 };
    f.entries = fuzz_byte(&data, &size) % 16;
    f.locals = fuzz_byte(&data, &size) % 16;
    f.datas = fuzz_byte(&data, &size) % 16;
    f.text = fuzz_byte(&data, &size);
    f.data_len = fuzz_byte(&data, &size) % 64;
    f.region = f.data_len + fuzz_byte(&data, &size);
    uint32_t r = 2 * (f.locals + f.datas);
    f.relocs = words(r, &data, &size);
    f.table = words(2 * f.entries, &data, &size);
    f.data = calloc(1, f.data_len ? f.data_len : 1);
    uint32_t *relocs = malloc(r * sizeof *relocs + 1), *table = malloc(2 * f.entries * sizeof *table + 1);
    if (!f.data || !relocs || !table)
        abort();
    memcpy(relocs, f.relocs, r * sizeof *relocs);
    memcpy(table, f.table, 2 * f.entries * sizeof *table);
    int rc = load_fix(&f);
    if (rc != 0 && rc != 1)
        abort();
    for (uint32_t i = 0; i < 2 * f.entries; i++)
        if (f.table[i] != table[i]) {
            if (i < 6 || i % 2)
                abort();
            ours(&f, f.table[i]);
        }
    for (uint32_t i = 0; !rc && i < r; i++)
        if (f.relocs[i])
            abort();
    if (!rc && f.datas) {               // the last one is whole, whatever came before it
        uint32_t v;
        memcpy(&v, f.data + relocs[r - 2], sizeof v);
        ours(&f, v);
    }
    free(relocs);
    free(table);
    free(f.relocs);
    free(f.table);
    free(f.data);
    return 0;
}
