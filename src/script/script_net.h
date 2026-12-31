// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of sos.wifi.scan, sos.net.resolve and sos.ping: requests that take a while
// (a scan, a DNS lookup, a ping a second), so they stay pending across main-loop passes as
// sos.http's do, and are served from the main loop only. One at a time for each script (`who`, below SCRIPT_RUNS).
//
// The scan shares the Wi-Fi name collection with a shell's SSID question (Tab), and the two can
// cut each other short, harmlessly: a question that ends while a script's scan joined its
// collection stops it, and the script gets the list as it stands (possibly empty); a script's
// own scan that a question's Tab joined is stopped when the script has its answer, and the next
// Tab starts a new scan. Scripts never stop a collection that none of them started, and share one: it goes on
// until the last of them has its answer.

#ifndef SOS_SCRIPT_NET_H
#define SOS_SCRIPT_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Move the pending request of type `type` (LR_SCAN, LR_RESOLVE, LR_PING; script_bridge.h) on, with
// its arguments in host/count. Returns false while it isn't finished; true once it is, with the
// answer (script_info.h records) in out and its length in *len, or *err set.
bool script_net_serve(unsigned who, int type, const char *host, uint32_t count, uint8_t *out, size_t cap,
                   size_t *len, const char **err);

// Drop whatever is pending (Ctrl-C, the script ended).
void script_net_drop(unsigned who);

#endif
