// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd bench`'s patterns, timing, verifying and results (docs/design/card-jobs.md §10), apart from
// the card and the card job's frame so that the host tests drive them against a fake card. Pure
// C: no SDK, no heap.
//
// What it measures is the card: sectors written and read through the raw hold (no decryption, no
// file system, no Wi-Fi), over one region of free blocks. Where the region comes from is the
// caller's: the free map `sd trim` reads (files/trim.h), or the card past sector 8192 for an
// unformatted card (`whole`). Nothing outside the region is written or erased.
//
// The patterns, in this order: sequential write then read at 512 B, 4 KB, 32 KB and 1 MB a
// command, then 4 KB at random places in the region. Every multi-block write (4 KB and up) runs
// twice, without and with ACMD23 (SET_WR_BLK_ERASE_COUNT), and is read back (the second one only
// to verify: not reported). A command is a write or read call of at most BENCH_CALL_SECTORS (32
// KB: the job's buffer); a 1 MB command is 32 calls back to back, timed as one: the driver's
// multi-block write goes on across them as one CMD25, its multi-block read is a CMD18 each.
//
// Each pattern's time is the sum of its commands' (the work between them, filling and verifying
// a buffer, isn't in it) and the final sync; each command's latency goes into a histogram of
// fixed log-scale buckets (bench_hist_t), so memory is bounded however many commands run. Every
// write is data from a seed and its sector (bench_fill()), every read is compared with it.

#ifndef SOS_FILES_BENCH_H
#define SOS_FILES_BENCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/trim.h"

#define BENCH_SECTOR 512u
#define BENCH_CALL_SECTORS 64u          // the most one call moves: 32 KB
#define BENCH_BUF_BYTES (BENCH_CALL_SECTORS * BENCH_SECTOR)
#define BENCH_MAX_CMDS 16384u           // most commands one pattern runs
#define BENCH_GIVE_UP 3                 // failed commands in a row
#define BENCH_FIRST_SECTOR 8192u        // `whole`: the card before it (headers, tables) is left alone

// --- the latency histogram ---------------------------------------------------------------------

// Microseconds below 8 each have a bucket; from 8, eight buckets an octave (the value's top bit
// and the three below it), to 2^27 - 1 us (134 s), where anything longer counts. A percentile is
// the top of its bucket (at most 12.5% over), but never past the largest value seen. 800 bytes.
#define BENCH_BUCKETS 200
#define BENCH_HIST_TOP ((1u << 27) - 1)

typedef struct {
    uint32_t n;
    uint32_t max_us;                    // the largest value added, exactly
    uint32_t count[BENCH_BUCKETS];
} bench_hist_t;

void bench_hist_clear(bench_hist_t *h);
void bench_hist_add(bench_hist_t *h, uint64_t us);
// The value the p-th per-mille of the samples is at or below (500: the median; 990: p99; 999:
// p99.9); 0 for no samples. With fewer than 1000 samples p99.9 is the largest.
uint32_t bench_hist_pct(const bench_hist_t *h, unsigned per_mille);

// --- the patterns ------------------------------------------------------------------------------

#define BENCH_PATTERNS 18

typedef struct {
    const char *key;                    // "seq_w_4k_a23": the result line's
    const char *label;                  // "seq write 4 KB +ACMD23": the table's
    uint16_t cmd_sectors;               // sectors a command
    bool write, random, a23;
    bool report;                        // shown and in the result line (else a read-back to verify)
    int8_t src;                         // a read: the write pattern whose data it expects
} bench_pattern_t;

extern const bench_pattern_t bench_patterns[BENCH_PATTERNS];

typedef enum {
    BENCH_PENDING,                      // not reached
    BENCH_DONE,
    BENCH_STOPPED,                      // a stop was asked part way: the figures are of what ran
    BENCH_SKIPPED,                      // the region holds no command of its size
    BENCH_FAILED,                       // the card failed BENCH_GIVE_UP commands in a row
} bench_state_t;

typedef struct {
    bench_state_t state;
    uint32_t ncmds;                     // planned
    uint32_t cmds;                      // timed
    uint32_t failed;                    // commands the card failed (not timed)
    uint32_t bad_sectors;               // sectors that read back wrong
    uint64_t first_bad;                 // the first of them, a card sector
    uint64_t us;                        // the commands' time and the final sync
    uint32_t p50, p99, p999, max;       // latency, us
} bench_res_t;

typedef enum {
    BENCH_RUN_OK,
    BENCH_RUN_STOPPED,                  // a stop was asked
    BENCH_RUN_FAILED,                   // the card gave up, or an erase never ended
} bench_run_t;

typedef enum {
    BENCH_CLEAN_NONE,                   // nothing was written
    BENCH_CLEAN_OK,                     // erased what was written
    BENCH_CLEAN_FAILED,                 // an erase failed or never ended
    BENCH_CLEAN_SKIPPED,                // the region can't be erased (see erase_len)
} bench_clean_t;

typedef struct {
    // The caller's, set before bench_region().
    // Write or read n sectors from the card's sector lba (the raw card, header included).
    bool (*write)(void *ctx, uint64_t lba, uint32_t n, const uint8_t *buf);
    bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf);
    bool (*sync)(void *ctx);            // the driver's open multi-block write finished
    // Erase n sectors from the volume's sector lba with the plain erase (NULL: the card has none).
    trim_erase_t (*erase)(void *ctx, uint64_t lba, uint32_t n);
    void (*pre_erase)(void *ctx, uint32_t blocks);  // the ACMD23 hint, 0: off (NULL: no ACMD23)
    uint64_t (*now_us)(void *ctx);
    bool (*stop)(void *ctx);            // true when a stop was asked (NULL: never)
    void (*beat)(void *ctx);            // before each call and erase (NULL: none)
    void (*progress)(void *ctx, uint64_t done);     // sectors of commands done, of bench_total()
    void (*line)(void *ctx, const char *text);      // a table line, without its newline
    void *ctx;
    uint8_t *buf;                       // BENCH_BUF_BYTES, word aligned (a DMA target)
    uint32_t card_offset;               // the card's sector of volume sector 0
    uint32_t align;                     // erase unit in sectors (0 or 1: any)
    uint32_t chunk;                     // most sectors one erase takes
    bool erase_first;                   // `erase`: erase the region before the run
    uint32_t seed;                      // the run's: data and the random places come from it

    // The card, for the result line.
    uint8_t cid[16];
    uint64_t card_sectors;
    uint32_t khz;
    const char *fw;                     // the firmware's commit
    bool encrypted;
    bool whole;                         // `whole`, else free blocks of an ext4 volume

    // Set by bench_region().
    uint64_t region_first;              // volume sectors: where the patterns go
    uint64_t region_len;
    uint64_t erase_len;                 // what an erase of it covers, a multiple of the unit
                                        // (0: the region holds no whole unit, or the card can't)

    // Found by bench_run().
    bench_res_t res[BENCH_PATTERNS];
    bench_run_t result;
    bool slowed;                        // the card fell back to 25 MHz: no figure for the clock asked
    bool erased_first;
    bool erase_failed;                  // the erase before the run (an erase that failed)
    uint64_t erase_us;                  // ...and how long it took
    bench_clean_t cleaned;
    uint64_t cleanup_us;
    uint64_t written_hi;                // sectors from region_first up to the last one written
    uint32_t bad_total;                 // sectors that read back wrong, of every pattern
    uint32_t pattern_at;                // the pattern a stop or a failure came in
    uint32_t cmd_at;                    // ...and its command
    bool aborted;                       // an erase said ABORT: nothing more was sent to the card

    // Internal.
    bench_hist_t hist;
    uint64_t done;
} bench_t;

// Picks the region from a free run: a_first, a_n: the largest run an erase unit fits in, already
// aligned inward (trim_t.best_first, best_n; 0: none), else raw_first, raw_n: the longest run as
// it is (trim_t.big_first, big_n), which can't be erased. The region is at most `want` sectors at
// the run's start; the erase covers it to the next unit. False (nothing set) if there is no room.
// Volume sectors. Before this, the caller's fields.
bool bench_region(bench_t *b, uint64_t want, uint64_t a_first, uint64_t a_n, uint64_t raw_first,
                  uint64_t raw_n);
// Sectors the commands of every pattern will move: the progress's total.
uint64_t bench_total(bench_t *b);
// Runs it: the erase if asked, every pattern, then erases what it wrote. A stop is looked at
// before every command (and between the calls of a 1 MB one); the erase of what was written
// goes on after it, and after a card that gave up.
bench_run_t bench_run(bench_t *b);

// A table line for pattern i's result, "seq write 4 KB  16384 x  1.52 MB/s ...". Not for a
// pattern that didn't run.
void bench_row(const bench_t *b, unsigned i, char *out, size_t cap);
// The result line (docs/design/card-jobs.md §10): "sd bench: v=1 cid_mid=... " and one group of
// key=value words per pattern, in pieces for `emit` of at most BENCH_PIECE_MAX characters, each
// ending with a space but the last. `first` and `last` mark the ends. The words are in a stable
// order; a latency is in microseconds, a rate in MB/s of 1048576 bytes with two decimals.
#define BENCH_PIECE_MAX 110
#define BENCH_PIECE_BUF 192             // room to build one in (what it holds is under BENCH_PIECE_MAX)
void bench_summary(const bench_t *b, void (*emit)(void *arg, const char *piece, bool first,
                                                  bool last), void *arg);

// Data from a seed and the card's sector: n sectors for lba, as bench_run() writes them.
void bench_fill(uint8_t *buf, uint64_t lba, uint32_t n, uint32_t seed);
// How many of the n sectors in buf are not what bench_fill() makes for lba and seed (0: all are);
// *first_bad: the card sector of the first that isn't (untouched when none).
uint32_t bench_check(const uint8_t *buf, uint64_t lba, uint32_t n, uint32_t seed,
                     uint64_t *first_bad);

// --- the card's offset ---------------------------------------------------------------------------

// The offset the card says of itself (encrypted: its volume starts past the header) must agree
// with what its erase info says when that could be read (info_ok), and an encrypted card has one,
// a plain card none: false, with the reason in why, when they disagree. Every write and erase of
// the run lands by this offset, so a wrong one would put them in the header or the wrong blocks.
bool bench_offset_ok(bool encrypted, uint32_t card_offset, bool info_ok, uint32_t info_offset,
                     char *why, size_t why_len);

// --- the bound ---------------------------------------------------------------------------------

// Where the run may write and erase: the glue's guard in front of the card, apart from the
// region arithmetic of bench_region() and bench_run() (a mistake there is caught here, and fails
// the run). Writes are card sectors, erases volume sectors, as the callbacks of bench_t take them.
typedef struct {
    uint64_t write_lo, write_hi;        // card sectors [lo, hi) a write may touch
    uint64_t erase_lo, erase_hi;        // volume sectors [lo, hi) an erase may touch
    bool violated;                      // a write or an erase was refused: the run has failed
} bench_bound_t;

// Empty (nothing allowed) until set.
void bench_bound_clear(bench_bound_t *bd);
// From the region bench_region() chose: writes in the region (by card_offset), erases in what the
// erase covers (erase_len).
void bench_bound_set(bench_bound_t *bd, const bench_t *b);
// True when the n sectors from lba are inside; else false, and the bound is violated for good.
bool bench_bound_write(bench_bound_t *bd, uint64_t lba, uint32_t n);
bool bench_bound_erase(bench_bound_t *bd, uint64_t lba, uint32_t n);

// --- whole -------------------------------------------------------------------------------------

#define BENCH_FOUND_LINES 8
#define BENCH_FOUND_LEN 112

// What `whole` found on the card, to show before it asks: lines of what is at sector 0 (a
// partition table with its partitions' types and sizes, a GPT, a file system, or nothing known).
typedef struct {
    bool refuse;                        // an ext4 volume or an encryption header: not overwritten
    char why[160];                      // when refused: the reason
    char found[BENCH_FOUND_LINES][BENCH_FOUND_LEN];
    unsigned nfound;
} bench_whole_t;

// Looks at the card for `whole`, reading its sectors as they are, raw (header included):
//  - an encryption header at sector 0, or its backup at sector 4096: refused;
//  - an ext4 superblock where a volume would start (sector 0, a partition of the MBR or the GPT),
//    one that looks damaged included: refused;
//  - card_offset not 0 (an encrypted card): refused without a look;
//  - else the lines of what is there, and the card is not refused: FAT, exFAT, NTFS or any other
//    file system is overwritten if the person says so.
// buf holds BENCH_BUF_BYTES. False when a sector can't be read (why says which): not overwritten.
bool bench_whole_look(bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf), void *ctx,
                      uint64_t card_sectors, uint32_t card_offset, uint8_t *buf,
                      bench_whole_t *out);

#endif
