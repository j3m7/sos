// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The settings record network (docs/design/settings-store.md §4): the filter, the routes, the
// board's own Wi-Fi network, and the WireGuard tunnel but for the key the board made, which is in the
// identity. A record of its own,
// so that one that can't be read closes the network and nothing else.
//
// Lists are here as they are stored; net/fw.h and the features turn them into what they use.
// Addresses are 4 bytes in network order. Whether a route has what it needs (an allowed address, a
// policy) is for the commands to check before they save: a record without isn't damaged.

#ifndef SOS_NET_SETTINGS_H
#define SOS_NET_SETTINGS_H

#include "core/setrecords.h"
#include "net/fw.h"

#define NET_POLICIES        4u
#define NET_ROUTES          8u
#define NET_ALLOWED         4u
#define NET_DNS             2u
#define NET_KEEPALIVE_MAX   3600
#define NET_DOMAIN_MAX      30u             // what a DHCP answer has room for (net/dhcpd.h)

enum { NET_ROUTE_WIFI = 0, NET_ROUTE_WG = 1, NET_ROUTE_UNREACHABLE = 255 };

typedef struct {
    uint8_t rules, rule[FW_RULES][FW_RULE_LEN];     // fw_rule_save()'s form, in their order
    // Interface, open (0 or 1). One not listed has its own default, which for a later kind of
    // interface may be closed: whoever loads the record starts from the filter's defaults.
    uint8_t policies, policy[NET_POLICIES][2];
    uint8_t routes, route[NET_ROUTES][10];          // to, prefix, NET_ROUTE_*, gateway (0: none)
    uint8_t wg_on;                                  // start the tunnel at boot
    uint8_t wg_imported[IDENTITY_WG_KEY];           // used in place of the board's own key
    uint8_t wg_peer[IDENTITY_WG_KEY];
    uint8_t wg_psk[IDENTITY_WG_KEY];
    char wg_host[CONFIG_NTP_SERVER_MAX + 1];        // the peer's name or address
    uint16_t wg_port;
    uint8_t wg_addr[4], wg_prefix;                  // ours inside the tunnel
    uint16_t wg_keepalive_s;
    uint8_t wg_allowed_count, wg_allowed[NET_ALLOWED][5];   // address, prefix: beside the subnet
    uint8_t wg_dns_count, wg_dns[NET_DNS][4];
    // The board's own Wi-Fi network (net/ap_conf.h says what 0 or empty stands for, and what is used).
    uint8_t ap_on;                                  // start it at boot; alone, or see ap_join
    char ap_name[CONFIG_SSID_MAX + 1];
    char ap_password[CONFIG_PASSWORD_MAX + 1];
    uint8_t ap_security, ap_channel;
    uint8_t ap_addr[4], ap_prefix;                  // the board's address there
    uint8_t ap_join;                                // join the saved networks too
    char ap_domain[NET_DOMAIN_MAX + 1];             // what the names there end in
    // Between the two (docs/design/forwarding.md): the rules (fw_pass_save()), in their order, and is it on?
    uint8_t passes, pass[FW_PASS_RULES][FW_PASS_LEN];
    uint8_t ap_forward;
} settings_network_t;

extern const settab_t settings_network_table;

// Did root choose a policy for this interface?
bool net_policy_chosen(const settings_network_t *net, unsigned interface);
// Is the network to/prefix all in the one of an address and its prefix (0: none)?
bool net_inside(uint32_t to, unsigned prefix, const uint8_t addr[4], unsigned of);
// May the tunnel's peer send from all of this network: is it in the tunnel's own, or an allowed one?
bool net_wg_allows(const settings_network_t *net, uint32_t to, unsigned prefix);

// The longest list, checked against the table by tests/test_settab.c.
#define NETWORK_LONGEST 848u
_Static_assert(NETWORK_LONGEST + SETTAB_ROOM <= SETREC_MAX, "room for newer firmware");

#endif
