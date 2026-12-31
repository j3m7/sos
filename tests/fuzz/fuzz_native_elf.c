// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's file that says it is ELF, any bytes behind that (src/native/load_elf.c, load_fix.c). What
// load_layout() takes must have every piece in the file and in its region, none over another; then the file is loaded and
// its addresses put in, in memory of exactly the program's size. Aborts, or the sanitizers do, if not.

#include <stdlib.h>
#include <string.h>

#include "native/load.h"

#include "fuzz.h"

#define BASE 0x11200020u                // on a grain, and on nothing larger
#define ROUTINE 600u
#define ARGS 512u

static void must(bool holds) {
    if (!holds)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const char *why;
    uint8_t head[LOAD_HEAD] = { 0 }, more[LOAD_MORE] = { 0 };
    memcpy(head, data, size < sizeof head ? size : sizeof head);
    memcpy(head, "\177ELF", 4);
    // The arena's size from a byte of the header that nothing looks at: 0, the linkers', for plenty.
    uint32_t bytes = head[15] ? head[15] * 1024u : 256 * 1024u;
    uint32_t len, at = load_more_at(head, size, &len, &why);
    must(!at == (why != NULL));
    if (!at)
        return 0;
    must(len <= LOAD_MORE && (uint64_t)at + len <= size);
    memcpy(more, data + at, len);

    load_t l;
    core1_span_t arena = { BASE, BASE + bytes };
    uint32_t wish = load_wish(head, more, size, ROUTINE, ARGS, 8u << 20);
    must(wish <= 8u << 20);
    if (wish && wish < 8u << 20)        // what it asks for is enough
        must(!load_layout(&l, head, more, size, (core1_span_t){ BASE, BASE + wish }, ROUTINE, ARGS));
    if (load_layout(&l, head, more, size, arena, ROUTINE, ARGS))
        return 0;

    must(l.mem.code.start == BASE && l.mem.code.end == l.mem.data.start && l.mem.data.end == arena.end);
    must(l.mem.code.end % 32 == 0 && l.mem.code.end <= arena.end);
    must(l.routine_at == BASE && l.elf.base >= BASE + ROUTINE && l.elf.base % 32 == 0);
    uint32_t end = l.elf.base;
    bool runs = false;
    for (int i = 0; i < LOAD_PIECES; i++) {
        const load_piece_t *p = &l.piece[i];
        must((uint64_t)p->from + p->len <= size);
        if (!p->len)
            continue;
        must(p->to >= end && p->len <= arena.end - p->to);
        end = p->to + p->len;
        must(end <= l.mem.code.end || p->to >= l.mem.data.start);      // in one region
        runs = runs || (l.entry > p->to && l.entry < end && end <= l.mem.code.end);
    }
    must(runs && (l.entry & 1));
    must(l.heap % 8 == 0 && l.heap >= end && l.heap >= l.elf.base + l.elf.data_end && l.heap <= l.stack_low);
    must(l.stack_low < l.stack_top && l.stack_top % 8 == 0 && l.stack_top <= arena.end - ARGS);

    // load_fix() may write to the data only.
    uint32_t n = l.elf.data_end, code = l.mem.code.end - l.elf.base;
    if (code > n)
        code = n;
    uint8_t *m = calloc(1, n), *was = malloc(code + 1);
    must(m && was);
    for (int i = 0; i < LOAD_PIECES; i++)
        if (l.piece[i].len)
            memcpy(m + (l.piece[i].to - l.elf.base), data + l.piece[i].from, l.piece[i].len);
    memcpy(was, m, code);
    load_fix_t f = load_fixes(&l, m - (l.elf.base - BASE));
    int rc = load_fix(&f);
    must(rc == 0 || rc == 1);
    must(!memcmp(was, m, code));
    free(was);
    free(m);
    return 0;
}
