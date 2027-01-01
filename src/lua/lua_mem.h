// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script's memory: Lua's allocator, and the check made before a script starts.
//
// On the Plus 2 W (LUA_ARENA) a script has an arena of its own, as large as its limit, taken
// whole when it starts, in the PSRAM pool or in SRAM, with a private TLSF over it
// (docs/design/lua-arena.md §5.1): core 1 never enters the allocators it would share with core 0.
// On the Pico 2 W its blocks come one by one from the shared heap, and growth keeps HEAP_RESERVE
// (core/heap.h) free, the room SSH logins and TLS handshakes count on (#541, #710).
// Pure C over core/heaptag.h and core/core1_mem.h, host tested in both forms (tests/test_lua_mem.c,
// tests/test_lua_mem_arena.c).

#ifndef SOS_LUA_MEM_H
#define SOS_LUA_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1_mem.h"
#include "script/script_lang.h"

#ifndef LUA_ARENA
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define LUA_ARENA 1
#else
#define LUA_ARENA 0
#endif
#endif
// Float conversions on a state of the script's own (lua_fp.h): on a board. A host build uses its C library.
#if LUA_ARENA || defined(PICO_ON_DEVICE)
#define LUA_FP 1
#else
#define LUA_FP 0
#endif

// The shared heap's free bytes are read again after the script has grown by this much since the
// last look. heap_free() is mallinfo(), which walks malloc's free lists under its lock: too slow
// for every allocation a script makes, cheap every 4 KB. Between two looks core 0 may allocate, so
// the reserve is guarded, not promised: what core 0 takes meanwhile is the margin.
#define LUA_MEM_LOOK 4096

// What a script on the shared heap may still take above its first allocations, checked before it
// starts. Measured on dev-1 (Lua 5.5, 2026-12-24) as the least free heap above the reserve and the
// script's block with which a start runs: 25,336 bytes for an empty file or a single print, 29,528
// for a file of a few lines, 32,984 for one of 20 lines. With less than this most scripts would
// fail before or at their first lines, so it is the smallest start worth making; anything the
// script needs beyond it is the allocator's to refuse.
#define LUA_START_MIN (30 * 1024)

typedef struct {
    uint32_t used;          // bytes the script holds now (as Lua counts them)
    uint32_t peak;          // the most it held
    uint32_t limit;         // its own limit (core/memlimit.h's MEMLIMIT_LUA or MEMLIMIT_LUA_PSRAM)
    uint32_t room;          // shared heap: bytes it may grow before the heap is looked at again
    void *tlsf;             // arena: its allocator; NULL if it couldn't be made
    size_t arena;           // arena: its bytes
    volatile uint32_t *told; // where core 0 finds `used` and `peak`, after one another; NULL: nowhere
} lua_mem_t;

// What a script with this limit needs of the runner (core1_memory_take()): the block it shares
// with core 0 and, with LUA_ARENA, the arena, in the PSRAM pool (psram) or in SRAM.
core1_mem_want_t lua_mem_want(uint32_t limit, bool psram);
// Where the request payload (SCRIPT_REQ_DATA bytes) and the output ring (SCRIPT_OUT_SIZE) are in that
// block; the arena's allocator and the float conversions' memory (lua_fp.h) are in front of them.
uint8_t *lua_mem_req_data(const core1_mem_t *mem);
char *lua_mem_out_buf(const core1_mem_t *mem);
// With LUA_ARENA: where lua_fp_begin()'s memory is.
void *lua_mem_fp(const core1_mem_t *mem);

// A new script with this limit: counters zeroed, and the allocator set up over `mem`'s arena.
// Without LUA_ARENA the memory isn't looked at (NULL will do).
void lua_mem_begin(lua_mem_t *m, uint32_t limit, const core1_mem_t *mem);

// Lua's lua_Alloc, ud a lua_mem_t. Growth past the script's limit is refused (NULL, and Lua
// raises "not enough memory"). In an arena so is what doesn't fit in one of its free pieces; on
// the shared heap, what would leave less than heap_reserve() free, and there a block that grows
// is counted at its whole new size, since realloc may hold the old and the new at once while it
// moves it. Shrinking and freeing always succeed.
void *lua_mem_alloc(void *ud, void *ptr, size_t osize, size_t nsize);

// Before a script starts, on core 0's main loop and with core 1's stack taken (core1_stack_take(),
// core/core1.h): NULL if there's room for what lua_mem_want() says above heap_reserve()
// (HEAP_RESERVE, and HEAP_RESERVE more for each TLS connection still opening: #914, the user's
// decision D5); on the shared heap LUA_START_MIN is asked for too. Else why not:
// SCRIPT_START_REFUSED, SCRIPT_START_REFUSED_PSRAM, or, when a smaller arena would fit, the size that
// would (in a static buffer).
const char *lua_mem_start_admit(uint32_t limit, bool psram);

#endif
