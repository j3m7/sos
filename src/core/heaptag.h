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
    HEAP_NET,       // SSH and TLS: all of wolfSSL/wolfSSH, session buffers, SFTP files.
                    // Named "ssh/tls".
                    // wolfCrypt's hooks don't say who asks, so its other users count here too,
                    // network or not: card encryption, sealed records, passwords, the RNG
    HEAP_LUA,       // the script's state and its source
    HEAP_EDIT,      // the editor's text, the pager's, and the shell's pipeline buffers; the
                    // captures, pipe rings and glob lists are bulk (docs/design/psram.md §5)
    HEAP_FILES,     // ls, cat, cp, format, sd check, sha256sum, gunzip's buffers
    HEAP_HTTP,      // http requests
    HEAP_TIME,      // NTS time sync
    HEAP_PING,      // ping runs
    HEAP_WIFI,      // network names a scan heard, while an SSID question wants them for Tab
    HEAP_HEALTH,    // `health full`: the RAM test's blocks and the image hash's context
    HEAP_ZLIB,      // zlib's state and window: gunzip, zcat (files/gz.h), gzip (files/gzw.h)
    HEAP_SHELL,     // the SSH sessions' shells, allocated at login (docs/design/ssh-detach.md),
                    // and the console's password shell and held output while a command is held
                    // behind its lock (shell/console_hold.h), and a running script's state
                    // (shell/script.h); the shells internal, the detached shells' output and
                    // cron's task runner bulk (docs/design/psram.md §4.5)
    HEAP_MAIL,      // a mail command's session: the IMAP parser and buffers (src/mail/)
    HEAP_DIRTABLE,  // the directory tables (files/dirtable.h): a cache, given back under pressure
    HEAP_CHAT,      // wall and chat's message ring, while chat is in use (chat/chat.h)
    HEAP_CERTS,     // certificates, public data (docs/design/psram.md §4.5): the extra roots'
                    // file and its DER (tls/certstore.c, certbundle.c, certchain.c) and the
                    // `cert add` job (tls/certadd.c). Keys and the TLS connections stay HEAP_NET.
                    // All bulk (psram.md §5); `tls roots add`'s stage and new file, which a file
                    // write reads, only where fs/fs.h's FS_BUFFERS_IN_PSRAM. Named "certs"
    HEAP_CORE1,     // core 1's stack while core 1 is up, whatever it runs (core/core1.h)
    HEAP_EXT4,      // the ext4 file system: lwext4's cache blocks and state (fs/ext4_mem.h);
                    // block-sized ones bulk (docs/design/ext4.md §5.4)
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
// Memory was refused somewhere: the directory tables give theirs back at the next main-loop poll
// (docs/design/dir-table.md §3.5). heap_alloc_reserved() and heap_realloc_reserved() call it for
// every tag but HEAP_DIRTABLE; Lua's allocator calls it itself (core 1). One atomic
// store, safe from either core and from interrupts; nothing in a build without the tables.
void heap_pressure(void);
// The directory tables give their memory back now rather than at the next poll, so they are never
// the reason a job is refused (docs/design/dir-table.md §3.5). Only on core 0's main loop: on core
// 1 or in an interrupt handler it raises pressure and they go at the next poll (#1088); while a
// table is in use (a build or a lookup, inside a FatFs call) dirtable_poll() keeps the pressure
// for after it. Nothing in a build without the tables.
void heap_reclaim(void);
// An admission's test: true if heap_free() is at least `need`; if it isn't, heap_reclaim() and
// look again. True in a host build without core/heap.c.
bool heap_admits(size_t need);
// heap_alloc_reserved() and heap_realloc_reserved() that, when refused, heap_reclaim() and try
// once more, so on core 0's main loop the directory tables are never the reason they fail (#1081,
// #1088); anywhere else the second try finds what the first did. A refused realloc leaves p as
// it was.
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

// The same per pool (psram.md §4.3, "pressure is per pool"): SRAM's are heap_pressure() and
// heap_reclaim(); the PSRAM pool's reach only what is in it (the directory tables on a board with
// one, files/dirtable.h's own_pool), for a `lua -p` script refused PSRAM. Same rules of where
// they may be called.
void heap_pressure_in(heap_pool_t pool);
void heap_reclaim_in(heap_pool_t pool);

// heap_alloc() and its family with a class. A HEAP_BULK request the PSRAM pool can't meet goes to
// SRAM as heap_alloc_reserved() would, whichever of these was called: never into HEAP_RESERVE.
// The PSRAM pool has no reserve (§4.3), and a refusal there raises no pressure (the directory
// tables are in SRAM). HEAP_NET may not ask for HEAP_BULK (§4.5): that is a programming error,
// which stops a test build (SOS_TEST_COMMANDS) and goes to SRAM in any other.
void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
// HEAP_BULK for a block that took no reserve before it moved (heap_alloc()): the pool, or else
// SRAM as heap_alloc() takes it, reserve or not, with no pressure raised. A board with no pool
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
// board without one. Neither counts as a fallback or raises pressure.
void *heap_alloc_from(heap_tag_t tag, heap_pool_t pool, size_t n);

// The pool a block is in, by the PSRAM pool's bounds as set up at boot (§4.2): heap_release(),
// heap_realloc() and the counters use it, so those take no class. A block stays in its pool: a
// PSRAM block that can't grow fails (NULL, kept) rather than moving to SRAM. Its _reserved and
// _or_reclaim resizes only need the pool to have room.
heap_pool_t heap_pool_of(const void *p);
// Has this board a PSRAM pool (set up at boot)?
bool heap_pool_ready(heap_pool_t pool);
// A pool's free bytes and the largest request it surely meets now: SRAM's are heap_free() and
// heap_largest_free() (core/heap.h); 0 for a pool the board hasn't.
size_t heap_pool_free(heap_pool_t pool);
size_t heap_pool_largest_free(heap_pool_t pool);
// HEAP_BULK requests that went to SRAM since boot: every one on a board without PSRAM.
size_t heap_bulk_fallbacks(void);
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
