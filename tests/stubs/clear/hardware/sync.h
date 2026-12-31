// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_core1_clear.c, which counts the barriers).
#pragma once
void barrier(void);
#define __dsb() barrier()
