// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The page that lists a directory (docs/design/httpd.md §6.1), a piece at a time: its start, a row
// for each name, its end. A name is somebody else's text: escaped where it is shown,
// percent-encoded in its link. Pure C, unit tested and fuzzed on the host.

#ifndef SOS_HTTPD_PAGE_H
#define SOS_HTTPD_PAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "httpd/httpd_path.h"

#define HTTPD_PAGE_NAME_MAX 255         // bytes of a name
#define HTTPD_PAGE_WHEN_MAX 48          // of a date, its NUL counted
#define HTTPD_PAGE_SHOWN 6              // the most one byte becomes where it is shown: "&quot;"

// The longest row, and the longest start or end, each with a NUL. A name's byte is up to 3 in its
// link; a start has the path twice.
#define HTTPD_PAGE_ROW_MAX                                                                        \
    (128 + HTTPD_PAGE_NAME_MAX * (3 + HTTPD_PAGE_SHOWN) + HTTPD_PAGE_WHEN_MAX * HTTPD_PAGE_SHOWN)
#define HTTPD_PAGE_START_MAX                                                                      \
    (400 + 2 * (CONFIG_USER_NAME_MAX + 4 + HTTPD_PATH_MAX) * HTTPD_PAGE_SHOWN)
#define HTTPD_PAGE_END_MAX 512

// Each puts its piece at out, NUL-terminated, and returns its length; 0 if it doesn't fit.
size_t httpd_page_start(const httpd_path_t *p, char *out, size_t size);
size_t httpd_page_row(const char *name, bool dir, uint64_t bytes, const char *when, char *out,
                      size_t size);
// `rows` were listed; `read` isn't 0 when the directory has more than the server reads.
size_t httpd_page_end(unsigned rows, unsigned read, char *out, size_t size);

#endif
