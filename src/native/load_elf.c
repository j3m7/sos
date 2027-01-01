// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The layout of a native program that is an ELF file (docs/design/program-file.md): see load.h. As in load.c
// every number of the file's may be a lie, so all sums are in 64 bits.

#include "native/load_elf.h"
#include "native/load_lib.h"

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
_Static_assert(ELF_NOTE == LOAD_LIB_HASH && ELF_NOTE + 32 == LOAD_LIB_MORE, "a library's: the same, and a hash");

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
    if (file < sizeof *h)
        return "not a program file";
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

static uint32_t note_at(const uint8_t *head, uint64_t file, uint32_t bytes, const char **why) {
    elf_t h;
    *why = header(&h, head, file);
    for (unsigned i = 0; !*why && i < h.segments; i++) {
        segment_t s = segment(head, i);
        if (s.type == NOTE && s.file == bytes) {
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

uint32_t elf_note_at(const uint8_t *head, uint64_t file, const char **why) { return note_at(head, file, ELF_NOTE, why); }

bool elf_private(const uint8_t *more) {
    note_t n;
    memcpy(&n, more, sizeof n);
    return n.finds & SOS_NOTE_PRIVATE;
}

bool elf_runs_lines(const uint8_t *more) {
    note_t n;
    memcpy(&n, more, sizeof n);
    return n.finds & SOS_NOTE_RUNS_LINES;
}

static const char *note(note_t *n, const uint8_t *more, bool lib) {
    memcpy(n, more, sizeof *n);
    if (n->name_len != 4 || n->len != (lib ? 44 : 12) || n->type != 1 || memcmp(n->name, "SOS", 4))
        return NOT_OURS;
    if (n->calls != ELF_CALLS || (n->finds & ~(SOS_NOTE_PRIVATE | (lib ? 0 : SOS_NOTE_RUNS_LINES))))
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

static const char *parts(parts_t *p, const elf_t *h, const uint8_t *head, uint64_t file, bool lib) {
    memset(p, 0, sizeof *p);
    p->align = CORE1_REGION_STEP;
    p->stack = LOAD_STACK;
    uint64_t end = 0;
    bool entry = lib && !h->entry, written = false;      // nobody starts a library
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

uint32_t elf_wish(const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t unsaid, uint32_t args, uint32_t most) {
    elf_t h;
    note_t n;
    parts_t p;
    if (header(&h, head, file) || note(&n, more, false) || parts(&p, &h, head, file, false))
        return 0;
    const uint32_t heap = n.heap ? n.heap : unsaid;
    if (!heap)
        return 0;
    // elf_layout()'s parts, and what the alignment can cost.
    uint64_t program = p.data_end;
    if (h.abi == FDPIC)
        program = up(p.text, CORE1_REGION_STEP) + LOAD_APART + p.align + (p.data_end - region_of(p.data));
    uint64_t all = p.align + program + heap + p.stack + args + 64;
    all = up(all, 4096);
    return all < most ? (uint32_t)all : most;
}

static uint32_t code_of(const uint8_t *head, const uint8_t *more, uint64_t file, bool lib, uint32_t *align) {
    elf_t h;
    note_t n;
    parts_t p;
    if (header(&h, head, file) || h.abi != FDPIC || note(&n, more, lib) || parts(&p, &h, head, file, lib) ||
        up(p.text, CORE1_REGION_STEP) > UINT32_MAX)
        return 0;
    *align = p.align;
    return (uint32_t)up(p.text, CORE1_REGION_STEP);
}

uint32_t elf_code(const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t *align) {
    return code_of(head, more, file, false, align);
}

const char *elf_layout(load_t *l, const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t code, core1_span_t arena,
                       uint32_t args) {
    elf_t h;
    note_t n;
    parts_t p;
    const char *why = header(&h, head, file);
    if (!why)
        why = note(&n, more, false);
    if (!why)
        why = parts(&p, &h, head, file, false);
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

// --- a program's libraries (load_lib.h) ---------------------------------------------------------------------------------

enum { NEEDED = 1, STRINGS = 5, STRING_BYTES = 10, OWN_NAME = 14 };     // of the dynamic section

uint32_t load_lib_more_at(const uint8_t head[LOAD_HEAD], uint64_t file, const char **why) {
    if (elf_is(head))
        return note_at(head, file, LOAD_LIB_MORE, why);
    *why = NOT_OURS;
    return 0;
}

uint32_t load_lib_code(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_LIB_MORE], uint64_t file, uint32_t *align) {
    return elf_is(head) ? code_of(head, more, file, true, align) : 0;
}

uint32_t load_lib_data(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_LIB_MORE], uint64_t file) {
    elf_t h;
    note_t n;
    parts_t p;
    if (!elf_is(head) || header(&h, head, file) || h.abi != FDPIC || note(&n, more, true) || parts(&p, &h, head, file, true))
        return 0;
    uint64_t bytes = (uint64_t)p.align + (p.data_end - region_of(p.data)) + 8;
    return bytes < UINT32_MAX ? (uint32_t)bytes : UINT32_MAX;
}

// The bytes at address `at` of the part that isn't written: where they are in the file. 0: they aren't all there.
static uint32_t in_file(const parts_t *p, uint32_t at, uint32_t bytes) {
    for (unsigned i = 0; i < p->pieces; i++) {
        const load_piece_t *k = &p->piece[i];
        if (k->to < p->text && at >= k->to && at - k->to <= k->len && bytes <= k->len - (at - k->to))
            return k->from + (at - k->to);
    }
    return 0;
}

static const char *heads(elf_t *h, parts_t *p, const uint8_t *head, uint64_t file, bool lib) {
    const char *why = header(h, head, file);
    if (!why && lib && h->abi != FDPIC)
        why = NOT_OURS;
    return why ? why : parts(p, h, head, file, lib);
}

uint32_t load_lib_image(const uint8_t head[LOAD_HEAD], uint64_t file, uint32_t *from) {
    elf_t h;
    parts_t p;
    uint32_t first = UINT32_MAX, end = 0;
    *from = 0;
    if (!elf_is(head) || heads(&h, &p, head, file, true))
        return 0;
    for (unsigned i = 0; i < p.pieces; i++) {
        const load_piece_t *k = &p.piece[i];
        if (k->to < p.data || !k->len)
            continue;
        first = k->from < first ? k->from : first;
        end = k->from + k->len > end ? k->from + k->len : end;
    }
    *from = first < end ? first : 0;
    return first < end ? end - first : 0;
}

uint32_t load_dynamic_at(const uint8_t head[LOAD_HEAD], uint64_t file, bool lib, uint32_t *len, const char **why) {
    elf_t h;
    parts_t p;
    *why = NULL;
    *len = 0;
    if (!elf_is(head) || ((elf_t *)memcpy(&h, head, sizeof h))->abi != FDPIC)
        return 0;                       // in one part: it has no libraries
    *why = heads(&h, &p, head, file, lib);
    uint32_t at = *why ? 0 : in_file(&p, p.dynamic, p.dynamic_len);
    if (!*why && p.dynamic_len > LOAD_DYNAMIC)
        *why = "its table of libraries is too long";
    if (!*why && !at)
        *why = DAMAGED;
    if (*why)
        return 0;
    *len = p.dynamic_len;
    return at;
}

const char *load_names(load_names_t *n, const uint8_t head[LOAD_HEAD], uint64_t file, bool lib, const uint8_t *dynamic, uint32_t len) {
    elf_t h;
    parts_t p;
    uint32_t strings = 0, bytes = 0, own = 0;
    memset(n, 0, sizeof *n);
    const char *why = heads(&h, &p, head, file, lib);
    if (why)
        return why;
    for (uint32_t i = 0; i + 8 <= len; i += 8) {
        uint32_t w[2];
        memcpy(w, dynamic + i, sizeof w);
        if (!w[0])
            break;
        if (w[0] == NEEDED) {
            if (n->needs == LOAD_LIBS)
                return "it needs more than four libraries";
            n->need[n->needs++] = w[1];
        } else if (w[0] == STRINGS) {
            strings = w[1];
        } else if (w[0] == STRING_BYTES) {
            bytes = w[1];
        } else if (w[0] == OWN_NAME) {
            own = w[1];
        }
    }
    if (!n->needs && !own)
        return lib ? DAMAGED : NULL;
    // A library has a name of its own and a program has none.
    uint32_t from = in_file(&p, strings, bytes);
    if (!from || lib != (own != 0) || own >= bytes)
        return DAMAGED;
    n->own = own ? from + own : 0;
    for (unsigned i = 0; i < n->needs; i++) {
        if (n->need[i] >= bytes)
            return DAMAGED;
        n->need[i] += from;
    }
    return NULL;
}

bool load_name_ok(const char *name, uint32_t room) {
    uint32_t i = 0;
    for (; i < room && name[i]; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '+' || c == '-' || (c == '.' && i)))
            return false;
    }
    return i && i < room;
}

const char *load_lib_layout(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_LIB_MORE], uint64_t file,
                            uint32_t code, core1_span_t free) {
    elf_t h;
    note_t n;
    parts_t p;
    memset(l, 0, sizeof *l);
    const char *why = elf_is(head) ? heads(&h, &p, head, file, true) : NOT_OURS;
    if (!why)
        why = note(&n, more, true);
    if (why)
        return why;
    uint32_t bytes = (uint32_t)up(p.text, CORE1_REGION_STEP);
    if (!code || code % p.align || (uint64_t)code + up(p.text, CORE1_REGION_STEP) > UINT32_MAX)
        return DAMAGED;                 // never: load_lib_code() said what it needs
    // As far into an alignment as in the file. The sums can wrap: data_base may be less than 0.
    uint32_t data_base = (uint32_t)up((uint32_t)(free.start - region_of(p.data)), p.align);
    uint64_t data = (uint64_t)free.start + (uint32_t)(data_base + region_of(p.data) - free.start);
    uint64_t heap = up(data + (p.data_end - region_of(p.data)), 8);
    if (heap > free.end)
        return "the program needs more memory";
    for (unsigned i = 0; i < p.pieces; i++) {
        l->piece[i] = p.piece[i];
        l->piece[i].to += p.piece[i].to < p.data ? code : data_base;
    }
    l->apart = true;
    l->mem.code = (core1_span_t){ code, code + bytes };
    l->heap = (uint32_t)heap;
    l->elf = (load_elf_t){ .base = code, .data_base = data_base, .two = true, .dynamic = p.dynamic, .dynamic_len = p.dynamic_len,
                           .text = p.text, .data = p.data, .data_file = p.data_file, .data_end = p.data_end };
    return NULL;
}

void link_fixes(link_fix_t *f, const load_t *l, const load_libs_t *libs) {
    memset(f, 0, sizeof *f);
    f->n = 1 + (libs->n < LOAD_LIBS ? libs->n : LOAD_LIBS);
    f->heap = f->descs = l->heap;
    f->heap_end = l->stack_low;
    for (unsigned i = 0; i < f->n; i++) {
        f->module[i].elf = i ? libs->elf[i - 1] : l->elf;
        memcpy(f->module[i].uses, libs->uses[i], sizeof f->module[i].uses);
    }
}
