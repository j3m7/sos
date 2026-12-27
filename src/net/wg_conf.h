// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The WireGuard tunnel's settings (docs/design/wireguard.md §5.5): from the settings records
// identity and network, and the forms people type and see. Pure C, host tested.

#ifndef SOS_WG_CONF_H
#define SOS_WG_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/config.h"
#include "net/net_settings.h"

#define WG_CONF_KEY         32u
#define WG_CONF_KEY_TEXT    45u             // base64 and a NUL
#define WG_CONF_HOST_MAX    CONFIG_NTP_SERVER_MAX
#define WG_CONF_PORT        51820u          // WireGuard's usual one
#define WG_CONF_KEEPALIVE   25u

typedef struct {
    bool have_priv, have_peer, have_psk;
    bool imported;                          // priv isn't the board's own
    bool on;                                // start it at boot
    uint8_t priv[WG_CONF_KEY], peer_pub[WG_CONF_KEY], psk[WG_CONF_KEY];
    char host[WG_CONF_HOST_MAX + 1];        // the peer's name or address; "": not set up
    uint16_t port;
    uint8_t addr[4], prefix;                // ours inside the tunnel
    uint16_t keepalive_s;
    uint8_t allowed_count, allowed[NET_ALLOWED][5];     // networks behind the peer: address, prefix
    uint8_t dns_count, dns[NET_DNS][4];     // for the board's names while the tunnel is its default
} wg_conf_t;

// Take them from the records. A peer's name or an address that can't be used is as if not set.
void wg_conf_get(const settings_identity_t *id, const settings_network_t *net, wg_conf_t *c);
// Put them in the network record, all but the board's own key, which is the identity's.
void wg_conf_put(const wg_conf_t *c, settings_network_t *net);

// Is all there that a tunnel needs?
bool wg_conf_complete(const wg_conf_t *c);

// Each NULL, or what's wrong with the text.
const char *wg_conf_parse_key(const char *text, uint8_t out[WG_CONF_KEY]);
const char *wg_conf_parse_endpoint(const char *text, wg_conf_t *c);     // host or host:port
const char *wg_conf_parse_address(const char *text, wg_conf_t *c);      // 10.99.0.2/24, 10.5.0.2/32
const char *wg_conf_parse_keepalive(const char *text, wg_conf_t *c);    // 0 to 3600
// Lists, with commas or spaces between; "-": none. Two halves of the internet (/1) are all of it.
const char *wg_conf_parse_networks(const char *text, wg_conf_t *c);     // 10.0.0.0/8, 0.0.0.0/0
const char *wg_conf_parse_dns(const char *text, wg_conf_t *c);

#define WG_CONF_LIST        (NET_ALLOWED * 20u)     // either list as text
const char *wg_conf_networks_text(const wg_conf_t *c, char out[WG_CONF_LIST]);
const char *wg_conf_dns_text(const wg_conf_t *c, char out[WG_CONF_LIST]);

void wg_conf_key_text(const uint8_t key[WG_CONF_KEY], char out[WG_CONF_KEY_TEXT]);

#endif
