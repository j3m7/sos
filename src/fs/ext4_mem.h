// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FS_EXT4_MEM_H
#define SOS_FS_EXT4_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// lwext4's allocator (docs/design/ext4.md §5.4): its ext4_user_malloc() and the others land
// here (CONFIG_USE_USER_MALLOC, config/lwext4/generated/ext4_config.h). Every block is counted,
// and a request that would take the bytes held past the budget is refused, so a runaway
// transaction fails with ENOMEM instead of taking the heap.
//
// Where a block goes is the backend's: ext4_mem_raw_alloc() and ext4_mem_raw_free(), which the
// board's file (ext4_mem_board.c: the SOS heap, HEAP_BULK for a block's size or more,
// HEAP_FAST below) and the host tests each provide.
//
// Bytes are counted as asked for, plus a header of EXT4_MEM_HEADER bytes per block that holds
// the size. Not thread-safe: lwext4 is called from one place at a time (ext4.md §4.6).

#define EXT4_MEM_HEADER 8u

typedef struct {
    size_t now;             // bytes held, headers included
    size_t peak;            // the most held since ext4_mem_reset_peak()
    size_t big_now;         // of `now`, blocks of at least ext4_mem_big bytes (cache blocks and
    size_t big_peak;        //   the like); their peak since the reset
    uint32_t blocks;        // blocks held
    uint32_t blocks_peak;
    uint32_t allocs;        // allocations since ext4_mem_reset_peak()
    uint32_t refused;       // refused by the budget since then
    uint32_t failed;        // the backend had no room, since then
    size_t budget;          // 0: none
} ext4_mem_stats_t;

// The size from which a block counts as big, and from which the board puts it in HEAP_BULK:
// the file system's block size, set at mount and at format.
extern size_t ext4_mem_big;

void ext4_mem_set_budget(size_t bytes);     // 0: no budget
void ext4_mem_reset_peak(void);             // peaks to what is held now, counters to 0
void ext4_mem_stats(ext4_mem_stats_t *out);

// The backend.
void *ext4_mem_raw_alloc(size_t n, bool big);
void ext4_mem_raw_free(void *p);

#endif
