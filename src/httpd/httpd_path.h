// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// From a request's target to what it names (docs/design/httpd.md §4): a user and a path below
// their public directory, or a path below the system's. Pure C, unit tested and fuzzed on the
// host. It says only what is asked for: whether that exists, and may be served, is the card's
// side's to say.

#ifndef SOS_HTTPD_PATH_H
#define SOS_HTTPD_PATH_H

#include <stdbool.h>
#include <stddef.h>

#include "core/config.h"

#define HTTPD_PATH_MAX 255              // the decoded path, below the directory it starts from

// The most directories a path may have below that one (httpd_file_find() looks at each on its own).
#define HTTPD_DEPTH_MAX 32

typedef struct {
    // "/~<user>/...": the name as given, which may be no user's. Empty: the system directory.
    char user[CONFIG_USER_NAME_MAX + 1];
    // Relative and decoded: "a/b.html", or "" for the directory itself. No empty name, and none
    // that starts with '.' (so no "." or ".."); no control characters.
    char path[HTTPD_PATH_MAX + 1];
    bool dir;                           // the target ended in '/'
    const char *query;                  // after the '?', in the target given ("" for none)
} httpd_path_t;

// Take a target apart (http_req_t.target: printable ASCII). Returns 0, or the status to answer
// with: 400 for a target that isn't a path or has a bad escape, a NUL, a '/' or a control
// character in an escape; 404 for a name that is never served; 414 for a path too long.
int httpd_path_parse(const char *target, httpd_path_t *out);

// A path or a name as a URL has it: '/', letters, digits and "-._" as they are, every other byte
// escaped. Returns the length, or 0 if it doesn't fit.
size_t httpd_path_encode(const char *s, char *out, size_t size);

// The same place with the '/' at the end, for the redirect a directory asked for without one
// gets: encoded again from the parts, with the query. Returns the length, or 0 if it doesn't fit
// or the query has a byte that isn't printable ASCII (none from http_req.c has), which must not
// reach a response's header.
size_t httpd_path_location(const httpd_path_t *p, char *out, size_t size);

#endif
