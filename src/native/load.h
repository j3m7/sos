// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's file (docs/design/native.md §12.1): YAFF version 6, as the pinned compiler writes it.
// Two parts, so that a hostile file meets as little privileged code as possible:
//   - load_layout() reads the header and says what goes where in the arena, or why the file is refused.
//     The runner's, privileged.
//   - load_fix() (load_fix.c) reads the file's tables and puts the addresses in. It runs in the box, as
//     the program does.
// Pure, tested on the host.

#ifndef SOS_NATIVE_LOAD_H
#define SOS_NATIVE_LOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "native/box_check.h"

#define LOAD_HEAD 144u                  // the header's bytes
#define LOAD_ARCH 12u                   // the architecture section's that count
#define LOAD_STACK      (32u * 1024)    // for a file that asks for nothing
#define LOAD_STACK_MIN  (4u * 1024)

// What load_fix() needs. The addresses are the program's; the pointers are the same places (apart on a
// host only). An offset into code counts from the start of the code, one into data from the start of
// the constants.
typedef struct {
    uint32_t *table;                    // the table of addresses (the GOT)
    uint32_t *data;                     // where data offset `constants` is
    uint32_t *relocs;                   // the file's tables; zero when load_fix() returns 0
    uint32_t entries;                   // of the table, two words each
    uint32_t locals, datas;             // relocations of each kind, two words each
    uint32_t text, constants, data_len, region;     // code; constants; with data; with .bss
    uint32_t text_at, constants_at, data_at;
} load_fix_t;

// 0, or 1: the file is damaged.
int load_fix(load_fix_t *f);

typedef struct {
    uint32_t from, len, to;             // in the file; bytes; in the arena, an address
} load_piece_t;

enum { LOAD_TEXT, LOAD_CONSTANTS, LOAD_DATA, LOAD_TABLE, LOAD_RELOCS, LOAD_PIECES };

typedef struct {
    load_piece_t piece[LOAD_PIECES];    // to read, any may be empty; the rest of the arena is zero
    box_mem_t mem;
    uint32_t routine_at;                // where load_fix()'s code goes, in the code region
    uint32_t entry;                     // with its Thumb bit
    uint32_t table_at;                  // r9
    uint32_t heap, stack_low, stack_top;    // [heap, stack_low) is free once the program runs
    uint32_t fix_locals, fix_datas;
    uint32_t text, constants, data_len, region;
    uint32_t constants_at, data_at;
} load_t;

// Where the architecture section is, 0 when `head` isn't a program's this firmware can run (*why).
uint32_t load_arch_at(const uint8_t head[LOAD_HEAD], uint64_t file, const char **why);

// The layout of a file of `file` bytes in the arena (32-byte aligned), with `routine` bytes of code for
// load_fix() and `args` bytes above the stack. NULL, or why not. Nothing is read from the arena.
const char *load_layout(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t arch[LOAD_ARCH],
                        uint64_t file, core1_span_t arena, uint32_t routine, uint32_t args);

#endif
