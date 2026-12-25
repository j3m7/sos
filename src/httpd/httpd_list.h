// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory being listed for a browser (docs/design/httpd.md §6.1): which of its names are shown,
// and the page as it is made, a few names a call. The memory is there only while one is.

#ifndef SOS_HTTPD_LIST_H
#define SOS_HTTPD_LIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "httpd/httpd_page.h"
#include "httpd/httpd_path.h"

#define HTTPD_LIST_STEP 4               // names read a call, but none once this has gone by:
#define HTTPD_LIST_US 5000u             //   each may be a read of the card, or several
#define HTTPD_LIST_MAX 1000             // and in all, those that aren't shown among them
#define HTTPD_LIST_SEND 1460            // bytes worth sending: a segment

typedef struct httpd_list {
    fs_dir_t dir;                       // open; where it is stays the same while it is
    uint16_t owner;
    uint16_t read, rows;                // names so far, and those shown
    uint16_t base;                      // bytes of the path that a name's own come after
    bool top, deepest;                  // of /var/www itself; no directory below it is served
    bool ended;                         // the page's last bytes are in buf
    size_t len;                         // of the page, not sent yet
    fs_stat_t st;
    char buf[HTTPD_LIST_SEND + HTTPD_PAGE_ROW_MAX];
} httpd_list_t;

// `path`, the directory that p names, opened with `who`, and the page's start made. FS_NOMEM without
// memory; *l is NULL then and after any other failure.
fs_err_t httpd_list_open(httpd_list_t **l, const httpd_path_t *p, const fs_cred_t *who,
                         uint16_t owner, const char *path);

// The next names, while less than HTTPD_LIST_SEND bytes wait; at least one. `clock` says the time in
// microseconds. A failure ends the listing for good.
fs_err_t httpd_list_read(httpd_list_t *l, uint64_t (*clock)(void));

// The first n bytes of buf were sent.
void httpd_list_sent(httpd_list_t *l, size_t n);

void httpd_list_close(httpd_list_t **l);        // and its memory; NULL there is fine

#endif
