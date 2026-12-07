// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `psram test`'s pure half (core/psramtest.h).

#include "core/psramtest.h"

uint32_t psramtest_word(uint32_t seed, uint32_t i) {
    // A multiply-xorshift mix (each step a bijection on 32 bits) of i * odd + seed * odd: at a
    // given index, different seeds give different words.
    uint32_t x = i * 0x9e3779b1u + seed * 0x85ebca77u + 0x6a09e667u;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

void psramtest_fill(volatile uint32_t *p, uint32_t n, uint32_t seed) {
    for (uint32_t i = 0; i < n; i++)
        p[i] = psramtest_word(seed, i);
}

uint32_t psramtest_check(const volatile uint32_t *p, uint32_t n, uint32_t seed) {
    for (uint32_t i = 0; i < n; i++)
        if (p[i] != psramtest_word(seed, i))
            return i;
    return n;
}

// Pass v's word at i; pass 0 is the zeroed start.
static uint32_t pass_word(uint32_t v, uint32_t i) {
    return v ? psramtest_word(v, i) : 0;
}

uint32_t psramtest_check_writer(const volatile uint32_t *p, uint32_t n, uint32_t done) {
    uint32_t i = 0;
    while (i < n && p[i] == pass_word(done + 1, i))       // the pass under way
        i++;
    while (i < n && p[i] == pass_word(done, i))           // the last pass finished
        i++;
    return i;
}

void psramtest_stat_add(psramtest_stat_t *s, uint32_t v) {
    if (!s->n || v < s->min)
        s->min = v;
    if (!s->n || v > s->max)
        s->max = v;
    s->sum += v;
    s->n++;
}

uint32_t psramtest_stat_avg(const psramtest_stat_t *s) {
    return s->n ? (uint32_t)((s->sum + s->n / 2) / s->n) : 0;
}

uint32_t psramtest_kbps(uint64_t bytes, uint64_t us) {
    if (!us)
        return 0;
    uint64_t v = bytes * 1000000u / 1024u / us;
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

uint32_t psramtest_ns10(uint64_t cycles, uint32_t count, uint32_t hz) {
    if (!count || !hz)
        return 0;
    // cycles / count cycles each, at hz: * 1e10 / hz tenths of a nanosecond.
    uint64_t v = (cycles * 10000000000ull / hz + count / 2) / count;
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

uint32_t psramtest_next(uint32_t *state) {
    uint32_t x = *state ? *state : 0x2545f491u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

void psramtest_chase_ring(volatile uint32_t *ring, uint32_t n, uint32_t stride, uint32_t *order,
                          uint32_t seed) {
    if (!n)
        return;
    for (uint32_t k = 0; k < n; k++)
        order[k] = k;
    // A random order (Fisher-Yates), then linked in that order: one cycle through every node.
    uint32_t st = seed;
    for (uint32_t k = n - 1; k > 0; k--) {
        uint32_t j = psramtest_next(&st) % (k + 1);
        uint32_t t = order[k];
        order[k] = order[j];
        order[j] = t;
    }
    // order[] read as a cycle: node order[k] links to order[k + 1], the last back to the first.
    for (uint32_t k = 0; k < n; k++)
        ring[order[k] * stride] = order[(k + 1) % n];
}
