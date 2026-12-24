// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For test_native_core1.c.

#pragma once
#include <stdint.h>
typedef struct { uint32_t ctrl, type, rnr, rlar; } fake_sau_t;
extern fake_sau_t fake_sau;
#define sau_hw (&fake_sau)
#define M33_SAU_CTRL_ALLNS_BITS    2u
#define M33_SAU_RLAR_ENABLE_BITS   1u
