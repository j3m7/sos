// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The WireGuard tunnel as a network interface of lwIP's (docs/design/wireguard.md §5): one peer,
// one subnet. lwIP sends what is for that subnet here, and everything else where it did before.
//
// lwIP's callbacks run in interrupts, so they only copy packets into two short queues. All of the
// protocol (net/wg_proto.h) runs in wg_if_poll(), from the main loop.
//
// Every function here is for the main loop, and takes lwIP's lock itself.

#ifndef SOS_WG_IF_H
#define SOS_WG_IF_H

#include <stdbool.h>
#include <stdint.h>

#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "net/net_settings.h"
#include "net/wg_proto.h"

#define WG_IF_MTU       1420u
// Packets waiting for the main loop, 1.5 KB each while the tunnel is up. Coming in, a TCP window
// of the size every connection but `fetch` has (SOS_TCP_WND_SMALL) has to fit, or a busy main loop
// loses packets and speed: 11,680 bytes, 9 packets of the tunnel's 1,380, and one to spare. Going
// out, lwIP keeps what doesn't fit and tries again.
#define WG_IF_RX        10u
#define WG_IF_TX        4u

typedef struct {
    uint8_t priv[WG_KEY_LEN], peer_pub[WG_KEY_LEN], psk[WG_KEY_LEN];
    bool have_psk;
    ip4_addr_t endpoint;                    // the peer's address outside the tunnel
    uint16_t port;
    ip4_addr_t addr;                        // ours inside, and the subnet's prefix length
    uint8_t prefix;                         // 8..30, or 32: no subnet
    // The networks behind the peer: what it may send from besides the subnet.
    uint8_t allowed_count;
    struct { ip4_addr_t net, mask; } allowed[NET_ALLOWED];
    uint16_t keepalive_s;                   // 0: none, and a session only while it's used
} wg_if_config_t;

typedef struct {
    wg_random_fn random;
    void *random_ctx;
    // The time now, if the clock can be trusted: false, and no handshake is started (§5.3).
    bool (*clock)(uint64_t *unix_s, uint32_t *ns);
    // A packet was queued: run the main loop. From an interrupt.
    void (*wake)(void);
} wg_if_hooks_t;

typedef enum {
    WG_IF_DOWN,
    WG_IF_NO_CLOCK,                         // a session is wanted, and the clock isn't checked
    WG_IF_NO_LINK,                          // the Wi-Fi network is down
    WG_IF_OVERLAP,                          // it has addresses of the tunnel's subnet
    WG_IF_IDLE,                             // no session, and nothing to send
    WG_IF_TRYING,                           // handshakes are going out
    WG_IF_UP,
} wg_if_state_t;

typedef struct {
    wg_if_state_t state;
    uint16_t port;                          // our UDP port, for a firewall's rule or its log
    bool ever;                              // a session was made since wg_if_up()
    uint64_t session_ms;                    // when the last one was
    uint32_t tries;                         // handshakes sent since then
    uint32_t bad_responses;                 // since then too: the peer has another preshared key, or a forger
    uint32_t rx_packets, tx_packets;
    uint64_t rx_bytes, tx_bytes;            // of IP packets, padding left out
    uint32_t rx_full, tx_full;              // packets the queues had no room for
    uint32_t rx_bad;                        // not from the peer, or replayed, or not for us
} wg_if_stats_t;

// From now on what is for the tunnel's subnet goes to the tunnel or nowhere, whether it is up or
// not, and never out over Wi-Fi in the clear. While the Wi-Fi network has addresses of that subnet
// itself they are that network's, or the board couldn't be reached there. NULL, or why not.
const char *wg_if_claim(const ip4_addr_t *addr, uint8_t prefix, struct netif *wifi);

// The Wi-Fi network may have changed: look again. wg_if_poll() does it too.
void wg_if_place(void);

// Start the tunnel over the Wi-Fi interface. NULL, or why not. The configuration is copied. The
// subnet is claimed even if there's no memory for the rest.
const char *wg_if_up(const wg_if_config_t *c, const wg_if_hooks_t *hooks, struct netif *wifi,
                     uint64_t now_ms);

// Stop it: the claim and the interface go, connections through it end, and keys and queues are
// wiped and freed. The time of the last handshake is kept until the next boot, so that the next
// tunnel's are later: a peer ignores an earlier one.
void wg_if_down(void);

// Stop it and forget that time too: the board has another owner, and will have another key.
void wg_if_forget(void);

// The peer has another address now. Its port and the session stay.
void wg_if_set_endpoint(const ip4_addr_t *a);

// Work through what is queued and what is due, at most one X25519 a call. Returns how many ms
// from now to call again if nothing wakes the loop: 0 at once, UINT32_MAX never (it is down).
uint32_t wg_if_poll(uint64_t now_ms);

void wg_if_stats(wg_if_stats_t *s, uint64_t now_ms);

#endif
