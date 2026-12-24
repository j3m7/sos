// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_updrun.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define count_of(a) (sizeof(a) / sizeof((a)[0]))
#define __no_inline_not_in_flash_func(f) f
#define __compiler_memory_barrier() __asm__ volatile("" ::: "memory")
#define SRAM_BASE 0u
#define SRAM_END UINTPTR_MAX
