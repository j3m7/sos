// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Directory tables (#1008, docs/design/dir-table.md): an in-RAM index of large exFAT
// directories, so that a lookup, create, rename or delete in one reads a few sectors instead of
// scanning the whole directory. A table holds, for each entry set of one directory, a 16-bit key
// of its name and the position of its file entry, sorted by (key, position), and a bitmap of the
// entries in use. FatFs asks it first (the hooks in lib/fatfs/source/ff.c, SOS-CHANGES.md there): a
// key with no record means the name is absent; a record is a position for FatFs to read and
// check as its scan would.
//
// This module is the data structure only: pure C, no FatFs types (a directory is its volume's
// mount ID and its start cluster), no SOS heap. Memory and the clock come from the caller
// (dirtable_env_t), so the host tests can refuse any allocation. FatFs runs on one core, so
// nothing here locks, except the pressure flag (dirtable_pressure()), which any core may raise.
//
// Every failure means "no table", never a wrong answer: a table that can't grow, doesn't match
// what FatFs reads, or is in doubt is dropped, and FatFs scans as it does without tables.

#ifndef SOS_DIRTABLE_H
#define SOS_DIRTABLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/memlimit.h"

#define DT_MAX            4                 // tables at once (§3.3)
// Bytes for all tables, headers and chunks (§3.3): the default; a test build's `mem limit
// dirtable` sets another with dirtable_set_budget() (core/memlimit.h).
#define DT_BUDGET         MEMLIMIT_DIRTABLE_DEFAULT
#define DT_MIN_SECTORS    32                // a scan must move the window over this many to keep
                                            // its table (§3.3, §12 decision 7)
#define DT_CHUNK          512               // records and bitmap come in chunks of this (§3.2)
// Chunk pointers in a table: the whole default budget. A test build sizes it for a larger
// budget, up to what the 8-bit chunk counts hold (127.5 KB a table); a bigger budget then holds
// more tables of that size.
#ifdef SOS_TEST_COMMANDS
#define DT_CHUNKS         255
#else
#define DT_CHUNKS         64
#endif
#define DT_PER_CHUNK      102               // 5-byte records per chunk
#define DT_BITS_PER_CHUNK (DT_CHUNK * 8)    // bitmap entries per chunk
#define DT_ALLOC_COST     8                 // the allocator's overhead per block, counted in the budget
#define DT_MARKS          8                 // marks kept; the oldest is replaced (§3.3)
#define DT_MARGIN         (16 * 1024)       // free heap kept above the reserve (§3.5, decision 5)
#define DT_CLEAR_MARGIN   (20 * 1024)       // a "no memory" mark clears at the reserve + this
#define DT_IDLE_MS        (10u * 60u * 1000u) // a table unused this long is freed (decision 4);
                                            // a "no memory" mark this old goes too
#define DT_MAX_POS        0xFFFFFFu         // positions are 24 bits (exFAT: at most 2^23 entries)

// What the module needs from its host. alloc and release are the heap (SOS:
// heap_alloc_reserved(HEAP_DIRTABLE, n) and heap_release(), or the PSRAM pool's on a board with
// one, fs/fat/dirtable_board.c; the host tests: counted malloc); largest_free and reserve are that
// pool's (SRAM: core/heap.h's heap_largest_free() and heaptag.h's heap_reserve(); PSRAM: its
// largest block and no reserve). busy_drop is called when dirtable_drop_all() arrives while a
// table is in use (§5.4): no path does that today, so it is a bug; NULL asserts. own_pool: the
// tables aren't in SRAM, so SRAM's pressure (dirtable_pressure(), dirtable_reclaim()) doesn't drop
// them: freeing them wouldn't help (psram.md §4.3).
typedef struct {
    void *(*alloc)(size_t n);
    void (*release)(void *p);
    size_t (*largest_free)(void);
    size_t (*reserve)(void);
    uint32_t (*now_ms)(void);               // milliseconds, wrapping
    void (*busy_drop)(void);
    bool own_pool;
} dirtable_env_t;

// Starts with no tables and no marks, the budget at memlimit_get(MEMLIMIT_DIRTABLE): DT_BUDGET,
// or what a test build's `mem limit dirtable` set before. env must outlive the module.
// Calling it again forgets everything without freeing: for tests, after dirtable_drop_all().
void dirtable_init(const dirtable_env_t *env);

// Whether dirtable_init() has run: until then FatFs's hooks do nothing.
bool dirtable_ready(void);

// The budget: for tests (the differential test uses a small one) and a test build's `mem limit
// dirtable`. Tables over it are evicted at once; a raise judges the "too big" marks again (a
// directory that fits three quarters of the new budget may build).
void dirtable_set_budget(size_t bytes);

// ---- The name key (§6) ----
// files/namehash.h's 32-bit FNV-1a of the up-cased name, folded to 16 bits.
uint16_t dirtable_key_fold(uint32_t namehash);
uint16_t dirtable_key(const uint16_t *upcased, size_t n);   // namehash() of n units, folded

// ---- Lookup (§4.2) ----
typedef enum {
    DT_NO_TABLE,    // no table for this directory: scan
    DT_NONE,        // no (more) records with the key: absent
    DT_FOUND,       // *pos is the next candidate, in position order
} dt_find_t;

// The first candidate with `key` (first true), or the next one after position `after`. The
// directory's table counts as in use until dirtable_lookup_end() or dirtable_leave().
dt_find_t dirtable_candidate(uint16_t fsid, uint32_t sclust, uint16_t key, bool first,
                             uint32_t after, uint32_t *pos);
void dirtable_lookup_end(void);

// ---- Allocation (§4.3) ----
// The position of the first run of n free entries (not in use, or at or past the end), as a
// scan from entry 0 would find it. False: no table (or n is 0).
bool dirtable_hint(uint16_t fsid, uint32_t sclust, uint32_t n, uint32_t *pos);

typedef enum {
    DT_ENTRY_NO_TABLE,
    DT_ENTRY_FREE,          // before the end, not in use
    DT_ENTRY_USED,          // before the end, in use
    DT_ENTRY_PAST_END,      // at or past the first never-used entry: free by the specification
} dt_entry_t;

// What the table says of the entry at pos, for dir_alloc() to compare with what it reads.
dt_entry_t dirtable_entry(uint16_t fsid, uint32_t sclust, uint32_t pos);

// ---- Changes (§4.4, §4.5) ----
// `entries` is the directory's size in entries (objsize / 32), for a "too big" mark's test.
// A set of n entries at pos was registered (after create_xdir()). With no table, only a "too
// big" mark's count changes. A table that can't grow is dropped (and the directory marked).
// These, dirtable_drop() and dirtable_mark_offspec() also end a build of the same directory,
// which could otherwise miss the change.
void dirtable_insert(uint16_t fsid, uint32_t sclust, uint16_t key, uint32_t pos, uint32_t n,
                     uint32_t entries);
// The set of n entries at pos was removed. Found by position, not by name. A table that has no
// record at pos, or a clear bit in the set, didn't match the card: dropped.
void dirtable_remove(uint16_t fsid, uint32_t sclust, uint32_t pos, uint32_t n, uint32_t entries);

// ---- Building (§4.6) ----
// Starts a table for the directory, fed by the scan that follows. False (no build): a table or a
// mark exists, or the first chunks couldn't be had (then a mark). One build at a time; a new
// one abandons the old.
bool dirtable_build_begin(uint16_t fsid, uint32_t sclust, uint32_t entries);
// The build's scan has moved the window over `sectors` so far. From DT_MIN_SECTORS on, the build
// may evict other tables for its chunks; before, a chunk that needs an eviction ends the build
// without a mark. If the same scan then passes DT_MIN_SECTORS (keep calling this after the build
// ended), the directory's next build may evict from its start (§4.6).
void dirtable_build_progress(uint32_t sectors);
// Whether a build is going on: false after it failed (too big or no memory), so an extra scan
// for a build on a hit can stop.
bool dirtable_building(void);
// The scan read the set of n entries at pos, whose name has `key`.
void dirtable_build_set(uint16_t key, uint32_t pos, uint32_t n);
// The scan read an entry in use that isn't part of a file's set (hook 2): in use for allocation.
void dirtable_build_used(uint32_t pos);
// The scan ended at entry `end` (the first type-0x00 entry, or the end of the chain) after
// moving the window over `sectors`. Keeps the table if sectors >= DT_MIN_SECTORS (evicting the
// least recently used table if there are DT_MAX). True: kept.
bool dirtable_build_end(uint32_t end, uint32_t sectors);
// Ends the build without a table or a mark (a disk error, a damaged set).
void dirtable_build_abort(void);
// Whether a directory of `entries` entries could have a table at all: its most sets (3 entries
// each) and a bitmap for all its entries fit the budget. The size check before a build on a hit.
bool dirtable_fits(uint32_t entries);

// ---- The cluster map (§4.7) ----
// The build's scan entered cluster idx of the directory (0: the start cluster), number clust.
// In increasing order from 0; anything else leaves the table without a map.
void dirtable_build_cluster(uint32_t idx, uint32_t clust);
// A stretch added cluster idx, number clust (hook 9). Extends the map if idx is the next one it
// lacks; a stretch inside the known chain drops the table.
void dirtable_grew(uint16_t fsid, uint32_t sclust, uint32_t idx, uint32_t clust);
// The known cluster nearest at or before index idx (idx >= 1): true with *at (1..idx) and its
// number. False: no map, or nothing past the start cluster to offer.
bool dirtable_cluster(uint16_t fsid, uint32_t sclust, uint32_t idx, uint32_t *at,
                      uint32_t *clust);

// ---- Dropping ----
// The directory's table didn't match the card (§4.2 step 4): drop it.
void dirtable_drop(uint16_t fsid, uint32_t sclust);
// An in-use entry past the end (§4.3): drop the table and mark the directory off-spec.
void dirtable_mark_offspec(uint16_t fsid, uint32_t sclust);
// A directory with this start cluster was deleted, or the cluster taken by f_mkdir() (§5.3):
// drop its table and its mark.
void dirtable_forget(uint16_t fsid, uint32_t sclust);
// A mount, an unmount or a format (hook 7), or crypt_off(): every table and mark goes. Inside a
// FatFs call only while no table is in use; otherwise deferred to dirtable_leave() (and
// env->busy_drop()).
void dirtable_drop_all(void);
bool dirtable_marked(uint16_t fsid, uint32_t sclust);

// ---- The end of every FatFs call (hook 8, §5.4) ----
typedef enum {
    DT_LEAVE_OK,        // FR_OK and the refusals that come before any change
    DT_LEAVE_DENIED,    // FR_DENIED: drops the tables only if this call wrote
    DT_LEAVE_ERROR,     // anything else: drops the tables
} dt_leave_t;

// This call changed the volume's metadata (a stretch, an insert or remove, a FAT, bitmap or
// directory write).
void dirtable_wrote(void);
// Ends the call: ends a lookup or build still open, drops the tables as `kind` says (and a drop
// deferred by dirtable_drop_all()), clears the "wrote" flag. True if tables were dropped.
bool dirtable_leave(dt_leave_t kind);

// ---- Outside FatFs (§3.3, §3.5) ----
// Memory ran short elsewhere: a refused heap_alloc_reserved() of another tag, TLS admission,
// a Lua script refused memory. Safe from any core and from interrupts: one atomic store. SRAM's
// pressure: ignored when the tables are in a pool of their own (dirtable_env_t.own_pool).
void dirtable_pressure(void);
// An admission found too little memory (heap_reclaim(), core/heaptag.h): pressure, and the poll
// at once, so the tables are freed before it looks again. Core 0's main loop, never inside a
// FatFs call (dirtable_poll() keeps it for later if it is); nothing before dirtable_init().
void dirtable_reclaim(void);
// The same for the pool the tables are in when it isn't SRAM (own_pool: the PSRAM pool), from
// core/heaptag.c's heap_pressure_in() and heap_reclaim_in(); nothing when they are in SRAM (SRAM's
// pressure reaches them then).
void dirtable_pool_pressure(void);
void dirtable_pool_reclaim(void);
// From the main loop (sdcard_poll()), never inside a FatFs call: drops the tables if pressure
// was raised since the last poll, frees tables unused for DT_IDLE_MS, and clears "no memory"
// marks when the heap has room again or they are DT_IDLE_MS old.
void dirtable_poll(void);

typedef struct {
    unsigned tables, marks, maps;
    size_t bytes;                       // counted against the budget, overheads included
    uint32_t records;
    uint32_t builds, kept, evictions, drops, busy_drops;
    uint32_t waits;                     // builds stopped before they might evict (§4.6)
} dirtable_stats_t;
dirtable_stats_t dirtable_stats(void);

#endif
