// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4's allocator hooks: counting and the budget (ext4_mem.h).

#include "fs/ext4_mem.h"

#include <string.h>

size_t ext4_mem_big = 4096;
void (*ext4_mem_reclaim)(void);
bool ext4_mem_reserve_used;
bool ext4_mem_admitted;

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

// The memory held for a call (ext4_mem_hold()): lists linked through each block's first word.
// Blocks from the heap's reserve apart: one of those handed out counts as taken from it.
enum { HELD_BIG, HELD_BIG_RESERVE, HELD_SMALL, HELD_LISTS, HELD_PIECE = 1024 };
#define HELD_SMALL_MOST (6u * 1024u)    // no call was seen to hold more in small ones
static void *held[HELD_LISTS];
static size_t held_n[HELD_LISTS];
static size_t held_block;               // the size of the big ones
static size_t held_want;                // how many of those the call asked for: a block lwext4
                                        // frees meanwhile is held again, up to that many

static void held_put(int list, void *p)
{
    *(void **)p = held[list];
    held[list] = p;
    held_n[list]++;
}

static void *held_get(int list)
{
    void *p = held[list];
    if (p) {
        held[list] = *(void **)p;
        held_n[list]--;
    }
    return p;
}

void ext4_mem_hold_end(void)
{
    held_want = 0;
    for (int i = 0; i < HELD_LISTS; i++)
        while (held[i])
            ext4_mem_raw_free(held_get(i));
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

bool ext4_mem_hold(size_t need)
{
    size_t block = ext4_mem_big + EXT4_MEM_HEADER, small = need / 8;
    if (small > HELD_SMALL_MOST)
        small = HELD_SMALL_MOST;
    size_t blocks = (need - small + block - 1) / block;
    size_t pieces = (small + HELD_PIECE - 1) / HELD_PIECE;
    size_t before[HELD_LISTS];
    if (block != held_block)
        ext4_mem_hold_end();
    held_block = block;
    memcpy(before, held_n, sizeof before);
    bool ok = true, reclaimed = false;
    while (ok && held_n[HELD_BIG] + held_n[HELD_BIG_RESERVE] < blocks) {
        void *p = ext4_mem_raw_alloc(block, true, false);
        if (!p && !ext4_mem_reserve_used && !reclaimed) {
            reclaimed = true;           // before the reserve, as raw_alloc()
            if (reclaim())
                continue;               // what it gave back may be held already
        }
        int list = p ? HELD_BIG : HELD_BIG_RESERVE;
        if (!p)
            p = ext4_mem_raw_alloc(block, true, true);
        ok = p != NULL;
        if (ok)
            held_put(list, p);
    }
    while (ok && held_n[HELD_SMALL] < pieces) {
        void *p = ext4_mem_raw_alloc(HELD_PIECE, false, true);
        ok = p != NULL;
        if (ok)
            held_put(HELD_SMALL, p);
    }
    if (ok && blocks > held_want)
        held_want = blocks;
    if (!ok)
        for (int i = 0; i < HELD_LISTS; i++)
            while (held_n[i] > before[i])
                ext4_mem_raw_free(held_get(i));
    return ok;
}

// A big one from what is held for the call.
static void *held_big(size_t n)
{
    if (n > held_block)
        return NULL;
    void *p = held_get(HELD_BIG);
    if (!p) {
        p = held_get(HELD_BIG_RESERVE);
        ext4_mem_reserve_used |= p != NULL;
    }
    return p;
}

// What is held for the call, then the heap above its reserve, then the clean cache given back, then
// the reserve (ext4.md §12, 33). In a call that took from the reserve already the cache comes last.
// What the cache gives back may be held again (ext4_user_free()), so that is looked at once more.
static void *raw_alloc(size_t n, bool big)
{
    void *p = big ? held_big(n) : NULL;
    if (p)
        return p;
    bool used = ext4_mem_reserve_used;
    p = ext4_mem_raw_alloc(n, big, false);
    if (!p && !used && reclaim()) {
        p = big ? held_big(n) : NULL;
        if (!p)
            p = ext4_mem_raw_alloc(n, big, false);
    }
    if (p)
        return p;
    p = ext4_mem_raw_alloc(n, big, true);
    if (!p && used && reclaim()) {
        p = big ? held_big(n) : NULL;
        if (!p)
            p = ext4_mem_raw_alloc(n, big, true);
    }
    // A small one from the held pieces' room.
    while (!p && !big && held[HELD_SMALL]) {
        ext4_mem_raw_free(held_get(HELD_SMALL));
        p = ext4_mem_raw_alloc(n, big, true);
    }
    // Or from a held block's, when the small ones were more than those.
    while (!p && !big && (held[HELD_BIG] || held[HELD_BIG_RESERVE])) {
        ext4_mem_raw_free(held_get(held[HELD_BIG] ? HELD_BIG : HELD_BIG_RESERVE));
        p = ext4_mem_raw_alloc(n, big, true);
    }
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
        bool room = reclaim() && whole <= st.budget - (st.now < st.budget ? st.now : st.budget);
        if (!room && !ext4_mem_admitted) {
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
    if (h->big && whole == held_block && held_n[HELD_BIG] + held_n[HELD_BIG_RESERVE] < held_want)
        held_put(ext4_mem_reserve_used ? HELD_BIG_RESERVE : HELD_BIG, h);
    else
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
