// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The uptime kept across resets in POWMAN scratch (core/glitchdet.c, #898): all 32 bits of the
// register are seconds (136 years), with no marker of its own. Whether it was written by SOS
// since the registers last cleared is told by REG_COUNT's marker instead: the two registers are
// in the same POWMAN scratch block, so they always clear together. A boot writes the uptime as 0
// before it writes the count's marker, so a reset between the two leaves 0, never a stale run.
// Header-only, so it is tested on the host.

#ifndef SOS_UPTIMEREG_H
#define SOS_UPTIMEREG_H

#include <stdint.h>

#define UPTIMEREG_MAGIC_COUNT 0x474c0000u   // "GL": REG_COUNT's upper half
#define UPTIMEREG_UNKNOWN     UINT32_MAX    // no uptime kept (the registers were cleared)

// The previous run's uptime in seconds from the two registers as a boot finds them.
static inline uint32_t uptimereg_read(uint32_t count_reg, uint32_t uptime_reg) {
    return (count_reg & 0xffff0000u) == UPTIMEREG_MAGIC_COUNT ? uptime_reg : UPTIMEREG_UNKNOWN;
}

// What the uptime register holds `now_us` after boot: whole seconds, held at UNKNOWN - 1 after
// 136 years so it never reads as unknown.
static inline uint32_t uptimereg_value(uint64_t now_us) {
    uint64_t s = now_us / 1000000;
    return s >= UPTIMEREG_UNKNOWN ? UPTIMEREG_UNKNOWN - 1 : (uint32_t)s;
}

#endif
