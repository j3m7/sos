// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dns_local.h"

#include "lwip/dns.h"

static dns_local_t names;

void dns_local_ask(dns_local_t who) {
    names = who;
}

err_t sos_dns_local(const char *name, size_t n, ip_addr_t *address) {
    uint32_t a = names ? names(name, n) : 0;
    if (!a)
        return ERR_ARG;
    ip_addr_set_ip4_u32(address, lwip_htonl(a));
    return ERR_OK;
}
