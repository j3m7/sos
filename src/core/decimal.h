// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A decimal number typed on the command line, without the C library's floats (#512). newlib's
// float parsing and printing share one unlocked state (dtoa's Bigint freelist, in the one
// reentrancy structure both cores use), and Lua on core 1 converts numbers with them all the
// time: so they are Lua's alone, and core 0's commands parse numbers here. Pure C, host-tested.

#ifndef SOS_DECIMAL_H
#define SOS_DECIMAL_H

#include <stdbool.h>
#include <stdint.h>

// `s` as thousandths: "37.5" -> 37500, "25" -> 25000, "0.125" -> 125. Digits, then at most one
// '.' with 1 to 3 digits after it; nothing else (no sign, space, exponent, or "5." / ".5").
// False if it isn't that, or is over `max` thousandths.
bool decimal_milli(const char *s, uint32_t max, uint32_t *out);

#endif
