// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What lwIP needs from its port and from SOS, for the WireGuard tests that run it
// (tests/test_wg_if.c, wg_lwip.c). They define sys_now() themselves.

#ifndef SOS_WG_LWIP_PORT_H
#define SOS_WG_LWIP_PORT_H

#include <stdlib.h>

#include "lwip/sys.h"

int lwip_locked;                            // tests/stubs/wg/pico/cyw43_arch.h

sys_prot_t sys_arch_protect(void) {
    return 0;
}
void sys_arch_unprotect(sys_prot_t p) {
    (void)p;
}
void sos_sntp_set_time(unsigned int sec, unsigned int us) {
    (void)sec;
    (void)us;
}
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) {
    *sec = *us = 0;
}
unsigned int sos_net_rand(void) {
    return (unsigned int)rand();
}
unsigned int sos_tcp_isn(unsigned int local_ip, unsigned short local_port, unsigned int remote_ip,
                         unsigned short remote_port) {
    return local_ip ^ remote_ip ^ ((unsigned int)local_port << 16) ^ remote_port;
}

#endif
