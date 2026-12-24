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

// Whether it starts at boot (`httpd on`), kept in the feature record (core/featstore.h). Setting it
// starts and stops nothing. NULL, or why it wasn't saved: it is then as it was.
typedef enum { HTTPD_BOOT_OFF, HTTPD_BOOT_ON, HTTPD_BOOT_UNKNOWN } httpd_boot_t;
httpd_boot_t httpd_at_boot(void);       // UNKNOWN: the record couldn't be read at boot
const char *httpd_set_at_boot(bool on);
// Once at boot, after featstore_init() and the Wi-Fi chip's driver: starts it if that says so.
void httpd_boot(void);

typedef struct {
    unsigned open, waiting;             // connections now
    uint32_t turned_away;               // connections that never got a place
    httpd_stats_t since;                // since it was started
} httpd_status_t;
void httpd_status(httpd_status_t *out);

#endif
