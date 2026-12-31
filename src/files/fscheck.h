// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The ext4 check's reading and judging (`sd check` on an unmounted card; docs/design/card-jobs.md
// §8.1), apart from the card and the card job's frame so that the host tests and the fuzzer drive
// it over images. Pure C: no SDK, no heap, nothing written. It parses the volume itself and uses
// none of lwext4, whose parsers trust what they read, but its hash of a name
// (fs/ext4_format.h).
//
// The light check is everything that can be judged from one structure at a time, with no table for
// the whole card:
//   - each group's descriptor: where its bitmaps and inode table lie, its counts against its
//     bitmaps and its inodes; the bitmaps show the group's own structures and the bits past
//     their end in use;
//   - each inode in use: mode, links, size against its blocks, its extent tree or block map, and
//     each of its blocks inside the volume, clear of the groups' structures, and in use by the
//     bitmap;
//   - each directory: its blocks' entries, `.` and `..`, the inode each entry names (in range, in
//     use, of the entry's type), and its index's root and nodes; with an index of one level (up to
//     508 blocks), that each name is in the block where the index looks for it.
// The superblock's free counts aren't judged: Linux leaves them behind after a crash, and e2fsck
// puts them right without calling it a fault.
// The full check (§8.2) is made when the caller gives the room for its tables, `tables`, which may be
// PSRAM: no read goes there. It adds what only the whole volume shows:
//   - a block two files hold, and which two; blocks in use by a bitmap that nothing holds;
//   - link counts against the names found; an inode in use that no directory names;
//   - a directory named twice, one whose `..` isn't the directory that names it, and one cut off
//     from the root, by itself or in a loop.
// Where damage hides part of the volume from it (a tree not followed to its end, a block that can't
// be read), what would need that part isn't judged: `unsure` says so. A file whose blocks weren't
// all seen would make them look lost.
//
// A volume must first pass the shape check (fs/ext4_shape.h), and its journal must be empty: with
// changes left to replay, what is in place isn't yet what the volume says. `force` checks it
// all the same (a card whose replay fails can't be checked otherwise).

#ifndef SOS_FILES_FSCHECK_H
#define SOS_FILES_FSCHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FSCHECK_SECTOR 512u
#define FSCHECK_BLOCK 4096u           // the only block size `sd format` makes
#define FSCHECK_LINES_MAX 50          // problems shown; the rest only counted
#define FSCHECK_LINE 150              // a problem's line, with its terminating zero
#define FSCHECK_GIVE_UP 8             // failed reads in a row: the card stopped answering
#define FSCHECK_FAILED_MAX 32           // blocks that failed to read, remembered
#define FSCHECK_DX_MAX 508u           // entries in an index's root block
#define FSCHECK_SHARED_MAX 32           // runs of blocks held twice whose two files are named

#define FSCHECK_UNSURE_BLOCKS 1u        // lost space wasn't judged
#define FSCHECK_UNSURE_NAMES 2u         // nor link counts and cut-off directories

typedef enum {
    FSCHECK_DONE,                     // read to the end: `problems` is the verdict
    FSCHECK_REFUSED,                  // not checked: `why` says why
    FSCHECK_UNREADABLE,               // the card stopped answering; `problems` so far
    FSCHECK_STOPPED,                  // `stop` said so; `problems` so far
} fscheck_result_t;

// The blocks it works in, one each: the card's reads go straight into them (a DMA target: SRAM,
// word aligned).
typedef struct {
    uint8_t bitmap[FSCHECK_BLOCK];    // a group's block bitmap, then a named inode's bitmap
    uint8_t inodes[FSCHECK_BLOCK];    // the group's inode bitmap
    uint8_t table[FSCHECK_BLOCK];     // the inode table's block being checked
    uint8_t tree[FSCHECK_BLOCK];      // an extent tree's node, or a block of pointers
    uint8_t dir[FSCHECK_BLOCK];       // a directory's block
    uint8_t named[FSCHECK_BLOCK];     // the inode table's block an entry's inode is in
    uint8_t claimed[FSCHECK_BLOCK];     // the block bitmap an inode's blocks are looked up in
    uint8_t desc[FSCHECK_SECTOR];     // a sector of group descriptors
} fscheck_buf_t;

// A directory, in the full check's table: a hash by inode number.
typedef struct {
    uint32_t ino;                       // 0: a free slot
    uint32_t named_by;                  // the directory with its name; 0: none seen
    uint32_t dotdot;                    // its ".."; 0: none, or damaged
    uint32_t walk;                      // the walk to the root that passed it; 0: none yet
} fscheck_dir_t;

typedef struct {
    // Set by the caller.
    // `n` sectors from `lba` of the volume (its sector 0 holds the partition table).
    bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf);
    bool (*stop)(void *ctx);            // NULL: never
    void (*beat)(void *ctx);            // before each read; NULL: none
    void (*line)(void *ctx, const char *text);      // a problem, as it is found
    void *ctx;
    fscheck_buf_t *buf;
    uint64_t volume_sectors;
    bool force;                         // check with a journal that isn't empty
    void *tables;                       // 4-byte aligned; NULL: the light check
    size_t tables_len;                  // fscheck_tables_bytes() of it; less: the light check

    // The outcome.
    char why[160];                      // REFUSED's reason
    bool unclean;                       // the journal isn't empty (REFUSED unless `force`)
    bool error_flag;                    // the superblock's error flag is set
    uint32_t problems, listed;
    uint64_t blocks;                    // the volume's
    uint32_t groups, inodes_total;
    uint32_t inodes_expected;           // in use by the superblock's count, for the progress
    uint32_t inodes_used, directories;  // checked so far
    bool full;                          // the tables were there and fit
    unsigned unsure;                    // FSCHECK_UNSURE_*, of the full check

    // Its own.
    uint64_t part_start, part_sectors;
    uint32_t inodes_per_group, table_blocks, gdt_blocks, reserved_gdt, first_ino;
    bool sparse;
    uint32_t bad_reads;                 // in a row
    uint64_t failed[FSCHECK_FAILED_MAX];            // each said once, and not read again
    uint32_t nfailed;
    fscheck_result_t end;             // DONE while it goes on
    uint64_t at_desc, at_named, at_bitmap, at_claimed;      // what those buffers hold
    struct {
        uint32_t ino;
        bool dir;
        uint64_t claimed;               // blocks it holds, its tree's own among them
        uint64_t next;                  // the first logical block after the last data block
        uint64_t written;               // the same, over blocks that aren't "unwritten"
        uint64_t dir_blocks;            // a directory's size
        uint8_t dx_levels, dx_version;
        uint16_t dx_count;
    } in;
    // The blocks an index's root names, second-level ones or leaves, and the first hash of each.
    uint32_t dx_nodes[FSCHECK_DX_MAX];
    uint32_t dx_hashes[FSCHECK_DX_MAX];
    uint8_t hash_seed[16];
    bool hash_unsigned;
    // The full check's.
    uint8_t *held;                      // a bit for each block: an inode holds it
    uint16_t *links;                    // for each inode: names found less its own count
    fscheck_dir_t *dirs;
    uint32_t dir_slots;
    bool naming;                        // the second walk of the inodes: who held them first
    struct { uint32_t start, len, first, second; } shared[FSCHECK_SHARED_MAX];
    uint32_t nshared, shared_more;
} fscheck_t;

// The room the full check's tables take on this volume (it reads the superblock and the group
// descriptors, through `buf`); 0 when the volume would be refused, which fscheck_run() then says.
// The caller's fields are set as for fscheck_run(), with a `stop` and a `beat` for where this runs.
size_t fscheck_tables_bytes(fscheck_t *c);

// Checks the volume. Everything but the caller's fields is reset first.
fscheck_result_t fscheck_run(fscheck_t *c);

#endif
