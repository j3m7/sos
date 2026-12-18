// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4 on the board, in every image with a card: the allocator's backend on the SOS heap
// (fs/ext4_mem.h) and the fatal path for lwext4's asserts.

#include <stdbool.h>
#include <stddef.h>

#include <ext4_debug.h>

#include "core/fault.h"
#include "core/heaptag.h"
#include "fs/ext4_mem.h"

// --- lwext4's asserts ---------------------------------------------------------------------------

// A failed assert is a bug or damage lwext4 didn't expect: the fatal path, which records it and
// resets (ext4.md §5.2, 1). The card's state is whatever reached it; the journal replays at the
// next mount.
void ext4_assert_failed(const char *file, int line) {
    sos_panic("lwext4: assert failed at %s:%d", file, line);
}

// --- the allocator's backend --------------------------------------------------------------------

void *ext4_mem_raw_alloc(size_t n, bool big) {
    // Big blocks are the cache's and the journal's block buffers: no keys (ext4.md §5.4).
    return heap_alloc_in(HEAP_EXT4, big ? HEAP_BULK : HEAP_FAST, n);
}

void ext4_mem_raw_free(void *p) {
    heap_release(HEAP_EXT4, p);
}

// Big blocks are asked for one at a time, so the pool takes as many as its free bytes hold in
// whole blocks, not only when one free run holds them all (heap_bulk_sram()'s question): with
// the Plus 2 W's 512 KB budget that question would count nearly all of it as SRAM's whenever the
// pool had no single run that large. Free bytes in runs shorter than a block are counted as if
// they held one; the pool's runs are large (a TLSF pool of 8 MB), and HEAP_BULK_SLACK is kept.
size_t ext4_mem_raw_sram(size_t big, size_t pool_taken) {
    size_t block = ext4_mem_big + EXT4_MEM_HEADER;
    if (!big || heap_pool_largest_free(HEAP_POOL_PSRAM) < block + HEAP_BULK_SLACK)
        return big;                     // no pool, or no free run in it holds a block
    size_t avail = heap_pool_free(HEAP_POOL_PSRAM);
    size_t keep = pool_taken + HEAP_BULK_SLACK;
    avail = avail > keep ? avail - keep : 0;
    avail -= avail % block;
    return big > avail ? big - avail : 0;
}
