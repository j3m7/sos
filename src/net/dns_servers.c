// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dns_servers.h"

#include <string.h>

#include "net/route_out.h"

static ip4_addr_t lease[DNS_MAX_SERVERS], fixed[DNS_MAX_SERVERS], tunnel[DNS_MAX_SERVERS];
static bool use_fixed, off;

void dns_servers_use(void) {
    static const ip4_addr_t none[DNS_MAX_SERVERS];
    _Static_assert(DNS_MAX_SERVERS == 2, "route_table_t.pinned");
    unsigned by = route_out_default();
    if (off)
        by = FW_INTERFACES;
    const ip4_addr_t *s = by == FW_WIFI ? use_fixed ? fixed : lease : by == FW_WG ? tunnel : none;
    route_out_pin(by == FW_WG ? (const uint32_t[2]){lwip_ntohl(s[0].addr), lwip_ntohl(s[1].addr)}
                              : (const uint32_t[2]){0});
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
        ip_addr_t a;
        ip_addr_copy_from_ip4(a, s[i]);
        if (!ip_addr_eq(dns_getserver(i), &a))
            dns_setserver(i, &a);
    }
}

void dns_servers_off(bool is_off) {
    off = is_off;
    dns_servers_use();
}

void dns_servers_fixed(const ip4_addr_t f[DNS_MAX_SERVERS]) {
    use_fixed = f != NULL;
    if (f)
        memcpy(fixed, f, sizeof(fixed));
    dns_servers_use();
}

void dns_servers_tunnel(const ip4_addr_t servers[DNS_MAX_SERVERS]) {
    if (servers)
        memcpy(tunnel, servers, sizeof(tunnel));
    else
        memset(tunnel, 0, sizeof(tunnel));
    dns_servers_use();
}

void sos_dhcp_dns(const ip4_addr_t *servers, unsigned n) {
    if (!n)
        return;                             // the reply names none: the ones there were stay
    memset(lease, 0, sizeof(lease));
    memcpy(lease, servers, (n < DNS_MAX_SERVERS ? n : DNS_MAX_SERVERS) * sizeof(lease[0]));
    dns_servers_use();
}

unsigned dns_servers_wifi(ip4_addr_t out[DNS_MAX_SERVERS]) {
    const ip4_addr_t *s = use_fixed ? fixed : lease;
    unsigned n = 0;
    for (unsigned i = 0; i < DNS_MAX_SERVERS; i++)
        if (!ip4_addr_isany_val(s[i]))
            out[n++] = s[i];
    return n;
}
