// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// When to ask for the network address again while joining: see wifi_addrask.h.

#include "net/wifi_addrask.h"

bool wifi_addrask_poll(wifi_addrask_t *a, uint32_t now_ms, bool waiting) {
    if (!waiting) {
        a->waiting = false;
        return false;
    }
    if (!a->waiting) {                  // the wait begins: lwIP has just asked
        a->waiting = true;
        a->asked = 0;
        a->next_ms = now_ms + WIFI_ADDRASK_FIRST_MS;
        return false;
    }
    if (a->asked >= WIFI_ADDRASK_COUNT || (int32_t)(now_ms - a->next_ms) < 0)
        return false;
    a->asked++;
    a->next_ms = now_ms + ((uint32_t)WIFI_ADDRASK_FIRST_MS << a->asked);
    return true;
}

uint32_t wifi_addrask_due(const wifi_addrask_t *a, uint32_t now_ms) {
    if (!a->waiting || a->asked >= WIFI_ADDRASK_COUNT)
        return UINT32_MAX;
    int32_t left = (int32_t)(a->next_ms - now_ms);
    return left > 0 ? (uint32_t)left : 0;
}
