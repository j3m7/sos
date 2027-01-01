// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A core 1 task's memory (docs/design/lua-arena.md §5.1): what the runner (core/core1.h) takes for
// a task before it starts and frees once it has been collected, however it ended. One piece of SRAM,
// in up to four parts: what only privileged code may touch, what core 0 tells the task (the task
// reads it), its stack, and the block, which the task writes and core 0 reads. And an arena, the memory the task's own allocator
// or program lives in. The runner knows sizes only; what is inside is the kind's and its client's.
// Pure C over core/heaptag.h, host tested (tests/test_lua_mem_arena.c). Core 0 only.

#ifndef SOS_CORE1_MEM_H
#define SOS_CORE1_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/heaptag.h"

// Both pieces start on this boundary and are a multiple of it long: an MPU region's granularity,
// so that a region can cover exactly the piece (lua-arena.md §5.5).
#define CORE1_MEM_ALIGN 32u

// What a piece of n bytes takes of its pool: the allocators align to 8, so this much holds an
// aligned one, rounded up.
static inline size_t core1_mem_piece(size_t n) {
    return ((n + CORE1_MEM_ALIGN - 1) & ~(size_t)(CORE1_MEM_ALIGN - 1)) + CORE1_MEM_ALIGN;
}

// An arena in PSRAM starts at the same place of each CORE1_ARENA_WAY bytes, whatever its size and whoever has one already.
// Flash and PSRAM share a cache of 16 KB in two halves, so where an arena starts decides which of the interpreter's code
// its first objects push out: with a start 32 bytes further down, a script beside a program that only waited computed sines
// 1.6 times slower (docs/design/scripts-beside-programs.md §10).
// How this start was chosen: 16 of them, 512 bytes apart, then the best stretch in steps of 32 and 64, timed with loops
// over strings and math.sin() in two builds whose code lay differently. 3904 to 4160 was good throughout in both, and this
// is its middle; the worst starts took 1.3 times (strings) and 1.9 times (sines) as long. Once the interpreter's hot code
// changes much, measure again: `core1 arena <start>` in a build with test commands, whose code has to lie where the
// release's does (docs/design/code-placement.md §4).
#define CORE1_ARENA_WAY 8192u
#define CORE1_ARENA_AT 4032u
_Static_assert(CORE1_ARENA_AT % CORE1_MEM_ALIGN == 0 && CORE1_ARENA_AT < CORE1_ARENA_WAY, "a region's start, in the way");

#ifdef SOS_TEST_COMMANDS
extern uint32_t core1_arena_start;      // `core1 arena <bytes>`: another one, for a measurement
extern bool core1_aside_sram;           // `core1 aside sram`: what lies aside is in SRAM from the next start on, to compare
#endif

// What an arena of n bytes takes of the PSRAM.
static inline size_t core1_mem_arena_piece(size_t n) {
    return ((n + CORE1_MEM_ALIGN - 1) & ~(size_t)(CORE1_MEM_ALIGN - 1)) + CORE1_ARENA_WAY;
}

typedef struct {
    heap_tag_t tag;         // whose memory it is, for `mem`
    size_t priv;            // bytes for the runner and core 0 alone; 0: none
    size_t told;            // bytes core 0 writes and the task reads; 0: none
    size_t stack;           // bytes of a stack of its own; 0: it runs on core 1's
    bool stack_psram;       // it is in PSRAM, right below the arena, which must be there too: slower, and SRAM is spared
    size_t block;           // bytes of SRAM the task writes, shared with core 0
    size_t aside;           // bytes for the runner and core 0 alone, in PSRAM below the arena, which must be there too: in no region of a
                            // task's, and wiped when it is given back. 0: none
    size_t arena;           // bytes of arena; 0: none
    heap_pool_t pool;       // the arena's pool; in SRAM it is one piece with the block
} core1_mem_want_t;             // each part is rounded up to CORE1_MEM_ALIGN, and may have a region of its own

typedef struct {
    uint8_t *block;         // want.block bytes, rounded up; NULL: nothing is held
    size_t block_len;
    uint8_t *priv;          // want.priv bytes, rounded up; NULL: none
    size_t priv_len;
    uint8_t *told;          // want.told bytes, rounded up; NULL: none
    size_t told_len;
    uint8_t *stack;         // want.stack bytes, rounded up; NULL: none. Below it is a part the task can't write
    size_t stack_len;
    uint8_t *aside;         // want.aside bytes, rounded up; NULL: none
    size_t aside_len;
    uint8_t *arena;         // want.arena bytes, rounded up; NULL: none
    size_t arena_len;
    heap_tag_t tag;
    void *raw[2];           // as the heap gave them
} core1_mem_t;

typedef enum {
    CORE1_MEM_FITS,
    CORE1_MEM_NO_SRAM,      // the heap is too short, or has no piece that large
    CORE1_MEM_NO_PSRAM,     // the pool has no piece as large as the arena
} core1_mem_fit_t;

// Whether a task could have `want` now, leaving heap_reserve() free, and `spare` bytes of SRAM the
// task will want later on. The largest free piece is asked for as well as the free bytes. For an
// arena that doesn't fit, *most (may be NULL) is the largest that would, 0 if none would.
// Ask with core 1's stack already taken (core1_stack_take(), core/core1.h): it may come out of the
// largest free piece, so no figure from before says what is left for this.
core1_mem_fit_t core1_mem_fits(const core1_mem_want_t *want, size_t spare, size_t *most);

// For a message: the SRAM that `want` takes in one piece, and in *room the most that could be had with `spare` left as above.
size_t core1_mem_sram(const core1_mem_want_t *want, size_t spare, size_t *room);

// What it takes of the SRAM in all, for a check before the start: the arena too when there is no room for it in PSRAM.
size_t core1_mem_heap(const core1_mem_want_t *want);

// Take it: false, and nothing held, when it can't be had with heap_reserve() left free.
bool core1_mem_take(const core1_mem_want_t *want, core1_mem_t *out);
// Give it back, what lies aside wiped; nothing for one that holds nothing.
void core1_mem_give(core1_mem_t *m);

// Core 0, before it reads `len` bytes at an address the task gave it: all of them are in one part that the task
// writes itself, its stack, its block or its arena. Nothing at all (len 0) is always fine.
bool core1_mem_owns(const core1_mem_t *m, const void *ptr, size_t len);

#endif
