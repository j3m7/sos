// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Wi-Fi station connection, driven from the main loop without blocking: connects to one of the
// networks saved in the live configuration (the first in sight, in the order saved), retries
// after failures and reconnects if the link drops.
// Power saving follows the configuration too (off by default).
//
// While connected it also announces its address once a minute (a gratuitous ARP). A device that
// sends nothing stops receiving broadcasts (seen within a couple of minutes, power saving on or
// off), so it can't answer ARP queries, and once the router's ARP entry expires it becomes
// unreachable ("no route to host") until it sends something itself.

#ifndef SOS_WIFI_H
#define SOS_WIFI_H

#include <stdbool.h>
#include <stdint.h>

#include "core/config.h"
#include "net/ap_order.h"
#include "net/wifi_names.h"

// The saved country as the driver's code, for cyw43_arch_init_with_country().
uint32_t wifi_country_code(void);

// Enable station mode and start connecting if a network is configured. After cyw43_arch_init().
void wifi_start(void);

// Advance the connection: call from the main loop. Logs state changes.
void wifi_poll(void);

// Drop the current connection and connect again with the (possibly changed) configuration,
// starting from the first saved network. While connected, a network preferred over the one in
// use that comes into reach isn't noticed: only a new attempt (this, or a dropped link) looks.
void wifi_reconnect(void);

// Leave the network for good (`poweroff --halt`): the link goes down and nothing brings it back,
// since the caller stops the main loop, and wifi_poll() with it. The chip stays on: the LED is
// its pin.
void wifi_stop(void);

// Before a restart that was asked for (wdog.c): tell the access point that the board leaves, if
// it is on a network or joining one. An access point that isn't told keeps the connection for
// some seconds after the restart, and one was seen to leave the new start's first join
// unanswered for that long (src/net/README.md, "Leaving before a restart"). True when the chip
// took the request: the caller then gives the frame a moment to go out. Milliseconds as a rule;
// about 2 s at most, with a chip that doesn't answer. Never called from a crash or a watchdog
// reset.
bool wifi_leave_for_restart(void);

// Apply the power-saving setting (settings()->wifi_powersave) to the radio: takes effect at once.
void wifi_apply_power(void);

// Give the chip the saved tries of a frame (config_wifi_retries(): `wifi retries`, 15 unless set):
// how often it sends a frame of an aggregate before it gives it up ("ampdu_retry_limit", 5 in the
// chip). At once, and wifi.c does it each time the link comes up. False if the chip didn't take
// the value, which is logged; Wi-Fi works on with the tries the chip has. True also when the
// chip's driver never started: there is nothing to tell then.
bool wifi_apply_retries(void);

// The station's MAC address, as the chip gave it when Wi-Fi started: the one in use, and the chip's
// own, which differ while root has set one (`wifi mac`). A change is used from the next start on.
// False if the chip's driver didn't start or the chip didn't say.
bool wifi_mac(uint8_t in_use[CONFIG_MAC_LEN], uint8_t own[CONFIG_MAC_LEN]);
#define WIFI_MAC_TEXT 18
const char *wifi_mac_text(const uint8_t mac[CONFIG_MAC_LEN], char out[WIFI_MAC_TEXT]);

// The keepalive announcement (on at boot). Off is only for testing: the device can then become
// unreachable after a while without traffic.
void wifi_set_keepalive(bool on);
bool wifi_keepalive(void);

// ARP packets received and sent since boot (lwIP's counters; they wrap at 65536).
void wifi_arp_counts(unsigned *received, unsigned *sent);

// Radio state while connected, from the Wi-Fi chip. False if a value couldn't be read.
typedef struct {
    int32_t rssi;           // dBm
    uint32_t channel;
    uint8_t bssid[6];       // the access point
    int32_t noise;          // dBm, the chip's noise floor estimate (0 if unknown)
    int32_t rate;           // current transmit rate, in 500 kbit/s units (0 if unknown)
    int32_t txpower;        // limit in quarter dBm; 127 = none set (0 if unknown)
} wifi_radio_t;
bool wifi_radio(wifi_radio_t *r);

// The chip's own counters ("counters" iovar): a version/length word, then 32-bit counters.
// Read straight into `out`, which the caller provides: WIFI_CHIP_COUNTER_WORDS words (the chip
// answers into a buffer of that size). Returns how many words it holds: that many, or 0 if the
// counters couldn't be read.
#define WIFI_CHIP_COUNTER_WORDS 256
unsigned wifi_chip_counters(uint32_t out[WIFI_CHIP_COUNTER_WORDS]);

// Debugging: read or write a 32-bit chip variable ("iovar") by name, e.g. "2g_rate", "ampdu_tx",
// "qtxpower". Returns the driver's result (0 = ok). The chip answers an unknown name with
// result 0 and the name's own bytes as the value. Changes last until the chip is restarted.
int wifi_iovar_get(const char *name, uint32_t *value);
int wifi_iovar_set(const char *name, uint32_t value);

// True while associated and holding an IP address.
bool wifi_up(void);

// Connected, or that and looking once more for a stronger access point: names are the network's to answer.
bool wifi_joined(void);
// What the station is doing, for the start of the board's own network (net/ap_order.h).
ap_station_t wifi_station(void);
// The station's address, from when there is one, which is before wifi_up(), and also while the network is
// out of reach: it keeps its address then, one that is set too, and the routes and the packet filter count
// with it. So the board's own network must not have the same addresses. False: none.
bool wifi_subnet(uint32_t *address, uint8_t *prefix);

// Is there a network at all: one joined, or the board's own (docs/design/access-point.md §6)? What only
// serves or reaches others asks this: SSH, an update's trial, the LED, `ping`. What needs the way out,
// such as time sync and the tunnel, asks wifi_up().
bool wifi_network(void);

// The chip itself has started (its firmware runs), whether or not it is on a network.
bool wifi_chip_up(void);

// The networks around, for Tab at an SSID question. wifi_names_start() starts collecting the
// names every scan hears (and a scan, unless one is running; it takes about 0.5 s);
// wifi_names_each() calls fn with them so far, strongest first, and says whether the scan is
// still running; wifi_names_stop() forgets them (the question was answered). They are kept on
// the heap only meanwhile, and forgotten 10 minutes after the last use all the same.
void wifi_names_start(void);
bool wifi_names_each(void (*fn)(const char *ssid, int rssi, void *arg), void *arg);
void wifi_names_stop(void);
// Are names being collected (a question's Tab, or a script's scan)? So a script's scan stops only
// a collection it started itself.
bool wifi_names_active(void);

// `wifi scan`: every access point a scan hears, with its address and channel (wifi_names.h has
// the list). One at a time, and a scan of its own: wifi_scan_start() returns NULL, or why not
// (no radio, no memory, another one collecting); then wifi_scan_step() until it isn't
// WIFI_SCAN_RUNNING. It first waits, 5 s at most, for a scan already running (a connection
// attempt's, Tab's) to end, since that one is part heard. After WIFI_SCAN_DONE wifi_scan_results() gives the
// list, strongest first, which stays as it is until wifi_scan_stop() frees it. Stop always,
// also to give up meanwhile: the chip then finishes its pass on its own (the driver can't end
// one), and nothing keeps what it hears. The scan ends on its own also if nobody steps
// (wifi_poll() sees to it); the list is then kept, and other callers refused, until the stop.
// While the chip scans it leaves the connection's channel for each other one in turn, so
// traffic waits: src/net/README.md, "A scan", has the figures.
typedef enum { WIFI_SCAN_RUNNING, WIFI_SCAN_DONE, WIFI_SCAN_FAILED } wifi_scan_t;
const char *wifi_scan_start(void);
// The same for the board's own network, right before it starts: wifi_scan_start() refuses while the board
// runs only that.
const char *wifi_scan_start_for_ap(void);
wifi_scan_t wifi_scan_step(void);
const wifi_station_t *wifi_scan_results(unsigned *count, bool *full);
void wifi_scan_stop(void);

// The SSID of the network connected to, or NULL while not connected.
const char *wifi_ssid(void);
// Is this saved network in use, looked for or being joined, or waited for between two tries? After its
// removal call wifi_reconnect() then, which lets go of it.
bool wifi_uses(const char *ssid);
// One that isn't was removed: its passphrase and key go from RAM now, not at the next connection.
void wifi_forget(const char *ssid);
// Connected: how, "WPA2", "WPA3" or "open"; else NULL.
const char *wifi_security(void);
// The saved network isn't joined as only less than WPA3 is on offer, with which it was joined before.
bool wifi_wpa3_missing(const char *ssid);
// It had only WPA or WEP on offer when it was last its turn, so it wasn't joined.
bool wifi_old_only(const char *ssid);
// Has this saved network a stored key that a join would use (net/wifi_psk.h)? Never the key.
bool wifi_key_stored(const config_wifi_net_t *net);

// Short description of the state, e.g. "connected", "connecting", "not configured".
const char *wifi_state(void);

// What the `wifi` health check judges (docs/design/health.md §9.9) and `wifi stats` shows: link
// drops nobody asked for (the link lost while connected; `wifi connect` and the like don't
// count), since when the link has been down, and the chip's firmware, read once by wifi_start().
#define WIFI_DROP_TIMES 8
typedef struct {
    bool configured;                    // a network is saved
    bool running;                       // configured, and the state machine is trying or up
    bool up;
    uint32_t down_since_s;              // uptime the link was last lost, or Wi-Fi started
    uint32_t drops;                     // since boot
    uint32_t drop_at_s[WIFI_DROP_TIMES];    // uptimes of the newest drops
    unsigned drop_n;                    // how many of them are set
    int32_t join_rssi;                  // dBm at the last join (0: none yet)
    const char *ver;                    // the chip's `ver` answer, one line; "" if not read
} wifi_counts_t;
void wifi_counts(wifi_counts_t *out);

// Static network settings (#610), as configured: an address instead of DHCP, resolvers instead
// of the lease's. Resolvers take effect within a second while connected; the address at the next
// join (`wifi connect`), and wifi_static_ip_active() says whether the interface has it now.
bool wifi_static_ip(void);
bool wifi_static_dns(void);
bool wifi_static_ip_active(void);

#ifdef SOS_TEST_COMMANDS
// `wifi fault drop`: disassociate as cyw43_wifi_leave() does, without telling the state machine,
// which then sees an ordinary link loss: it counts a drop and reconnects. False (nothing done)
// unless connected.
bool wifi_fault_drop(void);
#endif

#endif
