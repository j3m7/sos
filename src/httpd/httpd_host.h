// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which names the web server answers to (docs/design/httpd.md decision 14). A website can point
// its own name at the board's address and have a visitor's browser read the board's pages as its
// own (DNS rebinding); the browser still sends that website's name in Host, so it is refused. An
// address can't be pointed anywhere, so any is let through. Pure C.

#ifndef SOS_HTTPD_HOST_H
#define SOS_HTTPD_HOST_H

#include <stdbool.h>

#include "httpd/httpd_conf.h"

// `host` is the Host header's value: true for an IPv4 address, `hostname`, "<hostname>.local" or
// one of the rules file's names, in any case, with or without a port and one '.' at the end. "" (an HTTP/1.0 request without
// one, which no browser sends) is true too.
bool httpd_host_ok(const char *host, const char *hostname, const httpd_conf_t *conf);

#endif
