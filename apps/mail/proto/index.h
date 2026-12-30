// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's summary index (#961): what `mail list` shows of each
// stored message (summary.h), kept in <state dir>/<account>/<folder>.idx beside the folder's
// .state, so the list reads one file instead of every message's header. Pure C, host-tested and
// fuzzed: the file lives in a directory any shell may write (fs-layout.md §7), so it is parsed
// strictly, and one that doesn't parse is no index at all (the list reads the messages' files,
// as without one: slower, never wrong, never an error).
//
// The file: little-endian, packed, no padding.
//
//   header (32 bytes)
//     magic        7   "SOSMIX\n"
//     version      1   MAIL_INDEX_VERSION
//     uidvalidity  4   the folder's UIDVALIDITY when these records were made (never 0)
//     count        4   records that follow (.idx); 0 in a .idx.new, whose size decides (its
//                      reader refuses another count)
//     spare       16   0
//   records (176 bytes each; in a .idx, UIDs strictly increasing, none 0)
//     uid          4
//     date         8   UTC seconds, signed (with flags bit 0; years 1000-9999, as Date parses)
//     flags        1   bit 0: the message has a Date that parsed; the other bits 0
//     spare        3   0
//     from        64   the sender, decoded (mail_summary_t.from): UTF-8, NUL-terminated, then 0s
//     subject     96   the subject, decoded: the same
//
// A .idx is exactly 32 + 176 × count bytes, count at most MAIL_STATE_MAX; any other size means
// the whole file is ignored. The fields hold only what never changes once a message is stored
// (its flags, a delete or a move are the .state's): a record whose message the .state no longer
// has STORED is simply not shown, and the next rewrite drops it. The sender and subject are cut
// to fit at a UTF-8 boundary when decoded, which is all `mail list` shows of them; a reader that
// wants a whole subject reads the message.
//
// <folder>.idx.new: the records sync has made since the last merge (one state save's worth at a
// time), appended in download order (newest first, so not sorted), after a header whose
// uidvalidity must match. A cut sync can leave it with a partial last record: dropped. At the
// sync's end its records are merged into a new .idx through the staging directory (stage.h), and
// it is removed.

#ifndef SOS_MAIL_INDEX_H
#define SOS_MAIL_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/summary.h"

#define MAIL_INDEX_VERSION 1
#define MAIL_INDEX_HEADER  32
#define MAIL_INDEX_RECORD  176

typedef struct {
    uint32_t uid;
    mail_summary_t s;
} mail_index_rec_t;

// The header's bytes.
void mail_index_header_write(uint8_t out[MAIL_INDEX_HEADER], uint32_t uidvalidity,
                             uint32_t count);
// A header: NULL with *uidvalidity and *count set, or what's wrong (another magic or version, a
// UIDVALIDITY of 0, spare bytes not 0).
const char *mail_index_header_parse(const uint8_t in[MAIL_INDEX_HEADER], uint32_t *uidvalidity,
                                    uint32_t *count);

// Does a .idx of `size` bytes hold exactly `count` records, count at most MAIL_STATE_MAX?
bool mail_index_size_ok(uint64_t size, uint32_t count);
// The whole records a .idx.new of `size` bytes holds (a partial last one not counted), at most
// MAIL_STATE_MAX; 0 for a file shorter than its header.
uint32_t mail_index_new_count(uint64_t size);

// A record's bytes.
void mail_index_rec_write(const mail_index_rec_t *r, uint8_t out[MAIL_INDEX_RECORD]);
// A record: NULL, or what's wrong: a UID of 0; flags or spare bytes not as written; a date
// without its flag, or outside what Date can give; a sender or subject that isn't what
// mime_hdr_decode() writes (valid UTF-8 with no control character, its NUL inside the field,
// then 0s). So a record that parses writes back as the same bytes, and shows as the message's
// file would. A record that doesn't parse is skipped: its message is read from its file.
const char *mail_index_rec_parse(const uint8_t in[MAIL_INDEX_RECORD], mail_index_rec_t *r);

// The index's path beside a folder's state file: "<x>.state" gives "<x>.idx", or "<x>.idx.new"
// with `pending`. False if `state` doesn't end in ".state" or the path doesn't fit in `cap`.
bool mail_index_path(const char *state, bool pending, char *out, size_t cap);

// The merge's map of a .idx.new: (uid, position in the file) pairs, sorted by UID in place, a UID
// that came twice keeping its later position (the later download). Returns the pairs left.
typedef struct {
    uint32_t uid, pos;
} mail_index_map_t;
uint32_t mail_index_map_sort(mail_index_map_t *m, uint32_t n);
// The pair for uid in a sorted map, or NULL.
const mail_index_map_t *mail_index_map_find(const mail_index_map_t *m, uint32_t n, uint32_t uid);

#endif
