// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script's memory: see lua_mem.h.

#include "lua/lua_mem.h"

#include <stdio.h>
#include <string.h>

#include "core/core1.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/memlimit.h"
#include "lua/lua_fp.h"
#include "script/script_bridge.h"
#include "script/script_opts.h"

#if LUA_ARENA
#include "tlsf.h"

// The arena's allocator is at the start of the script's SRAM block: 3,188 bytes on the board.
static size_t ctl_size(void) {
    return (tlsf_size() + 7) & ~(size_t)7;
}

// Aligned to 8 on the board, as newlib's malloc gives and Lua expects; TLSF alone gives 4.
static size_t align(void) {
    return 2 * tlsf_align_size();
}

// The size to ask of TLSF for n bytes, n > 0. A block's header (4 bytes on the board) is between it
// and the one before, so with every size a multiple of align() less a header, every block is
// aligned without tlsf_memalign(). That one looks for a free block larger by the alignment and a
// block header: a hole a freed block left would never serve its own size again.
static size_t fit(size_t n) {
    size_t head = tlsf_alloc_overhead();
    return ((n + head + align() - 1) & ~(align() - 1)) - head;
}

// The float conversions' state and reserve, next; a host build has none (it uses its C library).
#pragma weak lua_fp_size
static size_t fp_size(void) {
    return lua_fp_size ? (lua_fp_size() + 7) & ~(size_t)7 : 0;
}
#else
static size_t ctl_size(void) {
    return 0;
}

static size_t fp_size(void) {
    return 0;
}

// heap_free() is core/heap.c's on the board; a host build without heap.c has no reserve to keep.
#pragma weak heap_free
#endif

core1_mem_want_t lua_mem_want(uint32_t limit, bool psram) {
    return (core1_mem_want_t){
        .tag = HEAP_LUA,
        .block = ctl_size() + fp_size() + SCRIPT_REQ_DATA + SCRIPT_OUT_SIZE,
        .arena = LUA_ARENA ? limit : 0,
        .pool = psram ? HEAP_POOL_PSRAM : HEAP_POOL_SRAM,
    };
}

void *lua_mem_fp(const core1_mem_t *mem) {
    return mem->block + ctl_size();
}

uint8_t *lua_mem_req_data(const core1_mem_t *mem) {
    return mem->block + ctl_size() + fp_size();
}

char *lua_mem_out_buf(const core1_mem_t *mem) {
    return (char *)lua_mem_req_data(mem) + SCRIPT_REQ_DATA;
}

void lua_mem_begin(lua_mem_t *m, uint32_t limit, const core1_mem_t *mem) {
    *m = (lua_mem_t){.limit = limit};
#if LUA_ARENA
    m->arena = mem->arena_len;
    m->tlsf = tlsf_create(mem->block);
    // The first block starts one header into the pool: the pool starts where that is aligned.
    size_t skip = align() - tlsf_alloc_overhead();
    if (m->tlsf && !tlsf_add_pool(m->tlsf, mem->arena + skip, mem->arena_len - skip))
        m->tlsf = NULL;
#else
    (void)mem;
#endif
}

#if LUA_ARENA
static void release(lua_mem_t *m, void *ptr) {
    if (ptr)
        tlsf_free(m->tlsf, ptr);
}

static void *resize(lua_mem_t *m, void *ptr, size_t osize, size_t nsize) {
    // More than the arena is refused here: TLSF's own size arithmetic wraps near SIZE_MAX.
    if (!m->tlsf || nsize > m->arena)
        return NULL;
    if (ptr) {
        void *same = tlsf_resize_in_place(m->tlsf, ptr, fit(nsize));
        if (same)
            return same;
    }
    void *p = tlsf_malloc_near(m->tlsf, fit(nsize));
    if (p && ptr) {
        memcpy(p, ptr, osize < nsize ? osize : nsize);
        tlsf_free(m->tlsf, ptr);
    }
    return p;
}
#else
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
        return false;
    }
    avail -= n;
    m->room = (uint32_t)(avail < LUA_MEM_LOOK ? avail : LUA_MEM_LOOK);
    return true;
}

static void release(lua_mem_t *m, void *ptr) {
    (void)m;
    heap_release(HEAP_LUA, ptr);
}

static void *resize(lua_mem_t *m, void *ptr, size_t osize, size_t nsize) {
    // A block that grows may move, and realloc then holds the old and the new together
    // until it has copied: so the room asked for is all of nsize, not nsize - osize.
    // (Lua doubles tables and strings: a 64 KB array going to 128 KB takes 128 KB more
    // for a moment.) `used` counts the net, below.
    if (nsize > osize && !may_grow(m, nsize))
        return NULL;                            // the heap's reserve (#710)
    return heap_realloc(HEAP_LUA, ptr, nsize);
}
#endif

void *lua_mem_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    lua_mem_t *m = ud;
    if (!ptr)
        osize = 0;                              // osize is the object type when ptr is NULL
    if (nsize == 0) {
        release(m, ptr);
        m->used -= (uint32_t)osize;
        return NULL;
    }
    if (nsize > osize && nsize - osize > m->limit - m->used)
        return NULL;                            // Lua raises "not enough memory"
    void *p = resize(m, ptr, osize, nsize);
    if (p) {
        m->used = m->used - (uint32_t)osize + (uint32_t)nsize;
        if (m->used > m->peak)
            m->peak = m->used;
    }
    return p;
}

const char *lua_mem_start_admit(uint32_t limit, bool psram) {
    core1_mem_want_t want = lua_mem_want(limit, psram);
    size_t most;
    core1_mem_fit_t fit = core1_mem_fits(&want, LUA_ARENA ? 0 : LUA_START_MIN, &most);
    if (fit == CORE1_MEM_FITS)
        return NULL;
    most &= ~(size_t)1023;                      // said in whole KB
    if (most > MEMLIMIT_LUA_MAX)
        most = MEMLIMIT_LUA_MAX;
    if (most >= LUA_START_MIN && most < limit) {
        static char why[96];
        char asked[24];
        snprintf(why, sizeof(why), "not enough free %s for a script of %s (-m %luK would fit)",
                 fit == CORE1_MEM_NO_PSRAM ? "PSRAM" : "memory",
                 script_opts_size_text(limit, asked, sizeof(asked)), (unsigned long)(most / 1024));
        return why;
    }
    return fit == CORE1_MEM_NO_PSRAM ? SCRIPT_START_REFUSED_PSRAM : SCRIPT_START_REFUSED;
}
