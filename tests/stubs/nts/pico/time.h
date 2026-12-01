// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for the Pico SDK's time.h, for tests/test_nts_sync.c (which defines the boot
// timer and moves it).
#pragma once

#include <stdint.h>

uint64_t time_us_64(void);
