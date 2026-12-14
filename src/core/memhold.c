// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Test-only heap holder (see memhold.h). Compiled only with -DSOS_TEST_COMMANDS=ON.

#ifndef SOS_TEST_COMMANDS
#error "memhold.c is a test tool and belongs only in test builds (-DSOS_TEST_COMMANDS=ON)"
#endif

#include "core/memhold.h"

#include <malloc.h>
#include <stdlib.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "pico/time.h"           // time_us_64

static void *blocks[MEMHOLD_MAX_BLOCKS];
static size_t sizes[MEMHOLD_MAX_BLOCKS];
static uint8_t pools[MEMHOLD_MAX_BLOCKS];   // heap_pool_t: SRAM's from malloc, PSRAM's tagged
static int count;
static uint64_t first_due_us;           // 0: no delayed release pending

// SRAM's blocks are plain malloc's (counted in `mem`'s "other"); the PSRAM pool's are
// HEAP_HEALTH's, from that pool only (heaptag.h's heap_alloc_from), in its psram column.
static void drop(void *p, heap_pool_t pool) {
    if (pool == HEAP_POOL_PSRAM)
        heap_release(HEAP_HEALTH, p);
    else
        free(p);
}

static bool keep_in(void *p, size_t n, heap_pool_t pool) {
    if (!p)
        return false;
    if (count == MEMHOLD_MAX_BLOCKS) {
        drop(p, pool);
        return false;
    }
    blocks[count] = p;
    sizes[count] = n;
    pools[count] = (uint8_t)pool;
    count++;
    return true;
}

static bool keep_block(void *p, size_t n) {
    return keep_in(p, n, HEAP_POOL_SRAM);
}

bool memhold_block(size_t n) {
    if (count == MEMHOLD_MAX_BLOCKS || n == 0)
        return false;
    return keep_block(malloc(n), n);
}

// The largest block up to `limit` that malloc gives now.
static size_t largest_upto(size_t limit) {
    size_t lo = 0, hi = limit + 1;          // lo fits, hi doesn't
    while (hi - lo > 1) {                   // to the byte: `mem largest` compares with it
        size_t mid = lo + (hi - lo) / 2;
        // volatile: GCC drops a malloc whose block is only freed, and takes it as a success.
        void *volatile p = malloc(mid);
        if (p) {
            free(p);
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return lo;
}

size_t memhold_largest(void) {
    return largest_upto(heap_info().total);
}

bool memhold_block_psram(size_t n) {
    if (count == MEMHOLD_MAX_BLOCKS || n == 0)
        return false;
    return keep_in(heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, n), n, HEAP_POOL_PSRAM);
}

size_t memhold_leave_psram(size_t keep) {
    size_t taken = 0;
    while (count < MEMHOLD_MAX_BLOCKS) {
        heap_pool_info_t p = heap_pool_info(HEAP_POOL_PSRAM);
        if (p.free <= keep + 64)
            break;
        // The largest request the pool surely meets, short of what must stay free.
        size_t n = p.largest < p.free - keep ? p.largest : p.free - keep;
        if (n < 64 || !memhold_block_psram(n))
            break;
        taken += n;
    }
    return taken;
}

size_t memhold_leave(size_t keep) {
    size_t taken = 0;
    while (count < MEMHOLD_MAX_BLOCKS) {
        size_t free_now = heap_free();
        if (free_now <= keep + 16)
            break;
        size_t n = largest_upto(free_now - keep);
        if (n < 16 || !keep_block(malloc(n), n))
            break;
        taken += n;
    }
    return taken;
}

int memhold_holes(int want, size_t size) {
    // Allocate a hole, then a separator right after it (in address order), and so on. Then
    // fill everything else and free the holes; each is bordered by held memory above, so they
    // can't merge. malloc serves a small request from any free fragment that fits, so a
    // separator that doesn't land right after its hole is kept (that fragment is then used up)
    // and another asked for.
    void *holes[32];
    if (want > 32)
        want = 32;
    int made = 0;
    while (made < want && count < MEMHOLD_MAX_BLOCKS - 1) {
        char *h = malloc(size);
        if (!h)
            break;
        bool placed = false;
        while (!placed && count < MEMHOLD_MAX_BLOCKS - 1) {
            char *s = malloc(64);
            if (!keep_block(s, 64))
                break;
            placed = s > h && s <= h + size + 32;   // the next chunk (malloc adds a header)
        }
        if (!placed) {
            free(h);
            break;
        }
        holes[made++] = h;
    }
    memhold_leave(0);
    for (int i = 0; i < made; i++)
        free(holes[i]);
    return made;
}

size_t memhold_release(void) {
    first_due_us = 0;
    size_t freed = 0;
    while (count > 0) {
        count--;
        drop(blocks[count], (heap_pool_t)pools[count]);
        freed += sizes[count];
        blocks[count] = NULL;
    }
    return freed;
}

static size_t free_first(void) {
    if (count == 0)
        return 0;
    size_t n = sizes[0];
    drop(blocks[0], (heap_pool_t)pools[0]);
    count--;
    for (int i = 0; i < count; i++) {
        blocks[i] = blocks[i + 1];
        sizes[i] = sizes[i + 1];
        pools[i] = pools[i + 1];
    }
    blocks[count] = NULL;
    return n;
}

size_t memhold_release_first(unsigned delay_ms) {
    if (count == 0)
        return 0;
    if (delay_ms == 0) {
        first_due_us = 0;                   // a pending delayed release would free the next one
        return free_first();
    }
    first_due_us = time_us_64() + (uint64_t)delay_ms * 1000;
    if (first_due_us == 0)
        first_due_us = 1;
    return sizes[0];
}

heap_pool_t memhold_first_pool(void) {
    return count ? (heap_pool_t)pools[0] : HEAP_POOL_SRAM;
}

void memhold_poll(void) {
    if (first_due_us && time_us_64() >= first_due_us) {
        first_due_us = 0;
        free_first();
    }
    if (first_due_us)
        loop_due(first_due_us);
}

size_t memhold_bytes_in(heap_pool_t pool) {
    size_t n = 0;
    for (int i = 0; i < count; i++)
        if (pools[i] == pool)
            n += sizes[i];
    return n;
}

int memhold_count(void) {
    return count;
}

int memhold_count_in(heap_pool_t pool) {
    int n = 0;
    for (int i = 0; i < count; i++)
        n += pools[i] == pool;
    return n;
}
