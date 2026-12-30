// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd trim`'s reading and erasing (docs/design/card-jobs.md; docs/design/ext4.md §5.8), apart from
// the card and the card job's frame so that the host tests drive it against a fake card. Pure C:
// no SDK, no heap.
//
// The volume is read, never mounted, so nothing changes under it: a volume unmounted cleanly has
// an empty journal, and its bitmaps on the card are the truth. A volume that says otherwise
// (needs-recovery set, a log in the journal, the error flag) is refused. Each block group's block
// bitmap is read, the free blocks coalesced into runs across groups, and each run erased (aligned
// inward to the card's allocation unit, in chunks). Never erased: an allocated block, the journal,
// any group's structures (superblock and descriptor copies, bitmaps, inode table), anything
// outside the partition, and so the encryption header, its backup and the partition table, which
// lie before the volume's first partition.
//
// A group whose descriptor says that its blocks were never used (BLOCK_UNINIT) is left alone: on
// a volume of SOS's that comes from damage, and lwext4 goes by the bitmap all the same. A group
// whose bitmap doesn't show its own structures in use, or doesn't agree with the descriptor's free
// count, makes the whole job refuse before anything is erased: the volume is damaged and
// 'sd check' says so.

#ifndef SOS_FILES_TRIM_H
#define SOS_FILES_TRIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TRIM_SECTOR 512u
#define TRIM_BLOCK 4096u                // the only block size `sd format` makes
#define TRIM_LINES_MAX 64               // ranges listed; the rest only counted
#define TRIM_GIVE_UP 3                  // failed chunks in a row

// What trim_t.buf holds: a block (the bitmap), and a sector (the descriptor).
#define TRIM_BUF_BYTES (TRIM_BLOCK + TRIM_SECTOR)

typedef enum {
    TRIM_OK,
    TRIM_REFUSED,                       // the volume isn't one to trim; t->why says why
    TRIM_STOPPED,                       // a stop was asked
    TRIM_FAILED,                        // the card failed a read, or stopped erasing
} trim_result_t;

typedef enum {
    TRIM_ERASE_OK,
    TRIM_ERASE_FAILED,                  // this range wasn't erased; the next may be tried
    TRIM_ERASE_ABORT,                   // stop at once: nothing more is sent to the card
} trim_erase_t;

typedef struct {
    // The caller's, set before trim_check().
    // Read n sectors of the volume (as the file system sees it: past the encryption header,
    // decrypted) from lba into buf: true when the read worked.
    bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf);
    // Erase n sectors of the volume from lba, with the plain erase.
    trim_erase_t (*erase)(void *ctx, uint64_t lba, uint32_t n);
    bool (*stop)(void *ctx);            // true when a stop was asked (NULL: never)
    void (*beat)(void *ctx);            // before each read and erase (NULL: none)
    void (*line)(void *ctx, const char *text);      // a report line, without its newline
    void *ctx;
    uint8_t *buf;                       // TRIM_BUF_BYTES, word aligned (a DMA target)
    uint64_t volume_sectors;
    uint32_t card_offset;               // the card's sector of volume sector 0
    uint32_t align;                     // erase unit in sectors (0 or 1: any)
    uint32_t chunk;                     // most sectors one erase takes; a multiple of align

    // Found by trim_check().
    char why[160];
    uint64_t part_start, part_sectors;  // the partition, in sectors of the volume
    uint32_t groups, blocks_per_group;
    uint64_t blocks;

    // Found by trim_survey().
    uint64_t free_sectors;              // the free blocks, in sectors
    uint64_t erasable_sectors;          // of them, what the erase unit lets through
    uint32_t runs;                      // coalesced free runs
    uint32_t uninit_groups;             // groups left alone
    // The survey also keeps two runs for `sd bench` (files/bench.h), in volume sectors: the one
    // with the most the erase unit lets through (best_first, best_n: already aligned inward), and
    // the longest of all (big_first, big_n: its free blocks as they are).
    uint64_t best_first, best_n;
    uint64_t big_first, big_n;

    // Done by trim_erase().
    uint64_t done_sectors;              // free sectors handled so far, erased or not
    uint64_t erased_sectors;
    uint32_t erased_chunks, failed_chunks;
    uint64_t next;                      // after a stop: the volume sector to go on from
    uint32_t in_row;
    bool gave_up;
    bool aborted;                       // the erase call said ABORT; `next` is its range

    // Internal.
    bool erasing;                       // the pass in progress: erase, else survey
    uint32_t listed;
    uint64_t run_start, run_len;        // the open run, in blocks
    trim_result_t pass_result;
} trim_t;

// The volume's partition, superblock and journal, and the refusals above. TRIM_OK sets the
// geometry. Nothing is written.
trim_result_t trim_check(trim_t *t);
// Reads every bitmap: the totals, and one line a run for the first TRIM_LINES_MAX. Needs
// trim_check(). Nothing is written.
trim_result_t trim_survey(trim_t *t);
// The part of the volume sectors [first, first + n) the erase unit lets through: inside the
// card's own unit boundaries (the card's sector is the volume's plus card_offset; align 0 or 1:
// any). *a_n is 0 for a range no unit fits in. Uses only t->align and t->card_offset.
void trim_inward(const trim_t *t, uint64_t first, uint64_t n, uint64_t *a_first, uint64_t *a_n);
// Erases the runs trim_survey() counted. A stop is seen before every chunk; what was erased by
// then is in the totals and `next`.
trim_result_t trim_erase(trim_t *t);

#endif
