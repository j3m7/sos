// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The chip's address map, as far as sdcard.c asks: the program's code and constants, in flash on
// the board, lie below everything that is written (the linker's symbols).
#pragma once
#include <stdint.h>
extern const char __data_start[];
#define SRAM_BASE ((uintptr_t)__data_start)
