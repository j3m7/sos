// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's WireGuard tunnel (docs/design/wireguard.md): its settings in flash, the peer's
// address looked up, and the interface (net/wg_if.h) run from the main loop.
//
// Main loop only, but for wg_covers().

#ifndef SOS_WG_H
#define SOS_WG_H

#include <stdbool.h>
#include <stdint.h>

#include "lwip/ip_addr.h"

#include "net/wg_conf.h"
#include "net/wg_if.h"

// At boot, after settings_init() and the network's start: turn it on if it was.
void wg_boot(void);
void wg_poll(void);

// The saved settings, keys included: the caller wipes them (wg_forget()). NULL, or why they
// can't be read; nothing saved is no error, and an empty configuration.
const char *wg_load(wg_conf_t *c);
// Save them, but for the board's own private key; the filter's and the routes stay. NULL, or why not.
const char *wg_save(const wg_conf_t *c);
// Is there a key this board made for itself, in use or behind an imported one?
bool wg_has_own_key(void);
// Save such a key. NULL, or why not.
const char *wg_save_private(const uint8_t priv[WG_CONF_KEY]);
void wg_forget(wg_conf_t *c);

// Run the tunnel with the saved settings (again, if it was on). NULL, or why it can't. It may
// still wait for the network, the clock or memory: wg_status() says.
const char *wg_on(void);
void wg_off(void);
bool wg_is_on(void);

typedef struct {
    bool on;
    const char *waiting;                    // why there's no interface yet, or NULL
    ip4_addr_t endpoint;                    // the peer's address, once looked up
    wg_if_stats_t t;                        // the interface's
    uint64_t now_ms;
} wg_status_t;
void wg_status(wg_status_t *s);

// Does a connection to this address go through the tunnel?
bool wg_covers(const ip_addr_t *to);

#endif
