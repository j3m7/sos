// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// zip_parse: a .zip archive's records read from bytes the caller has read (docs/design/archives.md
// §11): the end record, the central directory's entries and an entry's local header. Pure C, no
// file layer or SDK: files/unzip.c reads the card, tests/test_unzip.c and the fuzz target feed it
// anything. Sizes, offsets and names are the central directory's; a local header is read only
// for where the data starts.

#ifndef SOS_ZIP_PARSE_H
#define SOS_ZIP_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/tar_parse.h"

#define ZIP_END_LEN     22u             // the end record without its comment
#define ZIP_END_MOST    (ZIP_END_LEN + 65535u)  // and with the longest
#define ZIP_LOCATOR_LEN 20u             // the Zip64 locator, right before the end record
#define ZIP_CENTRAL_LEN 46u             // a directory entry without its name, extra and comment
#define ZIP_LOCAL_LEN   30u             // a local header without its name and extra
#define ZIP_WINDOW      4096u           // the most of an entry that is looked at

#define ZIP_STORED   0
#define ZIP_DEFLATED 8

#define ZIP_NO_ZIP64 "Zip64 archives are not supported"

typedef struct {
    uint64_t dir_pos;           // where the end record says the directory is
    uint64_t dir_size;
    uint64_t dir_near;          // where it is if it ends right before the end records, as it
                                // should: past dir_pos when bytes were put before the archive
    uint32_t entries;
} zip_end_t;

typedef struct {
    tar_kind_t kind;            // TAR_FILE, TAR_DIR, or what `unzip` skips (a link, a device)
    const char *refused;        // non-NULL: why it can't be extracted (static text)
    uint16_t method;
    uint32_t crc;
    uint32_t packed, size;      // its data in the archive, and extracted
    uint32_t offset;            // its local header, from the archive's start
    bool zip64;                 // a size or the offset needs Zip64: the figures above are not real
    bool dated;                 // mtime is known
    bool local;                 // and is local time (the DOS date), not UTC
    int64_t mtime;              // seconds since 1970
    uint16_t mode;              // bits of 07777; 0644 or 0755 when the archive has none
    size_t len;                 // the whole record's length: the next one follows
    char name[TAR_NAME_MAX];    // its bytes, "" if refused as too long
} zip_entry_t;

typedef enum {
    ZIP_OK,
    ZIP_MORE,           // the record goes on past what was given: read again from its start
    ZIP_BAD,            // not a directory entry, or it goes past the directory's end
} zip_result_t;

// The last end record in buf (n bytes, from buf_pos of a file of file_size bytes) whose comment
// fits in the file: its index, or SIZE_MAX. Windows read backwards must overlap by
// ZIP_END_LEN - 1 bytes.
size_t zip_find_end(const uint8_t *buf, size_t n, uint64_t buf_pos, uint64_t file_size);

// Read the end record at `pos` of the file. `locator`: the ZIP_LOCATOR_LEN bytes before it, or
// NULL if there aren't that many. NULL, or why the archive can't be read.
const char *zip_end(const uint8_t *rec, const uint8_t *locator, uint64_t pos, zip_end_t *end);

// Is this (4 bytes) the start of a directory entry?
bool zip_is_central(const uint8_t *p);

// The directory entry at p. `have`: bytes at p; `left`: bytes from p to the directory's end.
// ZIP_MORE only when fewer than ZIP_WINDOW and fewer than `left` were given.
zip_result_t zip_entry(const uint8_t *p, size_t have, uint64_t left, zip_entry_t *e);

// How far an entry's data is from its local header's start (ZIP_LOCAL_LEN bytes at p). 0: that
// isn't a local header.
uint32_t zip_local(const uint8_t *p);

#endif
