// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// See script_health_table.h. Moved from core/health.c (health_lua_table()), so that the core includes
// nothing from lua/ (docs/design/build-features.md §4.4). Pure C: host tested (tests/test_health.c,
// and tests/test_health_page.c for the paging with the real writer).

#include "script/script_health_table.h"

#include <stdint.h>

#include "core/health.h"

// Room kept after the checks for the page's tail: the list's close, "next" (an int: type, name
// length, "next", 8 bytes) and "more" (a bool: type, name length, "more", 1 byte).
#define TAIL (1 + (2 + 4 + 8) + (2 + 4 + 1))

void script_health_table(script_info_t *w, unsigned from) {
    health_status_t worst = health_worst();
    script_info_str(w, "worst", health_status_name(worst));
    script_info_int(w, "boot_ms", health_boot_ms());
    script_info_open(w, "checks");
    uint32_t now = health_now_s();
    unsigned i = from;
    bool more = false;
    for (; i < health_count(); i++) {
        const health_entry_t *e = health_entry(i);
        script_info_t saved = *w;
        script_info_open(w, "");
        script_info_str(w, "name", e->check->name);
        script_info_str(w, "status", health_status_name(e->result.status));
        script_info_str(w, "tier", health_tier_name(e->check->tier));
        if (e->result.status != HEALTH_NONE) {
            script_info_str(w, "text", e->result.text);
            script_info_int(w, "ago_s", now - e->at_s);
        }
        script_info_int(w, "runs", e->runs);
        script_info_int(w, "fails", e->fails);
        script_info_close(w);
        if (i > from && (w->failed || w->cap - w->len < TAIL)) {
            *w = saved;                         // the next page starts with this check
            more = true;
            break;
        }
    }
    script_info_close(w);
    script_info_int(w, "next", i);
    script_info_bool(w, "more", more);
}
