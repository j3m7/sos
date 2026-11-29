// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake lwIP's lock (tests/fuzz/fake_lwip.c): begin/end keep a depth, the outermost end is a
// point where the "interrupt" (queued lwIP callbacks) may run, as on the board.
#pragma once

void cyw43_arch_lwip_begin(void);
void cyw43_arch_lwip_end(void);
