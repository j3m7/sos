// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a scan saw: the names of the Wi-Fi networks, for Tab at an SSID question, and the access
// points one by one, for `wifi scan` (net/wifi.c keeps either only while it's wanted). Pure C,
// host tested.

#ifndef SOS_WIFI_NAMES_H
#define SOS_WIFI_NAMES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WIFI_NAMES_MAX     16      // networks remembered: the strongest
#define WIFI_NAME_LEN_MAX  32      // 802.11's limit on an SSID

typedef struct {
    char ssid[WIFI_NAME_LEN_MAX + 1];
    int16_t rssi;           // dBm, the strongest reading
} wifi_name_t;

// Add what a scan heard: `len` bytes of SSID at `ssid` (not NUL-terminated), at `rssi` dBm. The
// list (`*count` entries) keeps one entry per name with its strongest reading, strongest first;
// when it's full, a weaker name than all of it is dropped, a stronger one pushes out the
// weakest. Hidden networks (an empty name) and names holding a NUL byte are left out.
void wifi_names_add(wifi_name_t *list, unsigned *count, const uint8_t *ssid, size_t len,
                    int rssi);

// `wifi scan`: the access points themselves, each with its address and channel.
#define WIFI_STATIONS_MAX  48      // access points remembered: the strongest (44 bytes each)

typedef struct {
    uint8_t ssid[WIFI_NAME_LEN_MAX];    // as it was sent: any bytes, not terminated
    uint8_t ssid_len;
    uint8_t bssid[6];
    uint8_t channel;        // the one it is on (its primary channel)
    uint8_t second;         // 40 MHz wide: the channel it uses besides, 4 away; else 0
    uint8_t offers;         // WIFI_SEC_* (net/wifi_sec.h), 0: not known
    int16_t rssi;           // dBm, the strongest reading
} wifi_station_t;

// The channels of an access point, from what the chip says of it: `middle`, the channel its
// signal is centred on (all the driver passes on), and, of an 802.11n access point (`n`), the
// primary channel `primary`. 20 MHz wide the two are the same; 40 MHz wide the middle lies 2
// above or below the primary channel (4 and 8: 6), and is no channel anybody is "on". Sets
// *channel and *second (0: 20 MHz). A primary channel that can't go with the middle is not
// believed: the middle then, as the driver has it.
void wifi_station_channels(unsigned middle, bool n, unsigned primary, uint8_t *channel,
                           uint8_t *second);

// Add what a scan heard from the access point `bssid`. The list (`*count` entries of
// WIFI_STATIONS_MAX) keeps one entry per address, strongest first, with the channels and
// security (`offers`) of its strongest reading. A reading with a name gives it to an entry that had none (a hidden network
// answers some scans with its name). When the list is full a weaker access point than all of it
// is dropped and a stronger one pushes out the weakest: `*full` is set then, and never cleared.
// A name longer than an SSID may be is a broken frame and is left out.
void wifi_stations_add(wifi_station_t *list, unsigned *count, bool *full, const uint8_t bssid[6],
                       const uint8_t *ssid, size_t len, unsigned channel, unsigned second,
                       uint8_t offers, int rssi);

// Has it no name to show (a hidden network: no bytes, or only NUL bytes)?
bool wifi_station_hidden(const wifi_station_t *s);

// Its name for one line of a list, into `out` (WIFI_NAME_LEN_MAX + 1 bytes), terminated. The
// name is a stranger's text: every control character (a newline would start a line of the
// list, ESC a terminal sequence) and DEL become '.', and so does what
// else termtext_line() (shell/termtext.h) replaces: C1 controls, broken UTF-8, invisible characters.
void wifi_station_name(const wifi_station_t *s, char *out);

#endif
