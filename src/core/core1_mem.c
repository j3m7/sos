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

// What lies in SRAM whatever the arena's pool, in this order.
static size_t parts(const core1_mem_want_t *w) {
    return round_up(w->priv) + round_up(w->told) + round_up(w->stack) + round_up(w->block);
}

static size_t sram_piece(const core1_mem_want_t *w) {
    return core1_mem_piece(parts(w) + (sram_arena(w) ? w->arena : 0));
}

// The largest arena in a free piece of n bytes, beside `other` bytes in the same piece.
static size_t arena_in(size_t n, size_t other) {
    size_t taken = other + CORE1_MEM_ALIGN;
    return n > taken ? (n - taken) & ~(size_t)(CORE1_MEM_ALIGN - 1) : 0;
}

core1_mem_fit_t core1_mem_fits(const core1_mem_want_t *want, size_t spare, size_t *most) {
    if (most)
        *most = 0;
    if (heap_free && heap_largest_free) {
        size_t free_now = heap_free(), largest = heap_largest_free();
        size_t keep = heap_reserve() + spare;
        size_t piece = sram_piece(want);
        if (largest < piece || free_now < keep + piece) {
            if (most && sram_arena(want) && free_now > keep) {
                size_t room = free_now - keep < largest ? free_now - keep : largest;
                *most = arena_in(room, parts(want));
            }
            return CORE1_MEM_NO_SRAM;
        }
    }
    if (want->arena && want->pool == HEAP_POOL_PSRAM) {
        if (!heap_psram_top_fits(core1_mem_piece(want->arena))) {
            if (most)
                *most = arena_in(heap_pool_largest_free(HEAP_POOL_PSRAM), 0);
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
        pool = heap_alloc_psram_top(want->tag, core1_mem_piece(want->arena));
        if (!pool) {
            heap_release(want->tag, sram);
            return false;
        }
    }
    out->raw[0] = sram;
    out->raw[1] = pool;
    uint8_t *at = aligned(sram);
    if (want->priv) {
        out->priv = at;
        at += out->priv_len = round_up(want->priv);
    }
    if (want->told) {
        out->told = at;
        at += out->told_len = round_up(want->told);
    }
    if (want->stack) {
        out->stack = at;
        at += out->stack_len = round_up(want->stack);
    }
    out->block = at;
    out->block_len = round_up(want->block);
    if (want->arena) {
        out->arena = pool ? aligned(pool) : out->block + out->block_len;
        out->arena_len = round_up(want->arena);
    }
    return true;
}

static bool within(uintptr_t p, size_t len, const uint8_t *part, size_t size) {
    uintptr_t start = (uintptr_t)part;
    return part && p >= start && p - start <= size && len <= size - (p - start);
}

bool core1_mem_owns(const core1_mem_t *m, const void *ptr, size_t len) {
    uintptr_t p = (uintptr_t)ptr;
    return !len || within(p, len, m->stack, m->stack_len) || within(p, len, m->block, m->block_len) ||
           within(p, len, m->arena, m->arena_len);
}

void core1_mem_give(core1_mem_t *m) {
    if (!m->block)
        return;
    heap_release(m->tag, m->raw[0]);
    heap_release(m->tag, m->raw[1]);
    *m = (core1_mem_t){0};
}
