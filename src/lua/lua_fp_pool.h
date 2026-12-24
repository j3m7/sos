// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small first-fit allocator over one piece of memory: the reserve the C library's float
// conversions take their blocks from on core 1 (lua_fp.h). A few dozen blocks at most, so a list
// walked from the start is enough. No lock: one user. Pure C: tests/test_lua_fp_pool.c.

#ifndef SOS_LUA_FP_POOL_H
#define SOS_LUA_FP_POOL_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *base;
    size_t size;            // a multiple of 8
    size_t used, peak;      // bytes of blocks held, headers included
} lua_fp_pool_t;

// `mem` is aligned to 8; what `size` has beyond a multiple of 8 isn't used.
void lua_fp_pool_init(lua_fp_pool_t *p, void *mem, size_t size);
// Aligned to 8; NULL when no free piece is large enough, or for 0 bytes.
void *lua_fp_pool_alloc(lua_fp_pool_t *p, size_t n);
// NULL is nothing. Free neighbours become one piece again.
void lua_fp_pool_free(lua_fp_pool_t *p, void *block);
// The bytes a block can hold (at least what was asked).
size_t lua_fp_pool_usable(const void *block);

#endif
