// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A program's file and those of two shared libraries, any bytes (src/native/load_elf.c, link_fix.c): laid out as the loader does it,
// loaded, and the names found and addresses put in, in memory of exactly these sizes. No code may change, what is reported must be as
// load_lib.h says, and what the sanitizers see must be nothing. The input: three lengths of two bytes, and the files.

#include <sanitizer/asan_interface.h>
#include <stdlib.h>
#include <string.h>

#include "native/load_lib.h"

#include "fuzz.h"

#define BASE 0x11200020u
#define ROOM (192 * 1024u)
#define ARGS 512u
#define MODULES 3u

static void must(bool holds) {
    if (!holds)
        abort();
}

typedef struct {
    const uint8_t *file;
    size_t size;
    uint8_t head[LOAD_HEAD], more[LOAD_LIB_MORE];
    load_t at;
} module_t;

static uint32_t up(uint32_t v, uint32_t to) { return (v + to - 1) / to * to; }

// The same sums as src/native/run_host.c: what it reads is in the file, and what it takes for a name is one.
static bool heads(module_t *m, bool lib) {
    const char *why;
    memset(m->head, 0, sizeof m->head);
    memcpy(m->head, m->file, m->size < LOAD_HEAD ? m->size : LOAD_HEAD);
    memcpy(m->head, "\177ELF", 4);
    uint32_t len = LOAD_LIB_MORE, from = lib ? load_lib_more_at(m->head, m->size, &why) : load_more_at(m->head, m->size, &len, &why);
    if (!from)
        return false;
    must(len <= LOAD_LIB_MORE && (uint64_t)from + len <= m->size);
    memcpy(m->more, m->file + from, len);
    from = load_dynamic_at(m->head, m->size, lib, &len, &why);
    if (!from)
        return why == NULL;
    must(len <= LOAD_DYNAMIC && (uint64_t)from + len <= m->size);
    load_names_t n = { 0 };
    uint8_t *dynamic = malloc(len + 1);
    must(dynamic);
    memcpy(dynamic, m->file + from, len);
    why = load_names(&n, m->head, m->size, lib, dynamic, len);
    free(dynamic);
    if (why)
        return false;
    must(n.needs <= LOAD_LIBS && n.own < m->size);
    for (unsigned i = 0; i < n.needs; i++)
        must(n.need[i] < m->size);
    if (lib) {
        uint32_t at = 0, bytes = load_lib_image(m->head, m->size, &at);
        must((uint64_t)at + bytes <= m->size);
    }
    return true;
}

// Every piece in the file, and in the code or what is free.
static void pieces(const module_t *m, uint32_t from, uint32_t to) {
    for (int i = 0; i < LOAD_PIECES; i++) {
        const load_piece_t *p = &m->at.piece[i];
        if (!p->len)
            continue;
        must((uint64_t)p->from + p->len <= m->size);
        must((p->to >= m->at.mem.code.start && p->to < m->at.mem.code.end && p->len <= m->at.mem.code.end - p->to)
             || (p->to >= from && p->to < to && p->len <= to - p->to));
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static module_t m[MODULES];
    if (size < 2 * MODULES)
        return 0;
    const uint8_t *from = data + 2 * MODULES;
    size -= 2 * MODULES;
    for (unsigned i = 0; i < MODULES; i++) {
        size_t n = data[2 * i] | (size_t)data[2 * i + 1] << 8;
        m[i] = (module_t){ .file = from, .size = n < size ? n : size };
        from += m[i].size;
        size -= m[i].size;
        if (!heads(&m[i], i > 0))
            return 0;
    }
    // The code of each, then the arena; a piece between them that nobody may touch.
    uint32_t align, code[MODULES], at = BASE;
    for (unsigned i = 0; i < MODULES; i++) {
        code[i] = i ? load_lib_code(m[i].head, m[i].more, m[i].size, &align) : load_code(m[i].head, m[i].more, m[i].size, &align);
        if (!code[i] || code[i] > ROOM || align > 4096)
            return 0;
        at = up(at, align);
        m[i].at.mem.code.start = at;
        at = up(at + code[i], 32) + 64;
    }
    core1_span_t arena = { at, at + ROOM };
    load_t *l = &m[0].at;
    if (load_layout_apart(l, m[0].head, m[0].more, m[0].size, l->mem.code.start, arena, ARGS))
        return 0;
    load_libs_t libs = { .n = MODULES - 1, .uses = { { 1, 2 }, { 2 }, { 1 } } };
    pieces(&m[0], arena.start, l->heap);
    for (unsigned i = 1; i < MODULES; i++) {
        uint32_t free_at = l->heap;
        if (load_lib_layout(&m[i].at, m[i].head, m[i].more, m[i].size, m[i].at.mem.code.start, (core1_span_t){ free_at, l->stack_low }))
            return 0;
        must(m[i].at.heap >= free_at && m[i].at.heap <= l->stack_low && m[i].at.heap % 8 == 0);
        must(m[i].at.heap - free_at <= load_lib_data(m[i].head, m[i].more, m[i].size));      // what the arena was made larger by
        pieces(&m[i], free_at, m[i].at.heap);
        l->heap = m[i].at.heap;
        libs.elf[i - 1] = m[i].at.elf;
    }
    uint32_t all = l->stack_low - BASE, before = arena.start - BASE;
    uint8_t *host = calloc(1, all), *was = malloc(before);
    must(host && was);
    for (unsigned i = 0; i < MODULES; i++)
        for (int k = 0; k < LOAD_PIECES; k++)
            if (m[i].at.piece[k].len)
                memcpy(host + (m[i].at.piece[k].to - BASE), m[i].file + m[i].at.piece[k].from, m[i].at.piece[k].len);
    memcpy(was, host, before);
    for (unsigned i = 0; i < MODULES; i++)
        ASAN_POISON_MEMORY_REGION(host + (m[i].at.mem.code.end - BASE), 64);

    link_fix_t f;
    link_fixes(&f, l, &libs);
    f.host = host;
    f.host_at = BASE;
    int is = link_fix(&f);
    must(is >= LINK_DONE && is <= LINK_NO_ROOM);
    ASAN_UNPOISON_MEMORY_REGION(host, all);
    must(!memcmp(was, host, before));
    if (is == LINK_MISSING) {
        must(f.at < MODULES);
        const load_elf_t *e = f.at ? &libs.elf[f.at - 1] : &l->elf;
        must(f.name >= e->base && f.name < e->base + e->text);
    }
    if (is == LINK_DONE)
        must(f.heap % 8 == 0 && f.heap >= l->heap && f.heap <= l->stack_low);
    free(was);
    free(host);
    return 0;
}
