// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Names that the board knows without asking a server, for its own lookups: lwIP asks here first
// (DNS_LOOKUP_LOCAL_EXTERN, config/lwipopts.h). Today those of its own Wi-Fi network (net/ap_dns.h).
// lwIP's lock is held for every call.

#ifndef SOS_DNS_LOCAL_H
#define SOS_DNS_LOCAL_H

#include <stddef.h>
#include <stdint.h>

// The address of `name`, n bytes; 0: not known here.
typedef uint32_t (*dns_local_t)(const char *name, size_t n);
void dns_local_ask(dns_local_t who);        // NULL: nobody

#endif
