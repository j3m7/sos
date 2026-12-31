// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header: test_core1_clear.c is the cache.
#pragma once
#include <stdint.h>
void xip_cache_invalidate_range(uintptr_t start_offset, uintptr_t size_bytes);
