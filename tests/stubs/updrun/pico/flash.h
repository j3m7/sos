// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_flashop.c).
#pragma once
#include <stdint.h>
#define PICO_OK 0
int flash_safe_execute(void (*fn)(void *), void *param, uint32_t timeout_ms);
