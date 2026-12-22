// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clocks`: the text and the arithmetic (clocks.h).

#include "core/clocks.h"

#include <stdio.h>

#include "core/decimal.h"

const char *clocks_mhz(char *out, size_t cap, uint32_t khz) {
    uint32_t tenths = khz / 100u + (khz % 100u >= 50u);
    snprintf(out, cap, "%u.%u MHz", (unsigned)(tenths / 10u), (unsigned)(tenths % 10u));
    return out;
}

bool clocks_parse(const char *s, unsigned min, unsigned max, unsigned *tenths) {
    uint32_t khz;
    if (!decimal_milli(s, max * 100u, &khz) || khz % 100u || khz < min * 100u)
        return false;
    *tenths = khz / 100u;
    return true;
}

uint32_t clocks_divided(uint32_t source_khz, unsigned divider) {
    if (!divider)
        return 0;
    return source_khz / divider + (source_khz % divider >= divider - divider / 2u);
}

unsigned clocks_spi_divider(uint32_t source_khz, uint32_t want_khz) {
    if (!source_khz || !want_khz)
        return 0;
    // source / d <= want, in whole kHz as spi_get_baudrate() / 1000 gives them, so that a clock read
    // back from the block gives the divider it came from.
    unsigned d = source_khz / (want_khz + 1u) + 1u;
    return d + (d & 1u);
}

bool clocks_over(const clocks_row_t *row) {
    return row->limit_khz && row->khz > row->limit_khz + row->limit_khz / 1000u;
}

static const struct {
    uint8_t mhz;
    uint16_t vco_mhz;
    uint8_t div1, div2;
} sys_list[] = {                        // the order is the setting's: only ever added to
    {150, 1500, 5, 2},                  // what the SDK starts with
    {200, 1200, 6, 1},
    {218, 1308, 6, 1},                  // the PSRAM's 109 MHz, twice
};
#define SYS_COUNT (sizeof(sys_list) / sizeof(sys_list[0]))

bool clocks_sys_ok(uint8_t stored) {
    return stored == 0 || ((stored & 0x0fu) > 0 && (stored & 0x0fu) < SYS_COUNT &&
                           (stored >> 4) <= CLOCKS_GOOD);
}

uint8_t clocks_sys_store(unsigned mhz, clocks_proof_t proof) {
    if (mhz == sys_list[0].mhz)
        return 0;
    for (unsigned i = 1; i < SYS_COUNT; i++)
        if (sys_list[i].mhz == mhz)
            return (uint8_t)(i | (unsigned)proof << 4);
    return CLOCKS_SYS_NONE;
}

unsigned clocks_sys_mhz(uint8_t stored) {
    return sys_list[clocks_sys_ok(stored) ? stored & 0x0fu : 0].mhz;
}

clocks_proof_t clocks_sys_proof(uint8_t stored) {
    return clocks_sys_ok(stored) ? (clocks_proof_t)(stored >> 4) : CLOCKS_NEW;
}

bool clocks_sys_pll(unsigned mhz, uint32_t *vco_hz, unsigned *div1, unsigned *div2) {
    for (unsigned i = 0; i < SYS_COUNT; i++) {
        if (sys_list[i].mhz != mhz)
            continue;
        *vco_hz = sys_list[i].vco_mhz * 1000000u;
        *div1 = sys_list[i].div1;
        *div2 = sys_list[i].div2;
        return true;
    }
    return false;
}

clocks_boot_t clocks_boot_decide(uint8_t stored, unsigned marker_mhz, bool crashed) {
    clocks_boot_t b = {CLOCKS_DEFAULT_SYS_MHZ, stored, false, false};
    unsigned mhz = clocks_sys_mhz(stored);
    if (mhz == CLOCKS_DEFAULT_SYS_MHZ)
        return b;
    switch (clocks_sys_proof(stored)) {
    case CLOCKS_NEW:
        b.mhz = mhz;
        b.trial = true;
        b.store = clocks_sys_store(mhz, CLOCKS_TRIED);
        break;
    case CLOCKS_TRIED:
        break;
    case CLOCKS_GOOD:
        if (marker_mhz == mhz && crashed) {
            b.failed_now = true;
            b.store = clocks_sys_store(mhz, CLOCKS_TRIED);
        } else {
            b.mhz = mhz;
        }
        break;
    }
    return b;
}

unsigned clocks_wifi_divider(unsigned sys_mhz, unsigned max_mhz) {
    unsigned d = (sys_mhz + 2u * max_mhz - 1u) / (2u * max_mhz);
    return d ? d : 1u;
}

const char *clocks_heading(char *out, size_t cap) {
    snprintf(out, cap, "%-6s %11s %11s %11s  %s", "clock", "asked", "now", "limit", "from");
    return out;
}

const char *clocks_format(char *out, size_t cap, const clocks_row_t *row) {
    char asked[CLOCKS_MHZ_MAX] = "-", now[CLOCKS_MHZ_MAX] = "off", limit[CLOCKS_MHZ_MAX] = "-";
    char from[32];
    if (row->asked_khz == CLOCKS_ASKED_DEFAULT)
        snprintf(asked, sizeof(asked), "default");
    else if (row->asked_khz)
        clocks_mhz(asked, sizeof(asked), row->asked_khz);
    if (row->khz)
        clocks_mhz(now, sizeof(now), row->khz);
    if (row->limit_khz)
        clocks_mhz(limit, sizeof(limit), row->limit_khz);
    if (row->divider)
        snprintf(from, sizeof(from), "%s / %u", row->source, row->divider);
    else
        snprintf(from, sizeof(from), "%s", row->source);
    snprintf(out, cap, "%-6s %11s %11s %11s  %s%s%s%s", row->name, asked, now, limit, from,
             clocks_over(row) ? "  OVER ITS LIMIT" : "", row->note ? "  " : "",
             row->note ? row->note : "");
    return out;
}
