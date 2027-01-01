// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/ap_refused.h"

#include <string.h>

enum { FREE, REFUSED, IN, DONE };

static bool over(const ap_refused_client_t *c, uint32_t now) {
    return c->step == FREE || now - c->at >= (c->step == DONE ? AP_REFUSED_ONCE_MS : AP_REFUSED_MS);
}

static ap_refused_client_t *find(ap_refused_t *r, const uint8_t mac[6], uint32_t now) {
    for (unsigned i = 0; i < AP_REFUSED_N; i++)
        if (!over(&r->c[i], now) && !memcmp(r->c[i].mac, mac, 6))
            return &r->c[i];
    return NULL;
}

// A free place, or that of the oldest step. One that was sent away keeps its own until its minute is over: NULL if all do.
static ap_refused_client_t *place(ap_refused_t *r, uint32_t now) {
    ap_refused_client_t *best = NULL;
    for (unsigned i = 0; i < AP_REFUSED_N; i++) {
        if (over(&r->c[i], now))
            return &r->c[i];
        if (r->c[i].step != DONE && (!best || now - r->c[i].at > now - best->at))
            best = &r->c[i];
    }
    return best;
}

static void step(ap_refused_client_t *c, uint8_t to, uint32_t now) {
    c->step = to;
    c->at = now;
}

void ap_refused_assoc(ap_refused_t *r, const uint8_t mac[6], uint32_t reason, uint32_t now) {
    ap_refused_client_t *c = find(r, mac, now);
    if (reason == AP_REFUSED_KEY && !c) {
        c = place(r, now);
        if (!c)
            return;
        memcpy(c->mac, mac, 6);
        step(c, REFUSED, now);
    } else if (c && c->step != DONE && (reason == AP_REFUSED_KEY || !reason)) {
        step(c, reason ? REFUSED : IN, now);
    }
}

void ap_refused_again(ap_refused_t *r, const uint8_t mac[6], uint32_t now) {
    ap_refused_client_t *c = find(r, mac, now);
    if (c && c->step == IN)
        step(c, REFUSED, now);
}

bool ap_refused_due(ap_refused_t *r, uint8_t mac[6], uint32_t now) {
    for (unsigned i = 0; i < AP_REFUSED_N; i++) {
        ap_refused_client_t *c = &r->c[i];
        if (c->step == IN && now - c->at >= AP_REFUSED_LOGIN_MS) {
            memcpy(mac, c->mac, 6);
            step(c, DONE, now);
            return true;
        }
    }
    return false;
}
