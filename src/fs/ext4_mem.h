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
    size_t small_high;      // the most small blocks (`now` less `big_now`) held at once since
                            //   boot: not reset by ext4_mem_reset_peak() (ext4_mem_growth())
    uint32_t record_slots;  // slots in the records' block (ext4_mem_records()); 0: no block
    uint32_t records;       // of those, in use
    uint32_t records_peak;  // the most since ext4_mem_reset_peak()
    uint32_t records_over;  // records that went to the backend since then: every slot was in use
} ext4_mem_stats_t;

// The size from which a block counts as big, and from which the board puts it in HEAP_BULK:
// the file system's block size, set at mount and at format.
extern size_t ext4_mem_big;

// Called once before a request the budget would refuse, to give back memory that only saves a
// read (the backend's: the clean blocks of lwext4's cache). A request then refused counts as
// refused. NULL: none. Called the same way when the backend could only meet the request from the
// heap's reserve.
extern void (*ext4_mem_reclaim)(void);

// Set when a block came from the heap's reserve (ext4_mem_raw_alloc()): the file system clears it
// and gives back what it can at the end of the layer's call (fs_ext4.c). While it is set the
// heap's shortage no longer asks for the reclaim first, or each block read would drop the others.
extern bool ext4_mem_reserve_used;

// Set while a call may have changed something (fs_ext4.c, decision 33): the budget then refuses
// nothing, since nothing can be undone. What such calls were measured to take
// is held before they begin (ext4_mem_hold()).
extern bool ext4_mem_admitted;

// Takes `need` bytes from the heap and keeps them for lwext4's requests until
// ext4_mem_hold_end(), so that nothing else can have them meanwhile (core 1 allocates too): as
// blocks of ext4_mem_big bytes and an eighth, at most 6 KB, in small pieces, from above the
// heap's reserve first. What is held already counts. False, with what was held before
// still held, when the heap can't give it. The budget is not asked, and held memory is not in
// ext4_mem_stats() until lwext4 has it.
bool ext4_mem_hold(size_t need);
void ext4_mem_hold_end(void);

// One block for `count` of the records lwext4 keeps for each block in its cache (struct ext4_buf,
// `size` bytes), taken from the backend at mount. A record is made anew whenever a block comes into
// the cache; one at a time they ended up all over SRAM under load and split its free space
// (docs/design/ext4.md §5.4). With every slot in use, or no room for the block, a record is
// allocated as anything else is. A record in a slot counts as one from the backend does, its header
// included, so the budget means the same; the block's free slots are in no count of
// ext4_mem_stats_t, and ext4_mem_growth() counts them as memory still to be taken, which errs on
// the safe side. ext4_mem_records_end() gives the block back, at unmount; while a slot is
// still in use it stays, and the next mount goes on with it.
void ext4_mem_records(size_t size, unsigned count);
void ext4_mem_records_end(void);

void ext4_mem_set_budget(size_t bytes);     // 0: no budget
void ext4_mem_reset_peak(void);             // peaks to what is held now, counters to 0
void ext4_mem_stats(ext4_mem_stats_t *out);

// How much more lwext4 may still take, for another user of the heap to count before it starts
// something long (#1372: mail's sync and send). The budget bounds the whole; it is split by kind,
// because the board puts big blocks in HEAP_BULK (the PSRAM pool on the Plus 2 W) and small ones
// in SRAM. Small: what small blocks have held at most since boot (small_high), or
// EXT4_MEM_SMALL_FLOOR if that is more (a fresh boot hasn't written much yet), less what they
// hold now. Big: the rest of the budget's room. Both 0 without a budget: nothing bounds them.
// Not a promise: between the layer's calls lwext4 holds no more than the budget, but how it splits
// is history. Within one call it may pass it (ext4_mem_admitted), when nothing else runs on core 0.
// The floor: the Plus 2 W's small blocks peaked at 12 KB through a 600-file tar x and rm -r and a
// 930-message mail sync (dev-3, 2026-12-17, #1372), with room above that; heavier work (E3 in
// docs/design/ext4.md §9.2: 22 KB removing a 1 GB file in one call) raises small_high itself.
// It matters only where big blocks go to a PSRAM pool: on a board without one the whole room
// counts as SRAM, however it splits.
#define EXT4_MEM_SMALL_FLOOR (16u * 1024u)
void ext4_mem_growth(size_t *small, size_t *big);

// The bytes of `big` bytes of new big blocks, each ext4_mem_big bytes and asked for one at a
// time, that would land in SRAM now, after the caller has taken `pool_taken` bytes of the PSRAM
// pool for itself: what the pool's free bytes can't hold in whole blocks (all of it without a
// pool). The board's in ext4_mem_board.c, the host tests' in tests/ext4_ramdisk.c.
size_t ext4_mem_raw_sram(size_t big, size_t pool_taken);

// ext4_mem_raw_sram()'s figure from a PSRAM pool's free bytes and its largest free run (0 and 0
// without a pool): big blocks are asked for one at a time, so the pool takes as many as its free
// bytes hold in whole blocks (ext4_mem_big plus the header), after the caller's `pool_taken` and
// EXT4_MEM_POOL_SLACK, if any free run holds one block and the slack; the rest is SRAM's. Free
// bytes in runs shorter than a block count as if they held one (the pool's runs are large).
#define EXT4_MEM_POOL_SLACK 1024u
size_t ext4_mem_pool_short(size_t big, size_t pool_free, size_t pool_largest, size_t pool_taken);

// ext4_mem_growth() as SRAM: the small part, and the part of the big one that the backend would
// put in SRAM (all of it on a board without PSRAM), `pool_taken` as for ext4_mem_raw_sram().
size_t ext4_mem_sram_growth(size_t pool_taken);

// The backend. Without `reserve` a big block leaves the heap's reserve free (heaptag.h's
// heap_reserve()), or is refused; with it, it may use the reserve.
void *ext4_mem_raw_alloc(size_t n, bool big, bool reserve);
void ext4_mem_raw_free(void *p);

#endif
