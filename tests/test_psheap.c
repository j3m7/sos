// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests for src/core/psheap.c: the PSRAM pool (TLSF, lib/tlsf) over an ordinary buffer.

#include "core/psheap.h"

#include <stdint.h>
#include <stdlib.h>

#include "test.h"
#include "tlsf.h"

#define POOL (1024 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t) + 1];

static void fresh(size_t size) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, size));
}

static bool aligned(const void *p) {
    return ((uintptr_t)p & (2 * tlsf_align_size() - 1)) == 0;    // 16 here, 8 on the board
}

TEST(init_refuses_what_it_cant_use) {
    psheap_reset_for_test();
    CHECK(!psheap_ready());
    CHECK(psheap_alloc(16) == NULL);            // no pool: nothing, and no crash
    CHECK_EQ(psheap_free_bytes(), 0);
    CHECK_EQ(psheap_largest_free(), 0);
    CHECK(!psheap_owns(region));
    CHECK(!psheap_init(NULL, POOL));
    CHECK(!psheap_init(region, 100));           // too small
    CHECK(!psheap_ready());
    CHECK(psheap_init((char *)region + 3, POOL - 8));   // misaligned: rounded in
    CHECK(psheap_ready());
    CHECK(!psheap_init(region, POOL));          // once
    CHECK(!psheap_owns(region));                // the 3 bytes before aren't the pool's
    CHECK(psheap_size() <= POOL - 8);
    CHECK(psheap_check());
}

TEST(owns_by_bounds) {
    fresh(POOL);
    char *p = psheap_alloc(100);
    CHECK(p != NULL && psheap_owns(p) && psheap_owns(p + 99));
    CHECK(psheap_owns(region));
    CHECK(!psheap_owns((char *)region + POOL));         // one past the end
    CHECK(!psheap_owns((const void *)((uintptr_t)region - 1)));
    int on_stack;
    CHECK(!psheap_owns(&on_stack));
    void *m = malloc(16);
    CHECK(!psheap_owns(m));
    free(m);
    psheap_free(p);
}

TEST(blocks_are_eight_byte_aligned_and_usable) {
    fresh(POOL);
    void *held[64];
    for (int i = 0; i < 64; i++) {
        size_t n = (size_t)(1 + i * 37);
        held[i] = psheap_alloc(n);
        CHECK(held[i] != NULL);
        CHECK(aligned(held[i]));
        CHECK(psheap_usable(held[i]) >= n);
        memset(held[i], i, n);
    }
    CHECK(psheap_check());
    for (int i = 0; i < 64; i++) {
        size_t n = (size_t)(1 + i * 37);
        for (size_t j = 0; j < n; j++)
            if (((unsigned char *)held[i])[j] != (unsigned char)i)
                CHECK(!"a block was overwritten");
    }
    for (int i = 0; i < 64; i += 2)
        psheap_free(held[i]);
    CHECK(psheap_check());
    for (int i = 1; i < 64; i += 2)
        psheap_free(held[i]);
    CHECK_EQ(psheap_used_bytes(), 0);
    CHECK_EQ(psheap_free_bytes(), psheap_size());
    CHECK(psheap_check());
    CHECK(psheap_alloc(0) == NULL);
    psheap_free(NULL);                                  // like free(NULL)
    CHECK_EQ(psheap_usable(NULL), 0);
}

TEST(figures_follow_the_blocks) {
    fresh(POOL);
    size_t size = psheap_size();
    CHECK(size > POOL - 64 && size <= POOL);
    CHECK_EQ(psheap_free_bytes(), size);
    void *a = psheap_alloc(1000);
    size_t one = psheap_used_bytes();
    CHECK(one >= 1000 + sizeof(size_t));                // the block and its header
    CHECK_EQ(psheap_free_bytes(), size - one);
    void *b = psheap_alloc(50000);
    CHECK(psheap_used_bytes() >= one + 50000);
    psheap_free(a);
    CHECK(psheap_used_bytes() >= 50000 && psheap_used_bytes() < one + 50000);
    psheap_free(b);
    CHECK_EQ(psheap_used_bytes(), 0);
}

// psheap_largest_free() is a lower bound that is always met: a request of that size succeeds,
// whatever the pool's shape, and it is never more than the largest free block.
static void largest_is_met(void) {
    size_t big = psheap_largest_free();
    CHECK(big <= psheap_largest_block());
    if (big) {
        void *p = psheap_alloc(big);
        CHECK(p != NULL);
        psheap_free(p);
    }
}

TEST(largest_free_is_a_bound_that_holds) {
    fresh(POOL);
    largest_is_met();
    CHECK(psheap_largest_free() > POOL - POOL / 16);    // an empty pool: about all of it
    CHECK(psheap_alloc(POOL) == NULL);                  // more than there is
    // Fragment it: every other block of a run held.
    void *held[200];
    for (int i = 0; i < 200; i++)
        held[i] = psheap_alloc((size_t)(1000 + (i % 7) * 3000));
    for (int i = 0; i < 200; i += 2) {
        psheap_free(held[i]);
        held[i] = NULL;
    }
    largest_is_met();
    size_t walk = psheap_largest_block();
    CHECK(walk > 0);
    // The bound gives away at most a class and a header: about 1/32 of the block, plus some.
    CHECK(psheap_largest_free() + walk / 16 + 64 >= walk);
    for (int i = 0; i < 200; i++)
        psheap_free(held[i]);
    largest_is_met();
    // Full: nothing left, and the bound says so.
    void *all = psheap_alloc(psheap_largest_free());
    CHECK(all != NULL);
    while (psheap_largest_free()) {
        void *more = psheap_alloc(psheap_largest_free());
        CHECK(more != NULL);
        if (!more)
            break;
    }
    CHECK(psheap_check());
}

// At the bottom: TLSF rounds a request up to its smallest block, so a pool whose largest free
// block is just above the alignment's cost has none to give (#1119 review: a 1 KB pool after an
// 881-byte block said 16 and refused 16). Every split of a small pool, then.
TEST(largest_free_holds_at_the_bottom) {
    for (size_t k = 1; k <= 1000; k++) {
        fresh(1024);
        void *p = psheap_alloc(k);
        largest_is_met();
        size_t big = psheap_largest_free();
        if (big)
            CHECK(big >= sizeof(size_t));      // not a sliver no request fits
        psheap_free(p);
    }
    fresh(1024);
    CHECK(psheap_alloc(881) != NULL);
    largest_is_met();
}

// Sizes near SIZE_MAX would wrap inside TLSF's arithmetic: refused before it.
TEST(huge_requests_are_refused) {
    fresh(POOL);
    CHECK(psheap_alloc(SIZE_MAX) == NULL);
    CHECK(psheap_alloc(SIZE_MAX - 7) == NULL);
    CHECK(psheap_alloc(psheap_size() + 1) == NULL);
    void *p = psheap_alloc(100);
    CHECK(p != NULL);
    CHECK(psheap_resize_in_place(p, SIZE_MAX) == NULL);
    CHECK(psheap_resize_in_place(p, SIZE_MAX - 3) == NULL);
    CHECK(psheap_usable(p) >= 100 && psheap_usable(p) < 200);   // kept as it was
    psheap_free(p);
    CHECK_EQ(psheap_used_bytes(), 0);
    CHECK(psheap_check());
}

// TLSF's lists end below 16 MB (FL_INDEX_MAX, lib/tlsf/README.sos.md): a request there or past it fails and touches nothing,
// by each way in, also where rounding up to the next class goes past the last list.
TEST(requests_past_the_last_list_fail) {
    const size_t max = tlsf_block_size_max();
    CHECK_EQ(max, 16u * 1024 * 1024);
    static uint64_t ctl[8192 / sizeof(uint64_t)];
    CHECK(tlsf_size() <= sizeof ctl);
    tlsf_t t = tlsf_create(ctl);
    CHECK(t && tlsf_add_pool(t, region, POOL));
    const size_t sizes[] = {max / 2, max - max / 32, max - 4096, max - 64, max - 1, max, max + 1, 2 * max, (size_t)1 << 30};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        CHECK(!tlsf_malloc(t, sizes[i]) && !tlsf_malloc_near(t, sizes[i]));
        CHECK(!tlsf_memalign(t, 32, sizes[i]) && !tlsf_memalign_top(t, 32, sizes[i]) && !tlsf_top_fits(t, 32, sizes[i]));
        void *p = tlsf_malloc(t, 100);
        CHECK(p && !tlsf_resize_in_place(t, p, sizes[i]));
        tlsf_free(t, p);
        CHECK_EQ(tlsf_check(t), 0);
    }
    void *all = tlsf_malloc_near(t, POOL / 2);
    CHECK(all != NULL);
    tlsf_free(t, all);
    psheap_reset_for_test();
    CHECK(!psheap_init(region, max + tlsf_pool_overhead()));    // a free block of just this size has no list
    CHECK(!psheap_init(region, max + 4096));        // a pool past it: refused before anything is written
}

TEST(resize_in_place) {
    fresh(POOL);
    char *a = psheap_alloc(1000);
    memset(a, 'a', 1000);
    char *g = psheap_resize_in_place(a, 5000);          // the rest of the pool follows it
    CHECK(g == a);
    CHECK(psheap_usable(a) >= 5000);
    CHECK(a[0] == 'a' && a[999] == 'a');
    size_t grown = psheap_used_bytes();
    CHECK(psheap_resize_in_place(a, 100) == a);         // shrink: always in place
    CHECK(psheap_used_bytes() < grown);
    CHECK(a[0] == 'a' && a[99] == 'a');
    char *b = psheap_alloc(100);                        // right after a
    CHECK(b != NULL);
    size_t before = psheap_used_bytes();
    if (b > a)
        CHECK(psheap_resize_in_place(a, 100000) == NULL);   // b is in the way: a kept
    CHECK_EQ(psheap_used_bytes(), before);
    CHECK(a[0] == 'a' && a[99] == 'a');
    CHECK(psheap_resize_in_place(NULL, 10) == NULL);
    CHECK(psheap_resize_in_place(a, 0) == NULL);
    psheap_free(a);
    psheap_free(b);
    CHECK_EQ(psheap_used_bytes(), 0);
    CHECK(psheap_check());
}

// A large block from the far end: what is taken meanwhile and stays doesn't split the pool.
TEST(top_blocks_leave_the_pool_whole) {
    // From 1000 bytes: a smaller one may fit a gap near the start, which splits nothing.
    for (size_t n = 1000; n < POOL / 2; n = n * 5 / 4 + 1) {
        fresh(POOL);
        void *low = psheap_alloc(100);
        size_t before = psheap_largest_block();
        void *big = psheap_alloc_top(n);
        CHECK(big != NULL && aligned(big) && psheap_usable(big) >= n);
        memset(big, 0xA5, n);
        void *stays = psheap_alloc(200);
        CHECK(stays != NULL && (char *)stays < (char *)big);
        CHECK(psheap_check());
        psheap_free(big);
        CHECK(psheap_largest_block() + 300 >= before);
        psheap_free(low);
        psheap_free(stays);
        CHECK_EQ(psheap_used_bytes(), 0);
    }
    // Every small size: aligned and whole.
    fresh(POOL);
    for (size_t n = 1; n < 200; n++) {
        void *small = psheap_alloc_top(n);
        CHECK(small != NULL && aligned(small) && psheap_usable(small) >= n);
        memset(small, 0x5A, n);
        CHECK(psheap_check());
        psheap_free(small);
        CHECK_EQ(psheap_used_bytes(), 0);
    }
    // It serves what the bound promises, to the byte, and refuses what psheap_alloc() does.
    void *p = psheap_alloc_top(psheap_largest_free());
    CHECK(p != NULL && psheap_check());
    psheap_free(p);
    CHECK(psheap_alloc_top(0) == NULL && psheap_alloc_top(SIZE_MAX) == NULL);
    CHECK(psheap_check());
}

// One that is given back leaves a hole for the next of its size, also when nothing larger is free: the mail reader
// opened first and IRC second, then the reader closed and opened again.
TEST(top_blocks_find_their_own_hole) {
    for (size_t n = 1000; n < POOL / 2; n = n * 9 / 8 + 24) {
        fresh(POOL);
        void *first = psheap_alloc_top(n);
        void *second = psheap_alloc_top(n / 3 + 40);
        CHECK(first && second);
        while (psheap_largest_free() >= n / 2)          // nothing else is large enough
            CHECK(psheap_alloc(psheap_largest_free() >= n ? n / 2 : psheap_largest_free()) != NULL);
        CHECK(!psheap_top_fits(n) && psheap_alloc_top(n) == NULL);
        for (int again = 0; again < 3; again++) {
            psheap_free(first);
            CHECK(psheap_top_fits(n));
            void *p = psheap_alloc_top(n);
            CHECK(p == first && aligned(p) && psheap_usable(p) >= n);
            CHECK(psheap_check());
            if (!p)
                break;
        }
        CHECK(!psheap_top_fits(n));
    }
    CHECK(!psheap_top_fits(0) && !psheap_top_fits(SIZE_MAX) && !psheap_top_fits(POOL));
}

// What would fit if a block were freed: said before, and true after.
TEST(what_would_fit_without_a_block) {
    fresh(48 * 1024);
    uint32_t seed = 1;
    unsigned yes = 0, no = 0;
    for (int round = 0; round < 3000; round++) {
        void *b[40] = { 0 };
        for (unsigned i = 0; i < 40; i++) {
            seed = seed * 1103515245u + 12345u;
            b[i] = psheap_alloc(seed / 65536 % 3000 + 1);
        }
        for (unsigned i = 0; i < 40; i++) {
            seed = seed * 1103515245u + 12345u;
            if (b[i] && seed >> 30 == 0 && i != 20) {
                psheap_free(b[i]);
                b[i] = NULL;
            }
        }
        seed = seed * 1103515245u + 12345u;
        size_t n = seed / 65536 % 9000 + 1;
        CHECK(!psheap_stretch_with(&seed) && !psheap_fits_with(NULL, 1));
        bool had = psheap_top_fits(n), fits = psheap_fits_with(b[20], n);
        if (b[20]) {
            size_t stretch = psheap_stretch_with(b[20]);
            CHECK(stretch >= psheap_usable(b[20]));
            psheap_free(b[20]);
            b[20] = NULL;
            if (fits)
                CHECK(psheap_top_fits(n));
            else if (!had)
                CHECK(n + 200 >= stretch);
            yes += fits && !had;
            no += !fits && !had;
        }
        for (unsigned i = 0; i < 40; i++)
            psheap_free(b[i]);
    }
    if (yes <= 50 || no <= 50)
        printf("%u fitted without it, %u did not\n", yes, no);
    CHECK(yes > 50 && no > 50);
}

TEST(foreign_pointers_are_ignored) {
    fresh(POOL);
    void *m = malloc(32);
    size_t before = psheap_used_bytes();
    psheap_free(m);                                     // not the pool's: untouched
    CHECK_EQ(psheap_usable(m), 0);
    CHECK(psheap_resize_in_place(m, 64) == NULL);
    CHECK_EQ(psheap_used_bytes(), before);
    free(m);
}

// Random use against a model of what each block should hold.
TEST(random_use_keeps_contents_and_figures) {
    fresh(POOL);
    enum { SLOTS = 128 };
    unsigned char *blk[SLOTS] = {0};
    size_t len[SLOTS] = {0};
    unsigned seed = 12345;
    for (int step = 0; step < 20000; step++) {
        seed = seed * 1103515245u + 12345u;
        int i = (int)((seed >> 8) % SLOTS);
        size_t n = 1 + (seed >> 16) % ((seed & 1) ? 64 : 20000);
        if (blk[i]) {
            for (size_t j = 0; j < len[i]; j++)
                if (blk[i][j] != (unsigned char)((size_t)i + j))
                    CHECK(!"contents changed");
            if (seed & 2) {
                unsigned char *q = psheap_resize_in_place(blk[i], n);
                if (q) {
                    CHECK(q == blk[i]);
                    if (n < len[i])
                        len[i] = n;
                }
                continue;
            }
            psheap_free(blk[i]);
            blk[i] = NULL;
            continue;
        }
        bool fits = psheap_top_fits(n);
        blk[i] = seed & 0x1000000 ? psheap_alloc_top(n) : psheap_alloc(n);
        if (seed & 0x1000000 ? fits != !!blk[i] : blk[i] && !fits)
            CHECK(!"psheap_top_fits() was wrong");
        if (!blk[i])
            continue;
        CHECK(aligned(blk[i]));
        len[i] = n;
        for (size_t j = 0; j < n; j++)
            blk[i][j] = (unsigned char)((size_t)i + j);
        if (step % 1000 == 0)
            CHECK(psheap_check());
    }
    size_t sum = 0;
    for (int i = 0; i < SLOTS; i++)
        if (blk[i])
            sum += psheap_usable(blk[i]) + sizeof(size_t);
    CHECK_EQ(psheap_used_bytes(), sum);
    for (int i = 0; i < SLOTS; i++)
        psheap_free(blk[i]);
    CHECK_EQ(psheap_used_bytes(), 0);
    CHECK(psheap_check());
    largest_is_met();
}

TEST_MAIN(
    RUN(init_refuses_what_it_cant_use);
    RUN(owns_by_bounds);
    RUN(blocks_are_eight_byte_aligned_and_usable);
    RUN(figures_follow_the_blocks);
    RUN(largest_free_is_a_bound_that_holds);
    RUN(largest_free_holds_at_the_bottom);
    RUN(huge_requests_are_refused);
    RUN(requests_past_the_last_list_fail);
    RUN(resize_in_place);
    RUN(top_blocks_leave_the_pool_whole);
    RUN(top_blocks_find_their_own_hole);
    RUN(what_would_fit_without_a_block);
    RUN(foreign_pointers_are_ignored);
    RUN(random_use_keeps_contents_and_figures);
)
