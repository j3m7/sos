// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's lock for the WireGuard tests (tests/test_wg_if.c, wg_lwip.c): no interrupts there, so it
// only counts, to see that every path gives it back.
#ifndef SOS_STUB_WG_CYW43_ARCH_H
#define SOS_STUB_WG_CYW43_ARCH_H
extern int lwip_locked;
static inline void cyw43_arch_lwip_begin(void) {
    lwip_locked++;
}
static inline void cyw43_arch_lwip_end(void) {
    lwip_locked--;
}
#endif
