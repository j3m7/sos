// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests/test_console_board.c: the part of the SDK that src/shell/console_board.c uses.
#pragma once
typedef struct {
    void (*set_chars_available_callback)(void (*fn)(void *), void *param);
} stdio_driver_t;
