// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_host.h"

#include <stddef.h>
#include <string.h>

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// Exactly four decimal numbers of 1 to 3 digits, 0 to 255. Other spellings of an address ("1",
// "0x7f.1") are refused: a browser writes them out this way before it sends them.
static bool is_ipv4(const char *s, size_t n) {
    unsigned parts = 0;
    size_t i = 0;
    for (;;) {
        unsigned v = 0, digits = 0;
        while (i < n && is_digit(s[i]) && digits < 3) {
            v = v * 10 + (unsigned)(s[i++] - '0');
            digits++;
        }
        if (!digits || v > 255)
            return false;
        if (++parts == 4)
            return i == n;
        if (i == n || s[i] != '.')
            return false;
        i++;
    }
}

// The n bytes at s, any case, are name and then suffix.
static bool same(const char *s, size_t n, const char *name, const char *suffix) {
    size_t a = strlen(name), b = strlen(suffix);
    if (n != a + b)
        return false;
    for (size_t i = 0; i < n; i++)
        if (lower(s[i]) != lower(i < a ? name[i] : suffix[i - a]))
            return false;
    return true;
}

bool httpd_host_ok(const char *host, const char *hostname, const httpd_conf_t *conf) {
    if (!*host)
        return true;
    size_t n = strcspn(host, ":");
    if (host[n]) {                              // ":80"; a bare ':' is allowed by RFC 3986
        const char *port = host + n + 1;
        while (is_digit(*port))
            port++;
        if (*port)
            return false;
    }
    if (is_ipv4(host, n))
        return true;
    if (n && host[n - 1] == '.')
        n--;
    for (unsigned i = 0; i < conf->hosts; i++)
        if (same(host, n, conf->text + conf->host[i], ""))
            return true;
    return *hostname && (same(host, n, hostname, "") || same(host, n, hostname, ".local"));
}
