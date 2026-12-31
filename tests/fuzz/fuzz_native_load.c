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
    uint32_t len, arch_at = load_more_at(head, size, &len, &why);
    must(!arch_at == (why != NULL));
    if (!arch_at)
        return 0;
    if (head[0] != 'Y')                 // ELF: fuzz_native_elf.c
        return 0;
    must(arch_at >= LOAD_HEAD_YAFF && (uint64_t)arch_at + len <= size && len <= LOAD_MORE);
    uint8_t more[LOAD_MORE] = { 0 };
    memcpy(more, data + arch_at, len);
    load_t l;
    core1_span_t arena = { BASE, BASE + bytes };
    if (load_layout(&l, head, more, size, arena, ROUTINE, 512))
        return 0;

    must(l.mem.code.start == BASE && l.mem.code.end == l.mem.data.start && l.mem.data.end == arena.end);
    must(l.mem.code.end % 32 == 0 && l.mem.code.end <= arena.end);
    core1_span_t before = { BASE, BASE };
    for (int i = 0; i < LOAD_PIECES; i++) {
        const load_piece_t *p = &l.piece[i];
        must((uint64_t)p->from + p->len <= size);
        if (!p->len)
            continue;
        core1_span_t in = i == LOAD_TEXT ? l.mem.code : l.mem.data;
        must(p->to >= in.start && p->to <= in.end && p->len <= in.end - p->to && p->to >= before.end);
        before = (core1_span_t){ p->to, p->to + p->len };
    }
    must(l.routine_at >= BASE + l.piece[LOAD_TEXT].len && l.routine_at + ROUTINE <= l.mem.code.end);
    must((l.entry & 1) && l.entry > BASE && l.entry < BASE + l.piece[LOAD_TEXT].len);
    must(l.table_at % 4 == 0 && l.heap >= l.table_at + l.piece[LOAD_TABLE].len);
    must(l.heap + l.piece[LOAD_RELOCS].len <= l.stack_low);
    must(l.stack_low < l.stack_top && l.stack_top <= arena.end);

    // load_fix() may write to the data only, and not after the relocations.
    uint32_t code = l.mem.code.end - BASE, used = l.heap + l.piece[LOAD_RELOCS].len - BASE;
    uint8_t *m = calloc(1, used), *was = calloc(1, code);
    must(m && was);
    for (int i = 0; i < LOAD_PIECES; i++)
        if (l.piece[i].len)
            memcpy(m + (l.piece[i].to - BASE), data + l.piece[i].from, l.piece[i].len);
    memcpy(was, m, code);
    load_fix_t f = load_fixes(&l, m);
    if (!load_fix(&f))
        for (uint32_t i = 0; i < l.piece[LOAD_RELOCS].len; i++)
            must(!m[l.heap - BASE + i]);
    must(!memcmp(was, m, code));
    free(was);
    free(m);
    return 0;
}
