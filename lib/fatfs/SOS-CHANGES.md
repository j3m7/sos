# lib/fatfs: SOS's copy of FatFs

FatFs R0.15 w/patch1, as the SD card library carries it, at the commit `UPSTREAM` names: only the
files SOS builds or includes (docs/design/sd-vendor.md §2). Paths below this directory are
upstream's below its `src/ff15/`, except `source/ffconf.h`, which is upstream's
`src/include/ffconf.h`. Licence: `LICENSE.txt` (FatFs's own, BSD-1-Clause style).

FatFs goes in ext4's phase 4 (docs/design/ext4.md §6), with this directory. Until then it is held
here, not kept current.

The files' lines end in CR LF, as upstream's do; `.gitattributes` keeps git from changing them.

To update from upstream, see docs/design/sd-vendor.md §4. After any change to `ff.c`, run
`tests/test_dirtable_diff.c`, which compares FatFs with and without the directory tables.

## Changes

Each change is marked in the code with `SOS` and this file's name, or the issue it's for.

### `source/ffconf.h`: `FF_USE_CHMOD 1`

So `f_utime()` exists and `tar xf` can give files the archive's dates
(docs/design/archives.md §6.5). `f_utime()` and `FILINFO`'s layout depend on it, so SOS and
FatFs must see this one file: `ff.h` includes `"ffconf.h"` from beside itself.

### `source/ff.c`: the mount checks of FatFs R0.16 patch 2

The two mount checks of FatFs R0.16 patch 2 (elm-chan.org/fsw/ff/patches.html, July 10, 2026),
carried over to R0.15. Remove when FatFs here is R0.16 patch 2 or later.

- FAT12/16/32: a FAT of 0x200000 sectors or more (larger than the most clusters FAT32 allows
  need) is refused, before the FAT area's size (sectors per FAT times the number of FATs) is
  worked out in 32 bits.
- exFAT: fewer than 256 clusters (`MIN_EXFAT`) is refused, as more than `MAX_EXFAT` already was.

Patch 2's third change, to the exFAT label read in `f_getlabel()`, isn't carried: SOS builds
with `FF_USE_LABEL 0`. `src/files/fsck.c` and `fsck_exfat.c` refuse the same volumes, as
`mount_volume()` does.

### `source/ff.c`: an exFAT directory stretched by two or more clusters at once (#1083)

The bug, in FatFs R0.15 and still in R0.16 with its patches 1 and 2: `dir_alloc()` stretches a
directory through `dir_next(dp, 1)`, once per new cluster, and `dir_next()` marks each stretch
by setting bit 2 (4) of `obj.stat`. `dir_register()` then adds ONE cluster to the directory's
size. An entry set takes up to 19 entries (608 bytes), so with 512 B clusters (16 entries) a
name of 211 or more characters can need two new clusters. Two failures follow:

- A fragmented directory: its size grows by one cluster, not two. The set's last entries lie
  past it, so `sd check` reports the set as cut and its file's clusters as lost. FatFs itself
  still finds them (it follows the chain to its end); other systems trust the size.
- A contiguous directory (no FAT chain, `obj.stat` 2), or the root: entering the second new
  cluster calls `get_fat()` with `obj.stat` 6 (or 4), which it doesn't take as contiguous, and
  with a size that doesn't cover the first new cluster. It answers "internal error": the create
  fails with `FR_INT_ERR`, and the first new cluster is left allocated and lost.

With 1 KB or larger clusters one new cluster always holds a set, so only 512 B-cluster volumes
see either.

The fix, in `dir_next()` alone: on entering a cluster after a stretch, count the stretched
cluster in `obj.objsize` and clear the bit, so `get_fat()` reads the chain as it now is. The bit
is set again by the next stretch, so when `dir_alloc()` returns, the bit is set exactly when the
walk stretched the directory, and only its last stretch isn't counted yet: `dir_register()`'s
"one cluster" is then right.

Remove when a FatFs release fixes this; the report upstream waits on the user's check.

### `source/ff.c`: the directory tables' hooks (#1008, docs/design/dir-table.md §4)

Every change is inside `#if SOS_HAVE_DIRTABLE` (`SOS_DT()` is empty without it), so a build
without the option behaves as FatFs without the hooks. Three hooks sit in an `if`, which is left
as an empty `if (...) ;` (its condition reads only locals): the compiler may lay out
`dir_remove()`, `f_unlink()` and `f_mkdir()` a little differently. `#if`, not `#ifdef`: the
firmware defines every `SOS_HAVE_<feature>` to 0 or 1 (cmake/features.cmake), and `ff.c` is
compiled with the firmware's definitions. The logic is SOS's own, in `src/fs/fat/dirtable_ff.c`;
the hooks only call it, at the points of the design's table. `ff.c` includes its header by path,
`"fs/fat/dirtable_ff.h"` (line 26; `src/files/` until #1198), and the removal trace's below as
`"fs/fat/fsops_ff.h"` (line 32):

- hook 1, `dir_find()`'s exFAT branch: the table answers, or the scan feeds a build and ends it;
- hook 2, `dir_read()`: a build notes each entry's type;
- hook 3, `dir_alloc()`: start at the table's hint, compare each entry read, start again from
  entry 0 if the table disagrees;
- hook 4, `dir_register()`: the new set; hook 5, `dir_remove()`: the removed set;
- hook 6, `f_unlink()` and `f_mkdir()`: a directory's cluster freed or reused;
- hook 7, `mount_volume()`, `f_mount()`, `f_mkfs()`: every table and mark dropped;
- hook 8, `LEAVE_FF`: the end of every call, and "this call wrote" from `put_fat()`,
  `change_bitmap()`, `dir_clear()` and `store_xdir()`;
- hook 9, `dir_sdi()`: jump to a cluster by the table's cluster map (§4.7); `dir_next()`: a
  build's scan enters a cluster, or a stretch adds one;

and exports six of `ff.c`'s static functions to `dirtable_ff.c` (`ffx_*`). The host tests'
`fatfs_host_plain` builds this file with the hooks off, as FatFs before the tables, for
`test_dirtable_diff`.

### `source/ff.c`: the removal trace's hooks (`SOS_FSOPS_LOG`, test builds only)

Every change is inside `#if SOS_HAVE_FSOPS` (`SOS_FO()` is empty and `SOS_FO_LEAVE(res)` is
`(res)` without it), so a build without the option behaves as FatFs without the hooks. Two hooks
(R3 in `f_unlink()` and `f_rename()`) sit in an `if`, left as an empty `if (...) ;`. The logic is in `src/fs/fat/fsops_ff.c`, which says what each hook records and checks:

- R3, `f_unlink()` and `f_rename()`: after the lookup, the set as read and the path(s);
- R4, `f_open()` with `FA_CREATE_ALWAYS` on an existing file that has a cluster chain: the same,
  before the truncate (a new file has no chain: not recorded);
- R1, `dir_remove()`: before it clears anything, the set on the card at `blk_ofs` must be the
  one looked up, or it returns `FR_INT_ERR` having written nothing;
- R2, `remove_chain()`: the chain freed must be the looked-up object's, once; `f_truncate()`:
  the file's entry on the card must name the chain it frees;
- `LEAVE_FF`: the call's intent ends;

and builds the directory tables' `ffx_*` wrappers for it too, plus `ffx_load_obj_xdir()`.

### `source/ff.c`: `ffx_dir_seek()`, a directory seek (#1036)

One public call, declared in `src/fs/fat/ffx.h`:

    FRESULT ffx_dir_seek(DIR *dp, DWORD ofs);

It moves an open directory to the entry at byte offset `ofs` (a multiple of 32, else
`FR_INVALID_PARAMETER`), so the next `f_readdir()` reads from there. It is `validate()`, then
`dir_sdi()`, then `LEAVE_FF`, as `f_readdir(dp, NULL)` (the rewind) is with offset 0. An offset
at or past the directory's last cluster is `FR_INT_ERR`; the `DIR` must then be rewound before it
is read again.

Why: FatFs has no seek for directories. `f_readdir()` only goes forward an entry set at a time,
so reaching an offset through it reads every directory sector before it. That is what a Lua
listing that opens its directory again did to find its place (`src/lua/lua_held.c`),
O(position) per reopen. `dir_sdi()` reaches the offset by the cluster chain instead: the
directory table's cluster map when one is kept (hook 9 above), else a FAT read per ~128
clusters, or none at all for a contiguous directory. Never the directory's own sectors.

Not inside `#if SOS_HAVE_DIRTABLE`: Lua listings are there whether the directory tables are built
or not (`-DSOS_FEATURE_DIRTABLE=OFF`). The call needs nothing of theirs, and is faster with a
table only because `dir_sdi()` is.

### `source/ff.c`: an emptying open on exFAT keeps its entry's sector

`f_open()` with `FA_CREATE_ALWAYS` of an existing exFAT file frees its chain with
`remove_chain()`, which moves the window to the allocation bitmap, and `fp->dir_sect` was then
taken from the window: the bitmap's sector, not the entry's. FatFs's own lock keys by the
directory and the entry's offset and was right, but SOS keys its open-file table and the log
readers by `fp->dir_sect` and `fp->dir_ptr` (`logreaders_entry_of()`): two emptied files could
share a key (a false `FS_BUSY`), and an emptied file wasn't under its own key. Found by the
differential test (#1268). The exFAT branch now saves the sector and moves the window back after
`remove_chain()`, as the FAT branch does.
