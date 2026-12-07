// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// fsck: a consistency checker for the card's exFAT volume, run on an unmounted card.
// Pure C: it knows nothing of SPI, FatFs or the shell. It reads sectors through a callback and
// reports problems as text lines, so the same code runs on the board and on image files in
// tests/test_fsck.c. docs/design/sd-check.md has the design; the rules it leaves open are
// settled in "Rules" below, and for exFAT's own structures in fsck_exfat.h, whose pieces this
// file strings together.
//
// All memory comes from the caller's buffer, and the work is done a bounded number of sector
// reads at a time (fsck_step()), so the board's main loop keeps running during a check.
//
// Rules decided here (the design note leaves them open):
// - Volume: found as FatFs's find_volume() finds it (no partition table, GPT, then MBR). SOS
//   uses exFAT cards only (docs/design/exfat-only.md): a FAT boot sector is refused, with its
//   type as FatFs would tell it by the cluster count (fsck_result_t's not_exfat). An exFAT boot
//   sector is refused for what FatFs's mount_volume() refuses, plus two things it can't check
//   without them: a volume that runs past the end of its partition or the device, and a root
//   directory cluster out of range.
// - FAT entries: all 32 bits are read. A chain ends at 0xFFFFFFF8 or above. 0 (free) and the
//   bad mark (0xFFFFFFF7) break it, as does a value below 2 or above the cluster count + 1. A
//   cluster whose entry is free or bad is not counted in the chain, so it is reported once, as
//   the break, and never as "reached but free".
// - Sizes are compared only for chains that end properly; a broken chain is reported as
//   broken, not also as too short.
// - Directories: a directory whose chain loops is not entered. One whose chain breaks is read
//   up to the break. The stack holds the root and 63 levels below it: a directory 64 levels
//   down is reported and its chain counted, but its entries are not read, so what it holds
//   shows up as lost clusters.
// - Case: name hashes are computed, and names compared, with io->upcase, which the board sets
//   to FatFs's ff_wtoupper(). NULL means fsck_upcase() below, a subset: then names with letters
//   outside it get a hash FatFs computes differently (reported as wrong), and the volume's
//   up-case table is noted as differing from it.
// - Repeated names: two File entry sets in a directory with the same name, compared unit by unit
//   after io->upcase, as FatFs's dir_find() compares them. In pass 1 each directory is read once
//   more before its entries are followed: a Bloom filter of the names seen so far picks
//   candidates, and a rescan of the directory up to the entry confirms each one. Rescans stop,
//   with a note, once they have read four times the directory's size.
// - Cross-links: a NoFatChain run can share any part of another entry's clusters. An entry is
//   named when its last cluster (of its run, or
//   the last its chain reaches) was already used by an earlier entry, in the pass whose window
//   holds that cluster. Every re-used cluster is counted in cross_linked; if some are and no
//   entry was named, one line gives their number. The lines stay the same whatever the window.
// - Lost clusters (set in the allocation bitmap and reached by nothing) are reported as runs of
//   consecutive cluster numbers; a run that crosses a window boundary is still one line.
//   Clusters reached and clear in the bitmap are reported the same way, as "reached but free";
//   the FAT isn't used for accounting, and bad clusters aren't counted.
// - The walk: the root is read along its FAT chain; a subdirectory for DataLength / 32
//   entries, contiguously when NoFatChain is set, else along its chain, and at most FatFs's
//   MAX_DIR_EX (256 MB, 8388608 entries); a longer one is noted, and repair frees nothing. So is
//   a FAT-chained one whose chain is longer than its DataLength: FatFs reads such a directory
//   along its chain to the end, the walk only DataLength / 32 entries (#921).
//   A set with problems is still followed when its stream entry was read and its first
//   cluster is in range (FatFs refuses it, but the bitmap holds its clusters).
//   The chains of directories, the bitmap and the up-case table are checked against their
//   DataLength like files'. The allocation bitmap is read as FatFs reads it, contiguously from
//   its first cluster, so its FAT chain must run on cluster by cluster to 0xFFFFFFFF (FatFs
//   refuses the volume otherwise: a problem); without a usable bitmap entry the clusters are
//   not compared at all. The up-case table is read once, in pass 1.
// - Notes are report lines too, starting "note: ". They share the FSCK_REPORT_MAX limit with the
//   problems but are counted apart, and they don't make "no problems" false. They are: a chain
//   longer than its file (also counted in long_chains, the clusters repair trims), the dirty
//   and disk-error bits of VolumeFlags, an up-case table that maps characters unlike
//   io->upcase, and a directory whose repeated names weren't all checked (#999): the check's
//   reads of it reached 16 times its size (about 65,000 names, or a damaged or crafted
//   directory), or more than 33 names share one hash (fsck.c's DUP_KEYS + 1).
// - Work: in each pass, after following 4 * clusters + 64 chain steps (a NoFatChain run counts
//   its clusters) the walk stops with a
//   problem saying the result is incomplete. A volume whose chains don't overlap can't get
//   there; this bounds the work on a hostile or badly damaged card.
// - Summary: "no problems" or "N problems; <size> lost, <n> cross-linked", then "; volume
//   flagged dirty" when VolumeFlags says so, then "; N directories not checked for repeated
//   names" when any weren't (with no problems it begins "no problems found" then).

#ifndef SOS_FSCK_H
#define SOS_FSCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FSCK_REPORT_MAX   50    // report lines (problems and notes); later ones are only counted
#define FSCK_DEPTH_MAX    64    // directory levels read, the root included
#define FSCK_LINE_MAX     320   // longest report line, with its terminator
#define FSCK_SUMMARY_MAX  160
#define FSCK_WINDOW_MIN   16    // bytes of cluster bitmap at least: 128 clusters per pass

typedef struct {
    // Read `count` 512-byte sectors starting at `lba` (in the decrypted volume) into `buf`.
    bool (*read)(void *ctx, uint64_t lba, uint32_t count, uint8_t *buf);
    // One problem or note, already formatted, without a newline. Called at most
    // FSCK_REPORT_MAX times; later lines are only counted.
    void (*report)(void *ctx, const char *line);
    // Write sectors: NULL for a check. Only repair (fsck_repair.h) passes one, and only for
    // single sectors.
    bool (*write)(void *ctx, uint64_t lba, uint32_t count, const uint8_t *buf);
    void *ctx;
    uint64_t sectors;           // size of the device as the layer shows it
    // FatFs's up-case conversion, ff_wtoupper(), for exFAT names (see "Case on exFAT"
    // above); NULL: the subset in fsck_upcase().
    uint32_t (*upcase)(uint32_t c);
} fsck_io_t;

typedef enum { FSCK_KIND_NONE, FSCK_KIND_EXFAT } fsck_kind_t;

typedef struct {
    const char *why;            // FSCK_FAILED: why the check couldn't go on; else NULL
    fsck_kind_t kind;           // known once the volume is found
    const char *not_exfat;      // a FAT volume was found instead, and refused: "FAT12", "FAT16",
                                // "FAT32" or "FAT" (its count makes no sense); else NULL
    uint64_t volume_lba;        // where the volume starts on the device
    uint64_t volume_sectors;
    uint32_t clusters;          // cluster count
    uint32_t cluster_bytes;
    uint32_t passes;            // passes the check takes (known once the volume is found)
    uint32_t pass;              // the pass running, from 1
    uint32_t problems;          // problems found, reported or not
    uint32_t notes;
    uint32_t long_chains;       // notes for chains longer than their file (repair trims them)
    uint32_t reported;          // lines given to report()
    uint32_t files, dirs;       // entries walked (the root counts as a directory)
    uint32_t free_clusters;     // clear in the allocation bitmap
    uint32_t lost_clusters;     // set in the bitmap, reached by nothing
    uint32_t reached_free;      // exFAT: reached, but clear in the allocation bitmap
    uint32_t cross_linked;      // clusters reached by a second entry
    // Fragmentation (#694), files only, counted in pass 1 from chains that end properly: a
    // fragment is a run of consecutive clusters. fsck_most_fragmented() names the file.
    uint32_t fragmented;        // files in more than one fragment
    uint32_t max_fragments;     // the most fragments in one file (0: no file has clusters)
    uint32_t fat_chained;       // exFAT: files without NoFatChain (FatFs reads their FAT)
    bool dirty;                 // VolumeFlags' dirty bit set
    uint32_t dup_unchecked;     // directories whose repeated names weren't all checked (#999)
    uint32_t dup_rereads;       // reads of a directory beyond pass 1's scan, for repeats
    char summary[FSCK_SUMMARY_MAX];  // once FSCK_DONE: "no problems" or "N problems; ..."
} fsck_result_t;

typedef struct fsck fsck_t;     // the checker's state, placed in the caller's memory

enum { FSCK_MORE, FSCK_DONE, FSCK_FAILED };

// The fixed part of the checker's memory: about 7 KB (three sector buffers, two long names,
// the directory stack of 64 x 28 bytes, a 512-byte Bloom filter, exFAT's entry set reader,
// the path and the report line). fsck_new() uses the rest of `mem` as the cluster window: a
// bitmap of W bytes covers 8W clusters per pass.
size_t fsck_state_size(void);

// Set up a check of the device `io` describes (`io` is copied; a check never calls
// `io->write`) in `mem`, which must hold fsck_state_size() + FSCK_WINDOW_MIN bytes. NULL if it
// doesn't, or if `io` lacks a read callback or a size.
fsck_t *fsck_new(const fsck_io_t *io, void *mem, size_t mem_len);

// Do a bounded amount of work: at most `budget` sector reads (at least 1). FSCK_MORE: call
// again; FSCK_DONE: finished, see fsck_result(); FSCK_FAILED: couldn't go on (read error, no
// volume, a boot sector FatFs would refuse), see fsck_result()->why. After DONE or FAILED
// it returns the same again without doing anything.
int fsck_step(fsck_t *f, uint32_t budget);

const fsck_result_t *fsck_result(const fsck_t *f);

// The path of the file with fsck_result()->max_fragments fragments (the first one found), or
// "" when no file is in more than one. Valid until `f`'s memory is reused.
const char *fsck_most_fragmented(const fsck_t *f);

// Once FSCK_DONE: the fragmentation line `sd check` prints (#694), without a newline:
// "fragments: none" or "fragments: N files in more than one piece", on exFAT then "; M files
// not marked contiguous" (FatFs reads their FAT), then "; the most pieces, K: <path>". The path
// comes last and whole: `n` of FSCK_LINE_MAX + 64 holds any.
void fsck_fragments_line(const fsck_t *f, char *out, size_t n);

// FatFs's up-case mapping (ff_wtoupper()) for U+0000-U+017F (ASCII, Latin-1, Latin
// Extended-A) and U+0370-U+052F (Greek, Cyrillic); every other code unit maps to itself. Used
// to compare names; public so the tests can hold it against FatFs's.
uint16_t fsck_upcase(uint16_t c);

#endif
