// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See lua_fp_pool.h. The pieces follow one another from the base to the end, each with an 8-byte
// header: its size, header included, and whether it is held.

#include "lua/lua_fp_pool.h"

#include <stdbool.h>

typedef struct {
    uint32_t size;
    uint32_t held;
} piece_t;

#define HEAD sizeof(piece_t)

_Static_assert(HEAD == 8, "blocks stay aligned to 8");

static piece_t *at(const lua_fp_pool_t *p, size_t off) {
    return (piece_t *)(void *)(p->base + off);
}

void lua_fp_pool_init(lua_fp_pool_t *p, void *mem, size_t size) {
    size &= ~(size_t)7;
    *p = (lua_fp_pool_t){.base = mem, .size = size};
    if (size >= HEAD)
        *at(p, 0) = (piece_t){.size = (uint32_t)size};
}

void *lua_fp_pool_alloc(lua_fp_pool_t *p, size_t n) {
    if (!n || n > p->size)
        return NULL;
    size_t need = ((n + 7) & ~(size_t)7) + HEAD;
    for (size_t off = 0; off < p->size;) {
        piece_t *b = at(p, off);
        if (!b->held) {
            // The free pieces after this one join it here, so freeing needs no walk.
            while (off + b->size < p->size && !at(p, off + b->size)->held)
                b->size += at(p, off + b->size)->size;
            if (b->size >= need) {
                if (b->size - need > HEAD) {
                    *at(p, off + need) = (piece_t){.size = (uint32_t)(b->size - need)};
                    b->size = (uint32_t)need;
                }
                b->held = 1;
                p->used += b->size;
                if (p->used > p->peak)
                    p->peak = p->used;
                return b + 1;
            }
        }
        off += b->size;
    }
    return NULL;
}

void lua_fp_pool_free(lua_fp_pool_t *p, void *block) {
    if (!block)
        return;
    piece_t *b = (piece_t *)block - 1;
    b->held = 0;
    p->used -= b->size;
}

size_t lua_fp_pool_usable(const void *block) {
    return ((const piece_t *)block - 1)->size - HEAD;
}
