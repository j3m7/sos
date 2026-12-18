// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The PSRAM pool's health checks, the work on the board (Plus 2 W only): see psramcheck.h.
//
// The chip is reached through the uncached mirror, 64 MB above the cached window: through the
// cache a few KB would be tested in the cache. Around each uncached access the range's cache
// lines are cleaned first (a dirty line written back later would overwrite the test) and
// invalidated after (so the cached window doesn't keep what was there before). Blocks from the
// pool are 8-aligned but only a multiple of 4 bytes, so a block's last 8-byte cache line may hold
// the next block's header. The ranges cleaned and invalidated here start at an 8-aligned address
// and are a multiple of 8 long (the 256-byte pattern, 2 KB march steps), inside the block: whole
// lines of its own, never one with a header.

#include "core/psramcheck_board.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/memlimit.h"
#include "core/memtest.h"
#include "core/psheap.h"
#include "core/psramcheck.h"
#include "hardware/psram.h"
#include "hardware/regs/addressmap.h"
#include "hardware/xip_cache.h"
#if SOS_HAVE_LUA
#include "lua/lua_host.h"
#endif
#include "pico/time.h"

#define UNCACHED_OFFSET 0x04000000u         // 0x11... cached, 0x15... the same bytes uncached

static volatile uint32_t *uncached(const void *p) {
    return (volatile uint32_t *)((uintptr_t)p + UNCACHED_OFFSET);
}

static void clean(const void *p, size_t n) {
    xip_cache_clean_range((uintptr_t)p - XIP_BASE, n);
}

static void invalidate(const void *p, size_t n) {
    xip_cache_invalidate_range((uintptr_t)p - XIP_BASE, n);
}

// --- psram: at boot ------------------------------------------------------------------------------

static bool pattern(uint32_t *b, size_t n, psramcheck_boot_t *r) {
    size_t words = n / 4;
    volatile uint32_t *c = b, *u = uncached(b);
    // Written through the cache, read from the chip.
    for (size_t i = 0; i < words; i++)
        c[i] = psramcheck_word(0, i);
    clean(b, n);
    for (size_t i = 0; i < words; i++) {
        uint32_t got = u[i];
        if (got != psramcheck_word(0, i)) {
            r->fault = (psramcheck_fault_t){(uintptr_t)&b[i], psramcheck_word(0, i), got};
            r->to_chip = true;
            invalidate(b, n);
            return false;
        }
    }
    // Written to the chip, read through the cache once its lines are dropped.
    for (size_t i = 0; i < words; i++)
        u[i] = psramcheck_word(1, i);
    invalidate(b, n);
    for (size_t i = 0; i < words; i++) {
        uint32_t got = c[i];
        if (got != psramcheck_word(1, i)) {
            r->fault = (psramcheck_fault_t){(uintptr_t)&b[i], psramcheck_word(1, i), got};
            return false;
        }
    }
    return true;
}

health_step_t psramcheck_boot_step(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (cancel)
        return HEALTH_DONE;
    static bool ran;                        // the first run is the boot's
    psramcheck_boot_t r = {.available = psram_is_available(), .size = psram_get_size(),
                           .pool = heap_pool_ready(HEAP_POOL_PSRAM), .tlsf_ok = true,
                           .at_boot = !ran};
    ran = true;
    if (r.pool) {
        r.pool_size = psheap_size();
        size_t n = PSRAMCHECK_LINES * 8;
        uint32_t *b = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, n);
        if (b) {
            r.got_block = true;
            r.pattern_ok = pattern(b, n, &r);
            if (!r.pattern_ok) {
                // The chip gave back wrong words: the pool's headers may be wrong too. Walking
                // them (the release, TLSF's checks) could assert, and at boot that's a reboot
                // loop. The block stays taken; the FAIL says why.
                psramcheck_judge_boot(&r, true, out);
                return HEALTH_DONE;
            }
            heap_release(HEAP_HEALTH, b);
        }
        r.tlsf_ok = psheap_check();
    }
    psramcheck_judge_boot(&r, true, out);
    return HEALTH_DONE;
}

// --- psram-march: health full ------------------------------------------------------------------

typedef struct {
    uint8_t *chunk[PSRAMCHECK_CHUNKS];
    size_t len[PSRAMCHECK_CHUNKS];
    unsigned n;                             // chunks taken
    size_t at;                              // bytes of the last chunk tested
    uint64_t t0;
    psramcheck_march_t r;
} march_t;

static void give_back(march_t *m) {
    for (unsigned i = 0; i < m->n; i++)
        heap_release(HEAP_HEALTH, m->chunk[i]);
    m->n = 0;
}

// Take the next chunk: the largest the pool surely gives, at most PSRAMCHECK_CHUNK, whole steps,
// and never the last m->r.kept free bytes. A `lua -p` script has no other pool to grow in (2c), so
// the march leaves it its limit: a running one keeps growing, a new one at the default starts
// (#1131).
static bool take(march_t *m) {
    if (m->n == PSRAMCHECK_CHUNKS)
        return false;
    size_t free_now = heap_pool_free(HEAP_POOL_PSRAM);
    if (free_now <= m->r.kept)
        return false;
    size_t want = heap_pool_largest_free(HEAP_POOL_PSRAM);
    if (want > free_now - m->r.kept)
        want = free_now - m->r.kept;
    if (want > PSRAMCHECK_CHUNK)
        want = PSRAMCHECK_CHUNK;
    want -= want % PSRAMCHECK_STEP;
    if (!want)
        return false;
    uint8_t *p = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, want);
    if (!p)
        return false;
    m->chunk[m->n] = p;
    m->len[m->n] = want;
    m->n++;
    m->r.chunks++;
    m->at = 0;
    return true;
}

// One step: PSRAMCHECK_STEP bytes marched. False when the check is over.
static bool march_step(march_t *m) {
    if (!m->n || m->at == m->len[m->n - 1]) {
        if (!take(m))
            return false;
    }
    uint8_t *p = m->chunk[m->n - 1] + m->at;
    clean(p, PSRAMCHECK_STEP);
    memtest_fault_t f;
    bool ok = memtest_march(uncached(p), PSRAMCHECK_STEP / 4, NULL, NULL, &f);
    invalidate(p, PSRAMCHECK_STEP);
    if (!ok) {
        m->r.faulted = true;
        m->r.fault = (psramcheck_fault_t){(uintptr_t)(p + f.index * 4), f.wrote, f.read};
        return false;
    }
    m->at += PSRAMCHECK_STEP;
    m->r.tested += PSRAMCHECK_STEP;
    return true;
}

health_step_t psramcheck_march_step(void **state, bool cancel, health_result_t *out) {
    march_t *m = *state;
    if (cancel) {
        if (m) {
            give_back(m);
            heap_release(HEAP_HEALTH, m);
        }
        *state = NULL;
        return HEALTH_DONE;
    }
    if (!m) {
        if (!heap_pool_ready(HEAP_POOL_PSRAM)) {
            psramcheck_judge_march(&(psramcheck_march_t){0}, out);
            return HEALTH_DONE;
        }
        m = heap_zalloc(HEAP_HEALTH, sizeof(*m));
        if (!m) {
            out->status = HEALTH_SKIP;
            snprintf(out->text, sizeof(out->text), "no memory to run the test");
            return HEALTH_DONE;
        }
        m->r.pool = true;
        m->r.free_before = heap_pool_info(HEAP_POOL_PSRAM).free;
#if SOS_HAVE_LUA
        // The default limit (2 MB, #1169), or a running script's own when `lua -p -m` gave it
        // more (#1137).
        // The whole limit, not what the script has yet to take (limit - used): that would leave
        // more to test but needs the used bytes from core 1, and the limit is the promise. When
        // the kept bytes cover the free pool the check is a SKIP that says so. A new script
        // asking more than the default while the march runs may be refused at the start ("not
        // enough free PSRAM"), as one would be with the pool that full.
        m->r.kept = memlimit_get(MEMLIMIT_LUA_PSRAM);
        if (lua_host_psram_limit() > m->r.kept)
            m->r.kept = lua_host_psram_limit();
#endif
        m->t0 = time_us_64();
        *state = m;
        return HEALTH_MORE;
    }
    if (march_step(m))
        return HEALTH_MORE;
    give_back(m);
    m->r.tlsf_ok = psheap_check();
    m->r.ms = (uint32_t)((time_us_64() - m->t0) / 1000);
    psramcheck_judge_march(&m->r, out);
    heap_release(HEAP_HEALTH, m);
    *state = NULL;
    return HEALTH_DONE;
}
