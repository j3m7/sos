// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `psram test` (test builds on the Plus 2 W only): the phase 0 measurements of
// docs/design/psram.md §8, M1-M4. This half is pure (tests/test_psramtest.c): the test patterns,
// the check of core 1's writer, the run statistics and the arithmetic of the figures. The board
// half is core/psramtest_board.c.
//
// Every figure is one console line that starts with its measurement's name ("m1 ", "m2 ", ...),
// so a capture can be grepped. A measurement that hits its stop condition prints
// "<m>: STOP: <why>" and the run ends there.

#ifndef SOS_PSRAMTEST_H
#define SOS_PSRAMTEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The pattern word for `seed` at word index `i`: distinct for nearby indices and seeds, never the
// same for seed and seed + 1 at one index (so core 1's passes can be told apart), and not a
// constant, so a stuck data or address line shows.
uint32_t psramtest_word(uint32_t seed, uint32_t i);

// Fill and check `n` words with seed's pattern. psramtest_check returns the index of the first
// word that differs, or n when all match.
void psramtest_fill(volatile uint32_t *p, uint32_t n, uint32_t seed);
uint32_t psramtest_check(const volatile uint32_t *p, uint32_t n, uint32_t seed);

// Core 1's writer (M3 case c) writes pass after pass over `n` words, which start zeroed: pass v
// (from 1) writes psramtest_word(v, i) from i = 0 up, then publishes `done` = v. Stopped
// anywhere, each word must be pass done + 1's for a prefix and pass done's for the rest (pass 0's
// word being 0), and the prefix may be all of them (stopped just before publishing). Returns the
// index of the first word that breaks that, or n when none does.
uint32_t psramtest_check_writer(const volatile uint32_t *p, uint32_t n, uint32_t done);

// The minimum, the maximum and the sum of a measurement's runs.
typedef struct {
    uint32_t n;
    uint32_t min, max;
    uint64_t sum;
} psramtest_stat_t;

void psramtest_stat_add(psramtest_stat_t *s, uint32_t v);
uint32_t psramtest_stat_avg(const psramtest_stat_t *s);     // 0 with no runs

// KB/s for `bytes` in `us` microseconds (KB = 1024 bytes); 0 if us is 0.
uint32_t psramtest_kbps(uint64_t bytes, uint64_t us);
// Nanoseconds each, in tenths, for `count` operations in `cycles` cycles at `hz`: 125 is 12.5 ns.
uint32_t psramtest_ns10(uint64_t cycles, uint32_t count, uint32_t hz);

// A pseudo-random sequence (xorshift32) for the random reads and the chase ring; never 0.
uint32_t psramtest_next(uint32_t *state);

// Link `n` nodes, `stride` words apart in `ring`, into one cycle in random order: node k's first
// word holds the index of the next node. `order` is scratch of n words.
// Every node is visited once before the chase comes back to the first.
void psramtest_chase_ring(volatile uint32_t *ring, uint32_t n, uint32_t stride, uint32_t *order,
                          uint32_t seed);

#endif
