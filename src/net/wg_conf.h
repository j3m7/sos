// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The WireGuard tunnel's settings (docs/design/wireguard.md §5.5): their fields in the feature
// record (core/featrec.h), and the forms people type and see. Pure C, host tested.

#ifndef SOS_WG_CONF_H
#define SOS_WG_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/config.h"

#define WG_CONF_KEY         32u
#define WG_CONF_KEY_TEXT    45u             // base64 and a NUL
#define WG_CONF_HOST_MAX    CONFIG_NTP_SERVER_MAX
#define WG_CONF_PORT        51820u          // WireGuard's usual one
#define WG_CONF_KEEPALIVE   25u

typedef struct {
    bool have_priv, have_peer, have_psk;
    bool on;                                // start it at boot
    uint8_t priv[WG_CONF_KEY], peer_pub[WG_CONF_KEY], psk[WG_CONF_KEY];
    char host[WG_CONF_HOST_MAX + 1];        // the peer's name or address; "": not set up
    uint16_t port;
    uint8_t addr[4], prefix;                // ours inside the tunnel
    uint16_t keepalive_s;
    bool lost;                              // what is saved doesn't open: 'wg setup' replaces it
} wg_conf_t;

// Read them from the record's list. A field that is missing or malformed is as if not set.
void wg_conf_get(const uint8_t *list, size_t len, wg_conf_t *c);
// Put them in the list, in place of those there. False if there's no room: use the list no more.
bool wg_conf_put(uint8_t *list, size_t *len, size_t cap, const wg_conf_t *c);

// Is all there that a tunnel needs?
bool wg_conf_complete(const wg_conf_t *c);

// Each NULL, or what's wrong with the text.
const char *wg_conf_parse_key(const char *text, uint8_t out[WG_CONF_KEY]);
const char *wg_conf_parse_endpoint(const char *text, wg_conf_t *c);     // host or host:port
const char *wg_conf_parse_address(const char *text, wg_conf_t *c);      // 10.99.0.2/24
const char *wg_conf_parse_keepalive(const char *text, wg_conf_t *c);    // 0 to 3600

void wg_conf_key_text(const uint8_t key[WG_CONF_KEY], char out[WG_CONF_KEY_TEXT]);

#endif
