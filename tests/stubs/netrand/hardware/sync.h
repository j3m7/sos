// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for the Pico SDK's hardware/sync.h, for tests/test_netrand.c (which defines the
// two functions and counts the calls).
#pragma once

#include <stdint.h>

uint32_t save_and_disable_interrupts(void);
void restore_interrupts(uint32_t status);
