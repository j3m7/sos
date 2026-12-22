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
