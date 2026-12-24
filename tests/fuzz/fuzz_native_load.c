// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's file, any bytes (src/native/load.c, load_fix.c). What load_layout() takes must have
// every piece in the file and in its region, none over another; then the file is loaded and its
// addresses put in, in memory of exactly the arena's size. Aborts, or the sanitizers do, if not.

#include <stdlib.h>
#include <string.h>

#include "native/load.h"

#include "fuzz.h"

#define BASE 0x11200000u
#define ROUTINE 512u

static void must(bool holds) {
    if (!holds)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const char *why;
    uint8_t head[LOAD_HEAD] = { 0 };
    memcpy(head, data, size < sizeof head ? size : sizeof head);
    // The arena's size from the minor version, which nothing looks at: 0, the compiler's, for plenty.
    uint32_t bytes = head[34] ? head[34] * 1024u : 256 * 1024u;
    uint32_t arch_at = load_arch_at(head, size, &why);
    must(!arch_at == (why != NULL));
    if (!arch_at)
        return 0;
    must(arch_at >= LOAD_HEAD && (uint64_t)arch_at + LOAD_ARCH <= size);
    load_t l;
    core1_span_t arena = { BASE, BASE + bytes };
    if (load_layout(&l, head, data + arch_at, size, arena, ROUTINE, 512))
        return 0;

    must(l.mem.code.start == BASE && l.mem.code.end == l.mem.data.start && l.mem.data.end == arena.end);
    must(l.mem.code.end % 32 == 0 && l.mem.code.end <= arena.end);
    core1_span_t before = { BASE, BASE };
    for (int i = 0; i < LOAD_PIECES; i++) {
        const load_piece_t *p = &l.piece[i];
        must((uint64_t)p->from + p->len <= size);
        if (!p->len)
            continue;
        core1_span_t in = i <= LOAD_CONSTANTS ? l.mem.code : l.mem.data;
        must(p->to >= in.start && p->to <= in.end && p->len <= in.end - p->to && p->to >= before.end);
        before = (core1_span_t){ p->to, p->to + p->len };
    }
    must(l.routine_at >= l.constants_at + l.constants && l.routine_at + ROUTINE <= l.mem.code.end);
    must((l.entry & 1) && l.entry > BASE && l.entry < BASE + l.text);
    must(l.table_at % 4 == 0 && l.heap >= l.table_at + l.piece[LOAD_TABLE].len);
    must(l.heap + l.piece[LOAD_RELOCS].len <= l.stack_low && l.stack_low < l.stack_top && l.stack_top <= arena.end);

    // The data region alone, so that a write before it is seen; the code region can't be written.
    uint32_t len = l.mem.data.end - l.mem.data.start;
    uint8_t *m = calloc(1, len);
    must(m != NULL);
    for (int i = LOAD_DATA; i < LOAD_PIECES; i++)
        if (l.piece[i].len)
            memcpy(m + (l.piece[i].to - l.mem.data.start), data + l.piece[i].from, l.piece[i].len);
    load_fix_t f = {
        .table = (uint32_t *)(void *)(m + (l.table_at - l.mem.data.start)),
        .data = (uint32_t *)(void *)(m + (l.data_at - l.mem.data.start)),
        .relocs = (uint32_t *)(void *)(m + (l.heap - l.mem.data.start)),
        .entries = l.piece[LOAD_TABLE].len / 8, .locals = l.fix_locals, .datas = l.fix_datas,
        .text = l.text, .constants = l.constants, .data_len = l.data_len, .region = l.region,
        .text_at = BASE, .constants_at = l.constants_at, .data_at = l.data_at,
    };
    if (!load_fix(&f))
        for (uint32_t i = 0; i < l.piece[LOAD_RELOCS].len; i++)
            must(!m[l.heap - l.mem.data.start + i]);
    free(m);
    return 0;
}
