// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/psheap.c and lib/tlsf through heaptag.c's pool calls: any sequence of allocations,
// resizes and releases keeps every block's contents, the pool consistent (TLSF's own checks)
// and the counters equal to what is held. Each input starts from a fresh pool whose size is
// its first two bytes' choice.

#include "core/heaptag.h"
#include "core/psheap.h"
#include "tlsf.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz.h"

#define REGION (512 * 1024)
#define SLOTS 32
static _Alignas(16) uint64_t region[REGION / sizeof(uint64_t)];

static void check(int ok) {
    if (!ok)
        abort();
}

static void fill(unsigned char *p, size_t n, unsigned salt) {
    for (size_t i = 0; i < n; i++)
        p[i] = (unsigned char)(salt + i * 7);
}

static void verify(const unsigned char *p, size_t n, unsigned salt) {
    for (size_t i = 0; i < n; i++)
        check(p[i] == (unsigned char)(salt + i * 7));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // The pool: 1 KB to the whole region, at an offset of 0 to 15 bytes.
    size_t hi = fuzz_byte(&data, &size), lo = fuzz_byte(&data, &size);
    size_t want = 1024 + (hi << 11 | lo << 3);
    size_t off = fuzz_byte(&data, &size) & 15;
    if (want > REGION - off)
        want = REGION - off;
    psheap_reset_for_test();
    if (!psheap_init((char *)region + off, want))
        return 0;
    unsigned char *blk[SLOTS] = {0};
    size_t len[SLOTS] = {0};
    unsigned salt[SLOTS] = {0};
    while (size) {
        uint8_t op = fuzz_byte(&data, &size);
        unsigned i = op % SLOTS;
        unsigned shift = fuzz_byte(&data, &size) % 15;
        size_t n = (size_t)fuzz_byte(&data, &size) << shift;               // up to 255 << 14
        switch (op >> 5 & 3) {
        case 0:                                     // allocate (or release what's there)
        case 1:
            if (blk[i]) {
                verify(blk[i], len[i], salt[i]);
                heap_release(HEAP_HEALTH, blk[i]);
                blk[i] = NULL;
                break;
            }
            blk[i] = (op & 16) ? heap_zalloc_in(HEAP_HEALTH, HEAP_BULK, n + 1)
                   : (op & 128) ? heap_alloc_psram_top(HEAP_HEALTH, n + 1)
                               : heap_alloc_in(HEAP_HEALTH, HEAP_BULK, n + 1);
            check(!psheap_owns(blk[i]) || ((uintptr_t)blk[i] & (2 * tlsf_align_size() - 1)) == 0);
            if (!blk[i])
                break;
            len[i] = n + 1;
            salt[i] = op;
            if (op & 16)
                for (size_t j = 0; j < len[i]; j++)
                    check(blk[i][j] == 0);
            fill(blk[i], len[i], salt[i]);
            break;
        case 2: {                                   // resize: in the pool, or refused and kept
            if (!blk[i])
                break;
            unsigned char *q = heap_realloc(HEAP_HEALTH, blk[i], n + 1);
            if (!q) {
                verify(blk[i], len[i], salt[i]);
                break;
            }
            check(psheap_owns(q) == psheap_owns(blk[i]));
            size_t keep = len[i] < n + 1 ? len[i] : n + 1;
            verify(q, keep, salt[i]);
            blk[i] = q;
            len[i] = n + 1;
            fill(q, len[i], salt[i]);
            break;
        }
        default:                                    // the figures
            check(psheap_check());
            size_t big = psheap_largest_free();
            check(big <= psheap_largest_block());
            if (big) {
                check(psheap_top_fits(big));
                void *p = op & 1 ? psheap_alloc_top(big) : psheap_alloc(big);
                check(p != NULL);
                psheap_free(p);
            }
            break;
        }
    }
    size_t ps = 0;
    for (unsigned i = 0; i < SLOTS; i++)
        if (blk[i] && psheap_owns(blk[i]))
            ps += psheap_usable(blk[i]);
    check(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_PSRAM) == ps);
    for (unsigned i = 0; i < SLOTS; i++) {
        if (blk[i])
            verify(blk[i], len[i], salt[i]);
        heap_release(HEAP_HEALTH, blk[i]);
    }
    check(heap_tag_used(HEAP_HEALTH) == 0);
    check(psheap_used_bytes() == 0);
    check(psheap_check());
    return 0;
}
