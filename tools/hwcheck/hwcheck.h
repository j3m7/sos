// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: what the checks share. Each check prints one line, "PASS <name>: <detail>" or
// "FAIL <name>: <detail>"; hwcheck.c counts them and prints the RESULT line.

#ifndef HWCHECK_H
#define HWCHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pico/types.h"

// A check's result line, counted for the pass's RESULT line.
void hw_result(bool ok, const char *name, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
// A line that is information, not a check.
void hw_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// A word that depends on every bit of x (lowbias32, Chris Wellons' integer hash): the test
// patterns are hw_mix(address ^ seed), so a word read from the wrong place, or left over from
// an earlier pass with another seed, doesn't match.
static inline uint32_t hw_mix(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

// Bytes per second for n bytes in us microseconds (callers divide by 1024 or by 1024 * 1024).
static inline double hw_rate(size_t n, uint64_t us) {
    return us ? (double)n * 1e6 / (double)us : 0.0;
}

void hw_chip_checks(void);
void hw_psram_checks(uint pass);
// write: run the flash write test (always, in the RAM-only image).
void hw_flash_checks(uint pass, bool write);
void hw_wifi_checks(void);

#endif
