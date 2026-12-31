// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The addresses of a native program put in, by a routine that runs in the box: see load.h. It runs where it lies in flash,
// in a region of its own that the program doesn't have any more, and can reach nothing else of the firmware, so it calls
// nothing, not even a memset the compiler would like to put in, and has no data of its own (tests/native_fix_alone.cmake). What it gets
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
enum { NEEDED = 1, PLT_BYTES = 2, PLTGOT = 3, RELA = 7, REL = 17, REL_BYTES = 18, REL_SIZE = 19, IN_CODE = 22, FLAGS = 30, RELR = 36 };
// Android's packed tables: four numbers from each.
#define ANDROID_REL  0x6000000fu
#define ANDROID_RELR 0x6fffe000u
#define FLAG_IN_CODE   4u
#define R_ARM_RELATIVE 23u              // with no symbol
// Those of a file in two parts. The first two are our compiler's own (R_ARM_PRIVATE_2 and _3): which part the address moves
// with, as the end of one can be the start of the other, and an address outside of both can be meant.
#define R_ARM_WITH_CODE      114u
#define R_ARM_WITH_DATA      115u
#define R_ARM_FUNCDESC_VALUE 164u       // two words: a function's address and its r9

static inline __attribute__((always_inline, no_instrument_function))
uint32_t word_at(const uint8_t *p) { return ((const word_t *)(const void *)p)->v; }

// The compiler can't tell that it is the same number: comparisons with it stay comparisons, where several would
// become a table of addresses, which it can't reach (tests/native_fix_alone.cmake looks).
static inline __attribute__((always_inline, no_instrument_function))
uint32_t again(uint32_t v) {
    __asm__("" : "+r"(v));
    return v;
}

static inline __attribute__((always_inline, no_instrument_function))
int fix_elf(load_fix_t *f) {
    const load_elf_t e = f->elf;
    uint32_t rel = 0, bytes = 0, size = 8, table = 0;
    for (uint32_t i = 0; i < e.dynamic_len; i += 8) {
        uint32_t tag = word_at(f->image + e.dynamic + i), v = word_at(f->image + e.dynamic + i + 4);
        if (!tag)
            break;
        if (again(tag) == REL)
            rel = v;
        if (again(tag) == PLTGOT)
            table = v;
        if (again(tag) == REL_BYTES)
            bytes = v;
        if (again(tag) == REL_SIZE)
            size = v;
        if (again(tag) == NEEDED || again(tag) == RELA || again(tag) == IN_CODE || again(tag) == RELR ||
            again(tag) - ANDROID_REL < 4 || again(tag) - ANDROID_RELR < 4 || (again(tag) == PLT_BYTES && v) ||
            (again(tag) == FLAGS && (v & FLAG_IN_CODE)))
            return 1;
    }
    if (e.two) {
        if (table % 4 || table < e.data || table > e.data_end)
            return 1;
        f->r9 = e.data_base + table;
    }
    if (!bytes)
        return 0;
    // In what was loaded, or cleared: zeros are no relocation, so what isn't of the file ends the loop.
    bool in_text = rel < e.text && bytes <= e.text - rel;
    bool in_data = !e.two && rel >= e.data && rel < e.data_file && bytes <= e.data_file - rel;
    if (size != 8 || bytes % 8 || !(in_text || in_data))
        return 1;
    for (uint32_t i = 0; i < bytes; i += 8) {
        uint32_t place = word_at(f->image + rel + i), kind = word_at(f->image + rel + i + 4);
        uint32_t room = e.data_end - e.data, takes = again(kind) == R_ARM_FUNCDESC_VALUE ? 8 : 4;
        if (place < e.data || room < takes || place - e.data > room - takes)
            return 1;
        word_t *to = (word_t *)(void *)(f->data + (place - e.data));
        if (again(kind) == (e.two ? R_ARM_WITH_CODE : R_ARM_RELATIVE)) {
            to->v += e.base;
        } else if (e.two && again(kind) == R_ARM_WITH_DATA) {
            to->v += e.data_base;
        } else if (e.two && again(kind) == R_ARM_FUNCDESC_VALUE) {
            to[0].v += e.base;
            to[1].v = f->r9;
        } else {
            return e.two && again(kind) == R_ARM_RELATIVE ? 2 : 1;
        }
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

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
// What it returns to, the call that core 1 takes for its end. Behind it all, to the end of the region, an instruction that faults.
__asm__(".pushsection native_fix, 1, \"ax\", %progbits\n"
        ".balign 4\n"
        ".global native_fix_back\n"
        ".type native_fix_back, %function\n"
        ".thumb_func\n"
        "native_fix_back: svc #0\n"
        ".balignw 32, 0xde00\n"
        ".popsection\n");
#endif
