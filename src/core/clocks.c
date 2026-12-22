// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clocks`: the text and the arithmetic (clocks.h).

#include "core/clocks.h"

#include <stdio.h>

// "36.3 MHz", one decimal.
static void format_mhz(char *out, size_t cap, uint32_t khz) {
    uint32_t tenths = khz / 100u + (khz % 100u >= 50u);
    snprintf(out, cap, "%u.%u MHz", (unsigned)(tenths / 10u), (unsigned)(tenths % 10u));
}

uint32_t clocks_divided(uint32_t source_khz, unsigned divider) {
    if (!divider)
        return 0;
    return source_khz / divider + (source_khz % divider >= divider - divider / 2u);
}

bool clocks_over(const clocks_row_t *row) {
    return row->limit_khz && row->khz > row->limit_khz + row->limit_khz / 1000u;
}

const char *clocks_heading(char *out, size_t cap) {
    snprintf(out, cap, "%-6s %11s %11s  %s", "clock", "now", "limit", "from");
    return out;
}

const char *clocks_format(char *out, size_t cap, const clocks_row_t *row) {
    char now[20] = "off", limit[20] = "-", from[32];
    if (row->khz)
        format_mhz(now, sizeof(now), row->khz);
    if (row->limit_khz)
        format_mhz(limit, sizeof(limit), row->limit_khz);
    if (row->divider)
        snprintf(from, sizeof(from), "%s / %u", row->source, row->divider);
    else
        snprintf(from, sizeof(from), "%s", row->source);
    snprintf(out, cap, "%-6s %11s %11s  %s%s", row->name, now, limit, from,
             clocks_over(row) ? "  OVER ITS LIMIT" : "");
    return out;
}
