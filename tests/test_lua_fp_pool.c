// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_fp_pool.c: blocks are aligned, apart and inside the piece, freed
// neighbours join, a full pool refuses, and random use leaves every block's bytes alone.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "lua/lua_fp_pool.h"
#include "test.h"

#define SIZE 4096
static _Alignas(8) uint8_t mem[SIZE + 16];
static lua_fp_pool_t p;

static void fresh(size_t size) {
    memset(mem, 0xee, sizeof(mem));
    lua_fp_pool_init(&p, mem, size);
}

TEST(blocks_are_aligned_and_inside) {
    fresh(SIZE);
    uint8_t *a = lua_fp_pool_alloc(&p, 1), *b = lua_fp_pool_alloc(&p, 20);
    CHECK(a && b && a != b);
    CHECK_EQ((uintptr_t)a % 8, 0);
    CHECK_EQ((uintptr_t)b % 8, 0);
    CHECK(lua_fp_pool_usable(a) >= 1 && lua_fp_pool_usable(b) >= 20);
    CHECK(a >= mem && b + lua_fp_pool_usable(b) <= mem + SIZE);
    CHECK(lua_fp_pool_alloc(&p, 0) == NULL);
    lua_fp_pool_free(&p, NULL);
    lua_fp_pool_free(&p, a);
    lua_fp_pool_free(&p, b);
    CHECK_EQ(p.used, 0);
    CHECK_EQ(p.peak, 16 + 32);
}

TEST(all_of_it_and_no_more) {
    fresh(SIZE + 5);                                // the 5 aren't used
    CHECK(lua_fp_pool_alloc(&p, SIZE - 7) == NULL);
    CHECK(lua_fp_pool_alloc(&p, SIZE_MAX) == NULL);
    uint8_t *a = lua_fp_pool_alloc(&p, SIZE - 8);
    CHECK(a != NULL);
    memset(a, 1, SIZE - 8);
    CHECK_EQ(mem[SIZE], 0xee);
    CHECK(lua_fp_pool_alloc(&p, 1) == NULL);
    lua_fp_pool_free(&p, a);
    fresh(0);
    CHECK(lua_fp_pool_alloc(&p, 1) == NULL);
}

TEST(freed_neighbours_join) {
    fresh(SIZE);
    void *b[8];
    for (int i = 0; i < 8; i++)
        CHECK((b[i] = lua_fp_pool_alloc(&p, 504)) != NULL);
    CHECK(lua_fp_pool_alloc(&p, 1) == NULL);
    lua_fp_pool_free(&p, b[2]);
    lua_fp_pool_free(&p, b[4]);
    CHECK(lua_fp_pool_alloc(&p, 1000) == NULL);     // two holes, not one
    lua_fp_pool_free(&p, b[3]);
    CHECK(lua_fp_pool_alloc(&p, 3 * 512 - 8) == b[2]);
}

TEST(random_use_keeps_every_block) {
    fresh(SIZE);
    struct { uint8_t *at; size_t n; uint8_t v; } h[40] = {0};
    uint32_t r = 1;
    for (int k = 0; k < 200000; k++) {
        r = r * 1103515245u + 12345u;
        unsigned i = (r >> 16) % 40;
        if (h[i].at) {
            bool whole = true;
            for (size_t j = 0; j < h[i].n; j++)
                whole = whole && h[i].at[j] == h[i].v;
            CHECK(whole);
            lua_fp_pool_free(&p, h[i].at);
            h[i].at = NULL;
        } else {
            h[i].n = 1 + (r >> 8) % 300;
            h[i].v = (uint8_t)k;
            h[i].at = lua_fp_pool_alloc(&p, h[i].n);
            if (h[i].at)
                memset(h[i].at, h[i].v, h[i].n);
        }
    }
    for (int i = 0; i < 40; i++)
        lua_fp_pool_free(&p, h[i].at);
    CHECK_EQ(p.used, 0);
    CHECK(lua_fp_pool_alloc(&p, SIZE - 8) != NULL); // one piece again
}

TEST_MAIN(
    RUN(blocks_are_aligned_and_inside);
    RUN(all_of_it_and_no_more);
    RUN(freed_neighbours_join);
    RUN(random_use_keeps_every_block);
)
