// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's own Wi-Fi network (docs/design/access-point.md): starting it, keeping it up, and what it
// means for the station, which stays quiet meanwhile (§6). Its settings: net/ap_conf.h. Its interface
// in the routes and the filter is `ap` (net/fw.h).
//
// Main loop only, but for the driver's hook.

#ifndef SOS_WIFI_AP_H
#define SOS_WIFI_AP_H

#include <stdbool.h>
#include <stdint.h>

#include "net/dhcpd.h"

typedef struct {
    bool up;
    const char *state;                      // "running", "starting", or why it isn't
    const char *failed;                     // why the last start failed; NULL once it is up or off
    bool dhcp, dns;                         // up: its servers run
    unsigned max_clients;                   // the chip's; 0: not read
    // While it is up, what it started with: `wifi ap set` and `key new` count from the next start.
    const char *name, *domain;
    unsigned channel;
    bool channel_joined;                    // it is the joined network's
    bool channel_auto;                      // the board chose it
    unsigned security;                      // AP_WPA2 and so on (net/ap_conf.h)
    uint32_t address;
    uint8_t prefix;
    bool forwards;                          // between it and the joined network
    bool old_key;                           // `key new` since
} wifi_ap_status_t;

#if SOS_HAVE_AP
// Is it to run (`wifi ap on`, saved)?
bool wifi_ap_on(void);
// Is the station to stay quiet for it, that is join nothing and scan nothing? `wifi ap set join`, as it was
// when the network was turned on, or at boot.
bool wifi_ap_alone(void);
// On the air.
bool wifi_ap_up(void);
// Once a pass, after wifi_start(): starts it when it is to run, a step a pass, and stops it when it
// isn't.
void wifi_ap_poll(void);
// A client associated again, says the chip (net/wifi.c). The driver's lock is held, and nothing may be asked
// of the chip.
void wifi_ap_came_back(const uint8_t mac[6]);
// The same for one that associated, with the reason the chip gives: 0, or why it was refused.
void wifi_ap_associated(const uint8_t mac[6], uint32_t reason);
// Off the air at once. True if it was on it. The next wifi_ap_poll() starts it again if it is to run.
bool wifi_ap_stop(void);
void wifi_ap_status(wifi_ap_status_t *out);
// The address it would start with now: NULL, or why it can't start (ap_conf_place()).
const char *wifi_ap_place(uint32_t *address, uint8_t *prefix);
void wifi_ap_key_changed(void);             // the saved passphrase is another one now
// With what is saved now it can't start before the board restarts: the chip keeps another WPA3 password.
bool wifi_ap_needs_restart(void);
#define WIFI_AP_CLIENTS_MAX 16u
// The hardware addresses of the clients that are on it: how many. Asks the chip.
unsigned wifi_ap_clients(uint8_t macs[WIFI_AP_CLIENTS_MAX][6]);
// The address and name it has from the board; false: none, so it has one set by hand, or none yet.
bool wifi_ap_lease(const uint8_t mac[6], dhcpd_lease_t *out);
#else
static inline bool wifi_ap_on(void) { return false; }
static inline bool wifi_ap_alone(void) { return false; }
static inline bool wifi_ap_up(void) { return false; }
static inline void wifi_ap_poll(void) {}
static inline void wifi_ap_came_back(const uint8_t mac[6]) { (void)mac; }
static inline void wifi_ap_associated(const uint8_t mac[6], uint32_t reason) { (void)mac, (void)reason; }
static inline bool wifi_ap_stop(void) { return false; }
#endif

#endif
