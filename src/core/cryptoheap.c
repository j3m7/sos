// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// See cryptoheap.h. Moved from tls/tls.c (tls_init()), docs/design/build-features.md §4.2.

#include "core/cryptoheap.h"

#include <malloc.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "core/heap.h"
#include "core/heaptag.h"

// Kept apart from HEAP_NET's counter, which these hooks also feed: that one includes the
// application's own SSH, TLS and certificate blocks, and a connection's peak is wolfSSL's alone.
static int64_t heap_now;
static cryptoheap_watch_fn watcher;
static uint32_t refused;

static void note_peak(size_t block) {
    if (watcher)
        watcher(heap_now, block);
}

static void *count_malloc(size_t n) {
    void *p = heap_alloc_in(HEAP_NET, HEAP_INTERNAL, n);    // wolfSSL's: secret (psram.md §3.3)
    if (p) {
        size_t got = malloc_usable_size(p);
        heap_now += (int64_t)got;
        note_peak(got);
    } else {
        refused++;
    }
    return p;
}

// A block of cryptoheap_alloc_bulk()'s in the PSRAM pool: HEAP_FILES's, and not in heap_now.
static bool in_pool(const void *p) {
    return p && heap_pool_of(p) == HEAP_POOL_PSRAM;
}

static void count_free(void *p) {
    if (in_pool(p)) {
        wc_ForceZero(p, heap_usable(p));    // wolfSSH wipes most of its buffers, not all
        heap_release(HEAP_FILES, p);
        return;
    }
    if (p)
        heap_now -= (int64_t)malloc_usable_size(p);
    heap_release(HEAP_NET, p);
}

static void *count_realloc(void *p, size_t n) {
    if (in_pool(p)) {                       // nothing resizes one today: a new block, the old wiped
        void *q = NULL;
        if (n) {
            size_t old = heap_usable(p);
            q = cryptoheap_alloc_bulk(n);
            if (!q)
                return NULL;                // p is kept
            memcpy(q, p, old < n ? old : n);
        }
        count_free(p);
        return q;
    }
    size_t old = p ? malloc_usable_size(p) : 0;
    void *q = heap_realloc_in(HEAP_NET, HEAP_INTERNAL, p, n);
    if (q || n == 0) {
        size_t got = q ? malloc_usable_size(q) : 0;
        heap_now += (int64_t)got - (int64_t)old;
        note_peak(got);
    } else {
        refused++;
    }
    return q;
}

void *cryptoheap_alloc_bulk(size_t n) {
    if (n >= CRYPTOHEAP_BULK_MIN && heap_pool_ready(HEAP_POOL_PSRAM)) {
        void *p = heap_alloc_from(HEAP_FILES, HEAP_POOL_PSRAM, n);
        if (p)
            return p;
        heap_bulk_fell_back();
    }
    return count_malloc(n);
}

void cryptoheap_init(void) {
    wolfSSL_SetAllocators(count_malloc, count_free, count_realloc);
}

int64_t cryptoheap_in_use(void) {
    return heap_now;
}

uint32_t cryptoheap_refused(void) {
    return refused;
}

cryptoheap_watch_fn cryptoheap_watch(cryptoheap_watch_fn fn) {
    cryptoheap_watch_fn before = watcher;
    watcher = fn;
    return before;
}
