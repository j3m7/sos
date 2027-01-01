// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_updrun.c).
#pragma once

#include <stdint.h>
typedef struct { struct { uint32_t timing, rfmt, rcmd; } m[2]; uint32_t atrans[8]; } fake_qmi_t;
extern fake_qmi_t fake_qmi;
#define qmi_hw (&fake_qmi)
#define QMI_ATRANS2_BASE_LSB 0
#define QMI_ATRANS2_SIZE_LSB 16
