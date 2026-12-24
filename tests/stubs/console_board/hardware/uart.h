// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests/test_console_board.c: the part of the SDK that src/shell/console_board.c uses.
#pragma once
#include <stdbool.h>
#define uart_default 0
void uart_tx_wait_blocking(int uart);
bool uart_is_readable(int uart);
