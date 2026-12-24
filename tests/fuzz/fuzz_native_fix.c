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

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    load_fix_t f = { .text_at = 0x10000000, .constants_at = 0x10100000, .data_at = 0x10200000 };
    f.entries = fuzz_byte(&data, &size) % 16;
    f.locals = fuzz_byte(&data, &size) % 16;
    f.datas = fuzz_byte(&data, &size) % 16;
    f.text = fuzz_byte(&data, &size);
    f.constants = fuzz_byte(&data, &size) % 16 * 4;
    f.data_len = f.constants + fuzz_byte(&data, &size) % 16 * 4;
    f.region = f.data_len + fuzz_byte(&data, &size);
    uint32_t n = (f.data_len - f.constants) / 4, r = 2 * (f.locals + f.datas);
    f.relocs = words(r, &data, &size);
    f.table = words(2 * f.entries, &data, &size);
    f.data = calloc(n ? n : 1, 4);
    if (!f.data)
        abort();
    int rc = load_fix(&f);
    if (rc != 0 && rc != 1)
        abort();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v = f.data[i];
        if (v && !(v >= f.text_at && v < f.text_at + f.text) &&
            !(v >= f.constants_at && v < f.constants_at + f.constants) &&
            !(v >= f.data_at && v <= f.data_at + f.region - f.constants))
            abort();
    }
    for (uint32_t i = 0; !rc && i < r; i++)
        if (f.relocs[i])
            abort();
    free(f.relocs);
    free(f.table);
    free(f.data);
    return 0;
}
