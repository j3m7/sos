// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The addresses of a program and its shared libraries put in: see load_lib.h. It runs in the box as load_fix() does, and all that
// is said there holds: it lies in the same region, calls nothing, has no data, and checks each place only to say "damaged" rather
// than fault. It reads the code of each module and writes the data of all, which is the program's own memory.
//
// A name is looked for in the libraries that the module itself names, in their order, and the first that offers it has it.

#include <stddef.h>

#include "native/load_lib.h"

#define INLINE static inline __attribute__((always_inline, no_instrument_function))

typedef struct __attribute__((packed)) {
    uint32_t v;
} word_t;                               // on any address

enum { NEEDED = 1, PLTGOT = 3, HASH = 4, STRINGS = 5, SYMBOLS = 6, STRING_BYTES = 10, SYMBOL_SIZE = 11, OWN_NAME = 14,
       REL = 17, REL_BYTES = 18, REL_SIZE = 19 };
// The relocations. 114 and 115 as in load_fix.c; the others with a symbol, and 164 without one too.
enum { ABS = 2, TABLE = 21, WITH_CODE = 114, WITH_DATA = 115, FUNCDESC = 163, FUNCDESC_VALUE = 164 };
enum { FUNCTION = 2, WEAK = 2 };
#define SYMBOL 16u                      // bytes: name, value, size, kind and binding, visibility, section

INLINE uint8_t *at(const link_fix_t *f, uint32_t address) {
#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
    (void)f;
    return (uint8_t *)(uintptr_t)address;
#else
    return f->host + (address - f->host_at);
#endif
}
INLINE uint32_t get(const link_fix_t *f, uint32_t address) { return ((const word_t *)(const void *)at(f, address))->v; }
INLINE void set(const link_fix_t *f, uint32_t address, uint32_t v) { ((word_t *)(void *)at(f, address))->v = v; }

// So that comparisons stay comparisons: load_fix.c's again().
INLINE uint32_t again(uint32_t v) {
    __asm__("" : "+r"(v));
    return v;
}

INLINE bool in_text(const link_module_t *m, uint32_t from, uint32_t bytes) {
    return from < m->elf.text && bytes <= m->elf.text - from;
}

// The module's tables. False: damaged.
INLINE bool tables(link_fix_t *f, link_module_t *m) {
    uint32_t got = 0, size = 8, symbol = SYMBOL, hash = 0;
    for (uint32_t i = 0; i < m->elf.dynamic_len; i += 8) {
        uint32_t tag = get(f, m->elf.base + m->elf.dynamic + i), v = get(f, m->elf.base + m->elf.dynamic + i + 4);
        if (!tag)
            break;
        if (again(tag) == PLTGOT)
            got = v;
        else if (again(tag) == HASH)
            hash = v;
        else if (again(tag) == STRINGS)
            m->strings = v;
        else if (again(tag) == STRING_BYTES)
            m->string_bytes = v;
        else if (again(tag) == SYMBOLS)
            m->symbols = v;
        else if (again(tag) == SYMBOL_SIZE)
            symbol = v;
        else if (again(tag) == REL)
            m->relocs = v;
        else if (again(tag) == REL_BYTES)
            m->reloc_bytes = v;
        else if (again(tag) == REL_SIZE)
            size = v;
        else if (again(tag) != NEEDED && again(tag) != OWN_NAME)
            return false;
    }
    if (got % 4 || got < m->elf.data || got > m->elf.data_end || size != 8 || m->reloc_bytes % 8 || m->relocs % 4 || symbol != SYMBOL ||
        (m->reloc_bytes && !in_text(m, m->relocs, m->reloc_bytes)))
        return false;
    m->r9 = m->elf.data_base + got;
    if (!hash)
        return !m->symbols;             // it has no names
    if (hash % 4 || m->symbols % 4 || !in_text(m, hash, 8) || !m->string_bytes || !in_text(m, m->strings, m->string_bytes) ||
        *at(f, m->elf.base + m->strings + m->string_bytes - 1))
        return false;
    m->n_buckets = get(f, m->elf.base + hash);
    m->n_symbols = get(f, m->elf.base + hash + 4);
    m->buckets = hash + 8;
    uint32_t room = m->elf.text - m->buckets;
    return m->n_buckets && m->n_buckets <= room / 4 && m->n_symbols <= room / 4 - m->n_buckets &&
           in_text(m, m->symbols, 0) && m->n_symbols <= (m->elf.text - m->symbols) / SYMBOL;
}

// The symbol of this name that module `m` offers; 0: none. The name ends, as all strings of a module do.
INLINE uint32_t offered(const link_fix_t *f, const link_module_t *m, const uint8_t *name, uint32_t hash) {
    if (!m->n_buckets)
        return 0;
    uint32_t i = get(f, m->elf.base + m->buckets + 4 * (hash % m->n_buckets));
    for (uint32_t n = 0; i && i < m->n_symbols && n < m->n_symbols; n++) {
        uint32_t s = m->elf.base + m->symbols + SYMBOL * i, is = get(f, s);
        if (is < m->string_bytes && get(f, s + 12) >> 16) {
            const uint8_t *a = at(f, m->elf.base + m->strings + is), *b = name;
            while (*a && *a == *b)
                a++, b++;
            if (*a == *b)
                return s;
        }
        i = get(f, m->elf.base + m->buckets + 4 * (m->n_buckets + i));
    }
    return 0;
}

INLINE uint32_t hashed(const uint8_t *name) {
    uint32_t h = 0;
    for (; *name; name++) {
        h = (h << 4) + *name;
        uint32_t top = h & 0xf0000000u;
        h = (h ^ top >> 24) & ~top;
    }
    return h;
}

// What everybody takes as the address of the function at `code`: one descriptor for all modules. 0: no room.
INLINE uint32_t descriptor(link_fix_t *f, uint32_t code, uint32_t r9) {
    for (uint32_t d = f->descs; d < f->heap; d += 8)
        if (get(f, d) == code)
            return d;
    if (f->heap_end - f->heap < 8)
        return 0;
    uint32_t d = f->heap;
    f->heap += 8;
    set(f, d, code);
    set(f, d + 4, r9);
    return d;
}

// One word, or two, at `to`. What isn't LINK_DONE ends it.
INLINE int put(link_fix_t *f, const link_module_t *m, uint32_t to, uint32_t kind, uint32_t symbol) {
    uint32_t was = get(f, to);
    if (again(kind) == WITH_CODE || again(kind) == WITH_DATA) {
        if (symbol)
            return LINK_DAMAGED;
        set(f, to, was + (again(kind) == WITH_CODE ? m->elf.base : m->elf.data_base));
        return LINK_DONE;
    }
    if (again(kind) == FUNCDESC_VALUE && !symbol) {
        set(f, to, was + m->elf.base);
        set(f, to + 4, m->r9);
        return LINK_DONE;
    }
    if (again(kind) != ABS && again(kind) != TABLE && again(kind) != FUNCDESC && again(kind) != FUNCDESC_VALUE)
        return again(kind) == 23 ? LINK_NOT_OURS : LINK_DAMAGED;
    if (!symbol || symbol >= m->n_symbols)
        return LINK_DAMAGED;
    uint32_t s = m->elf.base + m->symbols + SYMBOL * symbol, name = get(f, s);
    const link_module_t *of = m;
    if (name >= m->string_bytes)
        return LINK_DAMAGED;
    if (!(get(f, s + 12) >> 16)) {      // another module's
        uint32_t weak = (get(f, s + 12) >> 4 & 15) == WEAK;
        const uint8_t *text = at(f, m->elf.base + m->strings + name);
        uint32_t hash = hashed(text);
        s = 0;
        for (uint32_t i = 0; !s && i < LOAD_LIBS && m->uses[i] && m->uses[i] < f->n; i++) {
            of = &f->module[m->uses[i]];
            s = offered(f, of, text, hash);
        }
        if (!s && weak) {               // it is 0, and so is its place, but for what is added to it
            if (again(kind) == FUNCDESC || again(kind) == TABLE)
                set(f, to, 0);
            return LINK_DONE;
        }
        if (!s) {
            f->name = m->elf.base + m->strings + name;
            return LINK_MISSING;
        }
    }
    uint32_t value = get(f, s + 4), is_function = (get(f, s + 12) & 15) == FUNCTION;
    if (again(kind) == FUNCDESC || again(kind) == FUNCDESC_VALUE) {
        if (!is_function || !(value & 1) || value >= of->elf.text)
            return LINK_DAMAGED;
        value += of->elf.base;
        if (again(kind) == FUNCDESC_VALUE) {
            set(f, to, value);
            set(f, to + 4, of->r9);
            return LINK_DONE;
        }
        uint32_t d = descriptor(f, value, of->r9);
        set(f, to, d);
        return d ? LINK_DONE : LINK_NO_ROOM;
    }
    bool written = value >= of->elf.data && value <= of->elf.data_end;
    if (is_function || (!written && value >= of->elf.text))
        return LINK_DAMAGED;
    set(f, to, value + (written ? of->elf.data_base : of->elf.base) + (again(kind) == ABS ? was : 0));
    return LINK_DONE;
}

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
__attribute__((section("native_fix"), no_instrument_function))
#endif
int link_fix(link_fix_t *f) {
    for (f->at = 0; f->at < f->n; f->at++)
        if (!tables(f, &f->module[f->at]))
            return LINK_DAMAGED;
    for (f->at = 0; f->at < f->n; f->at++) {
        const link_module_t *m = &f->module[f->at];
        uint32_t room = m->elf.data_end - m->elf.data;
        for (uint32_t i = 0; i < m->reloc_bytes; i += 8) {
            uint32_t place = get(f, m->elf.base + m->relocs + i), kind = get(f, m->elf.base + m->relocs + i + 4);
            uint32_t takes = again(kind & 255) == FUNCDESC_VALUE ? 8 : 4;
            if (place < m->elf.data || room < takes || place - m->elf.data > room - takes)
                return LINK_DAMAGED;
            int is = put(f, m, m->elf.data_base + place, kind & 255, kind >> 8);
            if (is != LINK_DONE)
                return is;
        }
    }
    return LINK_DONE;
}

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
// As in load_fix.c: the region that both are in ends at a multiple of 32 bytes, whichever is linked last.
__asm__(".pushsection native_fix, 1, \"ax\", %progbits\n"
        ".balignw 32, 0xde00\n"
        ".popsection\n");
#endif
