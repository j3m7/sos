// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_updrun.c).
#pragma once

#include <stdint.h>
void xip_cache_clean_all(void);
void xip_cache_invalidate_range(uintptr_t start_offset, uintptr_t size_bytes);
