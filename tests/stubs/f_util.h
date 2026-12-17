// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the SD card library's f_util.h (the tests on real FatFs implement it, or tests/fs_fat_board_stubs.c).
#pragma once

#include "ff.h"

const char *FRESULT_str(FRESULT i);
