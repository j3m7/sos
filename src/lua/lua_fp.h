// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Float conversions on core 1 (docs/design/lua-arena.md §5.3): the C library's snprintf and
// strtod for Lua, run on a state of the script's own. The library allocates while it converts, keeps
// blocks and errno in its state, and asserts that every allocation succeeds. With an arena (LUA_ARENA,
// lua_mem.h; lua_fp.c) its memory is a reserve in the script's block, which is always enough. On the
// Pico 2 W (lua_fp_heap.c) it is the heap: without enough of it the script gets Lua's error, and
// when the script ends the library's blocks are freed.
//
// The library's calls to its allocator, _malloc_r() and the rest, carry the state: the link sends
// them here (--wrap, CMakeLists.txt) and one with the script's state is served there, any
// other goes on to the library. With an arena so does __errno(), which carries nothing: on core 1 it answers with the
// script's state's while one is set, and for another boxed task (core/core1.h) with one of core 1's own.

#ifndef SOS_LUA_FP_H
#define SOS_LUA_FP_H

#include <stddef.h>

// The state and, with an arena, the reserve, in the script's SRAM block. The reserve can't be refused: the
// library asserts that its allocations succeed. What it takes is bounded, as numerals are
// (LUA_NUMERAL_MAX) and a format's precision is (99); see LUA_FP_RESERVE in lua_fp.c.
size_t lua_fp_size(void);

// Core 1, around a script: `mem` is lua_fp_size() bytes, aligned to 8.
void lua_fp_begin(void *mem);
void lua_fp_end(void);
// With an arena only, as is lua_fp_peak(). Core 0, after it reset core 1 under a script: its memory goes, so
// nothing may point to it.
void lua_fp_forget(void);

// The reserve's most bytes held by the running or last script, for the tests' and `mem`'s eyes.
size_t lua_fp_peak(void);

// Without an arena: raises "not enough memory" in the running script (lua_core1.c). Doesn't return.
void lua_fp_no_memory(void) __attribute__((noreturn));

int sos_lua_snprintf(char *restrict out, size_t cap, const char *restrict fmt, ...)
    __attribute__((format(printf, 3, 4)));
double sos_lua_fp_strtod(const char *restrict s, char **restrict end);

#endif
