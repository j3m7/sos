// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A core 1 task's memory: see core1_mem.h.

#include "core/core1_mem.h"

#include <string.h>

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

#ifdef SOS_TEST_COMMANDS
uint32_t core1_arena_start = CORE1_ARENA_AT;
bool core1_aside_sram;
#endif

// The first place at or after p where an arena starts (core1_mem.h).
static uint8_t *arena_at(void *p) {
    uintptr_t a = (uintptr_t)p, start = CORE1_ARENA_AT;
#ifdef SOS_TEST_COMMANDS
    start = core1_arena_start;
#endif
    return (uint8_t *)(a + (start - a) % CORE1_ARENA_WAY);
}

static bool sram_aside(void) {
#ifdef SOS_TEST_COMMANDS
    return core1_aside_sram;
#else
    return false;
#endif
}

static bool sram_arena(const core1_mem_want_t *w) {
    return w->arena && w->pool == HEAP_POOL_SRAM;
}

// What lies in SRAM whatever the arena's pool, in this order.
static size_t parts(const core1_mem_want_t *w) {
    return round_up(w->priv) + round_up(w->told) + (w->stack_psram ? 0 : round_up(w->stack)) + round_up(w->block) +
           (sram_aside() ? round_up(w->aside) : 0);
}

static size_t sram_piece(const core1_mem_want_t *w) {
    return core1_mem_piece(parts(w) + (sram_arena(w) ? w->arena : 0));
}

size_t core1_mem_sram(const core1_mem_want_t *want, size_t spare, size_t *room) {
    size_t free_now = heap_free ? heap_free() : 0, largest = heap_largest_free ? heap_largest_free() : 0;
    size_t keep = heap_reserve() + spare;
    *room = free_now > keep ? free_now - keep : 0;
    if (*room > largest)
        *room = largest;
    return sram_piece(want);
}

// What lies in PSRAM below the arena, whose own start stays where it is best (CORE1_ARENA_AT).
static size_t below(const core1_mem_want_t *w) {
    return (w->stack_psram ? round_up(w->stack) : 0) + (sram_aside() ? 0 : round_up(w->aside));
}

static size_t psram_piece(const core1_mem_want_t *w) {
    return core1_mem_arena_piece(w->arena) + below(w);
}

size_t core1_mem_heap(const core1_mem_want_t *w) {
    return sram_piece(w) + (w->arena && !sram_arena(w) ? heap_bulk_sram(psram_piece(w)) : 0);
}

// The largest arena in a free piece of n bytes that `taken` bytes go off for the rest and the start's place.
static size_t arena_in(size_t n, size_t taken) {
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
                *most = arena_in(room, parts(want) + CORE1_MEM_ALIGN);
            }
            return CORE1_MEM_NO_SRAM;
        }
    }
    if (want->arena && want->pool == HEAP_POOL_PSRAM) {
        if (!heap_psram_top_fits(psram_piece(want))) {
            if (most)
                *most = arena_in(heap_pool_largest_free(HEAP_POOL_PSRAM), CORE1_ARENA_WAY + below(want));
            return CORE1_MEM_NO_PSRAM;
        }
    }
    return CORE1_MEM_FITS;
}

bool core1_mem_take(const core1_mem_want_t *want, core1_mem_t *out) {
    *out = (core1_mem_t){.tag = want->tag};
    if ((want->stack_psram || want->aside) && (!want->arena || sram_arena(want)))
        return false;                   // no piece to put it in (a bug)
    void *sram = heap_alloc_reserved(want->tag, sram_piece(want));
    if (!sram)
        return false;
    void *pool = NULL;
    if (want->arena && !sram_arena(want)) {
        pool = heap_alloc_psram_top(want->tag, psram_piece(want));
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
    if (want->stack && !want->stack_psram) {
        out->stack = at;
        at += out->stack_len = round_up(want->stack);
    }
    out->block = at;
    out->block_len = round_up(want->block);
    if (want->arena) {
        out->arena = pool ? arena_at((uint8_t *)pool + below(want)) : out->block + out->block_len;
        out->arena_len = round_up(want->arena);
        uint8_t *low = out->arena;
        if (want->stack_psram && want->stack) {
            out->stack_len = round_up(want->stack);
            low = out->stack = low - out->stack_len;
        }
        if (want->aside) {
            out->aside_len = round_up(want->aside);
            out->aside = sram_aside() ? out->block + out->block_len : low - out->aside_len;
        }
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
    if (m->aside) {
        memset(m->aside, 0, m->aside_len);
        __asm__ volatile("" : : "r"(m->aside) : "memory");      // nobody reads it again: the zeros are written all the same
    }
    heap_release(m->tag, m->raw[0]);
    heap_release(m->tag, m->raw[1]);
    *m = (core1_mem_t){0};
}
