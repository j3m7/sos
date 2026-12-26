// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection as a table (docs/design/lua-arena.md §5.5): ranges in, MPU regions out,
// with no register touched, so it is tested on the host. core1_regions_add() lists one range with
// permissions of its own: a task's code runs unprivileged and sees only what is listed
// (docs/design/native.md, docs/design/script-box.md §3).
//
// The MPU (Armv8-M) wants ranges on 32-byte boundaries, and faults on an address in two regions:
// a table that would need either is refused, never rounded.

#ifndef SOS_CORE1_REGIONS_H
#define SOS_CORE1_REGIONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CORE1_REGIONS_MAX 8             // the RP2350's, for each core and security state
#define CORE1_REGION_STEP 32u

typedef struct {
    uint32_t start, end;                // [start, end)
} core1_span_t;

#define CORE1_MAY_WRITE 1u
#define CORE1_MAY_RUN   2u
#define CORE1_MAY_USER  4u              // unprivileged code too, else privileged code only

typedef struct {
    core1_span_t at[CORE1_REGIONS_MAX];
    uint8_t may[CORE1_REGIONS_MAX];     // CORE1_MAY_*; reading is always allowed
    unsigned n;
    bool failed;                        // something didn't fit or was wrong: don't use the table
} core1_regions_t;

// One more region. An empty span adds none.
void core1_regions_add(core1_regions_t *t, core1_span_t span, unsigned may);

// Region i as the registers want it: MPU_RBAR, and MPU_RLAR with attribute 0 and the region on.
uint32_t core1_region_rbar(const core1_regions_t *t, unsigned i);
uint32_t core1_region_rlar(const core1_regions_t *t, unsigned i);

#endif
