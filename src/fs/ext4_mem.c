// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4's allocator hooks: counting and the budget (ext4_mem.h).

#include "fs/ext4_mem.h"

#include <string.h>

size_t ext4_mem_big = 4096;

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

// The hooks' declarations, as lwext4's sources see them.
#include "generated/ext4_config.h"

void *ext4_user_malloc(size_t n)
{
    if (n > UINT32_MAX - EXT4_MEM_HEADER)
        return NULL;
    size_t whole = n + EXT4_MEM_HEADER;
    st.allocs++;
    if (st.budget && whole > st.budget - (st.now < st.budget ? st.now : st.budget)) {
        st.refused++;
        return NULL;
    }
    bool big = n >= ext4_mem_big;
    hdr_t *h = ext4_mem_raw_alloc(whole, big);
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
