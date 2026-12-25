// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The web server's rules file, /var/conf/httpd.conf (docs/design/httpd.md §8): its text to the
// settings it gives, and what they say about a file. Pure C, unit tested and fuzzed on the host;
// httpd_rules.c reads the file. What may be served (§4, §5) isn't a setting.

#ifndef SOS_HTTPD_CONF_H
#define SOS_HTTPD_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HTTPD_CONF_FILE_MAX 4096        // bytes of the file, comments and all
#define HTTPD_CONF_TYPES 16
#define HTTPD_CONF_HEADERS 8
#define HTTPD_CONF_HOSTS 4
#define HTTPD_CONF_TEXT_MAX 640         // the text of all types, headers and hosts together
#define HTTPD_USERDIR_MAX 32
#define HTTPD_CONNS_MIN 2
#define HTTPD_CONNS_MAX 4

typedef struct {
    uint8_t connections;                // served at once
    bool gzip;                          // <file>.gz for clients that take it
    bool listings;                      // a directory without an index.html shows what is in it
    uint8_t types, headers, hosts;      // how many of each
    char userdir[HTTPD_USERDIR_MAX + 1];
    // Where their text is in text[], each ended by a NUL.
    struct { uint16_t ext, type; } type[HTTPD_CONF_TYPES];
    struct { uint16_t pattern, name, value; } header[HTTPD_CONF_HEADERS];
    uint16_t host[HTTPD_CONF_HOSTS];
    uint16_t used;
    char text[HTTPD_CONF_TEXT_MAX];
} httpd_conf_t;

// What holds without a rules file.
extern const httpd_conf_t httpd_conf_defaults;

// The n bytes of a rules file into *out, from the defaults. NULL, or what is wrong and in which
// line (from 1); *out is then of no use.
const char *httpd_conf_parse(const char *text, size_t n, httpd_conf_t *out, unsigned *line);

// For a file, `path` being n bytes: the Content-Type a rule gives its extension (any case), or NULL.
const char *httpd_conf_type(const httpd_conf_t *conf, const char *path, size_t n);

// The headers the rules add for that file, by its last name: "Name: value\r\n" each, the most
// HTTPD_CONF_HEAD_MAX bytes with the NUL. Of several with one name the file's last counts. Returns
// the length; 0 too when they don't fit.
#define HTTPD_CONF_HEAD_MAX (HTTPD_CONF_TEXT_MAX + 4 * HTTPD_CONF_HEADERS + 1)
size_t httpd_conf_headers(const httpd_conf_t *conf, const char *path, size_t n, char *out,
                          size_t size);
// Whether one of them is `name`.
bool httpd_conf_has_header(const httpd_conf_t *conf, const char *path, size_t n,
                           const char *name);

#endif
