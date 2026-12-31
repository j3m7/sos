// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wifi_sec.h"

#include <string.h>

#include "net/wifi_events.h"

#define IE_RSN    48u
#define IE_VENDOR 221u

// The RSN element (IEEE 802.11, 9.4.2.24): a version (2 bytes), the group cipher (4), a count (2) and as
// many pairwise ciphers (4 each), a count (2) and as many ways to log in (4 each), and more. It may end
// after any of them; without ways to log in it means the one with a server.
static uint8_t read_rsn(const uint8_t *p, size_t len) {
    if (len < 8)
        return WIFI_SEC_OTHER;
    size_t at = 8 + 4u * (size_t)(p[6] | p[7] << 8);
    if (len < at + 2)
        return WIFI_SEC_OTHER;
    size_t n = (size_t)(p[at] | p[at + 1] << 8);
    uint8_t offers = 0;
    for (at += 2; n && at + 4 <= len; n--, at += 4) {
        static const uint8_t oui[3] = {0x00, 0x0f, 0xac};
        uint8_t kind = memcmp(p + at, oui, 3) ? 0 : p[at + 3];
        // 2: PSK, 4: PSK for fast moves, 6: PSK with SHA-256. 8: SAE, the one the chip knows of its kind.
        offers |= kind == 2 || kind == 4 || kind == 6 ? WIFI_SEC_WPA2
                : kind == 8 ? WIFI_SEC_WPA3 : WIFI_SEC_OTHER;
    }
    return offers ? offers : WIFI_SEC_OTHER;
}

uint8_t wifi_sec_read(const uint8_t *ies, size_t len, bool privacy) {
    uint8_t offers = 0;
    size_t at = 0;
    for (; at + 2 <= len && at + 2 + ies[at + 1] <= len; at += 2u + ies[at + 1]) {
        const uint8_t *body = ies + at + 2;
        size_t n = ies[at + 1];
        if (ies[at] == IE_RSN)
            offers |= read_rsn(body, n);
        else if (ies[at] == IE_VENDOR && n >= 4 && !memcmp(body, "\x00\x50\xf2\x01", 4))
            offers |= WIFI_SEC_OLD;
    }
    if (!(offers & ~WIFI_SEC_OLD) && (privacy || offers) && (at != len || !len))
        return 0;
    return offers ? offers : privacy ? WIFI_SEC_OLD : WIFI_SEC_OPEN;
}

const char *wifi_sec_name(uint8_t offers) {
    if (offers & WIFI_SEC_WPA3)
        return offers & WIFI_SEC_WPA2 ? "WPA2+WPA3" : "WPA3";
    return offers & WIFI_SEC_WPA2 ? "WPA2" : offers & WIFI_SEC_OTHER ? "other"
         : offers & WIFI_SEC_OLD ? "WPA/WEP" : offers & WIFI_SEC_OPEN ? "open" : "?";
}

wifi_join_t wifi_sec_choose(uint8_t offers, bool had_wpa3, bool try_other) {
    if (had_wpa3)
        return !offers || offers & WIFI_SEC_WPA3 ? WIFI_JOIN_WPA3 : WIFI_JOIN_NOT;
    if (offers == WIFI_SEC_OLD)
        return WIFI_JOIN_NOT;
    if (!offers)
        return try_other ? WIFI_JOIN_WPA3 : WIFI_JOIN_WPA2;
    if (offers & WIFI_SEC_WPA2 && try_other)
        return WIFI_JOIN_WPA2;
    return offers & WIFI_SEC_WPA3 ? WIFI_JOIN_WPA3 : WIFI_JOIN_WPA2;
}

void wifi_watch_join(wifi_watch_t *w) {
    *w = (wifi_watch_t){0};
}

bool wifi_watch_event(wifi_watch_t *w, const wifi_event_t *e) {
    if (!wifi_event_for_driver(e->interface, e->type))
        return false;
    if (e->interface == WIFI_EVENT_OF_AP)
        return true;
    if (e->type == WIFI_EVENT_DEAUTH_IND || e->type == WIFI_EVENT_DISASSOC_IND) {
        w->away = true;
    } else if (e->type == WIFI_EVENT_LINK && e->status == 0 && e->flags & 1) {
        w->in = true;
        w->away = false;
        memcpy(w->ap, e->address, 6);
    } else if (e->type == WIFI_EVENT_PRUNE && e->status == 0 && e->reason == WIFI_REASON_RSN) {
        if (w->in && (w->away || !memcmp(w->ap, e->address, 6)))
            w->changed = true;
        return false;
    }
    return true;
}

unsigned wifi_sec_keep(wifi_ap_t *aps, unsigned n, unsigned net, wifi_join_t how) {
    unsigned kept = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t o = aps[i].offers;
        bool fits = !o || (how == WIFI_JOIN_WPA3 ? (o & WIFI_SEC_WPA3) != 0
                                                 : (o & WIFI_SEC_WPA2) != 0);
        if (aps[i].net != net || fits)
            aps[kept++] = aps[i];
    }
    return kept;
}

// cyw43_ctrl.c's WIFI_JOIN_STATE_*, which no header has.
#define JOIN_KIND   0x000fu
#define JOIN_ACTIVE 0x0001u
#define JOIN_AUTH   0x0200u
#define JOIN_ALL    0x0e01u

wifi_relogin_t wifi_sec_relogin(uint32_t *join_state, bool link_up, uint32_t ms) {
    uint32_t kind = *join_state & JOIN_KIND;
    if (kind > JOIN_ACTIVE)                     // refused, or no such network
        return WIFI_RELOGIN_NO;
    if (kind == 0) {
        *join_state |= JOIN_ACTIVE;             // the events still to come make it JOIN_ALL
        if (*join_state == JOIN_ALL) {          // they have all been
            *join_state = JOIN_ACTIVE;
            return WIFI_RELOGIN_IN;
        }
    }
    bool begun = link_up || *join_state & JOIN_AUTH;    // the driver clears JOIN_AUTH as it sets the link up
    return ms >= (begun ? WIFI_RELOGIN_END_MS : WIFI_RELOGIN_BEGIN_MS) ? WIFI_RELOGIN_NO : WIFI_RELOGIN_WAIT;
}
