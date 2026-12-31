// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The addresses of a native program put in, by a routine that runs in the box: see load.h. It is copied
// into the program's code region and can reach nothing else, so it calls nothing, not even a memset the
// compiler would like to put in, and has no data of its own (tests/native_fix_alone.cmake). What it gets
// is the file's, checked for its size and nothing more: each place and target is checked here, to say
// "damaged" rather than fault.

#include "native/load.h"

typedef struct __attribute__((packed)) {
    uint32_t v;
} word_t;                               // a pointer in a packed structure is on any address

enum { CODE, DATA };                    // a relocation's section; 2 and 3 never come

// The address of an offset into a section, 0 when there is none.
static inline __attribute__((always_inline, no_instrument_function))
uint32_t address(const load_fix_t *f, uint32_t section, uint32_t offset) {
    if (section == CODE)
        return offset < f->text ? f->text_at + offset : 0;
    if (section != DATA || offset > f->region)      // the end is an address too
        return 0;
    return f->data_at + offset;
}

// ELF's: the base is added to each word the relocations name (program-file.md §5). All that is read of the file's
// numbers is read before the first word is written, which could change them.
enum { NEEDED = 1, PLT_BYTES = 2, RELA = 7, REL = 17, REL_BYTES = 18, REL_SIZE = 19, IN_CODE = 22, FLAGS = 30, RELR = 36 };
// Android's packed tables: four numbers from each.
#define ANDROID_REL  0x6000000fu
#define ANDROID_RELR 0x6fffe000u
#define FLAG_IN_CODE   4u
#define R_ARM_RELATIVE 23u              // with no symbol

static inline __attribute__((always_inline, no_instrument_function))
uint32_t word_at(const uint8_t *p) { return ((const word_t *)(const void *)p)->v; }

// The compiler can't tell that it is the same number: comparisons with it stay comparisons, where several would
// become a table of addresses, which are wrong in the copy (tests/native_fix_alone.cmake looks).
static inline __attribute__((always_inline, no_instrument_function))
uint32_t again(uint32_t v) {
    __asm__("" : "+r"(v));
    return v;
}

static inline __attribute__((always_inline, no_instrument_function))
int fix_elf(const load_fix_t *f) {
    const load_elf_t e = f->elf;
    uint32_t rel = 0, bytes = 0, size = 8;
    for (uint32_t i = 0; i < e.dynamic_len; i += 8) {
        uint32_t tag = word_at(f->image + e.dynamic + i), v = word_at(f->image + e.dynamic + i + 4);
        if (!tag)
            break;
        if (again(tag) == REL)
            rel = v;
        if (again(tag) == REL_BYTES)
            bytes = v;
        if (again(tag) == REL_SIZE)
            size = v;
        if (again(tag) == NEEDED || again(tag) == RELA || again(tag) == IN_CODE || again(tag) == RELR ||
            again(tag) - ANDROID_REL < 4 || again(tag) - ANDROID_RELR < 4 || (again(tag) == PLT_BYTES && v) ||
            (again(tag) == FLAGS && (v & FLAG_IN_CODE)))
            return 1;
    }
    if (!bytes)
        return 0;
    // In what was loaded, or cleared: zeros are no relocation, so what isn't of the file ends the loop.
    bool in_text = rel < e.text && bytes <= e.text - rel;
    bool in_data = rel >= e.data && rel < e.data_file && bytes <= e.data_file - rel;
    if (size != 8 || bytes % 8 || !(in_text || in_data) || e.data_end - e.data < 4)
        return 1;
    for (uint32_t i = 0; i < bytes; i += 8) {
        uint32_t place = word_at(f->image + rel + i), kind = word_at(f->image + rel + i + 4);
        if (kind != R_ARM_RELATIVE || place < e.data || place > e.data_end - 4)
            return 1;
        ((word_t *)(void *)(f->image + place))->v += e.base;
    }
    return 0;
}

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
__attribute__((section("native_fix"), no_instrument_function))
#endif
int load_fix(load_fix_t *f) {
    if (f->image)
        return fix_elf(f);
    // A label's address (&&here) has no relocation: its entry holds the offset into the code. Entries
    // that have one hold what the linker thought, and are written over below. 0 to 2 are the linker's.
    for (uint32_t i = 3; i < f->entries; i++) {
        uint32_t v = f->table[2 * i];
        if (v && v < f->text)
            f->table[2 * i] = f->text_at + v;
    }
    uint32_t *r = f->relocs;
    for (uint32_t i = 0; i < f->locals; i++, r += 2) {
        uint32_t entry = r[0] >> 2, to = address(f, r[0] & 3, r[1]);
        if (entry < 3 || entry >= f->entries || !to)
            return 1;
        f->table[2 * entry] = to;
    }
    for (uint32_t i = 0; i < f->datas; i++, r += 2) {
        uint32_t place = r[0], to = address(f, r[1] & 3, r[1] >> 2);
        if (f->data_len < 4 || place > f->data_len - 4 || !to)
            return 1;
        ((word_t *)(void *)(f->data + place))->v = to;
    }
    while (r != f->relocs) {            // the heap starts here: malloc's memory, all zero
        *--r = 0;
        __asm__ volatile("" ::: "memory");      // one by one, or it becomes a memset
    }
    return 0;
}
