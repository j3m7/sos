// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Heap use by feature: see heaptag.h.
//
// The counters are atomic because a tag can be used from both cores at once (Lua's state
// allocates on core 1 while core 0 holds the script's source under the same tag).
//
// A block is in SRAM (newlib's malloc) or in the PSRAM pool (core/psheap.h), told apart by the
// pool's bounds. psheap is reached through weak symbols, so the host tests that link this file
// without core/psheap.c see a board without PSRAM.

#include "core/heaptag.h"

#include "core/heap.h"
#include "core/meter.h"
#include "core/psheap.h"

#include <malloc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static struct {
    atomic_size_t used, peak;   // both pools
    atomic_size_t psram;        // the part of used in the PSRAM pool
} tags[HEAP_TAGS];

static atomic_size_t bulk_fallbacks;

#pragma weak psheap_ready
#pragma weak psheap_owns
#pragma weak psheap_alloc
#pragma weak psheap_alloc_top
#pragma weak psheap_top_fits
#pragma weak psheap_free
#pragma weak psheap_usable
#pragma weak psheap_resize_in_place
#pragma weak psheap_free_bytes
#pragma weak psheap_largest_free
#pragma weak psheap_size
#pragma weak psheap_used_bytes

// All of psheap's functions are in one object: one there means all are.
static bool ps_ready(void) {
    return psheap_ready && psheap_ready();
}

static bool in_ps(const void *p) {
    return psheap_owns && psheap_owns(p);
}

static const char *const names[HEAP_TAGS] = {
    // wolfSSL's and wolfCrypt's allocations (core/cryptoheap.c): SSH's and TLS's, and the
    // core's own crypto (heaptag.h).
    [HEAP_NET] = "ssh/tls",
    [HEAP_LUA] = "lua",
    [HEAP_EDIT] = "editor",
    [HEAP_FILES] = "files",
    [HEAP_HTTP] = "http",
    [HEAP_TIME] = "time",
    [HEAP_PING] = "ping",
    [HEAP_WIFI] = "wifi",
    [HEAP_HEALTH] = "health",
    [HEAP_ZLIB] = "zlib",
    [HEAP_SHELL] = "shell",
    [HEAP_CHAT] = "chat",
    [HEAP_CERTS] = "certs",
    [HEAP_CORE1] = "core1",
    [HEAP_EXT4] = "ext4",
    [HEAP_NATIVE] = "native",
    [HEAP_PYTHON] = "python",
};

// The tags whose only users are a feature's own files (CMakeLists.txt, SOS_SOURCES_<NAME>).
static const bool built[HEAP_TAGS] = {
    [HEAP_NET] = true,
    [HEAP_LUA] = SOS_HAVE_LUA,
    [HEAP_EDIT] = true,
    [HEAP_FILES] = true,
    [HEAP_HTTP] = true,
    [HEAP_TIME] = true,
    [HEAP_PING] = true,
    [HEAP_WIFI] = true,
    [HEAP_HEALTH] = true,
    [HEAP_ZLIB] = true,
    [HEAP_SHELL] = true,                // the console's held command too (shell/console_hold.h)
    [HEAP_CHAT] = true,
    [HEAP_CERTS] = true,                // TLS is always built (build-targets.md: NET always on)
    [HEAP_CORE1] = true,                // the runner is always built (core/core1.c)
    [HEAP_EXT4] = SOS_HAVE_FILES,       // lwext4's allocator (fs/ext4_mem_board.c)
    [HEAP_NATIVE] = SOS_HAVE_NATIVE,
    [HEAP_PYTHON] = SOS_HAVE_PYTHON,
};

// `time`'s count (core/meter.h); most host tests link no meter.c.
#pragma weak meter_heap

// The file system's blocks are no line's: its cache and journal are everybody's, and it frees them
// when a group commits or another command needs the room, so the line that made it take one would
// keep it in its figure for good.
static void count_for_line(heap_tag_t tag, heap_pool_t pool, int32_t n) {
    if (meter_heap && tag != HEAP_EXT4)
        meter_heap(pool == HEAP_POOL_PSRAM, n);
}

static void grew(heap_tag_t tag, heap_pool_t pool, size_t n) {
    count_for_line(tag, pool, (int32_t)n);
    if (pool == HEAP_POOL_PSRAM)
        atomic_fetch_add(&tags[tag].psram, n);
    size_t now = atomic_fetch_add(&tags[tag].used, n) + n;
    size_t peak = atomic_load(&tags[tag].peak);
    while (now > peak && !atomic_compare_exchange_weak(&tags[tag].peak, &peak, now))
        ;
}

static void shrank(heap_tag_t tag, heap_pool_t pool, size_t n) {
    count_for_line(tag, pool, -(int32_t)n);
    atomic_fetch_sub(&tags[tag].used, n);
    if (pool == HEAP_POOL_PSRAM)
        atomic_fetch_sub(&tags[tag].psram, n);
}

heap_pool_t heap_pool_of(const void *p) {
    return in_ps(p) ? HEAP_POOL_PSRAM : HEAP_POOL_SRAM;
}

void *heap_alloc(heap_tag_t tag, size_t n) {
    void *p = malloc(n);
    if (p)
        grew(tag, HEAP_POOL_SRAM, malloc_usable_size(p));
    return p;
}

void *heap_zalloc(heap_tag_t tag, size_t n) {
    void *p = calloc(1, n);
    if (p)
        grew(tag, HEAP_POOL_SRAM, malloc_usable_size(p));
    return p;
}

size_t heap_usable(void *p) {
    return in_ps(p) ? psheap_usable(p) : malloc_usable_size(p);
}

void heap_release(heap_tag_t tag, void *p) {
    if (!p)
        return;
    if (in_ps(p)) {
        shrank(tag, HEAP_POOL_PSRAM, psheap_usable(p));
        psheap_free(p);
        return;
    }
    shrank(tag, HEAP_POOL_SRAM, malloc_usable_size(p));
    free(p);
}

// A PSRAM block grows or shrinks where it is, or moves within the pool: psheap's lock is held
// for each step but not across the copy, which may be megabytes (psram.md §4.6).
static void *ps_realloc(heap_tag_t tag, void *p, size_t n) {
    size_t old = psheap_usable(p);
    void *q = psheap_resize_in_place(p, n);
    if (q) {
        size_t now = psheap_usable(q);
        if (now > old)
            grew(tag, HEAP_POOL_PSRAM, now - old);
        else
            shrank(tag, HEAP_POOL_PSRAM, old - now);
        return q;
    }
    q = psheap_alloc(n);
    if (!q)
        return NULL;                        // p is still allocated, still counted
    memcpy(q, p, old < n ? old : n);
    psheap_free(p);
    // The net change once p is gone, as the SRAM path counts a moving realloc: the peak doesn't
    // see both blocks.
    size_t now = psheap_usable(q);
    if (now > old)
        grew(tag, HEAP_POOL_PSRAM, now - old);
    else
        shrank(tag, HEAP_POOL_PSRAM, old - now);
    return q;
}

void *heap_realloc(heap_tag_t tag, void *p, size_t n) {
    if (n == 0) {
        heap_release(tag, p);
        return NULL;
    }
    if (p && in_ps(p))
        return ps_realloc(tag, p, n);
    size_t old = p ? malloc_usable_size(p) : 0;
    void *q = realloc(p, n);
    if (!q)
        return NULL;                        // p is still allocated, still counted
    size_t now = malloc_usable_size(q);
    if (now > old)
        grew(tag, HEAP_POOL_SRAM, now - old);
    else
        shrank(tag, HEAP_POOL_SRAM, old - now);
    return q;
}

// heap_free() and heap_largest_free() are core/heap.c's on the board; the host tests link no
// heap.c (weak: NULL there).
#pragma weak heap_free
#pragma weak heap_largest_free
#pragma weak heap_info

// TLS connections still opening: written on core 0, read on either core (one word).
static volatile uint32_t opening;

void heap_reserve_opening(unsigned n) {
    opening = n;
}

size_t heap_reserve(void) {
    return (size_t)HEAP_RESERVE * (1 + opening);
}

size_t heap_reserve_opening_share(void) {
    return (size_t)HEAP_RESERVE * opening;
}

// n more bytes leave heap_reserve() free.
static bool room_for(size_t n) {
    if (!heap_free)
        return true;
    size_t free_now = heap_free(), keep = heap_reserve();
    return free_now >= n && free_now - n >= keep;
}

bool heap_admits(size_t need) {
    return !heap_free || heap_free() >= need;
}

void *heap_alloc_reserved(heap_tag_t tag, size_t n) {
    return room_for(n) ? heap_alloc(tag, n) : NULL;
}

void *heap_realloc_reserved(heap_tag_t tag, void *p, size_t n) {
    if (p && in_ps(p))
        return heap_realloc(tag, p, n);     // the PSRAM pool has no reserve (psram.md §4.3)
    // A block that grows may move: realloc then holds the old and the new block together until
    // it has copied, so the room asked for is all of n, not n - old (as lua_mem.c counts).
    size_t old = p ? malloc_usable_size(p) : 0;
    if (n > old && !room_for(n))
        return NULL;
    return heap_realloc(tag, p, n);
}

void *heap_alloc_or_reclaim(heap_tag_t tag, size_t n) {
    return heap_alloc_reserved(tag, n);
}

void *heap_realloc_or_reclaim(heap_tag_t tag, void *p, size_t n) {
    return heap_realloc_reserved(tag, p, n);
}

// HEAP_NET is wolfSSL's: keys and session state, internal (psram.md §4.5). A refused class is a
// programming error: a test build stops at once, any other build keeps it in SRAM.
static heap_class_t allowed(heap_tag_t tag, heap_class_t cls) {
    if (tag == HEAP_NET && cls == HEAP_BULK) {
#if defined(SOS_TEST_COMMANDS)
        abort();
#endif
        return HEAP_INTERNAL;
    }
    return cls;
}

static void *bulk_ps(heap_tag_t tag, size_t n, bool zero) {
    if (!ps_ready())
        return NULL;
    void *p = psheap_alloc(n);
    if (p) {
        size_t got = psheap_usable(p);
        if (zero)
            memset(p, 0, got);
        grew(tag, HEAP_POOL_PSRAM, got);
    }
    return p;
}

// More than the whole SRAM heap: refused at once. heap_info() is core/heap.c's (weak).
static bool beyond_sram(size_t n) {
    return heap_info && n > heap_info().total;
}

// A HEAP_BULK request in SRAM: always keeping the reserve (§4.3).
static void *bulk_fallback(heap_tag_t tag, size_t n, bool zero) {
    atomic_fetch_add(&bulk_fallbacks, 1);
    if (beyond_sram(n) || !room_for(n))
        return NULL;
    return zero ? heap_zalloc(tag, n) : heap_alloc(tag, n);
}

void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (allowed(tag, cls) != HEAP_BULK)
        return heap_alloc(tag, n);
    void *p = bulk_ps(tag, n, false);
    return p ? p : bulk_fallback(tag, n, false);
}

void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (allowed(tag, cls) != HEAP_BULK)
        return heap_zalloc(tag, n);
    void *p = bulk_ps(tag, n, true);
    return p ? p : bulk_fallback(tag, n, true);
}

static void *bulk_unreserved(heap_tag_t tag, size_t n, bool zero) {
    if (allowed(tag, HEAP_BULK) == HEAP_BULK && ps_ready()) {
        void *p = bulk_ps(tag, n, zero);
        if (p)
            return p;
        atomic_fetch_add(&bulk_fallbacks, 1);
    }
    return zero ? heap_zalloc(tag, n) : heap_alloc(tag, n);
}

void *heap_alloc_bulk_unreserved(heap_tag_t tag, size_t n) {
    return bulk_unreserved(tag, n, false);
}

void *heap_zalloc_bulk_unreserved(heap_tag_t tag, size_t n) {
    return bulk_unreserved(tag, n, true);
}

void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (allowed(tag, cls) != HEAP_BULK)
        return heap_alloc_reserved(tag, n);
    void *p = bulk_ps(tag, n, false);
    return p ? p : bulk_fallback(tag, n, false);
}

void *heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return heap_alloc_reserved_in(tag, cls, n);
}

#ifdef SOS_CODE_IN_FLASH
bool (*heap_psram_short)(size_t n);
static bool gives_way(size_t n) { return heap_psram_short && heap_psram_short(n); }
#else
static bool gives_way(size_t n) { (void)n; return false; }
#endif

void *heap_alloc_from(heap_tag_t tag, heap_pool_t pool, size_t n) {
    if (pool == HEAP_POOL_SRAM)
        return heap_alloc(tag, n);
    // HEAP_NET never in PSRAM: as allowed() rules for HEAP_BULK (a test build stops).
    if (allowed(tag, HEAP_BULK) != HEAP_BULK)
        return NULL;
    void *p = bulk_ps(tag, n, false);
    return p || !gives_way(n) ? p : bulk_ps(tag, n, false);
}

void *heap_realloc_in(heap_tag_t tag, heap_class_t cls, void *p, size_t n) {
    if (!p && n)
        return heap_alloc_in(tag, cls, n);
    // A HEAP_BULK block that fell back to SRAM keeps the reserve as it grows (§4.3: whichever
    // function was called); all of n, as heap_realloc_reserved() counts a block that may move.
    if (p && n && allowed(tag, cls) == HEAP_BULK && !in_ps(p) && n > malloc_usable_size(p) &&
        (beyond_sram(n) || !room_for(n)))
        return NULL;
    return heap_realloc(tag, p, n);
}

void *heap_alloc_psram_top(heap_tag_t tag, size_t n) {
    if (allowed(tag, HEAP_BULK) != HEAP_BULK || !ps_ready())
        return NULL;
    void *p = psheap_alloc_top(n);
    if (!p && gives_way(n))
        p = psheap_alloc_top(n);
    if (p)
        grew(tag, HEAP_POOL_PSRAM, psheap_usable(p));
    return p;
}

bool heap_psram_top_fits(size_t n) {
    return ps_ready() && (psheap_top_fits(n) || (gives_way(n) && psheap_top_fits(n)));
}

bool heap_pool_ready(heap_pool_t pool) {
    return pool == HEAP_POOL_SRAM || (pool == HEAP_POOL_PSRAM && ps_ready());
}

size_t heap_pool_free(heap_pool_t pool) {
    if (pool == HEAP_POOL_SRAM)
        return heap_free ? heap_free() : 0;
    return ps_ready() ? psheap_free_bytes() : 0;
}

size_t heap_pool_largest_free(heap_pool_t pool) {
    if (pool == HEAP_POOL_SRAM)
        return heap_largest_free ? heap_largest_free() : 0;
    return ps_ready() ? psheap_largest_free() : 0;
}

heap_pool_info_t heap_pool_info(heap_pool_t pool) {
    heap_pool_info_t i = {0};
    if (pool == HEAP_POOL_SRAM && heap_info) {
        heap_info_t h = heap_info();
        i.total = h.total;
        i.used = h.used;
    } else if (pool == HEAP_POOL_PSRAM && ps_ready()) {
        i.total = psheap_size();
        i.used = psheap_used_bytes();
    } else {
        return i;
    }
    i.free = i.total > i.used ? i.total - i.used : 0;
    i.largest = heap_pool_largest_free(pool);
    return i;
}

void heap_bulk_fell_back(void) {
    atomic_fetch_add(&bulk_fallbacks, 1);
}

size_t heap_bulk_fallbacks(void) {
    return atomic_load(&bulk_fallbacks);
}

size_t heap_bulk_sram(size_t bulk) {
    if (bulk && ps_ready() && psheap_largest_free() >= bulk + HEAP_BULK_SLACK)
        return 0;
    return bulk;
}

char *heap_strdup(heap_tag_t tag, const char *s) {
    size_t n = strlen(s) + 1;
    char *p = heap_alloc(tag, n);
    if (p)
        memcpy(p, s, n);
    return p;
}

const char *heap_tag_name(heap_tag_t tag) {
    return names[tag];
}

bool heap_tag_built(heap_tag_t tag) {
    return built[tag];
}

size_t heap_tag_used(heap_tag_t tag) {
    return atomic_load(&tags[tag].used);
}

size_t heap_tag_used_in(heap_tag_t tag, heap_pool_t pool) {
    size_t ps = atomic_load(&tags[tag].psram);
    if (pool == HEAP_POOL_PSRAM)
        return ps;
    size_t all = atomic_load(&tags[tag].used);
    // Read apart: a PSRAM block that grows or moves on the other core between the two loads
    // shows here as SRAM for a moment. Only `mem` and heap-sum read it, and heap-sum takes a
    // second reading before it decides; never below 0.
    return all > ps ? all - ps : 0;
}

size_t heap_tag_peak(heap_tag_t tag) {
    return atomic_load(&tags[tag].peak);
}
