// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's answers to a script's LR_INFO requests: read-only tables about the board (see
// src/script/script_health.c and docs/lua.md).

#ifndef SOS_SCRIPT_HEALTH_H
#define SOS_SCRIPT_HEALTH_H

#include <stddef.h>
#include <stdint.h>

#include "script/script_info.h"

typedef enum {
    LH_SENSORS,                 // sos.sensors()
    LH_MEM,                     // sos.mem()
    LH_VERSION,                 // sos.version()
    LH_RESET,                   // sos.reset_reason()
    LH_GLITCH,                  // sos.glitch()
    LH_WIFI,                    // sos.wifi.status()
    LH_CLOCK,                   // sos.clock()
    LH_WHO,                     // sos.who()
    LH_SSH,                     // sos.ssh.status()
    LH_TLS,                     // sos.tls.roots()
#if SOS_HAVE_FILES
    LH_SD,                      // sos.sd.info()
#endif
    LH_DMESG,                   // sos.dmesg(): one page of the log, from cursor `arg`
    LH_HEALTH,                  // sos.health(): one page of the checks, from index `arg`
    LH_TABLES
} script_health_table_t;

// Write table `which` into buf (script_info.h records); `arg` is its argument (LH_DMESG's cursor).
// Returns the bytes used, or 0 if it didn't fit or `which` is unknown. `asks`: the script it is for (script_run.h).
struct script_run;
size_t script_health_fill(const struct script_run *asks, script_health_table_t which, uint32_t arg, uint8_t *buf, size_t cap);

#endif
