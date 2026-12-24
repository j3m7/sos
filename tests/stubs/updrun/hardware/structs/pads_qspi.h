// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_updrun.c).
#pragma once

#include <stdint.h>
typedef struct { uint32_t io[6]; } fake_pads_t;
extern fake_pads_t fake_pads;
#define pads_qspi_hw (&fake_pads)
