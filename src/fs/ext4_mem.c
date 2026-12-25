// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4's allocator hooks: counting and the budget (ext4_mem.h).

#include "fs/ext4_mem.h"

#include <string.h>

#include <ext4_debug.h>

// In a build with AddressSanitizer (host tests, fuzzers) a free slot of the records' block is off
// limits, as a freed allocation is.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define EXT4_MEM_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(EXT4_MEM_ASAN)
#include <sanitizer/asan_interface.h>
#else
#define ASAN_POISON_MEMORY_REGION(p, n) ((void)(p), (void)(n))
#define ASAN_UNPOISON_MEMORY_REGION(p, n) ((void)(p), (void)(n))
#endif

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
    st.records_peak = st.records;
    st.records_over = 0;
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

// The block for the cache's records (ext4_mem_records()): a bit for each slot, set while it is
// handed out, then the slots, without headers: a pointer into the block is one of them.
static uint32_t *rec_used;
static unsigned char *rec_slots;
static size_t rec_size;                 // as lwext4 asks for it
static size_t rec_step;                 // from one slot to the next

void ext4_mem_records(size_t size, unsigned count)
{
    ext4_mem_records_end();
    if (rec_used || !size || !count)
        return;                         // one still in use serves on
    size_t map = ((count + 31u) / 32u * sizeof *rec_used + 7u) & ~(size_t)7;
    size_t step = (size + 7u) & ~(size_t)7;
    if (count > (UINT32_MAX - map) / step)
        return;
    rec_used = ext4_mem_raw_alloc(map + count * step, false, true);
    if (!rec_used)
        return;
    memset(rec_used, 0, map);
    rec_slots = (unsigned char *)rec_used + map;
    rec_size = size;
    rec_step = step;
    st.record_slots = count;
    ASAN_POISON_MEMORY_REGION(rec_slots, count * step);
}

void ext4_mem_records_end(void)
{
    if (!rec_used || st.records)
        return;
    ASAN_UNPOISON_MEMORY_REGION(rec_slots, st.record_slots * rec_step);
    ext4_mem_raw_free(rec_used);
    rec_used = NULL;
    rec_slots = NULL;
    st.record_slots = 0;
}

static void *rec_get(void)
{
    for (unsigned i = 0; i < st.record_slots; i++) {
        if (rec_used[i / 32] & 1u << i % 32)
            continue;
        rec_used[i / 32] |= 1u << i % 32;
        if (++st.records > st.records_peak)
            st.records_peak = st.records;
        void *p = rec_slots + i * rec_step;
        ASAN_UNPOISON_MEMORY_REGION(p, rec_size);
        return p;
    }
    return NULL;
}

static bool rec_is(const void *p)
{
    uintptr_t a = (uintptr_t)p, base = (uintptr_t)rec_slots;
    return rec_used && a >= base && a - base < st.record_slots * rec_step;
}

static void rec_put(void *p)
{
    size_t off = (size_t)((unsigned char *)p - rec_slots), i = off / rec_step;
    ext4_assert(off % rec_step == 0 && (rec_used[i / 32] & 1u << i % 32));   // else freed twice
    rec_used[i / 32] &= ~(1u << i % 32);
    st.records--;
    ASAN_POISON_MEMORY_REGION(p, rec_step);
}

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
    bool rec = rec_used && n == rec_size;
    void *p = rec ? rec_get() : NULL;
    if (!p) {
        hdr_t *h = raw_alloc(whole, big);
        if (h) {
            h->size = (uint32_t)n;
            h->big = big;
            p = h + 1;
            st.records_over += rec;
        } else if (rec) {
            p = rec_get();              // the cache given back meanwhile may have freed a slot
        }
        if (!p) {
            st.failed++;
            return NULL;
        }
    }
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
    return p;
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
    if (rec_is(p)) {
        st.now -= rec_size + EXT4_MEM_HEADER;
        st.blocks--;
        rec_put(p);
        return;
    }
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
    size_t old = rec_is(p) ? rec_size : ((hdr_t *)p - 1)->size;
    void *q = ext4_user_malloc(n);
    if (!q)
        return NULL;
    memcpy(q, p, old < n ? old : n);
    ext4_user_free(p);
    return q;
}
