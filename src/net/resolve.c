// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/resolve.h"

#include <stdio.h>

#include "pico/time.h"
#include "lwip/ip4_addr.h"

#include "core/log.h"
#include "net/dns_stats.h"
#include "net/dns_wifi.h"

// Lookups in flight that net_resolve() passes its own callback for, to note when lwIP answers
// them (lwIP context, under its lock like net_resolve() itself). More at once than this
// (lwIP's table holds 4) go through with the caller's callback, their answers unnoted.
#define PENDING 8
static struct {
    bool used;
    dns_found_callback found;
    void *arg;
} pending[PENDING];

static char refused_text[96];

static void answered(const char *name, const ip_addr_t *addr, void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    dns_found_callback found = pending[i].found;
    void *caller_arg = pending[i].arg;
    pending[i].used = false;
    if (addr)
        dns_stats_answer(name, time_us_64());
    found(name, addr, caller_arg);
}

err_t net_resolve(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg) {
    ip4_addr_t literal;
    bool is_literal = ip4addr_aton(name, &literal) != 0;
    unsigned slot = PENDING, in_flight = 0;
    for (unsigned i = 0; i < PENDING; i++) {
        if (pending[i].used)
            in_flight++;
        else if (slot == PENDING)
            slot = i;
    }
    err_t err;
    if (slot < PENDING && !is_literal) {
        pending[slot].used = true;
        pending[slot].found = found;
        pending[slot].arg = arg;
        err = dns_gethostbyname(name, addr, answered, (void *)(uintptr_t)slot);
        if (err != ERR_INPROGRESS)
            pending[slot].used = false;     // answered now, or refused: no callback comes
    } else {
        err = dns_gethostbyname(name, addr, found, arg);
    }
    uint32_t again;
    dns_outcome_t o = dns_stats_lookup(name, is_literal,
                                       err == ERR_OK ? DNS_R_OK
                                       : err == ERR_INPROGRESS ? DNS_R_INPROGRESS : DNS_R_OTHER,
                                       time_us_64(), &again);
    if (o == DNS_REFUSED) {
        if (err == ERR_MEM)
            snprintf(refused_text, sizeof(refused_text), "DNS lookup refused: the resolver's "
                     "table is full (%u lookups in flight)", in_flight);
        else if (err == ERR_VAL)            // lwIP's word for an empty list
            snprintf(refused_text, sizeof(refused_text), "DNS lookup refused: there are no DNS "
                     "servers ('net')");
        else
            snprintf(refused_text, sizeof(refused_text), "DNS lookup refused (lwIP error %d)",
                     (int)err);
    } else if (o == DNS_MISS && again != DNS_STATS_NEVER) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "dns: %s asked again %lu s after its last answer",
                name, (unsigned long)again);
    }
    return err;
}

err_t net_resolve_wifi(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg) {
    ip4_addr_t literal;
    if (ip4addr_aton(name, &literal)) {
        ip_addr_copy_from_ip4(*addr, literal);
        return ERR_OK;
    }
    err_t err = dns_wifi_ask(name, found, arg);
    uint32_t again;
    dns_stats_lookup(name, false, err == ERR_INPROGRESS ? DNS_R_INPROGRESS : DNS_R_OTHER,
                     time_us_64(), &again);
    if (err != ERR_INPROGRESS)
        snprintf(refused_text, sizeof(refused_text), "DNS lookup refused: %s",
                 err == ERR_RTE   ? "Wi-Fi is down, or has no DNS servers"
                 : err == ERR_MEM ? "too many are waiting" : "not a name");
    return err;
}

const char *net_resolve_refused(void) {
    return refused_text[0] ? refused_text : "DNS lookup refused";
}
