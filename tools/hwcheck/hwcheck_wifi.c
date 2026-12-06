// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: the RM2 Wi-Fi module (CYW43439). The driver starts, a scan runs, the driver stops
// again. The output names no network: it counts the access points seen and gives the strongest
// signal and the channels, since a run's output is posted in a public issue.

#include "hwcheck.h"

#include <stdio.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

#define MAX_APS 64

typedef struct {
    uint reports, aps;
    int strongest;
    uint32_t channels;              // bit n: seen on channel n
    uint8_t bssid[MAX_APS][6];      // to count each access point once; never printed
} scan_t;

static int on_result(void *env, const cyw43_ev_scan_result_t *r) {
    scan_t *s = env;
    s->reports++;
    if (r->rssi > s->strongest)
        s->strongest = r->rssi;
    if (r->channel < 32)
        s->channels |= 1u << r->channel;
    for (uint i = 0; i < s->aps; i++)
        if (!memcmp(s->bssid[i], r->bssid, 6))
            return 0;
    if (s->aps < MAX_APS)
        memcpy(s->bssid[s->aps++], r->bssid, 6);
    return 0;
}

void hw_wifi_checks(void) {
#if HWCHECK_PARK
    int r = hw_led_wifi_up();       // started at boot and kept up: it drives the LED
#else
    int r = cyw43_arch_init();
#endif
    hw_result(r == 0, "wifi init", "cyw43_arch_init() %d", r);
    if (r)
        return;
    cyw43_arch_enable_sta_mode();
    uint8_t mac[6];
    cyw43_wifi_get_mac(&cyw43_state, CYW43_ITF_STA, mac);
    hw_info("wifi mac starts %02x:%02x:%02x (the maker's prefix; the rest isn't printed)", mac[0],
            mac[1], mac[2]);

    static scan_t s;
    memset(&s, 0, sizeof s);
    s.strongest = -1000;
    cyw43_wifi_scan_options_t opts = {0};
    uint64_t t = time_us_64();
    r = cyw43_wifi_scan(&cyw43_state, &opts, &s, on_result);
    while (r == 0 && cyw43_wifi_scan_active(&cyw43_state) && time_us_64() - t < 15000000) {
        cyw43_arch_poll();
        sleep_ms(20);
    }
    char chans[100] = "";
    for (uint c = 1, n = 0; c < 32; c++)
        if (s.channels & 1u << c)
            n += (uint)snprintf(chans + n, sizeof chans - n, "%s%u", n ? "," : "", c);
    hw_result(r == 0 && s.aps > 0, "wifi scan",
              "start %d; %u access points (%u reports) in %.1f s, strongest %d dBm, channels %s", r,
              s.aps, s.reports, (double)(time_us_64() - t) / 1e6, s.aps ? s.strongest : 0,
              s.aps ? chans : "none");
#if !HWCHECK_PARK
    cyw43_arch_deinit();
#endif
}
