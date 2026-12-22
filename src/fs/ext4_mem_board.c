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

void *ext4_mem_raw_alloc(size_t n, bool big, bool reserve) {
    // Big blocks are the cache's and the journal's block buffers: no keys (ext4.md §5.4).
    if (big && reserve)
        return heap_alloc_bulk_unreserved(HEAP_EXT4, n);
    return heap_alloc_in(HEAP_EXT4, big ? HEAP_BULK : HEAP_FAST, n);
}

bool ext4_mem_raw_room(size_t big, size_t small) {
    // The slack is for the blocks' headers.
    return heap_pool_largest_free(HEAP_POOL_SRAM) >=
           small + ext4_mem_raw_sram(big, 0) + EXT4_MEM_POOL_SLACK;
}

void *ext4_mem_raw_try(size_t n, bool big) {
    return heap_try(big ? HEAP_BULK : HEAP_FAST, n);
}

void ext4_mem_raw_try_done(void *p) {
    heap_try_done(p);
}

void ext4_mem_raw_free(void *p) {
    heap_release(HEAP_EXT4, p);
}

// Per block against the PSRAM pool's free bytes (ext4_mem_pool_short()), not heap_bulk_sram()'s
// "one free run holds it all": with the Plus 2 W's 512 KB budget that question would count nearly
// all of it as SRAM's whenever the pool had no single run that large. Both 0 without a pool.
size_t ext4_mem_raw_sram(size_t big, size_t pool_taken) {
    return ext4_mem_pool_short(big, heap_pool_free(HEAP_POOL_PSRAM),
                               heap_pool_largest_free(HEAP_POOL_PSRAM), pool_taken);
}
