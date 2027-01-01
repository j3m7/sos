// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The settings of the board's own Wi-Fi network (docs/design/access-point.md §9): what is used where
// one isn't set, and what may be set. They are in the settings record network (net_settings.h).
//
// Pure C, host tested (tests/test_ap_conf.c).

#ifndef SOS_AP_CONF_H
#define SOS_AP_CONF_H

#include <stdbool.h>
#include <stdint.h>

#include "net/net_settings.h"

#define AP_NAME_MAX         32u             // 802.11's
#define AP_PASSWORD_LEN     20u             // of one the board makes: 100 bits
#define AP_CHANNEL_DEFAULT  6u              // where the board can't choose one
#define AP_ADDRESS_DEFAULT  0xc0a80401u     // 192.168.4.1
#define AP_PREFIX_DEFAULT   24u
#define AP_PREFIX_MIN       24u
#define AP_PREFIX_MAX       28u
#define AP_DOMAIN_DEFAULT   "home.arpa"     // RFC 8375

// settings_network_t.ap_security. 0: not set, which stands for the default of the day, so that one
// that was chosen stays when the default changes. WPA3_WPA2: each client takes the one it knows.
enum { AP_WPA2 = 1, AP_WPA3 = 2, AP_WPA3_WPA2 = 3 };

// The network's name: the one set, or "sos-" and the hostname, cut to fit.
void ap_conf_name(const settings_network_t *net, const char *hostname, char out[AP_NAME_MAX + 1]);
// May a network be on this channel in the country?
bool ap_conf_allowed(unsigned channel, const char *country);
// 0: the board chooses one at the start (net/ap_channel.h). The default when the country (two letters, or ""
// for none) doesn't have the one set.
unsigned ap_conf_channel(const settings_network_t *net, const char *country);
unsigned ap_conf_security(const settings_network_t *net);
// "WPA2", "WPA3", "WPA3 and WPA2"; NULL: not one of this firmware's.
const char *ap_conf_security_name(unsigned security);
// The board's address there; the default if none is set, or one that can't be used. False: the default.
bool ap_conf_address(const settings_network_t *net, uint32_t *address, uint8_t *prefix);

// What the names on the network end in: the default if none is set, or one that can't be used.
const char *ap_conf_domain(const settings_network_t *net);

// The network the board has joined, beside its own.
#define AP_DNS_MAX          2u
typedef struct {
    uint32_t address;                       // ours in it; 0: none
    uint8_t prefix;
    uint32_t dns[AP_DNS_MAX];               // the servers in use, in it or not; 0: none
} ap_joined_t;

// The address to start with (docs/design/ap-and-station.md §6): NULL, or why there is none, and then
// *address is the first choice. One that is set stays, and must be free of the joined network and the
// tunnel. With none set it is the first of three, one in each private range, that is also free of what the
// routes and the tunnel lead to. joined NULL: no network.
const char *ap_conf_place(const settings_network_t *net, const ap_joined_t *joined, uint32_t *address,
                          uint8_t *prefix);
// And while it runs with that address: NULL, or who has it now. set: root chose it.
const char *ap_conf_clash(const settings_network_t *net, const ap_joined_t *joined, uint32_t address,
                          uint8_t prefix, bool set);

// Is the board to pass packets on between its own network and the joined one? Only with an address that root
// chose: the default is the same on every board, and no router can have a route to it.
bool ap_conf_forward(const settings_network_t *net);

// Take a setting from the words of a command: NULL, or why not. "default" goes back to the default, which for
// the channel is "auto".
const char *ap_conf_set_name(settings_network_t *net, const char *text);
const char *ap_conf_set_channel(settings_network_t *net, const char *text, const char *country);
const char *ap_conf_set_address(settings_network_t *net, const char *text);
const char *ap_conf_set_join(settings_network_t *net, const char *text);    // on, off
const char *ap_conf_set_forward(settings_network_t *net, const char *text); // the same
// A client picks its own name, and has NAME.domain then in the board's own lookups. So one word alone is
// only for what isn't on the internet: lan, home, internal.
const char *ap_conf_set_domain(settings_network_t *net, const char *text);
const char *ap_conf_set_security(settings_network_t *net, const char *text);

// A passphrase from this many random bytes: letters and digits that aren't mistaken for others.
void ap_conf_password(const uint8_t random[AP_PASSWORD_LEN], char out[AP_PASSWORD_LEN + 1]);

// Put `allow ssh|dns|dhcp on ap` first in the rules, those that aren't there. False, and nothing is
// changed: there is no room.
bool ap_conf_rules(fw_set_t *s);

// Do two subnets share addresses?
bool ap_conf_overlaps(uint32_t a, unsigned a_prefix, uint32_t b, unsigned b_prefix);

#endif
