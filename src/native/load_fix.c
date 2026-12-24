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
static inline __attribute__((always_inline)) uint32_t address(const load_fix_t *f, uint32_t section,
                                                              uint32_t offset) {
    if (section == CODE)
        return offset < f->text ? f->text_at + offset : 0;
    if (section != DATA || offset > f->region)      // the end is an address too
        return 0;
    return f->data_at + offset;
}

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
__attribute__((section(".native_fix")))
#endif
int load_fix(load_fix_t *f) {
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
