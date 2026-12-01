// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for the Pico SDK's cyw43_arch.h, for tests/test_nts_sync.c: the lwIP lock is a
// no-op (the test's fake lwIP runs callbacks from the test's own loop).
#pragma once

static inline void cyw43_arch_lwip_begin(void) {}
static inline void cyw43_arch_lwip_end(void) {}
