// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// See cryptoheap.h. Moved from tls/tls.c (tls_init()), docs/design/build-features.md §4.2.

#include "core/cryptoheap.h"

#include <malloc.h>
#include <stddef.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "core/heap.h"
#include "core/heaptag.h"

// Kept apart from HEAP_NET's counter, which these hooks also feed: that one includes the
// application's own SSH, TLS and certificate blocks, and a connection's peak is wolfSSL's alone.
static int64_t heap_now;
static cryptoheap_watch_fn watcher;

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
    }
    return p;
}

static void count_free(void *p) {
    if (p)
        heap_now -= (int64_t)malloc_usable_size(p);
    heap_release(HEAP_NET, p);
}

static void *count_realloc(void *p, size_t n) {
    size_t old = p ? malloc_usable_size(p) : 0;
    void *q = heap_realloc_in(HEAP_NET, HEAP_INTERNAL, p, n);
    if (q || n == 0) {
        size_t got = q ? malloc_usable_size(q) : 0;
        heap_now += (int64_t)got - (int64_t)old;
        note_peak(got);
    }
    return q;
}

void cryptoheap_init(void) {
    wolfSSL_SetAllocators(count_malloc, count_free, count_realloc);
}

int64_t cryptoheap_in_use(void) {
    return heap_now;
}

void cryptoheap_watch(cryptoheap_watch_fn fn) {
    watcher = fn;
}
