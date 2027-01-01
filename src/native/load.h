// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's file, ELF (docs/design/program-file.md; load_elf.c).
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

#define LOAD_HEAD      436u             // the file's first bytes, zeros after its end: its header and program headers
#define LOAD_MORE      28u              // the most that load_more_at() asks for
#define LOAD_STACK      (32u * 1024)    // for a file that asks for nothing
#define LOAD_STACK_MIN  (4u * 1024)
#ifndef LOAD_APART
#define LOAD_APART      0u              // a test's: so many bytes more between the two parts of a program that has two
#endif

// `base` is where the file's address 0 lies, the others are addresses from there. A file of OS/ABI 65 (FDPIC) is in two
// parts that lie at any distance: what can be written has a base of its own, `data_base`, which may be less than 0
// (the sums wrap). For the others it is `base` again.
typedef struct {
    uint32_t base, data_base;
    bool two;
    uint32_t dynamic, dynamic_len;      // loaded whole
    uint32_t text;                      // the end of what can't be written
    uint32_t data, data_file, data_end; // what can: its start, the end of what is in the file, its end
} load_elf_t;

// What load_fix() needs and says. The addresses in `elf` are the program's; the pointers are the same places (apart on a
// host only).
typedef struct {
    uint8_t *image;                     // where the file's address 0 is
    load_elf_t elf;
    uint32_t r9;                        // for the program's start: load_fix() writes it for a file in two parts
    uint8_t *data;                      // where what can be written starts
} load_fix_t;

// Why a file in two parts isn't taken when another compiler made it: GCC's relocations don't say with which part an address
// moves (docs/design/program-file.md §8.1).
#define LOAD_NOT_OUR_TWO "the program is in two parts (FDPIC), but SOS's compiler didn't make it"

// 0; 1: the file is damaged; 2: LOAD_NOT_OUR_TWO.
int load_fix(load_fix_t *f);

typedef struct {
    uint32_t from, len, to;             // in the file; bytes; in the arena, an address
} load_piece_t;

enum { LOAD_PIECES = 4 };               // the most parts of a file that are loaded

// The caller clears the arena, reads the pieces (one that comes short ends it), runs load_fix(), then the entry, with the
// stack at stack_top.
typedef struct {
    load_piece_t piece[LOAD_PIECES];    // any may be empty
    bool apart;                         // its code isn't in the arena: load_layout_apart()
    box_mem_t mem;
    uint32_t entry;                     // with its Thumb bit
    load_elf_t elf;
    uint32_t heap, stack_low, stack_top;    // [heap, stack_low) is free once the program runs
} load_t;

// The second piece of the file to read before its layout: where it is and *len bytes, LOAD_MORE at most. 0 when `head`
// isn't a program's this firmware can run (*why).
uint32_t load_more_at(const uint8_t head[LOAD_HEAD], uint64_t file, uint32_t *len, const char **why);

// The arena for a program: the heap it says it needs (`cc -heap-size=N`), or `unsaid` if it doesn't say, with its code, data and
// stack. `most` at most; 0 when it isn't a program, or neither says a heap. `args` as for load_layout().
uint32_t load_wish(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE], uint64_t file, uint32_t unsaid,
                   uint32_t args, uint32_t most);

// The layout of a file of `file` bytes in the arena (32-byte aligned), with `args` bytes from stack_top on for the caller.
// NULL, or why not.
const char *load_layout(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE],
                        uint64_t file, core1_span_t arena, uint32_t args);

// Of a file in two parts, its code and constants can lie in memory of their own, for several copies of the program
// to read (docs/design/shared-code.md §5): how many bytes that is, and on what boundary, 32 at least. 0: it is in one part, or
// isn't a program's.
uint32_t load_code(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE], uint64_t file, uint32_t *align);

// Such a file, or a library, is marked: its code is never to be written to flash (SOS_NOTE_PRIVATE).
bool load_private(const uint8_t more[LOAD_MORE]);
// Such a program is marked: it may run command lines (SOS_NOTE_RUNS_LINES). Of a file that load_layout() takes.
bool load_runs_lines(const uint8_t more[LOAD_MORE]);

// The layout of such a file with its code at `code`; the arena has the rest, and load_wish() less load_code() is enough for it.
// Only addresses of the code depend on `code`. NULL, or why not.
const char *load_layout_apart(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE],
                              uint64_t file, uint32_t code, core1_span_t arena, uint32_t args);

// What load_fix() gets for this layout; `arena` is where the code region's first byte is. Its data is as far from there as the
// layout says, also when the code lies apart.
load_fix_t load_fixes(const load_t *l, uint8_t *arena);
// ... and where the two regions are somewhere else, each by itself (a test on a PC).
load_fix_t load_fixes_apart(const load_t *l, uint8_t *code, uint8_t *arena);

#endif
