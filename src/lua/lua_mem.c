// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script's memory: see lua_mem.h.

#include "lua/lua_mem.h"

#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "lua/lua_bridge.h"
#include "lua/lua_core1.h"

// heap_free() is core/heap.c's on the board; a host build without heap.c has no reserve to keep.
#pragma weak heap_free
#pragma weak heap_largest_free

void lua_mem_begin(lua_mem_t *m, uint32_t limit, bool psram) {
    *m = (lua_mem_t){.limit = limit, .psram = psram};
}

// The PSRAM pool's side of may_grow(): its free bytes, no reserve. A refusal raises the pool's
// pressure, so the directory tables in it give theirs back (2b's own_pool tables).
static bool may_grow_psram(lua_mem_t *m, size_t n) {
    size_t avail = heap_pool_free(HEAP_POOL_PSRAM);
    if (n > avail) {
        m->room = 0;
        heap_pressure_in(HEAP_POOL_PSRAM);
        return false;
    }
    avail -= n;
    m->room = (uint32_t)(avail < LUA_MEM_LOOK ? avail : LUA_MEM_LOOK);
    return true;
}

// May the script grow by n bytes and still leave heap_reserve() free (HEAP_RESERVE, more while
// TLS connections are opening)? Looks at the heap only when
// n is more than the room left from the last look.
static bool may_grow(lua_mem_t *m, size_t n) {
    if (n <= m->room) {
        m->room -= (uint32_t)n;
        return true;
    }
    if (m->psram)
        return may_grow_psram(m, n);
    if (!heap_free)
        return true;
    size_t free_now = heap_free(), keep = heap_reserve();
    size_t avail = free_now > keep ? free_now - keep : 0;
    if (n > avail) {
        m->room = 0;
        heap_pressure();                        // the directory tables give theirs back (#1008)
        return false;
    }
    avail -= n;
    m->room = (uint32_t)(avail < LUA_MEM_LOOK ? avail : LUA_MEM_LOOK);
    return true;
}

void *lua_mem_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    lua_mem_t *m = ud;
    if (!ptr)
        osize = 0;                              // osize is the object type when ptr is NULL
    if (nsize == 0) {
        heap_release(HEAP_LUA, ptr);
        m->used -= (uint32_t)osize;
        return NULL;
    }
    if (nsize > osize) {
        if (m->used - osize + nsize > m->limit)
            return NULL;                        // Lua raises "not enough memory"
        // A block that grows may move, and realloc then holds the old and the new together
        // until it has copied: so the room asked for is all of nsize, not nsize - osize.
        // (Lua doubles tables and strings: a 64 KB array going to 128 KB takes 128 KB more
        // for a moment.) `used` counts the net, below.
        if (!may_grow(m, nsize))
            return NULL;                        // likewise: the heap's reserve (#710)
    }
    // A block stays in its pool as it grows (heap_realloc(), §4.2); a new one comes from the
    // script's pool only.
    void *p = !ptr && m->psram ? heap_alloc_from(HEAP_LUA, HEAP_POOL_PSRAM, nsize)
                               : heap_realloc(HEAP_LUA, ptr, nsize);
    if (p) {
        m->used = m->used - (uint32_t)osize + (uint32_t)nsize;
        if (m->used > m->peak)
            m->peak = m->used;
    } else if (m->psram && nsize > osize) {
        // The pool had the bytes but not in one piece (may_grow_psram() counts free bytes, and
        // the room fast path doesn't look): the tables there still give theirs back.
        m->room = 0;
        heap_pressure_in(HEAP_POOL_PSRAM);
    }
    return p;
}

const char *lua_mem_start_check(bool core1_up, size_t heap_free_now, size_t largest_free,
                                bool psram, size_t pool_free) {
    size_t need = (size_t)LUA_REQ_DATA + LUA_OUT_SIZE + (psram ? 0 : LUA_START_MIN) +
                  heap_reserve();
    if (!core1_up) {
        if (largest_free < LUA_CORE1_STACK)
            return LUA_START_REFUSED;
        need += LUA_CORE1_STACK;
    }
    if (heap_free_now < need)
        return LUA_START_REFUSED;
    return psram && pool_free < LUA_START_MIN ? LUA_START_REFUSED_PSRAM : NULL;
}

static const char *start_check_now(bool core1_up, bool psram) {
    size_t pool = psram ? heap_pool_free(HEAP_POOL_PSRAM) : 0;
    if (!heap_free || !heap_largest_free)
        return psram && pool < LUA_START_MIN ? LUA_START_REFUSED_PSRAM : NULL;
    return lua_mem_start_check(core1_up, heap_free(), heap_largest_free(), psram, pool);
}

const char *lua_mem_start_admit(bool core1_up, bool psram) {
    const char *no_room = start_check_now(core1_up, psram);
    if (no_room) {                              // the pool that was short: its tables give way
        heap_reclaim_in(strcmp(no_room, LUA_START_REFUSED_PSRAM) ? HEAP_POOL_SRAM
                                                                 : HEAP_POOL_PSRAM);
        no_room = start_check_now(core1_up, psram);
    }
    return no_room;
}
