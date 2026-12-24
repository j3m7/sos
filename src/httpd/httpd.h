// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The web server (docs/design/httpd.md): files a user puts in ~/public_html, and root's in
// /var/www, for browsers on the network. Off until `httpd start`, or on from boot
// after `httpd on`. Main loop only.

#ifndef SOS_HTTPD_H
#define SOS_HTTPD_H

#include <stdbool.h>
#include <stdint.h>

#include "httpd/httpd_conn.h"

// NULL, or why it didn't start.
const char *httpd_start(void);
void httpd_stop(void);
bool httpd_running(void);
void httpd_poll(void);
// Once at boot, after the Wi-Fi chip's driver: starts it if the setting (`httpd on`) says so.
void httpd_boot(void);

typedef struct {
    unsigned open, waiting;             // connections now
    uint32_t turned_away;               // connections that never got a place
    httpd_stats_t since;                // since it was started
} httpd_status_t;
void httpd_status(httpd_status_t *out);

#endif
