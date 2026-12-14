// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs removal trace (SOS_FSOPS_LOG, test builds only): every removal FatFs makes, with the
// name it looked up, the entry set it actually clears and the context (the command line, the
// poller) behind it, and a check that the two agree. Made for the directory tables' soak: a
// file's set was cleared in place and its clusters freed with no command naming it; the next
// such removal names its call and caller, or is refused before it writes.
//
// lib/fatfs/source/ff.c calls these (#if SOS_HAVE_FSOPS; lib/fatfs/SOS-CHANGES.md):
//
//   R3  f_unlink(), f_rename(), after the lookup of the object: fsops_ff_intend() keeps the
//       entry set as read from the card (fs->dirbuf), its place and the path(s);
//   R4  f_open() with FA_CREATE_ALWAYS on an existing file with clusters, before the truncate:
//       the same (a file just created has none, and isn't recorded);
//   R1  dir_remove(), before it clears anything: fsops_ff_remove() reads the set at blk_ofs
//       from the card and compares it, byte for byte, with the one the lookup kept;
//   R2  remove_chain(), at entry: fsops_ff_chain() checks that a removal frees the chain of
//       the object it looked up, once (a rename frees none); f_truncate(), before it frees:
//       fsops_ff_ftrunc() checks that the file's entry on the card names the chain;
//   and LEAVE_FF: fsops_ff_leave() ends the call's intent.
//
// A disagreement is a MISMATCH: it is recorded, latched and reported (fsops_port_mismatch()),
// and the hook returns FR_INT_ERR: dir_remove() then clears nothing, remove_chain() frees
// nothing (an overwrite has already reset its entry by then). From then on every removal is
// refused, and the firmware refuses every card write (files/sdcard.c), so the card keeps its
// state for reading.
//
// This file is pure C over ff.c's exported internals: the host tests compile it into every
// FatFs test (a false MISMATCH fails them). files/fsops.c is the firmware's side: the log file,
// `sd fsops` and the contexts' setters.

#ifndef SOS_FSOPS_FF_H
#define SOS_FSOPS_FF_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"
#include "fs/fat/ffx.h"

typedef enum {
    FSOPS_UNLINK = 1,           // R3: f_unlink() looked up its object
    FSOPS_RENAME,               // R3: f_rename() looked up the old name
    FSOPS_TRUNC,                // R4: f_open() FA_CREATE_ALWAYS truncates an existing file
    FSOPS_REMOVE,               // R1: dir_remove() clears a set
    FSOPS_CHAIN,                // R2: remove_chain() frees clusters
    FSOPS_FTRUNC,               // R2: f_truncate() is about to free a file's clusters
    FSOPS_MISMATCH,             // a check failed (why says which)
} fsops_kind_t;

typedef enum {
    FSOPS_OK,
    FSOPS_NO_INTENT,            // dir_remove() with no lookup before it in the call
    FSOPS_PLACE,                // dir_remove() at another directory, offset or end than looked up
    FSOPS_SET,                  // the set on the card differs from the one looked up
    FSOPS_CHAIN_START,          // the chain freed isn't the looked-up object's
    FSOPS_CHAIN_EXTRA,          // a second chain in one removal, or one in a rename
    FSOPS_ENTRY,                // f_truncate(): the file's entry names another first cluster
    FSOPS_LATCHED,              // refused: a MISMATCH happened before
} fsops_why_t;

#define FSOPS_CTX 40            // the context: "<owner>|<line>", cut to fit
#define FSOPS_TEXT 100          // the path(s), or the names compared
#define FSOPS_RING 64           // records kept in RAM (about 11 KB); drained every pass

typedef struct {
    uint32_t seq;               // 1, 2, ...: a gap in what is read means records overwritten
    uint8_t kind, why, stat, res;   // fsops_kind_t, fsops_why_t, the object's stat, FRESULT
    uint64_t us;                // fsops_port_now_us()
    uint32_t dir;               // the directory's start cluster (a CHAIN: the object's)
    uint32_t ofs, last;         // the set's first and last entry, as byte offsets in dir
    uint32_t clst;              // the object's first cluster (a CHAIN: the first freed)
    uint32_t pclst;             // a CHAIN's previous cluster (0: the whole chain); an FTRUNC's
                                // new size
    uint32_t size;              // the object's size (low 32 bits)
    char ctx[FSOPS_CTX];
    char text[FSOPS_TEXT];
} fsops_rec_t;

typedef struct {
    uint32_t unlinks, renames, truncs;  // lookups for a removal
    uint32_t removes, chains, ftruncs;  // passed their checks (else: mismatches, refused)
    uint32_t chains_alone;      // freed with no removal in the call (f_truncate(), f_mkdir())
    uint32_t mismatches, refused;
    uint32_t seq;               // the last record's
    bool latched;
} fsops_stats_t;

// ---- Called from ff.c's hooks ----
void fsops_ff_intend(int op, const DIR *dp, const TCHAR *path, const TCHAR *path2);
FRESULT fsops_ff_remove(DIR *dp, DWORD last);
FRESULT fsops_ff_chain(const FFOBJID *obj, DWORD clst, DWORD pclst);
FRESULT fsops_ff_ftrunc(FIL *fp);
FRESULT fsops_ff_leave(FRESULT res);

// ---- For SOS and the tests ----
// Who is calling FatFs: the owner (a poller's name, set by the main loop; clears the line) and
// the line (a command line, set by the shell). Copied into each record (cut to 15 and 23
// bytes), never pointed to.
void fsops_owner(const char *owner);
void fsops_line(const char *line);
fsops_stats_t fsops_ff_stats(void);
// Record seq if the ring still holds it, else NULL.
const fsops_rec_t *fsops_ff_rec(uint32_t seq);
bool fsops_latched(void);
const char *fsops_kind_name(int kind);
const char *fsops_why_name(int why);
// Forget everything, the latch included (host tests only).
void fsops_ff_reset(void);

// ---- Provided by the user of this file (files/fsops.c; tests/dirtable_mismatch.c) ----
uint64_t fsops_port_now_us(void);
// A MISMATCH was recorded (rec), the latch is set.
void fsops_port_mismatch(const fsops_rec_t *rec);

#endif
