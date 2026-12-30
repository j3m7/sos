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
#include "httpd/httpd_conf.h"
#include "httpd/httpd_list.h"
#include "httpd/httpd_path.h"

#define HTTPD_INDEX "index.html"
#define HTTPD_GZ ".gz"
// "/home/<name>/<userdir>/<path>/index.html.gz" and its NUL.
#define HTTPD_CARD_PATH_MAX                                                                       \
    (sizeof("/home/") + CONFIG_USER_NAME_MAX + sizeof("//") + HTTPD_USERDIR_MAX +                  \
     HTTPD_PATH_MAX + sizeof("/" HTTPD_INDEX HTTPD_GZ))

typedef enum {
    HTTPD_FILE_OK,                      // *f is the file
    HTTPD_FILE_MORE,                    // httpd_file_find(): not known yet, call it again
    HTTPD_FILE_DIR,                     // a directory that may be served, asked for without a '/'
    HTTPD_FILE_LIST,                    // a directory to list: f->list is open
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
    fs_time_t mtime;
    // Why nothing is served, for `httpd check` (never for the browser): about `path`, which is
    // then the part of the way that was refused. NULL when all is well; with HTTPD_FILE_OK it
    // is about the ".gz" copy that is there and isn't served.
    const char *why;
    char path[HTTPD_CARD_PATH_MAX];
    uint8_t step;                       // httpd_file_find()'s, 0 before and after a look-up,
    uint16_t owner, next;               //   whose files it wants, and how far down the path it is
    bool gz;                            // it is the file's ".gz" copy, and path ends so
    bool absent;                        // the directory at the path's end has no index.html
    httpd_list_t *list;                 // HTTPD_FILE_LIST's, until httpd_file_close()
    bool open;
    fs_file_t file;                     // where it is stays the same while it is open
} httpd_file_t;

// Find what p names and see that it may be served and can be opened now. One name of the path is
// looked at a call, since each look walks the card from its root and a path may have over a hundred:
// HTTPD_FILE_MORE until it is known, and the next call (with the same p and f) goes on. f->step is 0
// for the first. With `gzip`, the file's ".gz" copy is found in its place when there is one that may
// be served too. With HTTPD_FILE_OK the file is left open, giving way (FS_O_YIELD), as the list of
// HTTPD_FILE_LIST is: httpd_file_close() before *f goes, and after a look-up that is given up.
// (Not when the ".gz" copy is found but can't be opened just then: the first read opens.)
// Before a first look-up *f is zeroed, or closed.
httpd_file_result_t httpd_file_find(const httpd_path_t *p, const httpd_conf_t *conf, bool gzip,
                                    httpd_file_t *f);

// Up to n bytes from `at`, into buf: HTTPD_FILE_OK with *got, 0 of them only at the end. Opens the
// file again if someone took it, and closes it at its end or at a failure.
httpd_file_result_t httpd_file_read(httpd_file_t *f, uint64_t at, void *buf, size_t n,
                                    size_t *got);
void httpd_file_close(httpd_file_t *f);

// The path without the ".gz" of a copy: how many bytes of f->path. Types and headers go by it.
size_t httpd_file_plain(const httpd_file_t *f);
// Whether it is a .json file, by its name: its results may be new at any time (§4).
bool httpd_file_is_json(const char *path, size_t n);
// The Content-Type for a path of n bytes, by its extension: the rules', else the built-in one.
const char *httpd_file_type(const httpd_conf_t *conf, const char *path, size_t n);

#endif
