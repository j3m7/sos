// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/psheap.h"

#include <stdint.h>

#include "tlsf.h"

// TLSF's control block: 2,396 bytes on the board, 4,456 on a 64-bit host (pointers are twice
// the size). psheap_init() refuses the pool if tlsf_size() says this is too small.
#if UINTPTR_MAX > 0xFFFFFFFFu
#define PSHEAP_CTL_BYTES 4480
#else
#define PSHEAP_CTL_BYTES 2400
#endif
static uint64_t ctl_mem[PSHEAP_CTL_BYTES / sizeof(uint64_t)];

static tlsf_t ctl;
static pool_t pool;          // tlsf_add_pool()'s handle (tlsf_get_pool() is for one made with
                             // the control block)
static uintptr_t lo, hi;    // the region, [lo, hi)
static size_t pool_bytes;   // what TLSF manages: the region less its pool overhead
static size_t used;         // the sum, over blocks held, of block size + header

// The lock: core/psheap_board.c's recursive mutex on the board. These weak no-ops stand in for
// the host tests, which are single-threaded.
__attribute__((weak)) void psheap_lock_enter(void) {}
__attribute__((weak)) void psheap_lock_exit(void) {}

// Every block is aligned to twice TLSF's own alignment: 8 bytes on the board, where TLSF alone
// gives 4, as newlib's malloc does. Always through tlsf_memalign(), so the host build (TLSF
// aligns to 8 there, this to 16) runs the same path as the board.
static size_t psheap_align(void) {
    return 2 * tlsf_align_size();
}

static size_t block_cost(const void *p) {
    return tlsf_block_size((void *)(uintptr_t)p) + tlsf_alloc_overhead();
}

bool psheap_init(void *base, size_t size) {
    if (ctl || !base || tlsf_size() > sizeof ctl_mem)
        return false;
    uintptr_t a = (uintptr_t)base;
    uintptr_t start = (a + psheap_align() - 1) & ~(uintptr_t)(psheap_align() - 1);
    if (start < a || size < start - a)
        return false;
    size_t n = (size - (start - a)) & ~(psheap_align() - 1);
    if (n < 1024 || n - tlsf_pool_overhead() >= tlsf_block_size_max())
        return false;
    tlsf_t t = tlsf_create(ctl_mem);
    pool_t p = t ? tlsf_add_pool(t, (void *)start, n) : NULL;
    if (!p)
        return false;
    pool = p;
    lo = start;
    hi = start + n;
    pool_bytes = n - tlsf_pool_overhead();
    used = 0;
    ctl = t;
    return true;
}

bool psheap_ready(void) {
    return ctl != NULL;
}

bool psheap_owns(const void *p) {
    uintptr_t u = (uintptr_t)p;
    return ctl && u >= lo && u < hi;
}

static void *take(void *(*from)(tlsf_t, size_t, size_t), size_t n) {
    // More than the pool: refused here, as TLSF's own size arithmetic wraps near SIZE_MAX (a
    // request of SIZE_MAX would come back as a 12-byte block).
    if (!ctl || n == 0 || n > pool_bytes)
        return NULL;
    psheap_lock_enter();
    void *p = from(ctl, psheap_align(), n);
    if (p)
        used += block_cost(p);
    psheap_lock_exit();
    return p;
}

void *psheap_alloc(size_t n) {
    return take(tlsf_memalign, n);
}

void *psheap_alloc_top(size_t n) {
    return take(tlsf_memalign_top, n);
}

bool psheap_top_fits(size_t n) {
    if (!ctl || n == 0 || n > pool_bytes)
        return false;
    psheap_lock_enter();
    bool fits = tlsf_top_fits(ctl, psheap_align(), n);
    psheap_lock_exit();
    return fits;
}

void psheap_free(void *p) {
    if (!p || !psheap_owns(p))
        return;
    psheap_lock_enter();
    used -= block_cost(p);
    tlsf_free(ctl, p);
    psheap_lock_exit();
}

size_t psheap_usable(const void *p) {
    if (!p || !psheap_owns(p))
        return 0;
    // No lock: a held block's size bits don't change under another caller. The same header
    // word's flag bits do (TLSF marks the previous block free or used when the other core
    // frees or takes its neighbour), but tlsf_block_size() masks them, and on the M33 it is
    // one aligned load, so the size read is whole. A race detector on the host still sees it.
    return tlsf_block_size((void *)(uintptr_t)p);
}

void *psheap_resize_in_place(void *p, size_t n) {
    if (!p || n == 0 || n > pool_bytes || !psheap_owns(p))
        return NULL;
    psheap_lock_enter();
    size_t before = block_cost(p);
    void *q = tlsf_resize_in_place(ctl, p, n);
    if (q)
        used = used - before + block_cost(q);
    psheap_lock_exit();
    return q;
}

size_t psheap_size(void) {
    return ctl ? pool_bytes : 0;
}

size_t psheap_used_bytes(void) {
    psheap_lock_enter();
    size_t u = used;
    psheap_lock_exit();
    return u;
}

size_t psheap_free_bytes(void) {
    if (!ctl)
        return 0;
    psheap_lock_enter();
    size_t f = pool_bytes - used;
    psheap_lock_exit();
    return f;
}

size_t psheap_largest_free(void) {
    if (!ctl)
        return 0;
    psheap_lock_enter();
    // Every free block in the top non-empty class is at least `cls` bytes, and TLSF's search
    // finds a block for any request up to the class's base. tlsf_memalign asks for
    // n + align + one block header when n is a multiple of align, so the largest n it surely
    // serves is cls - align - header, rounded down to align. Below TLSF's smallest block
    // (block_size_min) a request is rounded up to it, so such an n would need more: none.
    size_t cls = tlsf_largest_free_class(ctl);
    psheap_lock_exit();
    size_t extra = psheap_align() + tlsf_block_size_min() + tlsf_alloc_overhead();
    if (cls <= extra)
        return 0;
    size_t n = (cls - extra) & ~(psheap_align() - 1);
    return n < tlsf_block_size_min() ? 0 : n;
}

static void largest_walker(void *ptr, size_t size, int is_used, void *user) {
    (void)ptr;
    size_t *best = user;
    if (!is_used && size > *best)
        *best = size;
}

size_t psheap_largest_block(void) {
    if (!ctl)
        return 0;
    size_t best = 0;
    psheap_lock_enter();
    tlsf_walk_pool(pool, largest_walker, &best);
    psheap_lock_exit();
    return best;
}

typedef struct {
    const void *p;
    size_t run, found;
    bool has;
} stretch_t;
static void stretch_walker(void *ptr, size_t size, int is_used, void *user) {
    stretch_t *s = user;
    if (is_used && ptr != s->p) {
        s->run = 0;
        s->has = false;
        return;
    }
    s->run += size + tlsf_alloc_overhead();
    s->has |= ptr == s->p;
    if (s->has)
        s->found = s->run;
}

size_t psheap_stretch_with(const void *p) {
    stretch_t s = { .p = p };
    if (!ctl || !p)
        return 0;
    psheap_lock_enter();
    tlsf_walk_pool(pool, stretch_walker, &s);
    psheap_lock_exit();
    return s.found;
}

bool psheap_fits_with(const void *p, size_t n) {
    size_t have = psheap_stretch_with(p), slack = 2 * psheap_align() + tlsf_block_size_min() + 2 * tlsf_alloc_overhead();
    return have > slack && n <= have - slack;
}

bool psheap_check(void) {
    if (!ctl)
        return true;
    psheap_lock_enter();
    bool ok = tlsf_check(ctl) == 0 && tlsf_check_pool(pool) == 0;
    psheap_lock_exit();
    return ok;
}

#if defined(SOS_PSHEAP_RESET)
void psheap_reset_for_test(void) {
    ctl = NULL;
    pool = NULL;
    lo = hi = 0;
    pool_bytes = used = 0;
}
#endif
