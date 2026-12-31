// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a scan saw: the networks' names and the access points (see wifi_names.h).

#include "net/wifi_names.h"

#include <string.h>

#include "shell/termtext.h"

void wifi_names_add(wifi_name_t *list, unsigned *count, const uint8_t *ssid, size_t len,
                    int rssi) {
    if (len == 0 || len > WIFI_NAME_LEN_MAX || memchr(ssid, 0, len))
        return;
    unsigned n = *count;
    unsigned i;
    for (i = 0; i < n; i++)
        if (!strncmp(list[i].ssid, (const char *)ssid, len) && list[i].ssid[len] == '\0')
            break;
    if (i < n) {                        // heard before: keep the stronger reading
        if (rssi <= list[i].rssi)
            return;
    } else if (n < WIFI_NAMES_MAX) {    // new, and there's room
        i = n++;
    } else {                            // new, list full: only if stronger than the weakest
        if (rssi <= list[n - 1].rssi)
            return;
        i = n - 1;
    }
    // Take the entry out, then put it back where its reading sorts it (strongest first).
    wifi_name_t e;
    memcpy(e.ssid, ssid, len);
    e.ssid[len] = '\0';
    e.rssi = (int16_t)rssi;
    while (i > 0 && list[i - 1].rssi < e.rssi) {
        list[i] = list[i - 1];
        i--;
    }
    list[i] = e;
    *count = n;
}

static bool no_name(const uint8_t *ssid, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (ssid[i])
            return false;
    return true;
}

bool wifi_station_hidden(const wifi_station_t *s) {
    return no_name(s->ssid, s->ssid_len);
}

void wifi_station_channels(unsigned middle, bool n, unsigned primary, uint8_t *channel,
                           uint8_t *second) {
    *channel = (uint8_t)middle;
    *second = 0;
    if (!n || primary < 1 || primary > 14)
        return;
    if (primary + 2 == middle || middle + 2 == primary) {
        *channel = (uint8_t)primary;
        *second = (uint8_t)(2 * middle - primary);
    }
}

void wifi_stations_add(wifi_station_t *list, unsigned *count, bool *full, const uint8_t bssid[6],
                       const uint8_t *ssid, size_t len, unsigned channel, unsigned second,
                       uint8_t offers, int rssi) {
    if (len > WIFI_NAME_LEN_MAX)
        return;
    unsigned n = *count;
    unsigned i;
    for (i = 0; i < n; i++)
        if (!memcmp(list[i].bssid, bssid, 6))
            break;
    wifi_station_t e;
    if (i < n) {                        // heard before
        e = list[i];
        bool named = wifi_station_hidden(&e) && !no_name(ssid, len);
        if (rssi <= e.rssi && !named)
            return;
        if (named || !no_name(ssid, len)) {     // a reading without the name doesn't take it away
            memset(e.ssid, 0, sizeof(e.ssid));
            memcpy(e.ssid, ssid, len);
            e.ssid_len = (uint8_t)len;
        }
        if (rssi <= e.rssi) {           // only the name is news: it stays where it is
            list[i] = e;
            return;
        }
    } else {
        if (n < WIFI_STATIONS_MAX) {    // new, and there's room
            i = n++;
        } else {                        // new, list full: only if stronger than the weakest
            *full = true;
            if (rssi <= list[n - 1].rssi)
                return;
            i = n - 1;
        }
        memset(&e, 0, sizeof(e));
        memcpy(e.bssid, bssid, 6);
        memcpy(e.ssid, ssid, len);
        e.ssid_len = (uint8_t)len;
    }
    e.channel = (uint8_t)channel;
    e.second = (uint8_t)second;
    e.offers = offers;
    e.rssi = (int16_t)rssi;
    // Take the entry out, then put it back where its reading sorts it (strongest first).
    while (i > 0 && list[i - 1].rssi < e.rssi) {
        list[i] = list[i - 1];
        i--;
    }
    list[i] = e;
    *count = n;
}

void wifi_station_name(const wifi_station_t *s, char *out) {
    size_t len = s->ssid_len <= WIFI_NAME_LEN_MAX ? s->ssid_len : WIFI_NAME_LEN_MAX;
    for (size_t i = 0; i < len; i++)
        out[i] = s->ssid[i] < 0x20 || s->ssid[i] == 0x7f ? '.' : (char)s->ssid[i];
    out[len] = '\0';
    termtext_line(out, len, out);
}
