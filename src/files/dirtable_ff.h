// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The directory tables' side of FatFs (#1008, docs/design/dir-table.md §4): what the hooks of
// src/files/patches/fatfs-dir-table.patch call, and the few ff.c internals the patch exports for
// it (ffx_*). ff.c includes this when SOS_HAVE_DIRTABLE is set; dirtable_ff.c implements it with
// files/dirtable.h, so the logic is compiled (and warned about) as SOS's code, not the library's.
//
// exFAT only, never the root directory. Every answer from a table is one the scan would give
// (§5); with SOS_DIRTABLE_VERIFY each is checked against a scan before it is used (§9.4).

#ifndef SOS_DIRTABLE_FF_H
#define SOS_DIRTABLE_FF_H

#include "ff.h"
#include "files/dirtable.h"

// ---- Exported from ff.c by the patch (thin wrappers around its static functions) ----
FRESULT ffx_dir_sdi(DIR *dp, DWORD ofs);
FRESULT ffx_dir_next(DIR *dp, int stretch);
FRESULT ffx_dir_read_file(DIR *dp);          // DIR_READ_FILE()
FRESULT ffx_move_window(FATFS *fs, LBA_t sect);
WORD ffx_xname_sum(const WCHAR *name);
DWORD ffx_get_fat(FFOBJID *obj, DWORD clst);

// ---- Called from ff.c's hooks ----
// Hook 9 (§4.7). dir_sdi(), before it follows the chain from *clst (the start cluster) for *ofs
// bytes of csz-byte clusters: moves both to the nearest cluster the table's map knows, after
// checking it (and, with SOS_DIRTABLE_VERIFY, comparing it with a walk); else leaves them.
void dirtable_ff_seek(DIR *dp, DWORD *clst, DWORD *ofs, DWORD csz);
// dir_next() entered the cluster holding byte ofs of the directory: a build's scan feeds the map.
void dirtable_ff_cluster(const DIR *dp, DWORD ofs);
// dir_next() stretched the directory by clst, which holds byte ofs (after dir_clear()).
void dirtable_ff_grew(const DIR *dp, DWORD ofs, DWORD clst);
// Hook 1, dir_find()'s exFAT branch after the name's hash. True: answered by the table (*res is
// the answer, dp as the scan would leave it); false: scan (a build may start, fed by the hooks
// below).
int dirtable_ff_find(DIR *dp, WORD hash, FRESULT *res);
// Hook 1, after each set the scan's DIR_READ_FILE() returned.
void dirtable_ff_scan_set(DIR *dp);
// Hook 1, when the scan ends: res is its answer. A miss ends the build; a hit may carry it on to
// the end of the directory on a copy of dp (§4.6), then leaves dp exactly as the hit left it.
FRESULT dirtable_ff_scan_end(DIR *dp, FRESULT res, WORD hash);
// Hook 2, in dir_read() at each entry's type byte b.
void dirtable_ff_entry(const DIR *dp, BYTE b);
// Hook 3, dir_alloc(): the byte offset to start at (0: from the start, as unpatched).
DWORD dirtable_ff_alloc_start(DIR *dp, UINT n_ent);
// Hook 3, each entry dir_alloc() reads after starting at a hint: false if the table disagreed
// (it is dropped, or the directory marked off-spec): dir_alloc() starts again from entry 0.
int dirtable_ff_alloc_check(const DIR *dp, int is_free);
// Hook 4, dir_register() after create_xdir(): the new set of n_ent entries at dp->blk_ofs.
void dirtable_ff_register(const DIR *dp, UINT n_ent);
// Hook 5, dir_remove() after clearing the set from blk_ofs to last (a byte offset).
void dirtable_ff_remove(const DIR *dp, DWORD blk_ofs, DWORD last);
// Hook 6: a directory starting at sclust was deleted, or the cluster given to a new one.
void dirtable_ff_forget(const FATFS *fs, DWORD sclust);
// Hook 7: a mount, an unmount, a format.
void dirtable_ff_reset(void);
// Hook 8 (LEAVE_FF): ends the call, returns res.
FRESULT dirtable_ff_leave(FRESULT res);
// The functions that change the volume's metadata: put_fat(), change_bitmap(), dir_clear(),
// store_xdir().
void dirtable_ff_wrote(void);

// ---- For SOS and the tests ----
// Which group of hook 8 (§5.4) a result falls in.
dt_leave_t dirtable_ff_group(FRESULT res);
// Tables on or off for one physical drive (all on by default once the module has its env). A
// change drops every table (a table kept while off would miss the changes meanwhile).
void dirtable_ff_enable(BYTE pdrv, int on);
// The self-check on or off at run time, in a build with SOS_DIRTABLE_VERIFY (on by default): off
// for measuring sector counts (tests/maildir_bench.c).
void dirtable_ff_verify(int on);
// A table's answer differed from the scan's (SOS_DIRTABLE_VERIFY). Provided by the user of
// FatFs: the host tests fail, the firmware logs it (phase 4). The scan's answer is used and every
// table dropped.
void dirtable_ff_mismatch(const char *what, const WCHAR *name);

typedef struct {
    uint32_t lookups, absent, hits, stale, collisions, hints, verified;
    uint32_t seeks;                     // dir_sdi() jumps by a cluster map (hook 9)
} dirtable_ff_stats_t;
dirtable_ff_stats_t dirtable_ff_stats(void);

#endif
