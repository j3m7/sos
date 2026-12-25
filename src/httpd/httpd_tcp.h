// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The web server's plain TCP: its listener, the connections that wait for a place, and httpd_io_t
// (httpd_conn.h) over lwIP (docs/design/httpd.md §7). Call from the main loop.

#ifndef SOS_HTTPD_TCP_H
#define SOS_HTTPD_TCP_H

#include <stdbool.h>
#include <stdint.h>

#include "httpd/httpd_conn.h"

#define HTTPD_PORT 80
#define HTTPD_CONNS HTTPD_CONNS_MAX     // served at once, or fewer by the rules file
#define HTTPD_WAITING 2                 // open and waiting for a place, or half-open

extern const httpd_io_t httpd_tcp_io;

// Listen. NULL, or why it can't.
const char *httpd_tcp_open(void);
// Stop listening, and reset the connections that wait. Those taken are the caller's to abort.
void httpd_tcp_close(void);
// How many are served at once from now on; those taken already stay.
void httpd_tcp_places(unsigned n);

// The connection that has waited longest, for httpd_tcp_io: NULL when none waits. One that has
// waited too long is reset instead; *due is lowered to when the next one will have.
void *httpd_tcp_take(uint64_t now);
unsigned httpd_tcp_waiting(uint64_t now, uint64_t *due);
// Memory for what it receives, needed before anything can be read. False: none.
bool httpd_tcp_receive(void *io);

// Connections turned away or given up on before they had a place, since httpd_tcp_open().
uint32_t httpd_tcp_turned_away(void);

#endif
