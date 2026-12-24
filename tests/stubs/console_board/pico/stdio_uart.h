// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests/test_console_board.c: the part of the SDK that src/shell/console_board.c uses.
#pragma once
#include "pico/stdio/driver.h"
extern stdio_driver_t stdio_uart;
void stdio_uart_init(void);
void stdio_uart_deinit(void);
