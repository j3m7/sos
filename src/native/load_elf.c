// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The layout of a native program that is an ELF file (docs/design/program-file.md): see load.h. As in load.c
// every number of the file's may be a lie, so all sums are in 64 bits.

#include "native/load_elf.h"

#include <string.h>

typedef struct {
    uint8_t magic[4], bits, order, version, abi, abi_version, zero[7];
    uint16_t type, machine;
    uint32_t version2, entry, segments_at, sections_at, flags;
    uint16_t size, segment_size, segments, section_size, sections, names;
} elf_t;
_Static_assert(sizeof(elf_t) == 52, "ELF's header");

typedef struct {
    uint32_t type, from, at, physical, file, memory, flags, align;
} segment_t;
_Static_assert(sizeof(segment_t) == 32, "a program header");
_Static_assert(LOAD_HEAD == sizeof(elf_t) + ELF_SEGMENTS * sizeof(segment_t), "what is read of the file at first");

typedef struct {
    uint32_t name_len, len, type;
    char name[4];
    uint32_t calls, heap, finds;
} note_t;
_Static_assert(sizeof(note_t) == ELF_NOTE, "our note");

enum { LOAD = 1, DYNAMIC = 2, INTERPRETER = 3, NOTE = 4, THREAD = 7, STACK = 0x6474e551 };
enum { RUN = 1, WRITE = 2 };
#define SHARED_KIND 3u                  // ET_DYN: it can lie anywhere
#define ARM         40u
#define EABI        0xff000000u
#define EABI5       0x05000000u
#define ALIGN_MOST  4096u
#define FDPIC       65u                 // the OS/ABI of files in two parts: code and constants, and what is written

#define DAMAGED "the program file is damaged"
#define NOT_OURS "the program isn't built for SOS"

static uint64_t up(uint64_t v, uint32_t step) {
    return (v + step - 1) & ~(uint64_t)(step - 1);
}

static segment_t segment(const uint8_t *head, unsigned i) {
    segment_t s;
    memcpy(&s, head + sizeof(elf_t) + i * sizeof s, sizeof s);
    return s;
}

bool elf_is(const uint8_t *head) { return !memcmp(head, "\177ELF", 4); }

// The header's own numbers. NULL, or why not.
static const char *header(elf_t *h, const uint8_t *head, uint64_t file) {
    memcpy(h, head, sizeof *h);
    if (file > UINT32_MAX)
        return "the program file is too large";
    if (h->bits != 1 || h->order != 1 || h->machine != ARM || (h->flags & EABI) != EABI5)
        return "not a program for this board";
    if ((h->abi && h->abi != FDPIC) || h->abi_version)
        return NOT_OURS;
    if (h->type != SHARED_KIND)
        return "the program can't be moved: link it with -pie";
    if (h->version != 1 || h->version2 != 1 || h->segments_at != sizeof *h || h->segment_size != sizeof(segment_t) ||
        !h->segments || h->segments > ELF_SEGMENTS || sizeof *h + (uint64_t)h->segments * sizeof(segment_t) > file)
        return DAMAGED;
    return NULL;
}

uint32_t elf_note_at(const uint8_t *head, uint64_t file, const char **why) {
    elf_t h;
    *why = header(&h, head, file);
    for (unsigned i = 0; !*why && i < h.segments; i++) {
        segment_t s = segment(head, i);
        if (s.type == NOTE && s.file == ELF_NOTE) {
            if ((uint64_t)s.from + s.file > file)
                *why = DAMAGED;
            else if (s.from)            // (0 is the header, and says "none")
                return s.from;
        }
    }
    if (!*why)
        *why = NOT_OURS;
    return 0;
}

static const char *note(note_t *n, const uint8_t *more) {
    memcpy(n, more, sizeof *n);
    if (n->name_len != 4 || n->len != 12 || n->type != 1 || memcmp(n->name, "SOS", 4))
        return NOT_OURS;
    if (n->calls != ELF_CALLS || n->finds)
        return "the program is built for another version of SOS";
    return NULL;
}

// What the segments say together. `text` and `data` are where the parts end and begin.
typedef struct {
    uint32_t text, data, data_file, data_end;       // addresses from 0; the data's bytes in the file end at data_file
    uint32_t dynamic, dynamic_len;
    uint32_t stack, align;
    unsigned pieces;
    load_piece_t piece[LOAD_PIECES];                // `to` from 0 as well
} parts_t;

static const char *parts(parts_t *p, const elf_t *h, const uint8_t *head, uint64_t file) {
    memset(p, 0, sizeof *p);
    p->align = CORE1_REGION_STEP;
    p->stack = LOAD_STACK;
    uint64_t end = 0;
    bool entry = false, written = false;
    for (unsigned i = 0; i < h->segments; i++) {
        segment_t s = segment(head, i);
        if (s.type == INTERPRETER)
            return "the program needs a library that isn't in it";
        if (s.type == THREAD)
            return "the program has thread-local data";
        if (s.type == STACK && s.memory)
            p->stack = s.memory;
        if (s.type == DYNAMIC) {
            p->dynamic = s.at;
            p->dynamic_len = s.file;
        }
        if (s.type != LOAD || !s.memory)
            continue;
        if ((s.flags & (RUN | WRITE)) == (RUN | WRITE))
            return "the program has code that can be written";
        if (s.align > ALIGN_MOST)
            return "the program asks for an alignment over 4096: link it with -z max-page-size=32";
        if (s.align & (s.align - 1) || s.file > s.memory || (uint64_t)s.from + s.file > file || s.at < end ||
            p->pieces == LOAD_PIECES || (!p->pieces && s.at >= CORE1_REGION_STEP))
            return DAMAGED;
        if (s.align > p->align)
            p->align = s.align;
        bool writes = s.flags & WRITE;
        if ((written && !writes) || (!writes && s.file != s.memory))
            return DAMAGED;             // data comes last, and code has no part that isn't in the file
        end = (uint64_t)s.at + s.memory;
        if (end > UINT32_MAX)
            return DAMAGED;
        if (writes && !written)
            p->data = s.at;
        if (writes) {
            p->data_file = s.at + s.file;
            p->data_end = (uint32_t)end;
        } else {
            p->text = (uint32_t)end;
        }
        written = writes;
        entry = entry || ((s.flags & RUN) && (h->entry & 1) && h->entry > s.at && h->entry - s.at < s.file);
        p->piece[p->pieces++] = (load_piece_t){ s.from, s.file, s.at };
    }
    if (!p->text || !entry)
        return DAMAGED;
    if (!written)                       // no data at all: its region starts after the code
        p->data = p->data_file = p->data_end = (uint32_t)up(p->text, CORE1_REGION_STEP);
    if (h->abi != FDPIC && (p->data & ~(CORE1_REGION_STEP - 1)) < p->text)
        return "the program's data is too close to its code: link it with -z max-page-size=32";
    // The dynamic section, which the fix-up reads, is whole in one piece of the file.
    bool in_one = !p->dynamic_len;
    for (unsigned i = 0; i < p->pieces; i++)
        in_one = in_one || (p->dynamic >= p->piece[i].to && p->dynamic - p->piece[i].to <= p->piece[i].len &&
                            p->dynamic_len <= p->piece[i].len - (p->dynamic - p->piece[i].to));
    if (p->dynamic % 4 || p->dynamic_len % 8 || !in_one)
        return DAMAGED;
    if (h->abi == FDPIC && (!p->dynamic_len || p->dynamic >= p->text))
        return LOAD_NOT_OUR_TWO;        // it says where r9 is, and copies of a program can share it
    if (p->stack < LOAD_STACK_MIN)
        p->stack = LOAD_STACK_MIN;
    return NULL;
}

static uint32_t region_of(uint32_t at) { return at & ~(CORE1_REGION_STEP - 1); }

uint32_t elf_wish(const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t args, uint32_t most) {
    elf_t h;
    note_t n;
    parts_t p;
    if (header(&h, head, file) || note(&n, more) || parts(&p, &h, head, file) || !n.heap)
        return 0;
    // elf_layout()'s parts, and what the alignment can cost.
    uint64_t program = p.data_end;
    if (h.abi == FDPIC)
        program = up(p.text, CORE1_REGION_STEP) + LOAD_APART + p.align + (p.data_end - region_of(p.data));
    uint64_t all = p.align + program + n.heap + p.stack + args + 64;
    all = up(all, 4096);
    return all < most ? (uint32_t)all : most;
}

uint32_t elf_code(const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t *align) {
    elf_t h;
    note_t n;
    parts_t p;
    if (header(&h, head, file) || h.abi != FDPIC || note(&n, more) || parts(&p, &h, head, file) ||
        up(p.text, CORE1_REGION_STEP) > UINT32_MAX)
        return 0;
    *align = p.align;
    return (uint32_t)up(p.text, CORE1_REGION_STEP);
}

const char *elf_layout(load_t *l, const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t code, core1_span_t arena,
                       uint32_t args) {
    elf_t h;
    note_t n;
    parts_t p;
    const char *why = header(&h, head, file);
    if (!why)
        why = note(&n, more);
    if (!why)
        why = parts(&p, &h, head, file);
    if (why)
        return why;

    if (code && (h.abi != FDPIC || code % p.align || code + up(p.text, CORE1_REGION_STEP) > UINT32_MAX))
        return DAMAGED;                 // never: load_code() said what it needs

    // The arena: the program as it was linked, heap, stack, arguments. One in two parts: its second begins right behind
    // the first, whatever distance the file has, and as far into an alignment as there.
    uint64_t base = up(arena.start, p.align);
    uint32_t data_base = (uint32_t)base;
    uint64_t data_region = base + region_of(p.data);
    if (code) {
        base = code;
        data_base = (uint32_t)up((uint32_t)(arena.start - region_of(p.data)), p.align);
        data_region = (uint64_t)arena.start + (uint32_t)(data_base + region_of(p.data) - arena.start);
    } else if (h.abi == FDPIC) {
        uint64_t behind = base + p.text + LOAD_APART;
        data_base = (uint32_t)up(behind - region_of(p.data), p.align);
        data_region = behind + (uint32_t)(data_base + region_of(p.data) - (uint32_t)behind);    // less than an alignment more
    }
    uint64_t heap = up(data_region + (p.data_end - region_of(p.data)), 8);
    uint64_t top = ((uint64_t)arena.end - (args < arena.end ? args : arena.end)) & ~7ull;
    uint64_t stack = up(p.stack, 8);
    if (top < stack || heap > top - stack)
        return "the program needs more memory";

    for (unsigned i = 0; i < p.pieces; i++) {
        l->piece[i] = p.piece[i];
        l->piece[i].to += p.piece[i].to < p.data ? (uint32_t)base : data_base;
    }
    l->mem.code = code ? (core1_span_t){ code, code + (uint32_t)up(p.text, CORE1_REGION_STEP) }
                       : (core1_span_t){ arena.start, (uint32_t)data_region };
    l->mem.data = (core1_span_t){ code ? arena.start : (uint32_t)data_region, arena.end };
    l->entry = (uint32_t)base + h.entry;
    l->heap = (uint32_t)heap;
    l->stack_low = (uint32_t)(top - stack);
    l->stack_top = (uint32_t)top;
    l->elf = (load_elf_t){ .base = (uint32_t)base, .data_base = data_base, .two = h.abi == FDPIC, .dynamic = p.dynamic, .dynamic_len = p.dynamic_len, .text = p.text,
                           .data = p.data, .data_file = p.data_file, .data_end = p.data_end };
    return NULL;
}
