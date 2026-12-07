// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script's memory (#710): Lua's allocator, and the check made before a script starts. Both keep
// HEAP_RESERVE (core/heap.h) free, the room SSH logins and TLS handshakes count on (#541). Pure C
// over core/heaptag.h and heap_free(), host tested (tests/test_lua_mem.c).

#ifndef SOS_LUA_MEM_H
#define SOS_LUA_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The heap's free bytes are read again after the script has grown by this much since the last
// look. heap_free() is mallinfo(), which walks malloc's free lists under its lock: too slow for
// every allocation a script makes, cheap every 4 KB. Between two looks core 0 may allocate, so
// the reserve is guarded, not promised: what core 0 takes meanwhile is the margin.
#define LUA_MEM_LOOK 4096

// What a script may still take above its first allocations, checked before it starts: a Lua
// state with SOS's libraries opened takes about 23 KB (measured on dev-1, 2026-12-02: a trivial
// script's HEAP_LUA, less core 1's stack and the 6 KB block, was 23,144 to 23,176 B). Less than
// that and the script would fail before its first line, so this is the smallest start worth
// making; anything the script needs beyond it is the allocator's to refuse.
#define LUA_START_MIN (24 * 1024)

#define LUA_START_REFUSED "not enough free memory to start a script (mem shows it)"

typedef struct {
    uint32_t used;          // bytes the script holds now (as Lua counts them)
    uint32_t peak;          // the most it held
    uint32_t limit;         // its own limit (core/memlimit.h's MEMLIMIT_LUA)
    uint32_t room;          // bytes it may grow before the heap is looked at again
} lua_mem_t;

// A new script with this limit: counters zeroed, the heap looked at on the first allocation.
void lua_mem_begin(lua_mem_t *m, uint32_t limit);

// Lua's lua_Alloc, ud a lua_mem_t. Growth is refused (NULL, and Lua raises "not enough memory")
// past the script's limit, or when it would leave less than HEAP_RESERVE free; a block that grows
// is counted at its whole new size, since realloc may hold the old and the new at once while it
// moves it. Shrinking and freeing always succeed. Blocks are HEAP_LUA's.
void *lua_mem_alloc(void *ud, void *ptr, size_t osize, size_t nsize);

// Before a script starts: NULL if there's room, else LUA_START_REFUSED. Room is the request and
// output block (LUA_REQ_DATA + LUA_OUT_SIZE), LUA_START_MIN and heap_reserve() within
// `heap_free_now` (HEAP_RESERVE, and HEAP_RESERVE more for each TLS connection still opening:
// #914, the user's decision D5); plus, when core 1 is parked (`core1_up` false), its stack (LUA_CORE1_STACK), which is one
// allocation and so must also fit in `largest_free` (heap_largest_free()).
const char *lua_mem_start_check(bool core1_up, size_t heap_free_now, size_t largest_free);
// lua_mem_start_check() on the heap as it is now; when it refuses, the directory tables give
// their memory back (heap_reclaim()) and it looks again, so they are never the reason a script
// can't start (#1008). Core 0's main loop.
const char *lua_mem_start_admit(bool core1_up);

#endif
