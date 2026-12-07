// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Heap use by feature: see heaptag.h.
//
// The counters are atomic because a tag can be used from both cores at once (Lua's state
// allocates on core 1 while core 0 holds the script's source under the same tag).

#include "core/heaptag.h"

#include "core/heap.h"

#include <malloc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static struct {
    atomic_size_t used, peak;
} tags[HEAP_TAGS];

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
    [HEAP_MAIL] = "mail",
    [HEAP_DIRTABLE] = "dirtable",
    [HEAP_CHAT] = "chat",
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
    [HEAP_MAIL] = SOS_HAVE_MAIL,
    [HEAP_DIRTABLE] = SOS_HAVE_DIRTABLE,
    [HEAP_CHAT] = true,
};

static void grew(heap_tag_t tag, size_t n) {
    size_t now = atomic_fetch_add(&tags[tag].used, n) + n;
    size_t peak = atomic_load(&tags[tag].peak);
    while (now > peak && !atomic_compare_exchange_weak(&tags[tag].peak, &peak, now))
        ;
}

static void shrank(heap_tag_t tag, size_t n) {
    atomic_fetch_sub(&tags[tag].used, n);
}

void *heap_alloc(heap_tag_t tag, size_t n) {
    void *p = malloc(n);
    if (p)
        grew(tag, malloc_usable_size(p));
    return p;
}

void *heap_zalloc(heap_tag_t tag, size_t n) {
    void *p = calloc(1, n);
    if (p)
        grew(tag, malloc_usable_size(p));
    return p;
}

void heap_release(heap_tag_t tag, void *p) {
    if (!p)
        return;
    shrank(tag, malloc_usable_size(p));
    free(p);
}

void *heap_realloc(heap_tag_t tag, void *p, size_t n) {
    if (n == 0) {
        heap_release(tag, p);
        return NULL;
    }
    size_t old = p ? malloc_usable_size(p) : 0;
    void *q = realloc(p, n);
    if (!q)
        return NULL;                        // p is still allocated, still counted
    size_t now = malloc_usable_size(q);
    if (now > old)
        grew(tag, now - old);
    else
        shrank(tag, old - now);
    return q;
}

// heap_free() is core/heap.c's on the board; the host tests link no heap.c (weak: NULL there).
#pragma weak heap_free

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

// files/dirtable.c's, in a build with the tables; weak, so builds and host tests without them link.
#pragma weak dirtable_pressure
void dirtable_pressure(void);

void heap_pressure(void) {
    if (dirtable_pressure)
        dirtable_pressure();
}

#pragma weak dirtable_reclaim
void dirtable_reclaim(void);

// core/heap.c's on the board; a host test may define it (weak: NULL, the main thread, otherwise).
#pragma weak heap_main_thread

// Off core 0's main loop (core 1, an interrupt handler: lwIP's callbacks) the tables aren't
// touched: pressure only, as a refusal raises, and they go at the next poll (#1088). On it,
// dirtable_poll() keeps the pressure for later itself while a table is in use (a build or a
// lookup inside a FatFs call), and drops them otherwise, inside a FatFs call too (§5.4).
void heap_reclaim(void) {
    if (heap_main_thread && !heap_main_thread()) {
        heap_pressure();
        return;
    }
    if (dirtable_reclaim)
        dirtable_reclaim();
}

bool heap_admits(size_t need) {
    if (!heap_free || heap_free() >= need)
        return true;
    heap_reclaim();
    return heap_free() >= need;
}

// A refusal for another tag tells the tables to give their memory back; theirs doesn't (a table
// that can't grow just isn't made, files/dirtable.h).
static bool room_for_tag(heap_tag_t tag, size_t n) {
    if (room_for(n))
        return true;
    if (tag != HEAP_DIRTABLE)
        heap_pressure();
    return false;
}

void *heap_alloc_reserved(heap_tag_t tag, size_t n) {
    return room_for_tag(tag, n) ? heap_alloc(tag, n) : NULL;
}

void *heap_realloc_reserved(heap_tag_t tag, void *p, size_t n) {
    // A block that grows may move: realloc then holds the old and the new block together until
    // it has copied, so the room asked for is all of n, not n - old (as lua_mem.c counts).
    size_t old = p ? malloc_usable_size(p) : 0;
    if (n > old && !room_for_tag(tag, n))
        return NULL;
    return heap_realloc(tag, p, n);
}

void *heap_alloc_or_reclaim(heap_tag_t tag, size_t n) {
    void *p = heap_alloc_reserved(tag, n);
    if (!p) {
        heap_reclaim();
        p = heap_alloc_reserved(tag, n);
    }
    return p;
}

void *heap_realloc_or_reclaim(heap_tag_t tag, void *p, size_t n) {
    void *q = heap_realloc_reserved(tag, p, n);
    if (!q) {
        heap_reclaim();
        q = heap_realloc_reserved(tag, p, n);
    }
    return q;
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

size_t heap_tag_peak(heap_tag_t tag) {
    return atomic_load(&tags[tag].peak);
}
