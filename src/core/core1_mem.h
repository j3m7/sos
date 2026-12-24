// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A core 1 task's memory (docs/design/lua-arena.md §5.1): what the runner (core/core1.h) takes for
// a task before it starts and frees once it has been collected, however it ended. A small SRAM
// block for what the task shares with core 0, and an arena, the memory the task's own allocator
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

typedef struct {
    heap_tag_t tag;         // whose memory it is, for `mem`
    size_t block;           // bytes of SRAM shared with core 0
    size_t arena;           // bytes of arena; 0: none
    heap_pool_t pool;       // the arena's pool; in SRAM it is one piece with the block
} core1_mem_want_t;

typedef struct {
    uint8_t *block;         // want.block bytes, rounded up; NULL: nothing is held
    size_t block_len;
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

// Whether a task could have `want` now, leaving heap_reserve() free, with `stack` bytes more in
// one piece when core 1's stack has to be taken too (0: it is up), and `spare` bytes of SRAM the
// task will want later on. The largest free piece is asked for as well as the free bytes. For an
// arena that doesn't fit, *most (may be NULL) is the largest that would, 0 if none would.
// core1_mem_take() may still fail: two pieces can want the same free one.
core1_mem_fit_t core1_mem_fits(const core1_mem_want_t *want, size_t stack, size_t spare,
                               size_t *most);

// Take it: false, and nothing held, when it can't be had with heap_reserve() left free.
bool core1_mem_take(const core1_mem_want_t *want, core1_mem_t *out);
// Give it back; nothing for one that holds nothing.
void core1_mem_give(core1_mem_t *m);

#endif
