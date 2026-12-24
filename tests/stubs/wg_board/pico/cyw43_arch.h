// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's lock and the Wi-Fi interface, for tests/test_wg.c.
#ifndef SOS_STUB_WG_BOARD_CYW43_ARCH_H
#define SOS_STUB_WG_BOARD_CYW43_ARCH_H
#include "lwip/netif.h"
#define CYW43_ITF_STA 0
extern struct cyw43_stub {
    struct netif netif[1];
} cyw43_state;
extern int lwip_locked;
static inline void cyw43_arch_lwip_begin(void) {
    lwip_locked++;
}
static inline void cyw43_arch_lwip_end(void) {
    lwip_locked--;
}
#endif
