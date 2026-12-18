// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The PSRAM pool's health checks, the pure half: see psramcheck.h.

#include "core/psramcheck.h"

#include <stdarg.h>
#include <stdio.h>

__attribute__((format(printf, 3, 4)))
static void set(health_result_t *out, health_status_t status, const char *fmt, ...) {
    out->status = status;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out->text, sizeof(out->text), fmt, ap);
    va_end(ap);
}

static unsigned kb(size_t n) {
    return (unsigned)(n / 1024);
}

uint32_t psramcheck_word(unsigned pass, size_t i) {
    uint32_t x = (uint32_t)i * 0x9e3779b9u ^ (pass ? 0xa5a5c3c3u : 0x3c3c5a5au);
    return x ^ x >> 15;
}

void psramcheck_judge_boot(const psramcheck_boot_t *in, bool expected, health_result_t *out) {
    if (!in->available || !in->pool) {
        if (expected)
            set(out, HEALTH_WARN, "no PSRAM %s: large blocks use the heap",
                in->available ? "pool" : "found");
        else
            set(out, HEALTH_SKIP, "no PSRAM on this board");
        return;
    }
    if (in->got_block && !in->pattern_ok) {
        set(out, HEALTH_FAIL, "0x%08lx read %08lx for %08lx (%s)", (unsigned long)in->fault.addr,
            (unsigned long)in->fault.read, (unsigned long)in->fault.wrote,
            in->to_chip ? "cache to chip" : "chip to cache");
        return;
    }
    if (!in->tlsf_ok) {
        set(out, HEALTH_FAIL, "the pool's lists are inconsistent (TLSF check)");
        return;
    }
    if (!in->got_block) {
        set(out, in->at_boot ? HEALTH_WARN : HEALTH_SKIP, "%u KB, pool %u KB; full: pattern not run",
            kb(in->size), kb(in->pool_size));
        return;
    }
    set(out, HEALTH_PASS, "%u KB, pool %u KB; pattern and lists ok", kb(in->size),
        kb(in->pool_size));
}

void psramcheck_judge_march(const psramcheck_march_t *in, health_result_t *out) {
    if (!in->pool) {
        set(out, HEALTH_SKIP, "no PSRAM pool");
        return;
    }
    if (in->faulted) {
        set(out, HEALTH_FAIL, "0x%08lx read %08lx for %08lx", (unsigned long)in->fault.addr,
            (unsigned long)in->fault.read, (unsigned long)in->fault.wrote);
        return;
    }
    if (!in->tlsf_ok) {
        set(out, HEALTH_FAIL, "the pool's lists are inconsistent (TLSF check)");
        return;
    }
    if (!in->tested) {
        // All the free bytes kept for a `lua -p` script's limit (a running one's, when `lua -m`
        // gave it more than the default, #1137) is not a pool without room: say which it was.
        if (in->kept && in->free_before <= in->kept + PSRAMCHECK_STEP)
            set(out, HEALTH_SKIP, "%u KB free, all kept for a Lua script's limit (%u KB)",
                kb(in->free_before), kb(in->kept));
        else
            set(out, HEALTH_SKIP, "pool free %u KB: nothing to take", kb(in->free_before));
        return;
    }
    set(out, HEALTH_PASS, "%u KB of %u KB free in %lu.%lu s: no faults", kb(in->tested),
        kb(in->free_before), (unsigned long)(in->ms / 1000), (unsigned long)(in->ms % 1000 / 100));
}
