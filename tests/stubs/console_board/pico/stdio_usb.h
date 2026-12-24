// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests/test_console_board.c: the part of the SDK that src/shell/console_board.c uses.
#pragma once
#include <stdbool.h>
bool stdio_usb_init(void);
bool stdio_usb_connected(void);
