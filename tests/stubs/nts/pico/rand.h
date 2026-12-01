// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for the Pico SDK's rand.h, for tests/test_nts_sync.c (which defines it).
#pragma once

#include <stdint.h>

uint64_t get_rand_64(void);
