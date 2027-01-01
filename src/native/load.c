// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The layout of a native program: see load.h. This is YAFF's; ELF's is in load_elf.c. Every number of the file's may be a lie, so all sums are
// in 64 bits, where none of them can wrap: each term is 32 bits, and there are few.

#include "native/load.h"

#include <string.h>

#include "native/load_elf.h"

#define LOAD_ARCH 12u                   // of the architecture section, the bytes that count

// The compiler's YaffHeader, 144 bytes without gaps, little-endian as we are.
typedef struct __attribute__((packed)) {
    uint8_t magic[4];
    uint8_t type;
    uint16_t arch;
    uint8_t version;
    uint32_t code, init, data, bss, entry;
    uint16_t libraries;
    uint8_t align, separate;
    uint16_t major, minor;
    uint32_t symbol_relocs, local_relocs, data_relocs, copy_relocs;
    uint32_t exports, imports;          // one more than there are
    uint32_t got, got_plt, plt;
    uint32_t arch_at, libraries_at, relocs_at, imports_at, exports_at, text_at;
    uint32_t import_lookup_at, export_lookup_at, import_hash_at, export_hash_at;
    uint32_t stack, heap;               // 0xFFFFFFFF: no wish
    uint32_t constants;                 // of data's first bytes, those that are never written
    uint32_t data_align, data_phase;    // of what follows them
    uint32_t memory, debug_at, debug;
} yaff_t;
_Static_assert(sizeof(yaff_t) == LOAD_HEAD_YAFF, "the header of version 6");

typedef struct __attribute__((packed)) {
    uint16_t size;
    uint8_t arch, fpu, float_abi, flags;
    uint8_t zero[2];
    uint32_t needs;
} yaff_arch_t;
_Static_assert(sizeof(yaff_arch_t) == LOAD_ARCH, "the architecture section");

#define PROGRAM     1
#define ARMV8M      4
#define EXACT_THUMB 1                   // code addresses come with their Thumb bit
#define NEEDS_FLOAT 1u                  // the only hardware that is open to a program

#define DAMAGED "the program file is damaged"

static uint64_t up(uint64_t v, uint32_t step) {
    return (v + step - 1) & ~(uint64_t)(step - 1);
}

static uint32_t arch_at(const uint8_t *head, uint64_t file, const char **why) {
    yaff_t h;
    memcpy(&h, head, sizeof h);
    *why = NULL;
    if (file < LOAD_HEAD_YAFF || memcmp(h.magic, "YAFF", 4))
        *why = "not a program file";
    else if (file > UINT32_MAX)
        *why = "the program file is too large";
    else if (h.version != 6)
        *why = "the program file is of another version";
    else if (h.type != PROGRAM || h.arch != ARMV8M || h.separate != 1)
        *why = "not a program for this board";
    else if (h.libraries || h.imports != 1 || h.copy_relocs)
        *why = "the program needs a library that isn't in it";
    else if (h.exports != 1 || h.symbol_relocs)
        *why = "the program file has names in it: compile with -fvisibility=hidden";
    else if (h.init || h.got_plt || h.align != 4 || h.arch_at < LOAD_HEAD_YAFF ||
             (uint64_t)h.arch_at + LOAD_ARCH > file)
        *why = DAMAGED;
    return *why ? 0 : h.arch_at;
}

uint32_t load_more_at(const uint8_t head[LOAD_HEAD], uint64_t file, uint32_t *len, const char **why) {
    bool elf = file >= LOAD_HEAD_YAFF && elf_is(head);
    *len = elf ? ELF_NOTE : LOAD_ARCH;
    return elf ? elf_note_at(head, file, why) : arch_at(head, file, why);
}

uint32_t load_wish(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE], uint64_t file, uint32_t args,
                   uint32_t most) {
    if (elf_is(head))
        return elf_wish(head, more, file, args, most);
    yaff_t h;
    memcpy(&h, head, sizeof h);
    if (memcmp(h.magic, "YAFF", 4) || h.version != 6 || h.heap == UINT32_MAX)
        return 0;
    // load_layout()'s parts, each rounded up by the most its alignment can take. Its relocations lie where
    // the heap will be.
    uint64_t relocs = ((uint64_t)h.local_relocs + h.data_relocs) * 8;
    uint64_t stack = h.stack == UINT32_MAX ? LOAD_STACK : h.stack;
    uint64_t n = (uint64_t)h.code + h.plt + h.data + h.bss + h.got + args +
                 (h.heap > relocs ? h.heap : relocs) + (stack < LOAD_STACK_MIN ? LOAD_STACK_MIN : stack) +
                 h.data_align + 2 * CORE1_REGION_STEP + 64;
    n = up(n, 4096);
    return n < most ? (uint32_t)n : most;
}

const char *load_layout(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE],
                        uint64_t file, core1_span_t arena, uint32_t args) {
    memset(l, 0, sizeof *l);
    const char *why;
    if (arena.start % CORE1_REGION_STEP || arena.end % CORE1_REGION_STEP)
        return "the program's memory isn't aligned";
    if (elf_is(head))
        return elf_layout(l, head, more, file, 0, arena, args);
    if (!arch_at(head, file, &why))
        return why;
    yaff_t h;
    yaff_arch_t a;
    memcpy(&h, head, sizeof h);
    memcpy(&a, more, sizeof a);
    if (a.size < LOAD_ARCH || a.arch != ARMV8M || !(a.flags & EXACT_THUMB))
        return DAMAGED;
    if (a.needs & ~NEEDS_FLOAT)
        return "the program needs hardware it can't have";

    // The file: header, tables, then code, PLT, constants and data, table of addresses; debug data after
    // that is never read.
    uint64_t text = (uint64_t)h.code + h.plt;
    uint64_t data_from = h.text_at + text, table_from = data_from + h.data;
    uint64_t relocs = ((uint64_t)h.local_relocs + h.data_relocs) * 8;
    uint64_t end = h.debug_at ? h.debug_at : file;
    if (end > file || h.relocs_at < LOAD_HEAD_YAFF || h.relocs_at + relocs > h.text_at ||
        table_from + h.got > end || h.got % 8 || h.constants > h.data ||
        !(h.entry & 1) || h.entry >= h.code)
        return DAMAGED;
    if ((h.data_align & (h.data_align - 1)) || h.data_align > 4096 || h.data_phase >= h.data_align)
        return DAMAGED;
    uint64_t stack = h.stack == UINT32_MAX ? LOAD_STACK : h.stack;
    if (stack < LOAD_STACK_MIN)
        stack = LOAD_STACK_MIN;

    // The arena: code; then data, .bss, table, heap, stack, arguments. The constants stay
    // with the data, though they are never written: the format can't tell the address after the last
    // constant (a loop's end) from that of the first datum, so the two must stay neighbours.
    uint64_t data_region = up(arena.start + text, CORE1_REGION_STEP);
    // The first address whose data after the constants gets the alignment it was linked with.
    uint64_t data_at = data_region + ((h.data_phase - h.constants - data_region) & (h.data_align - 1));
    uint64_t table_at = data_at + h.data + h.bss;
    uint64_t heap = up(table_at + h.got, 8);
    uint64_t top = ((uint64_t)arena.end - (args < arena.end ? args : arena.end)) & ~7ull;
    stack = up(stack, 8);
    if (data_at % 4 || table_at % 4)
        return DAMAGED;                 // words that aren't on words
    if (top < stack || heap + relocs > top - stack)
        return "the program needs more memory";

    l->piece[LOAD_TEXT] = (load_piece_t){ h.text_at, (uint32_t)text, arena.start };
    l->piece[LOAD_DATA] = (load_piece_t){ (uint32_t)data_from, h.data, (uint32_t)data_at };
    l->piece[LOAD_TABLE] = (load_piece_t){ (uint32_t)table_from, h.got, (uint32_t)table_at };
    l->piece[LOAD_RELOCS] = (load_piece_t){ h.relocs_at, (uint32_t)relocs, (uint32_t)heap };
    l->mem.code = (core1_span_t){ arena.start, (uint32_t)data_region };
    l->mem.data = (core1_span_t){ (uint32_t)data_region, arena.end };
    l->entry = arena.start + h.entry;
    l->table_at = (uint32_t)table_at;
    l->heap = (uint32_t)heap;
    l->stack_low = (uint32_t)(top - stack);
    l->stack_top = (uint32_t)top;
    l->locals = h.local_relocs;
    l->datas = h.data_relocs;
    l->region = h.data + h.bss;         // it fits in the arena, so it fits in 32 bits
    return NULL;
}

bool load_private(const uint8_t more[LOAD_MORE]) { return elf_private(more); }

uint32_t load_code(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE], uint64_t file, uint32_t *align) {
    return elf_is(head) ? elf_code(head, more, file, align) : 0;
}

const char *load_layout_apart(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE],
                              uint64_t file, uint32_t code, core1_span_t arena, uint32_t args) {
    memset(l, 0, sizeof *l);
    if (arena.start % CORE1_REGION_STEP || arena.end % CORE1_REGION_STEP || !code || !elf_is(head))
        return "the program's memory isn't aligned";
    l->apart = true;
    return elf_layout(l, head, more, file, code, arena, args);
}

load_fix_t load_fixes_apart(const load_t *l, uint8_t *code, uint8_t *arena) {
    return (load_fix_t){ .image = code + (l->elf.base - l->mem.code.start), .elf = l->elf,
                         .data = arena + (l->elf.data_base + l->elf.data - l->mem.data.start) };
}

load_fix_t load_fixes(const load_t *l, uint8_t *arena) {
    uint32_t start = l->mem.code.start;
    if (l->elf.base)
        return load_fixes_apart(l, arena, arena + (l->mem.data.start - start));
    return (load_fix_t){
        .r9 = l->table_at,
        .table = (uint32_t *)(void *)(arena + (l->table_at - start)),
        .data = arena + (l->piece[LOAD_DATA].to - start),
        .relocs = (uint32_t *)(void *)(arena + (l->heap - start)),
        .entries = l->piece[LOAD_TABLE].len / 8,
        .locals = l->locals,
        .datas = l->datas,
        .text = l->piece[LOAD_TEXT].len,
        .data_len = l->piece[LOAD_DATA].len,
        .region = l->region,
        .text_at = start,
        .data_at = l->piece[LOAD_DATA].to,
    };
}
