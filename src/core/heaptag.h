// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_HEAPTAG_H
#define SOS_HEAPTAG_H

#include <stdbool.h>
#include <stddef.h>

// Heap use by feature, for `mem`: malloc and friends with a tag naming what the memory is for.
// Each tag keeps the bytes it holds now and the most it has held. A block is counted at the size
// its pool really gave it (malloc_usable_size, or psheap_usable for the PSRAM pool), so freeing
// needs no size and blocks carry no header; the pools' own bookkeeping per block isn't counted.
// Pure C, safe from both cores.
typedef enum {
    HEAP_NET,       // SSH and TLS: all of wolfSSL/wolfSSH (but SFTP's large buffers in PSRAM:
                    // HEAP_FILES), session buffers, SFTP files.
                    // Named "ssh/tls".
                    // wolfCrypt's hooks don't say who asks, so its other users count here too,
                    // network or not: card encryption, sealed records, passwords, the RNG
    HEAP_LUA,       // the script's state and its source
    HEAP_EDIT,      // the editor's text, the pager's, and the shell's pipeline buffers; the
                    // captures, pipe rings and glob lists are bulk (docs/design/psram.md §5)
    HEAP_FILES,     // ls, cat, cp, format, sha256sum, gunzip's buffers; in PSRAM, SFTP's large
                    // buffers too (core/cryptoheap.h)
    HEAP_HTTP,      // http requests
    HEAP_TIME,      // NTS time sync
    HEAP_PING,      // ping runs
    HEAP_WIFI,      // what a scan heard: names while an SSID question's Tab wants them, `wifi scan`'s list
    HEAP_HEALTH,    // `health full`: the RAM test's blocks and the image hash's context
    HEAP_ZLIB,      // zlib's state and window: gunzip, zcat (files/gz.h), gzip (files/gzw.h)
    HEAP_SHELL,     // the SSH sessions' shells, allocated at login (docs/design/ssh-detach.md),
                    // and the console's password shell and held output while a command is held
                    // behind its lock (shell/console_hold.h), and a running script's state
                    // (shell/script.h); the shells internal, the detached shells' output and
                    // cron's task runner bulk (docs/design/psram.md §4.5)
    HEAP_CHAT,      // wall and chat's message ring, while chat is in use (chat/chat.h)
    HEAP_CERTS,     // certificates, public data (docs/design/psram.md §4.5): the extra roots'
                    // file and its DER (tls/certstore.c, certbundle.c, certchain.c) and the
                    // `cert add` job (tls/certadd.c). Keys and the TLS connections stay HEAP_NET.
                    // All bulk (psram.md §5), `tls roots add`'s stage and new file too (the
                    // card layer takes PSRAM buffers through SRAM, fs/fs.h). Named "certs"
    HEAP_CORE1,     // core 1's stack while core 1 is up, whatever it runs (core/core1.h)
    HEAP_EXT4,      // the ext4 file system: lwext4's cache blocks and state (fs/ext4_mem.h);
                    // block-sized ones bulk (docs/design/ext4.md §5.4)
    HEAP_NATIVE,    // a native program while it runs: its memory (bulk) and what core 1 shares with
                    // core 0 (native/run_host.c)
    HEAP_PYTHON,    // a Python script while it runs: its heap (bulk) and what core 1 shares with core 0
                    // (python/py_lang.c)
    HEAP_TAGS
} heap_tag_t;

// Like malloc, calloc(1, n), realloc and free. A block must be resized and released under the
// tag it was allocated with. heap_realloc() to 0 bytes releases and returns NULL.
void *heap_alloc(heap_tag_t tag, size_t n);
void *heap_zalloc(heap_tag_t tag, size_t n);
void *heap_realloc(heap_tag_t tag, void *p, size_t n);
// The same, but NULL (nothing allocated, p kept) when the heap would then have less than
// HEAP_RESERVE (core/heap.h) free: for buffers a shell keeps open-ended (#541). A growing block
// needs room for all of its new size (it may move, and both are held while it copies). A host build
// without core/heap.c always has room (heap_free() is weak here), unless a test provides it.
void *heap_alloc_reserved(heap_tag_t tag, size_t n);
void *heap_realloc_reserved(heap_tag_t tag, void *p, size_t n);
// The room those leave: HEAP_RESERVE, and HEAP_RESERVE more for each TLS connection still
// opening (#763). tls_admit() let each of those in on 64 KB of its own that its handshake has yet
// to take, so a buffer or a script that grows meanwhile mustn't count on it. Set by the TLS
// layer (tls.c) whenever a connection opens, gets through its handshake or closes.
void heap_reserve_opening(unsigned n);
size_t heap_reserve(void);
// The part of heap_reserve() for those connections (0 with none opening): what an admission
// with a keep of its own adds to it, so it doesn't take their room either (#914).
size_t heap_reserve_opening_share(void);
void heap_release(heap_tag_t tag, void *p);
// An admission's test: true if heap_free() is at least `need`. True in a host build without
// core/heap.c.
bool heap_admits(size_t need);
// heap_alloc_reserved() and heap_realloc_reserved() under the names their callers know (#1081).
// They once gave the directory tables' memory back and tried again; with the tables gone
// (docs/design/ext4.md §17, step 4) they are the same calls. A refused realloc leaves p as it was.
void *heap_alloc_or_reclaim(heap_tag_t tag, size_t n);
void *heap_realloc_or_reclaim(heap_tag_t tag, void *p, size_t n);
char *heap_strdup(heap_tag_t tag, const char *s);

// Where memory goes (docs/design/psram.md §4.1): the caller says how it's used, the board says
// where that is. The functions above are HEAP_FAST's.
typedef enum {
    HEAP_FAST,      // SRAM: everything until a call site says otherwise
    HEAP_BULK,      // large and streamed or cold: the PSRAM pool when the board has one with
                    // room, else SRAM (a fallback, counted, always keeping HEAP_RESERVE)
    HEAP_INTERNAL,  // never PSRAM, whatever a later policy says: secrets, DMA targets, data an
                    // interrupt handler reads
} heap_class_t;

// The pools a block can be in. A board without PSRAM (the Pico 2 W) has only SRAM.
typedef enum {
    HEAP_POOL_SRAM,
    HEAP_POOL_PSRAM,
    HEAP_POOLS
} heap_pool_t;

// heap_alloc() and its family with a class. A HEAP_BULK request the PSRAM pool can't meet goes to
// SRAM as heap_alloc_reserved() would, whichever of these was called: never into HEAP_RESERVE.
// The PSRAM pool has no reserve (§4.3). HEAP_NET may not ask for HEAP_BULK (§4.5): that is a
// programming error, which stops a test build (SOS_TEST_COMMANDS) and goes to SRAM in any other.
void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
// HEAP_BULK for a block that took no reserve before it moved (heap_alloc()): the pool, or else
// SRAM as heap_alloc() takes it, reserve or not. A board with no pool
// gets exactly heap_alloc(), so a Pico 2 W behaves as before (§4.3); a fallback from a pool is
// counted (heap_bulk_fallbacks()).
void *heap_alloc_bulk_unreserved(heap_tag_t tag, size_t n);
void *heap_zalloc_bulk_unreserved(heap_tag_t tag, size_t n);
// realloc for an allocator that starts from NULL (Lua's): with p NULL, heap_alloc_in(); with a
// block, heap_realloc() (cls is ignored: a block stays in its pool).
void *heap_realloc_in(heap_tag_t tag, heap_class_t cls, void *p, size_t n);

// From one pool only, never the other: for what must test or fill that pool (the `psram` health
// checks, `mem hold psram`) and for a program that chooses its pool when it starts (§4.3). SRAM
// is heap_alloc()'s (no reserve kept: the caller judges its room); PSRAM is the pool's, NULL on a
// board without one. Neither counts as a fallback.
void *heap_alloc_from(heap_tag_t tag, heap_pool_t pool, size_t n);
#ifdef SOS_CODE_IN_FLASH
// Asked when the pool has no room for heap_alloc_from(), heap_alloc_psram_top() or heap_psram_top_fits(), which only the main loop
// calls, with the bytes that are wanted: true if something was given back and they fit now, and then it is tried once more. NULL: nobody has anything to spare.
extern bool (*heap_psram_short)(size_t n);
#endif
// From PSRAM only, from the end of the free block found (psheap_alloc_top()): a script's arena.
void *heap_alloc_psram_top(heap_tag_t tag, size_t n);
// Whether it would serve n bytes now (psheap_top_fits()).
bool heap_psram_top_fits(size_t n);

// The pool a block is in, by the PSRAM pool's bounds as set up at boot (§4.2): heap_release(),
// heap_realloc() and the counters use it, so those take no class. A block stays in its pool: a
// PSRAM block that can't grow fails (NULL, kept) rather than moving to SRAM. Its _reserved and
// _or_reclaim resizes only need the pool to have room.
heap_pool_t heap_pool_of(const void *p);
// The bytes a block really has, in either pool (malloc_usable_size() for one in SRAM).
size_t heap_usable(void *p);
// Has this board a PSRAM pool (set up at boot)?
bool heap_pool_ready(heap_pool_t pool);
// A pool's free bytes and the largest request it surely meets now: SRAM's are heap_free() and
// heap_largest_free() (core/heap.h); 0 for a pool the board hasn't.
size_t heap_pool_free(heap_pool_t pool);
size_t heap_pool_largest_free(heap_pool_t pool);
// HEAP_BULK requests that went to SRAM since boot: every one on a board without PSRAM.
size_t heap_bulk_fallbacks(void);
// Counts one more, for a caller that asked the pool itself (heap_alloc_from()) and went to SRAM its
// own way: core/cryptoheap.c.
void heap_bulk_fell_back(void);
// The part of `bulk` bytes of HEAP_BULK requests, about to be made, that would land in SRAM now:
// none when the PSRAM pool's largest free block holds them all (with HEAP_BULK_SLACK for the
// blocks' headers), else all of them. For an admission check that guards SRAM (psram.md §4.3):
// it asks heap_admits() for its SRAM part plus this, not for the whole.
#define HEAP_BULK_SLACK 1024u
size_t heap_bulk_sram(size_t bulk);
// A pool's figures together, for `mem` and sos.mem(): total and used bytes (used includes the
// pool's per-block bookkeeping), free (total - used) and the largest request it surely meets.
// All 0 for a pool the board hasn't.
typedef struct {
    size_t total, used, free, largest;
} heap_pool_info_t;
heap_pool_info_t heap_pool_info(heap_pool_t pool);

const char *heap_tag_name(heap_tag_t tag);
bool heap_tag_built(heap_tag_t tag);        // false: its feature is left out of this build, so
                                            // `mem` and Lua's sos.mem() don't list it
size_t heap_tag_used(heap_tag_t tag);       // bytes held now, both pools
size_t heap_tag_peak(heap_tag_t tag);       // the most held at once since boot, both pools
size_t heap_tag_used_in(heap_tag_t tag, heap_pool_t pool);  // the part of heap_tag_used() there

#endif
