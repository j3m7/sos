// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/bounce.c (docs/design/psram.md §3.2): a read into the PSRAM pool goes
// through a sector of SRAM, one into SRAM is one f_read() as before. The pool is core/psheap.c
// over a buffer; the file is a pattern in memory, with an error that can be set at an offset.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#include "files/bounce.h"
#include "test.h"

#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// --- the file ----------------------------------------------------------------------------------

static size_t file_len;
static FSIZE_t fail_at = (FSIZE_t)-1;     // a read that reaches this offset fails
static unsigned reads;
static size_t biggest;                    // the most one f_read() was asked for
static bool into_pool;                    // an f_read() was handed a pool buffer

static uint8_t at(size_t i) {
    return (uint8_t)(i * 7 + i / 251);
}

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    reads++;
    if (btr > biggest)
        biggest = btr;
    into_pool |= heap_pool_of(buf) == HEAP_POOL_PSRAM;
    *br = 0;
    bool fails = fail_at < fp->pos + btr;           // as FatFs: what came before the error is read
    UINT n = fails ? (UINT)(fail_at > fp->pos ? fail_at - fp->pos : 0)
                   : fp->pos + btr <= file_len ? btr : (UINT)(file_len - fp->pos);
    for (UINT i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = at((size_t)fp->pos + i);
    fp->pos += n;
    *br = n;
    return fails ? FR_DISK_ERR : FR_OK;
}

static void reset(size_t len) {
    file_len = len;
    fail_at = (FSIZE_t)-1;
    reads = 0;
    biggest = 0;
    into_pool = false;
}

static bool same(const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (b[i] != at(i))
            return false;
    return true;
}

// --- tests -------------------------------------------------------------------------------------

// Into SRAM: one f_read() of the whole, into the caller's buffer, with or without a pool.
TEST(sram_is_one_f_read) {
    static uint8_t buf[5000];
    reset(sizeof(buf));
    FIL f = {0};
    UINT got = 0;
    CHECK_EQ(bounce_read(&f, buf, sizeof(buf), &got), FR_OK);
    CHECK_EQ(got, sizeof(buf));
    CHECK_EQ(reads, 1);
    CHECK_EQ(biggest, sizeof(buf));
    CHECK(same(buf, sizeof(buf)));
}

// Into the pool: sector-sized steps through SRAM, the last one partial, every byte in place.
TEST(pool_goes_through_chunks) {
    size_t n = 3 * BOUNCE_CHUNK + 100;
    uint8_t *b = heap_alloc_in(HEAP_CERTS, HEAP_BULK, n);
    CHECK(b != NULL);
    CHECK_EQ(heap_pool_of(b), HEAP_POOL_PSRAM);
    reset(n);
    FIL f = {0};
    UINT got = 0;
    CHECK_EQ(bounce_read(&f, b, (UINT)n, &got), FR_OK);
    CHECK_EQ(got, n);
    CHECK_EQ(reads, 4);
    CHECK_EQ(biggest, BOUNCE_CHUNK);
    CHECK(!into_pool);
    CHECK(same(b, n));
    heap_release(HEAP_CERTS, b);
}

// The file ends before what was asked: a short read, as f_read() gives, and no read after it.
TEST(pool_stops_at_the_end) {
    size_t n = 4 * BOUNCE_CHUNK;
    uint8_t *b = heap_alloc_in(HEAP_CERTS, HEAP_BULK, n);
    CHECK_EQ(heap_pool_of(b), HEAP_POOL_PSRAM);
    reset(BOUNCE_CHUNK + 10);
    FIL f = {0};
    UINT got = 0;
    CHECK_EQ(bounce_read(&f, b, (UINT)n, &got), FR_OK);
    CHECK_EQ(got, BOUNCE_CHUNK + 10);
    CHECK_EQ(reads, 2);
    CHECK(same(b, got));
    heap_release(HEAP_CERTS, b);
}

// A read error part way: returned, with every byte read before it copied and counted (the step
// that failed read one), so the count matches the file's position.
TEST(pool_read_error) {
    size_t n = 4 * BOUNCE_CHUNK;
    uint8_t *b = heap_alloc_in(HEAP_CERTS, HEAP_BULK, n);
    CHECK_EQ(heap_pool_of(b), HEAP_POOL_PSRAM);
    reset(n);
    fail_at = 2 * BOUNCE_CHUNK + 1;
    FIL f = {0};
    UINT got = 99;
    CHECK_EQ(bounce_read(&f, b, (UINT)n, &got), FR_DISK_ERR);
    CHECK_EQ(got, 2 * BOUNCE_CHUNK + 1);
    CHECK_EQ(f.pos, got);
    CHECK_EQ(reads, 3);
    CHECK(same(b, got));
    heap_release(HEAP_CERTS, b);
}

// Nothing asked: no read, none copied.
TEST(pool_zero_bytes) {
    uint8_t *b = heap_alloc_in(HEAP_CERTS, HEAP_BULK, 16);
    reset(100);
    FIL f = {0};
    UINT got = 99;
    CHECK_EQ(bounce_read(&f, b, 0, &got), FR_OK);
    CHECK_EQ(got, 0);
    CHECK_EQ(reads, 0);
    heap_release(HEAP_CERTS, b);
}

TEST_MAIN(
    RUN(sram_is_one_f_read);              // before the pool: a board without one
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    RUN(sram_is_one_f_read);
    RUN(pool_goes_through_chunks);
    RUN(pool_stops_at_the_end);
    RUN(pool_read_error);
    RUN(pool_zero_bytes);
    CHECK_EQ(heap_tag_used(HEAP_CERTS), 0);
)
