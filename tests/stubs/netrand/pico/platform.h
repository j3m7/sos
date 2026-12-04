// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for the Pico SDK's pico/platform.h, for tests/test_netrand.c (which defines
// panic(): it records the message and jumps back to the test).
#pragma once

void panic(const char *fmt, ...) __attribute__((noreturn));
