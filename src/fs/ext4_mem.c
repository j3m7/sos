// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4's allocator hooks: counting and the budget (ext4_mem.h).

#include "fs/ext4_mem.h"

#include <string.h>

size_t ext4_mem_big = 4096;
void (*ext4_mem_reclaim)(void);
bool ext4_mem_reserve_used;

static ext4_mem_stats_t st;

// The header in front of each block: its size as asked for, and whether it was big.
typedef struct {
    uint32_t size;
    uint32_t big;
} hdr_t;
_Static_assert(sizeof(hdr_t) == EXT4_MEM_HEADER, "the header is EXT4_MEM_HEADER bytes");

void ext4_mem_set_budget(size_t bytes)
{
    st.budget = bytes;
}

void ext4_mem_reset_peak(void)
{
    st.peak = st.now;
    st.big_peak = st.big_now;
    st.blocks_peak = st.blocks;
    st.allocs = st.refused = st.failed = 0;
}

void ext4_mem_stats(ext4_mem_stats_t *out)
{
    *out = st;
}

void ext4_mem_growth(size_t *small, size_t *big)
{
    *small = *big = 0;
    if (!st.budget)
        return;
    size_t room = st.now < st.budget ? st.budget - st.now : 0;
    size_t small_now = st.now - st.big_now;
    size_t high = st.small_high > EXT4_MEM_SMALL_FLOOR ? st.small_high : EXT4_MEM_SMALL_FLOOR;
    size_t s = high > small_now ? high - small_now : 0;
    *small = s < room ? s : room;
    *big = room - *small;
}

size_t ext4_mem_pool_short(size_t big, size_t pool_free, size_t pool_largest, size_t pool_taken)
{
    size_t block = ext4_mem_big + EXT4_MEM_HEADER;
    if (!big || pool_largest < block + EXT4_MEM_POOL_SLACK)
        return big;                     // no pool, or no free run in it holds a block
    size_t keep = pool_taken + EXT4_MEM_POOL_SLACK;
    size_t avail = pool_free > keep ? pool_free - keep : 0;
    avail -= avail % block;
    return big > avail ? big - avail : 0;
}

size_t ext4_mem_sram_growth(size_t pool_taken)
{
    size_t small, big;
    ext4_mem_growth(&small, &big);
    return small + ext4_mem_raw_sram(big, pool_taken);
}

bool ext4_mem_heap_room(size_t need)
{
    enum { PIECE = 1024 };
    size_t block = ext4_mem_big + EXT4_MEM_HEADER, small = need / 8;
    size_t blocks = (need - small + block - 1) / block, pieces = (small + PIECE - 1) / PIECE;
    if (ext4_mem_raw_room(blocks * block, small))
        return true;
    void *taken = NULL;                 // each block's first word is the next one's address
    bool ok = true;
    for (size_t i = 0; ok && i < blocks + pieces; i++) {
        bool big = i < blocks;
        void **p = (void **)ext4_mem_raw_try(big ? block : PIECE, big);
        ok = p != NULL;
        if (ok) {
            *p = taken;
            taken = (void *)p;
        }
    }
    while (taken) {
        void *next = *(void **)taken;
        ext4_mem_raw_try_done(taken);
        taken = next;
    }
    return ok;
}

// Memory that only saves a read given back, once per request; false inside another's.
static bool reclaim(void)
{
    static bool reclaiming;
    if (!ext4_mem_reclaim || reclaiming)
        return false;
    reclaiming = true;
    ext4_mem_reclaim();
    reclaiming = false;
    return true;
}

// The heap above its reserve, then the clean cache given back, then the reserve, as far as the
// budget goes (ext4.md §12, 33). In a call that took from the reserve already the cache comes
// last.
static void *raw_alloc(size_t n, bool big)
{
    bool used = ext4_mem_reserve_used;
    void *p = ext4_mem_raw_alloc(n, big, false);
    if (!p && !used && reclaim())
        p = ext4_mem_raw_alloc(n, big, false);
    if (p)
        return p;
    p = ext4_mem_raw_alloc(n, big, true);
    if (!p && used && reclaim())
        p = ext4_mem_raw_alloc(n, big, true);
    if (p)
        ext4_mem_reserve_used = true;
    return p;
}

// The hooks' declarations, as lwext4's sources see them.
#include "generated/ext4_config.h"

void *ext4_user_malloc(size_t n)
{
    if (n > UINT32_MAX - EXT4_MEM_HEADER)
        return NULL;
    size_t whole = n + EXT4_MEM_HEADER;
    st.allocs++;
    if (st.budget && whole > st.budget - (st.now < st.budget ? st.now : st.budget)) {
        // Memory that only saves a read is given back, once, before a request is refused.
        if (!reclaim() || whole > st.budget - (st.now < st.budget ? st.now : st.budget)) {
            st.refused++;
            return NULL;
        }
    }
    bool big = n >= ext4_mem_big;
    hdr_t *h = raw_alloc(whole, big);
    if (!h) {
        st.failed++;
        return NULL;
    }
    h->size = (uint32_t)n;
    h->big = big;
    st.now += whole;
    st.blocks++;
    if (big)
        st.big_now += whole;
    if (st.now > st.peak)
        st.peak = st.now;
    if (st.big_now > st.big_peak)
        st.big_peak = st.big_now;
    if (st.now - st.big_now > st.small_high)
        st.small_high = st.now - st.big_now;
    if (st.blocks > st.blocks_peak)
        st.blocks_peak = st.blocks;
    return h + 1;
}

void *ext4_user_calloc(size_t count, size_t n)
{
    if (n && count > SIZE_MAX / n)
        return NULL;
    void *p = ext4_user_malloc(count * n);
    if (p)
        memset(p, 0, count * n);
    return p;
}

void ext4_user_free(void *p)
{
    if (!p)
        return;
    hdr_t *h = (hdr_t *)p - 1;
    size_t whole = (size_t)h->size + EXT4_MEM_HEADER;
    st.now -= whole;
    st.blocks--;
    if (h->big)
        st.big_now -= whole;
    ext4_mem_raw_free(h);
}

// Unused by lwext4 today; a new block and a copy, so the counting stays in one place.
void *ext4_user_realloc(void *p, size_t n)
{
    if (!p)
        return ext4_user_malloc(n);
    if (!n) {
        ext4_user_free(p);
        return NULL;
    }
    size_t old = ((hdr_t *)p - 1)->size;
    void *q = ext4_user_malloc(n);
    if (!q)
        return NULL;
    memcpy(q, p, old < n ? old : n);
    ext4_user_free(p);
    return q;
}
