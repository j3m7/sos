// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for the Pico SDK's pico/time.h, for the tests of src/net/netrand.c and
// src/core/memhold.c (which define the clock and move it).
#pragma once

#include <stdint.h>

uint64_t time_us_64(void);
