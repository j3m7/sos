// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A core 1 task's memory: see core1_mem.h.

#include "core/core1_mem.h"

#include "core/heap.h"

// core/heap.c's on the board; a host build without it always has room (as heaptag.c).
#pragma weak heap_free
#pragma weak heap_largest_free

static size_t round_up(size_t n) {
    return (n + CORE1_MEM_ALIGN - 1) & ~(size_t)(CORE1_MEM_ALIGN - 1);
}

static uint8_t *aligned(void *p) {
    return (uint8_t *)round_up((uintptr_t)p);
}

static bool sram_arena(const core1_mem_want_t *w) {
    return w->arena && w->pool == HEAP_POOL_SRAM;
}

static size_t sram_piece(const core1_mem_want_t *w) {
    return core1_mem_piece(round_up(w->block) + (sram_arena(w) ? w->arena : 0));
}

// The largest arena in a free piece of n bytes, beside `other` bytes in the same piece.
static size_t arena_in(size_t n, size_t other) {
    size_t taken = other + CORE1_MEM_ALIGN;
    return n > taken ? (n - taken) & ~(size_t)(CORE1_MEM_ALIGN - 1) : 0;
}

core1_mem_fit_t core1_mem_fits(const core1_mem_want_t *want, size_t stack, size_t spare,
                               size_t *most) {
    if (most)
        *most = 0;
    if (heap_free && heap_largest_free) {
        size_t free_now = heap_free(), largest = heap_largest_free();
        size_t keep = heap_reserve() + stack + spare;
        size_t piece = sram_piece(want);
        if (largest < stack || largest < piece || free_now < keep + piece) {
            if (most && sram_arena(want) && largest >= stack && free_now > keep) {
                size_t room = free_now - keep < largest ? free_now - keep : largest;
                *most = arena_in(room, round_up(want->block));
            }
            return CORE1_MEM_NO_SRAM;
        }
    }
    if (want->arena && want->pool == HEAP_POOL_PSRAM) {
        size_t largest = heap_pool_largest_free(HEAP_POOL_PSRAM);
        if (largest < core1_mem_piece(want->arena)) {
            if (most)
                *most = arena_in(largest, 0);
            return CORE1_MEM_NO_PSRAM;
        }
    }
    return CORE1_MEM_FITS;
}

bool core1_mem_take(const core1_mem_want_t *want, core1_mem_t *out) {
    *out = (core1_mem_t){.tag = want->tag};
    void *sram = heap_alloc_reserved(want->tag, sram_piece(want));
    if (!sram)
        return false;
    void *pool = NULL;
    if (want->arena && !sram_arena(want)) {
        pool = heap_alloc_from(want->tag, want->pool, core1_mem_piece(want->arena));
        if (!pool) {
            heap_release(want->tag, sram);
            return false;
        }
    }
    out->raw[0] = sram;
    out->raw[1] = pool;
    out->block = aligned(sram);
    out->block_len = round_up(want->block);
    if (want->arena) {
        out->arena = pool ? aligned(pool) : out->block + out->block_len;
        out->arena_len = round_up(want->arena);
    }
    return true;
}

void core1_mem_give(core1_mem_t *m) {
    if (!m->block)
        return;
    heap_release(m->tag, m->raw[0]);
    heap_release(m->tag, m->raw[1]);
    *m = (core1_mem_t){0};
}
