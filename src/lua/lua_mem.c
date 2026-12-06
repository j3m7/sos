// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script's memory: see lua_mem.h.

#include "lua/lua_mem.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "lua/lua_bridge.h"
#include "lua/lua_core1.h"

// heap_free() is core/heap.c's on the board; a host build without heap.c has no reserve to keep.
#pragma weak heap_free
#pragma weak heap_largest_free

void lua_mem_begin(lua_mem_t *m, uint32_t limit) {
    *m = (lua_mem_t){.limit = limit};
}

// May the script grow by n bytes and still leave heap_reserve() free (HEAP_RESERVE, more while
// TLS connections are opening)? Looks at the heap only when
// n is more than the room left from the last look.
static bool may_grow(lua_mem_t *m, size_t n) {
    if (n <= m->room) {
        m->room -= (uint32_t)n;
        return true;
    }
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
    void *p = heap_realloc(HEAP_LUA, ptr, nsize);
    if (p) {
        m->used = m->used - (uint32_t)osize + (uint32_t)nsize;
        if (m->used > m->peak)
            m->peak = m->used;
    }
    return p;
}

const char *lua_mem_start_check(bool core1_up, size_t heap_free_now, size_t largest_free) {
    size_t need = (size_t)LUA_REQ_DATA + LUA_OUT_SIZE + LUA_START_MIN + heap_reserve();
    if (!core1_up) {
        if (largest_free < LUA_CORE1_STACK)
            return LUA_START_REFUSED;
        need += LUA_CORE1_STACK;
    }
    return heap_free_now >= need ? NULL : LUA_START_REFUSED;
}

static const char *start_check_now(bool core1_up) {
    if (!heap_free || !heap_largest_free)
        return NULL;
    return lua_mem_start_check(core1_up, heap_free(), heap_largest_free());
}

const char *lua_mem_start_admit(bool core1_up) {
    const char *no_room = start_check_now(core1_up);
    if (no_room) {
        heap_reclaim();
        no_room = start_check_now(core1_up);
    }
    return no_room;
}
