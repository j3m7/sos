// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Heap figures, and newlib's malloc lock.
//
// The SDK's pico_malloc wraps malloc, calloc, realloc and free in its own mutex, so the two cores
// never allocate at once. But mallinfo() isn't wrapped: it walks malloc's free lists under
// newlib's __malloc_lock(), which by default does nothing. Reading the figures on core 0 while
// a Lua script on core 1 is inside realloc could then follow a pointer that has just become a
// script's data. So __malloc_lock()/__malloc_unlock() take a recursive mutex here (recursive
// because newlib's realloc calls malloc with the lock held); newlib calls them in malloc, free,
// realloc and mallinfo. Inside the SDK's wrappers it's the second lock taken, always in that
// order, and mallinfo takes only this one, so they can't deadlock. Nothing allocates from an
// interrupt: lwIP uses its own pools, the SSH accept callback leaves its allocations to the main
// loop, the TLS callbacks only fill a buffer allocated beforehand, and log_msg() formats with
// the SDK's printf, which doesn't allocate. If something ever did, it couldn't deadlock here
// either: the mutex's owner is the core, so an interrupt on the core holding it passes through
// (unprotected, as before this lock), and one on the other core waits only for that
// allocation to finish.

#include "core/heap.h"

#include <malloc.h>
#include <newlib.h>
#include <reent.h>
#include <unistd.h>

#include "core/heapwalk.h"
#include "hardware/sync.h"
#include "pico/mutex.h"
#include "pico/platform.h"

// newlib's bins and the arena's start (mallocr.c), for heap_largest_free(): the layout
// core/heapwalk.h describes, checked for as bgcheck_board.c's heap-walk does.
#if defined(_NEWLIB_VERSION) && __NEWLIB__ == 4 && \
    (!defined(MALLOC_ALIGNMENT) || MALLOC_ALIGNMENT == 8)
#define HEAP_LAYOUT_KNOWN 1
_Static_assert(sizeof(size_t) == 4 && sizeof(void *) == 4, "heapwalk.h's layout is 32-bit");
extern void *__malloc_av_[];
extern char *__malloc_sbrk_base;
#endif
// mallocr.c's malloc_getpagesize without HAVE_SYSCONF_PAGESIZE or SMALL_MEMORY: what malloc
// rounds an sbrk to. A smaller real page only makes heap_largest_free() lower than the truth.
#define HEAP_SBRK_PAGE 4096u

auto_init_recursive_mutex(heap_lock);

void __malloc_lock(struct _reent *r) {
    (void)r;
    recursive_mutex_enter_blocking(&heap_lock);
}

void __malloc_unlock(struct _reent *r) {
    (void)r;
    recursive_mutex_exit(&heap_lock);
}

bool heap_lock_held(void) {
    return heap_lock.enter_count;
}

// The linker's: the heap's start and end, and where sbrk stops (the SDK's _sbrk: the stack).
extern char __end__, __HeapLimit, __StackLimit;

void heap_init(void) {
    mallopt(M_TRIM_THRESHOLD, 2 * HEAP_SBRK_PAGE);
}

heap_info_t heap_info(void) {
    struct mallinfo mi = mallinfo();
    heap_info_t h = {
        .total = (size_t)((uintptr_t)&__HeapLimit - (uintptr_t)&__end__),
        .used = mi.uordblks,
        .arena = mi.arena,
    };
    return h;
}

void heap_snapshot(heap_snapshot_t *out) {
    recursive_mutex_enter_blocking(&heap_lock);     // mallinfo() takes it again: recursive
    struct mallinfo mi = mallinfo();
    void *end = sbrk(0);
    recursive_mutex_exit(&heap_lock);
    out->used = mi.uordblks;
    out->free = mi.fordblks;
    out->arena = mi.arena;
    out->end = (uintptr_t)end;
}

size_t heap_free(void) {
    heap_info_t h = heap_info();
    return h.total > h.used ? h.total - h.used : 0;
}

static uint32_t read_word(void *ctx, uint32_t addr) {
    (void)ctx;
    return *(const volatile uint32_t *)(uintptr_t)addr;
}

size_t heap_largest_free(void) {
#ifndef HEAP_LAYOUT_KNOWN
    return heap_free();
#else
    // sbrk's limit and the heap's end, whichever is lower.
    uintptr_t limit = (uintptr_t)&__HeapLimit < (uintptr_t)&__StackLimit
                          ? (uintptr_t)&__HeapLimit : (uintptr_t)&__StackLimit;
    recursive_mutex_enter_blocking(&heap_lock);
    uintptr_t base = (uintptr_t)__malloc_sbrk_base;
    size_t n = 0;
    if (base != (uintptr_t)-1) {            // malloc has run (it has, long before anyone asks)
        heapwalk_view_t v = {
            .read = read_word,
            .first = (uint32_t)((base + 7) & ~(uintptr_t)7),
            .top = (uint32_t)(uintptr_t)__malloc_av_[2],
            .end = (uint32_t)(uintptr_t)sbrk(0),
            .av = (uint32_t)(uintptr_t)__malloc_av_,
        };
        n = heapwalk_largest_request(&v, (uint32_t)limit, HEAP_SBRK_PAGE);
    }
    recursive_mutex_exit(&heap_lock);
    return n;
#endif
}
