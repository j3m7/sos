// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A file's time, and the open-file table's two types (fs_table.h), on their own: fs.h's handles hold a key and a
// ticket, and fs.h includes this header rather than the table's, whose functions are the
// layer's alone (docs/design/ext4.md §4.6 rule 1: nothing outside the layer reads the table).

#ifndef SOS_FS_FS_TYPES_H
#define SOS_FS_FS_TYPES_H

#include <stdbool.h>
#include <stdint.h>

// A moment, UTC: a file's modification time, the clock (fs_now()). Always both parts together, so
// that no caller sets a time and leaves another's fraction. A source of whole seconds (an archive,
// SFTP) gives nsec 0.
typedef struct {
    int64_t sec;                        // since 1970; 0 is a date, 1970-01-01
    uint32_t nsec;                      // 0 to 999999999
} fs_time_t;

// A whole second.
static inline fs_time_t fs_time_s(int64_t sec) {
    return (fs_time_t){ .sec = sec };
}

// Not memcmp(): the structure has padding.
static inline bool fs_time_same(fs_time_t a, fs_time_t b) {
    return a.sec == b.sec && a.nsec == b.nsec;
}

static inline bool fs_time_after(fs_time_t a, fs_time_t b) {
    return a.sec != b.sec ? a.sec > b.sec : a.nsec > b.nsec;
}

// A file's identity, from the backend: the inode number and generation. The table only compares
// keys; it never reads meaning into them.
typedef struct {
    uint32_t hi, lo;
} fs_key_t;

// What a handle keeps of its open, for fs_table_close() and the questions below. The caller's
// memory, as the handle is; the fields are the table's. A ticket all zeros (a handle never
// opened, or one closed) is not held, so closing it or asking about it is harmless.
typedef struct {
    uint32_t epoch;                     // the table's reset count at open: a reset outdates it
    uint32_t aside;                     // the entry's aside generation at open
    uint32_t revoke;                    // the entry's revoke generation at open (a yielding
                                        //   reader's: its yielding generation)
    uint8_t slot;                       // the entry
    bool write;                         // the file's writer, else one of its readers
    bool yields;                        // a reader that gives way to anyone
    bool taken;                         // a reader revoked by itself (fs_table_take())
    bool held;                          // opened and not yet closed
} fs_ticket_t;

#endif
