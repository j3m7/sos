// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// From what a request names to a file on the card that may be served (docs/design/httpd.md §5),
// and its bytes a chunk at a time (§6). Every question is asked with the user's own credential, or
// "nobody"'s for the system's directory; what isn't theirs, or what others could have changed, is
// refused. The file stays open while it is sent, but gives way (FS_O_YIELD), so that the server never
// stops a program replacing it.

#ifndef SOS_HTTPD_FILE_H
#define SOS_HTTPD_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "httpd/httpd_path.h"

#define HTTPD_USER_DIR "public_html"
#define HTTPD_INDEX "index.html"
// "/home/<name>/public_html/<path>/index.html" and its NUL.
#define HTTPD_CARD_PATH_MAX                                                                       \
    (sizeof("/home/") + CONFIG_USER_NAME_MAX + sizeof("/" HTTPD_USER_DIR "/") + HTTPD_PATH_MAX +  \
     sizeof("/" HTTPD_INDEX))

typedef enum {
    HTTPD_FILE_OK,                      // *f is the file
    HTTPD_FILE_DIR,                     // a directory that may be served, asked for without a '/'
    HTTPD_FILE_NONE,                    // nothing to serve: a 404, whatever the cause
    HTTPD_FILE_BUSY,                    // someone writes it, or the open-file table is full: later
    HTTPD_FILE_DOWN,                    // no card, or no memory
    HTTPD_FILE_CHANGED,                 // httpd_file_read(): not the file that was found
} httpd_file_result_t;

typedef struct {
    const fs_cred_t *who;
    fs_card_t card;
    fs_id_t id;
    uint64_t size;
    int64_t mtime;
    // Why nothing is served, for `httpd check` (never for the browser): about `path`, which is
    // then the part of the way that was refused. NULL when all is well.
    const char *why;
    char path[HTTPD_CARD_PATH_MAX];
    bool open;
    fs_file_t file;                     // where it is stays the same while it is open
} httpd_file_t;

// Find what p names and see that it may be served and can be opened now. *f isn't open before or
// after.
httpd_file_result_t httpd_file_find(const httpd_path_t *p, httpd_file_t *f);

// Up to n bytes from `at`, into buf: HTTPD_FILE_OK with *got, 0 of them only at the end. Leaves
// the file open until its end, or a failure; httpd_file_close() before *f goes.
httpd_file_result_t httpd_file_read(httpd_file_t *f, uint64_t at, void *buf, size_t n,
                                    size_t *got);
void httpd_file_close(httpd_file_t *f);

// The Content-Type for a path, by its extension.
const char *httpd_file_type(const char *path);

#endif
