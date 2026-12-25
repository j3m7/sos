// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's request for an address, sent again before lwIP would: see dhcp_again.h.

#include "net/dhcp_again.h"

#include "lwip/dhcp.h"
#include "lwip/ip4_addr.h"
#include "lwip/prot/dhcp.h"

bool dhcp_again_wanted(const struct netif *n) {
    const struct dhcp *d = netif_dhcp_data(n);
    return d && netif_is_up(n) && netif_is_link_up(n) && ip4_addr_isany_val(*netif_ip4_addr(n)) &&
        (d->state == DHCP_STATE_SELECTING || d->state == DHCP_STATE_REQUESTING);
}

void dhcp_again(struct netif *n) {
    if (!dhcp_again_wanted(n))
        return;
    struct dhcp *d = netif_dhcp_data(n);
    u8_t state = d->state, tries = d->tries;
    u16_t timeout = d->request_timeout;
    d->request_timeout = 1;
    dhcp_fine_tmr();
    d = netif_dhcp_data(n);
    if (d && d->state == state) {
        d->tries = tries;
        d->request_timeout = timeout;
    }
}
