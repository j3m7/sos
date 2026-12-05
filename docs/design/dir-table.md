# Directory table: design note for an in-RAM index of large exFAT directories

Status (2026-12-05): design only, nothing built. Issue #1008 (#357 option 2). It assumes the
read-ahead change #1007 (#357 option 1) lands first; §7 and §8 give figures with and without it.
The questions in §12 are for the reviewer and the user.

Goal: in a large directory, a lookup, create, rename or delete reads a few sectors instead of
scanning the whole directory. A table in RAM, one per large directory, holds a hash of every
name and the entry's position. FatFs asks the table first. A name the table doesn't have is
absent without reading the card. A name it has sends FatFs straight to the entry, where FatFs
reads it and compares the name as it does today. Nothing is stored on the card, and the card's
format doesn't change.

Terms used below:
- **Entry:** one 32-byte exFAT directory entry. **Entry set:** a file's or directory's entries: a
  file entry (type 0x85), a stream entry (0xC0) and one name entry (0xC1) per 15 characters. A
  37-character name takes 5 entries.
- **Position:** an entry's index in its directory (its byte offset / 32). FatFs's `dp->blk_ofs`
  is the byte offset of a set's file entry; `dp->dptr` is the entry it is at.
- **Scan:** FatFs reading a directory from entry 0, one 512-byte sector (16 entries) per card
  read, through the one-sector window (`move_window()`). **S:** the sectors a full scan reads.
  On dev-1 the 2,000-file test directory has S = 638.
- **NameHash:** the 16-bit name hash exFAT stores in each stream entry (`XDIR_NameHash`).
- Line numbers are in FatFs as SOS builds it: the library's ff.c with
  `src/files/patches/fatfs-mount-checks.patch` applied (`build/fatfs_patched/ff.c`).

## 1. What exists today

| Piece | Where | What it means for the table |
|---|---|---|
| `dir_find()` scans from entry 0 with `dir_read()`, loading every entry set (`load_xdir()`, checksum checked) and comparing the full name only when NameHash matches | ff.c:2385; hash at :2402, loop at :2404, match at :2413 | Every lookup costs up to S. A miss always costs S: the scan runs to the end-of-directory entry (type 0x00, never used). |
| `dir_alloc()` also starts at entry 0 (`dir_sdi(dp, 0)`) and takes the first run of n free entries (in-use bit 7 clear: deleted or never used), stretching the directory by a cluster at its end | ff.c:1807, :1817; stretch in `dir_next()` :1777 | A create pays a second scan unless a free run comes early (§8.1). |
| `dir_register()` (exFAT): `dir_alloc()`, then `create_xdir()` builds the new set in `fs->dirbuf`; the caller writes it with `store_xdir()` | ff.c:2466, :2483, :2507 | The point where a new name and its position are both known. |
| `dir_remove()` clears bit 7 of each entry of the set; entries are never moved or compacted | ff.c:2572, :2587 | Deleted entries stay and are scanned past (#357 §3); positions never change. |
| `f_rename()`: look up the old name, look up the new name (must be absent), `dir_register()` the new set, `store_xdir()`, then `dir_remove()` the old set | ff.c:5142; :5175, :5180, :5189, :5227 | Two lookups and an allocation in one call; register before remove. |
| `f_unlink()` (:4964), `f_mkdir()` (:5058), `f_open()` with a create flag (:3719), `f_stat()`, `f_opendir()`, `f_chdir()` | ff.c | All reach `dir_find()` through `follow_path()` (:3052), once per path component. |
| `fs->id`: a mount ID, `++Fsid` at every successful `mount_volume()` | ff.c:3592 (`static WORD Fsid`, :466) | Changes at every mount, including FatFs's own remount when the drive reports `STA_NOINIT` (after `sd speed`, for one). |
| `FF_FS_LOCK 16`: open files are keyed by (directory start cluster, `dptr`); open files can't be renamed or deleted (`chk_share(dp, 2)`) | ff.c:946; library `ffconf.h` | The table's hit path must leave `dptr` exactly where the scan would (§4.2). |
| Configuration: exFAT, `FF_USE_LFN 3` (name buffers on the heap), `FF_MAX_LFN 255`, `FF_FS_RPATH 2`, `FF_FS_REENTRANT 0`, `FF_FS_TINY 0` | `config/fatfs/ffconf.h` over the library's | One volume; FatFs runs on core 0 only (core 1's Lua asks core 0, `lua_host.c`). No locking needed. |
| SOS's paths that remount or rewrite the card: `drop_card()`, `forget_card()`, `format_answered()` (`f_mkfs`), `check_begin()`/`check_finish()` (`sd check`, `sd check fix`) | `src/files/sdcard.c` | Every one calls `f_unmount()` first. `sd check fix` writes the card through the layer, outside FatFs, but only while unmounted ([sd-check.md](sd-check.md) §2). |
| Host FatFs: `fatfs_host` compiles the same patched ff.c over a RAM disk (`tests/fsck_disk.c`: read hook, read and write fault counters) | `tests/CMakeLists.txt:1104` | The prototype and tests run there first (§9). |
| `tests/maildir_bench.c` (#342, closed; commit 75802742): sector counts per Maildir operation up to 5,000 files | `git show 75802742:tests/maildir_bench.c` | Revived as the prototype's yardstick (§9.2). |

The patch mechanism (`cmake/patch_copy.cmake`) already applies a list of patches in order, so
the table's FatFs changes are a second patch file next to the mount checks.

## 2. Goals and non-goals

Goals:
- Lookups, creates, renames and deletes in a directory of 500-5,000 files read a few sectors,
  not S or 2S.
- **The same answers as unpatched FatFs**, always: the same results, the same entries chosen,
  the same bytes on the card (§5, §9.3). The table changes how many sectors are read, nothing
  else.
- Bounded RAM, given back on unmount, and a plain scan whenever the table is missing, full,
  evicted or in doubt.

Non-goals:
- Listing (`f_readdir()`): it reads every entry anyway. `ls` stays O(N).
- The root directory: SOS's root holds a handful of entries, and it is the one directory with
  system entries (allocation bitmap, up-case table).
- Persisting anything on the card (§10).
- Making the watchdog ceiling go away: building a table is still one scan inside one FatFs
  call (§7).

## 3. The table

### 3.1 Per-directory layout

A table describes one directory and holds:

| Field | Size | What |
|---|---|---|
| key | 6 B | `fs->id` (16 bits) and the directory's start cluster (`dp->obj.sclust`, 32 bits) |
| records | 5 B per entry set | sorted by (hash, position): a 16-bit **name key** (§6) and a 24-bit position |
| used-entry bitmap | 1 bit per entry, up to `end` | which entries have bit 7 set (in use), for allocation |
| `end` | 4 B | position of the first type-0x00 entry (end of directory); everything from there on is free |
| bookkeeping | ~20 B | record count and capacity, bitmap length, last-use stamp, flags |

- **Why 24 bits of position:** exFAT directories are at most 256 MB (`MAX_DIR_EX`), 2^23
  entries. 3 bytes cover that; a 4-byte position would make records 6 B, 20 % more.
- **Why sorted records:** a lookup is a binary search on the name key (13 steps at 5,000); an
  insert or delete moves at most the whole array (25 KB at 5,000 files: tens of microseconds on
  the RP2350, against ~0.8 ms for one sector read). Equal keys are ordered by position, so
  candidates are tried in directory order (§5.1).
- **Why a bitmap and not a list of holes:** it is exact and needs no merging of neighbouring
  holes. At 5 entries per file it costs 0.63 B per file, an eighth of the records.

### 3.2 Sizes

37-character names (5 entries each), records 5 B, bitmap 1 bit per entry, ~40 B of header;
allocator overhead and growth room (§3.4) not counted:

| files | entries | records | bitmap | total |
|---|---|---|---|---|
| 500 | 2,500 | 2,500 B | 313 B | **2.8 KB** |
| 2,000 | 10,000 | 10,000 B | 1,250 B | **11.3 KB** |
| 5,000 | 25,000 | 25,000 B | 3,125 B | **28.2 KB** |
| 20,000 | 100,000 | 100,000 B | 12,500 B | **112.5 KB** (over budget: no table) |

Mail names (`<uid>.<uidvalidity>.sos;2,<flags>`, `src/mail/maildir.c`, about 25 characters)
take 4 entries: the records are the same, the bitmap a fifth smaller.

### 3.3 Which directories, how many, and the budget

- **A table is kept when a full scan of a non-root directory read at least 32 sectors**
  (`DT_MIN_SECTORS`; ~100 files of 37 characters; a scan of ~27 ms today). The directory's
  recorded size (`objsize`) can't decide it: SOS's `sd format` lets FatFs pick the cluster size,
  which is 128 KB on cards of 32 GB and more (ff.c:6041), so there every directory is at least
  128 KB. The decision is made at the end of the scan, from what it read (§4.6).
- **At most 4 tables** (`DT_MAX`) and **32 KB in all** (`DT_BUDGET`), from `HEAP_FILES` through
  `heap_alloc_reserved()`, so a table never takes the 64 KB a TLS handshake needs
  (`HEAP_RESERVE`). 32 KB holds one 5,000-file directory, or two at mail's 2,000 maximum (P1 in
  [email-sync.md](email-sync.md) §8) with room to spare. Larger directories get no table and
  behave as today.
- **Eviction:** least recently used, whole tables. A new table evicts the oldest until it fits;
  if it can't fit alone, it isn't kept.
- **Idle release:** a table unused for 10 minutes is freed, from `sdcard_poll()` (main loop,
  outside any FatFs call). §12, question 3.
- `mem` shows the tables under the files tag (§12, question 1 asks whether they deserve a tag
  of their own).

### 3.4 Memory running out

Every allocation may fail, and every failure means "no table", never a wrong answer:
- **During a build** (§4.6) the records array grows by half again each time it fills. If it
  can't grow, or the budget can't make room, the build is abandoned; the scan that carried it
  goes on and answers as today.
- **After a build** the arrays are trimmed to the count plus 1/8 for growth.
- **An insert that needs more room and can't get it drops the table.** So does a bitmap that
  can't grow. The next scan of that directory may build it again.

Dropping a table is always safe: every operation falls back to today's scan.

## 4. Hooks in ff.c

The data structure lives in SOS's own module, `src/files/dirtable.c` (pure C, no FatFs types beyond
integers, host tested on its own). The FatFs patch, `src/files/patches/fatfs-dir-table.patch`, adds
calls at the points below, each inside `#if SOS_HAVE_DIRTABLE`. The candidate loop that reads
entries (§4.2) has to be in ff.c, because it uses ff.c's static functions (`dir_sdi()`,
`dir_read()`); the module only hands out positions. Estimated size: ~70 changed lines in ff.c.

| # | Where | Hook |
|---|---|---|
| 1 | `dir_find()` exFAT branch, after `hash` (:2402) | Lookup (§4.2); build during the scan (§4.6) |
| 2 | `dir_read()`, its loop over entries (:2321, where it reads the entry type) | During a build only: note in-use entries that aren't file entries (§4.6) |
| 3 | `dir_alloc()`, `dir_sdi(dp, 0)` (:1817) and its loop | Start at the table's hint; tell the table what each entry read was (§4.3) |
| 4 | `dir_register()` exFAT branch, after `create_xdir()` (:2507) | Insert the new set (§4.4) |
| 5 | `dir_remove()` loop (:2587) | Remove the set (§4.5) |
| 6 | `f_unlink()` after `dir_remove()` of a directory (:5034); `f_mkdir()` after `create_chain()` (:5081) | Drop any table keyed by that start cluster (§5.3) |
| 7 | `mount_volume()` where it invalidates (:3428); `f_mount()` (:3684, :3702); `f_mkfs()` (:5911) | Drop all tables |
| 8 | `LEAVE_FF` (:245) | A call ending in an error that may follow a write drops all tables (§5.4) |

### 4.1 Which table

`dp->obj.sclust` is the directory's start cluster (0 for the root, which never gets a table).
A table is used only if its key matches (`fs->id`, `sclust`). FatFs makes relative paths start
at `fs->cdir`, a start cluster too, so a directory reached by any spelling of its path finds
the same table. Renaming or moving a directory keeps its start cluster, so its table stays
valid.

### 4.2 Lookup (`dir_find()`)

With a table for the directory, before the scan:
1. Compute the name key of `fs->lfnbuf` (§6).
2. **No record with that key: the name is absent.** Set `dp->sect = 0` (as `dir_read()` does at
   the end of a scan) and return `FR_NO_FILE`. No card read.
3. **Records with that key: try each, in position order.** `dir_sdi(dp, pos * 32)`, then
   `DIR_READ_FILE(dp)`, exactly as the scan reads a set, so `blk_ofs`, `dptr`, `dirbuf` and the
   window end up as the scan would leave them (that matters for `FF_FS_LOCK`'s key and for the
   callers that use `dirbuf`). Then the scan's own test: NameHash equal to `xname_sum()` of the
   name, and the name equal up to case. A match returns `FR_OK`.
4. **A candidate that isn't what the table says** is a stale table: `dir_read()` found its file
   entry somewhere other than `pos`, or found none (`FR_NO_FILE`), or reported an error, or the
   set's name doesn't have the record's key (computed from `dirbuf`). Drop the table and run the
   original scan from entry 0, which answers (and may rebuild, §4.6).
5. **Every candidate a different name with the same key** (a genuine key collision): absent,
   `FR_NO_FILE`.

A hit reads the 1-2 sectors of the set (a 5-entry set crosses a sector boundary for 4 of the
16 starting slots, so 1.25 sectors on average). Directories FatFs made contiguous
(`GenFlags` NoFatChain, as `f_mkdir()` makes them) need no FAT read to find the sector; a
fragmented one makes `dir_sdi()` follow the cluster chain, about one FAT sector more.

### 4.3 Allocation (`dir_alloc()`)

The table gives a hint: the position of the first run of n free entries in the bitmap, where
everything at or after `end` counts as free. With an exact bitmap that is the very run
`dir_alloc()` would find from entry 0, so the card gets the same bytes as without the table.
`dir_alloc()` starts there instead of 0 and still checks every entry it reads, as now:
- If the run is free, it is taken: 1-2 sector reads, the same sectors `store_xdir()` writes
  next.
- If an entry in it is in use (a stale bitmap), `dir_alloc()` carries on from there as it does
  today, and each entry it reads updates the bitmap (hook 3).
- A hint at or past the directory's allocated size would make `dir_sdi()` fail (it follows the
  chain and returns `FR_INT_ERR` past its end). The hint is clamped below that, and if
  `dir_sdi()` fails anyway, `dir_alloc()` starts at 0.

**Growth:** when `dir_alloc()` runs off the end, `dir_next()` adds a cluster, zeroes it
(`dir_clear()`) and `dir_register()` updates the directory's size. Nothing to do in the table:
entries past `end` were already free in it, and the insert (§4.4) moves `end` past the new set.
The bitmap grows by 128 B (1,024 entries) at a time; if it can't, the table is dropped.

### 4.4 Register (`dir_register()`)

After `create_xdir()`: the new set's position (`dp->blk_ofs`), its length (`n_ent`) and its name
(`fs->lfnbuf`, the name just looked up) are known. Insert the record, set the bitmap bits, move
`end` past the set if it reaches beyond. The set isn't on the card yet: the caller writes it with
`store_xdir()` (`f_open()`, `f_mkdir()`, `f_rename()`). If that write fails, the call returns an
error and hook 8 drops the table (§5.4). If the table outlived it anyway, the record would be
a false "present": the hit path would find no such set and drop the table (§4.2, step 4).

### 4.5 Remove (`dir_remove()`)

`dir_remove()` walks the set from `blk_ofs` to `dptr`, clearing bit 7 of each entry. The hook
clears the same bitmap bits and removes the record **by position** (`blk_ofs`), looking it up by a
linear search over the positions (5,000 records: about 25 KB read from RAM, well under 0.1 ms).
By position, not by name, because in `f_rename()` `fs->dirbuf` already holds the new set when
the old one is removed, and because a rename that only changes case gives both names the same
key. If no record has that position, the table didn't match the card: drop it.

### 4.6 Building a table

A table is built from a full scan FatFs makes anyway:
- **A miss** (`dir_find()` reaching the end) in a directory without a table. Before the scan,
  the hook allocates a small records array (64 records, plus a bitmap) and the scan feeds it: each
  set `DIR_READ_FILE()` returns gives a record (name key from `dirbuf`, `blk_ofs`) and its bits
  (`XDIR_NumSec` + 1 entries); hook 2 marks in-use entries that aren't file entries (a stray
  secondary entry left by an interrupted delete, for instance), which `dir_alloc()` treats as
  in use. When the scan ends at a type-0x00 entry or at the end of the chain, `end` is set and the
  table is kept if the scan read at least `DT_MIN_SECTORS`; otherwise it is freed.
- **A hit** in a directory without a table that has already read `DT_MIN_SECTORS`: the hook
  finishes the scan to the end on a copy of the `DIR`, then puts `dp` back on the match with
  `dir_sdi(dp, blk_ofs)` and `DIR_READ_FILE(dp)` (1-2 sectors), so the caller sees exactly the
  state of a plain hit. The cost is the rest of the scan, once. Without this, a workload made only
  of hits never builds a table: `rm -r` deletes in directory order, so each `f_unlink()` finds its
  file before the end. §12, question 2.
- **Anything else ends the build without a table:** a disk error, `FR_INT_ERR` from a damaged
  set (the scan returns it as today), no memory, or the budget. The scan's answer is unchanged in
  every case.

Not built from `f_readdir()`: a listing spreads over many calls, with other calls in between.
Possible later (§12, question 9).

## 5. Correctness

Two kinds of answers come from the table:

| Answer | If the table is stale | Why |
|---|---|---|
| "The name is at position p" | **safe** | FatFs reads the set at p and makes the scan's own test (§4.2). A wrong position is noticed, the table dropped, and the scan answers. |
| "Allocate from position p" | **safe** | `dir_alloc()` reads every entry it takes and skips used ones (§4.3). The worst case is a later free run than the first, or a scan. |
| "The name is absent" | **dangerous** | Nothing checks it. A false "absent" before a create or a rename makes a second entry with a name already in the directory. |

So correctness rests on one invariant:

> **Completeness:** while a table is in use, every in-use entry set in its directory on the card
> has a record with its position and the key of its name.

Extra records are harmless (they are checked). A missing record is the bug. The rest of this
section lists every way the directory can change, and how each keeps completeness or drops the
table.

### 5.1 Same answers as the scan

The scan returns the first set (in position order) whose NameHash equals `xname_sum()` of the
name and whose name equals it up to case. Any such set has the same name key as the name looked
up (§6: the key is a function of the up-cased name), so under completeness it is among the
candidates, and the candidates are tried in position order with the same test. So the table
returns the same set, or "absent" exactly when the scan would. The one difference is in §5.5.

### 5.2 Changes through FatFs

| Change | Covered by |
|---|---|
| create (`f_open()` with `FA_CREATE_*`, `f_mkdir()`) | §4.4 insert |
| delete (`f_unlink()`) | §4.5 remove |
| rename within a directory | insert (new) then remove (old, by position) |
| rename across directories | insert into the new directory's table, remove from the old one's; each only if it has a table |
| rename of a directory | its own table keeps its key (start cluster unchanged) |
| directory grows by a cluster | §4.3: entries past `end` are free in the table already |
| `f_close()`, `f_sync()`, `f_utime()`, `f_chmod()`, `f_truncate()`, `f_expand()` | rewrite a set in place (`store_xdir()` at `c_ofs`): same position, same name; nothing to do |
| `f_rename()`'s window: the new set written, the old not yet removed | both are on the card, and both in the table, at each step; a failure in between ends the call with an error (§5.4) |

### 5.3 Directory identity

The key is (`fs->id`, start cluster). Within one mount a start cluster can be reused: a
directory deleted with `f_unlink()` (it must be empty) frees its cluster, and a later `f_mkdir()`
or file may take it. Hook 6 drops the table at both ends: when a directory is deleted, and when
`f_mkdir()` allocates a cluster (in case a table for that cluster survived some other way). A
stale table of an empty directory would in fact hold no records, so it couldn't answer a wrong
"absent", but nothing should rest on that. Across mounts, `fs->id` changes, and hook 7 drops all
tables anyway; the key check is the second guard (the 16-bit ID wraps after 65,536 mounts).

### 5.4 Changes outside the hooks

| Path | What happens to the card | Table |
|---|---|---|
| `sd unmount`, a card taken out (card detect, or `settle_lost()` after a card stops answering), `config reset` | `drop_card()`, `forget_card()`, `sdcard_owner_gone()`: `f_unmount()`, layer off (`crypt_off()`) | hook 7 (`f_mount()`): all dropped |
| Remount by FatFs itself (`STA_NOINIT` after `sd speed`, a reinitialized card) | `mount_volume()` re-reads the volume | hook 7 (:3428) and a new `fs->id` |
| `sd format` | `f_unmount()`, `f_mkfs()` | hook 7 (`f_mount()`, and :5911 in `f_mkfs()`) |
| `sd check`, `sd check fix`, the `sd-check` health check | runs only unmounted (`check_begin()` calls `f_unmount()`), writes through the layer outside FatFs, leaves the card unmounted (`check_finish()`) | dropped at the start; the next mount has a new ID |
| Other writes through the layer that aren't FatFs's | `repair_after_mount()` rewrites the encryption header (sector 0 of the raw card, below the volume). SOS has no USB mass storage and no other raw writer (searched `disk_write` and the layer's callers) | no directory changes |
| A FatFs call that fails halfway (`FR_DISK_ERR`, `FR_INT_ERR`, `FR_DENIED` after a stretch, a write the card refused, `sd fault` in test builds) | possibly a partial set, a set in the window not yet written, a cluster chained but not zeroed | hook 8, below |
| A write failure that surfaces in a later call | `sync_window()` writes a dirty window at the next `move_window()`, possibly inside an `f_stat()` | hook 8 runs on every API function, so it catches this too |
| `FF_FS_LOCK` | refuses to rename or delete an open file; changes no entries | lookups leave `dptr` as the scan does (§4.2), so lock keys match; `clear_share()` and hook 7 both run in `f_mount()` |
| Power loss, `sd fault reboot`, a watchdog reset | the card may hold a half-finished operation (e.g. both names after `f_rename()`'s window, #357 §3) | the tables were in RAM and are gone; the first scan after the mount builds from the card as it is, and answers as an unpatched FatFs would |
| A card swapped without FatFs noticing | not a case SOS handles today: a new card fails its first command (it needs initializing), which drops the mount; if it didn't, FatFs's own state (window, free-cluster hints, current directory) would already be wrong | `fs->id` unchanged, so the table would be stale like the rest |

**Hook 8.** `LEAVE_FF` ends every FatFs API function; with `FF_FS_REENTRANT 0` it is
`return res` (ff.c:245). The patch makes it `return dirtable_leave(res)`, which drops all tables
unless `res` is one of the answers FatFs gives before writing anything: `FR_OK`, `FR_NO_FILE`,
`FR_NO_PATH`, `FR_INVALID_NAME`, `FR_EXIST`, `FR_LOCKED`, `FR_TOO_MANY_OPEN_FILES`,
`FR_WRITE_PROTECTED`, `FR_INVALID_OBJECT`, `FR_INVALID_DRIVE`, `FR_NOT_ENABLED`,
`FR_NO_FILESYSTEM`, `FR_INVALID_PARAMETER`. `FR_EXIST` and `FR_NO_FILE` must not drop: `tar xf`
and `mail sync` meet them in normal work. `FR_DENIED` does drop, because `dir_alloc()` returns it
after it may have stretched the directory; its other causes (a read-only file, `rm` of a
non-empty directory, a full card) are rare. Errors are rare, and a rebuild costs one scan, so
dropping everything is the simple choice. Every API function that can write ends in `LEAVE_FF`
(`f_close()` writes through `f_sync()`); `f_mkfs()` has its own exit and hook 7.

As a defence in depth, SOS also calls `dirtable_drop_all()` from `crypt_off()` in `sdcard.c`, the
place #1007 drops its read-ahead cache: every SOS path in the table's first rows (unmount, card
loss, `config reset`, format, `sd check`) passes there. FatFs's own remount doesn't, and needs
hook 7.

### 5.5 The one difference: damaged sets

A scan stops at the first damaged set (`load_xdir()`: bad order or checksum, `FR_INT_ERR`), so
today every lookup that has to pass it fails. A table built before the damage happened jumps
over it and answers lookups of other names. The table can only be built from a scan that passed
every set without error, and damage can only appear later through a failed write (hook 8 drops
the table) or outside FatFs (only while unmounted, §5.4). So this needs a card changing under a
mounted FatFs. If it happens, the table's answers are the better ones; `sd check` remains the
remedy.

## 6. Hashes and case

`xname_sum()` (ff.c:2097) computes NameHash over the name **after** `ff_wtoupper()`, one UTF-16
unit at a time: `sum = ROR16(sum) + low byte`, then the same with the high byte. That is the
exFAT specification's NameHash, computed with FatFs's own up-case function rather than the
volume's up-case table. `dir_find()` compares the stored NameHash with it, then the name unit by
unit through `ff_wtoupper()`.

Consequences:
- **Case-only differences are the same name** for the hash and for the compare. `mv readme
  README` looks up `README`, finds `readme` itself, and FatFs treats it as the same entry
  (`f_rename()`: same directory and `dptr`). The table finds the same candidate; the new set is
  inserted and the old one removed by position (§4.5), so both steps work although the two names
  have the same key.
- **A set whose stored NameHash differs from FatFs's computation** (a name written by a driver
  whose up-case table folds a character differently) is invisible to `dir_find()` today. The
  hit path makes the same NameHash test, so it stays invisible: same behaviour.
- **NameHash is a poor key for typical names.** The issue proposed keying the table on it. A check
  of its spread on name patterns SOS will see (the function above run over generated names, Python,
  not committed) says otherwise:

  | names | count | distinct NameHash values | other names sharing a name's hash, on average | a uniform 16-bit hash |
  |---|---|---|---|---|
  | `file000123.txt` (one counter) | 2,000 | 380 | 5.0 | 0.03 |
  | same | 5,000 | 761 | 7.4 | 0.08 |
  | #342's bench names (`<t+i>.M<i>P0.U<i+1>.sos;2,`) | 2,000 | 452 | 4.6 | 0.03 |
  | SOS mail names (`<uid>.<uidvalidity>.sos;2,<flags>`, consecutive UIDs) | 2,000 | ~1,200 | 1.2 | 0.03 |
  | same | 5,000 | ~2,600 | 1.4-1.8 | 0.08 |

  Digits differ only in their low four bits, and the rotate-and-add mixes so little that names
  differing in a few digits land on few values. Every shared value costs a candidate read (1.25
  sectors), on hits and on misses: 6-8 sectors per lookup at 2,000 counter-named files instead of
  ~1.3.

**Decision: the table keys on its own 16-bit hash of the up-cased name** (FNV-1a over the
`ff_wtoupper()` UTF-16 units, folded to 16 bits). Completeness (§5) holds for any function of the
up-cased units, because the scan's match implies equal up-cased units. NameHash is still tested
on the hit path, as the scan tests it. The key costs CPU: about 37 `ff_wtoupper()` calls per
name, during the build (tens of ms at 5,000 files, against a 1.36 s scan) and once per lookup.
With a uniform key, the chance that a name not in the directory meets a record anyway is
1 − (1 − 1/65,536)^N: 0.8 % at 500 files, 3.0 % at 2,000, 7.3 % at 5,000, 26 % at 20,000. A
24-bit key would cut that about 256 times for 1 B more per record (§12, question 4).

## 7. The watchdog

The watchdog resets the chip if the main loop doesn't come round for 8 s (`SOS_WATCHDOG_MS`).
A FatFs call can't be split, and a shell command's FatFs calls run in one pass: `mv` makes
six lookups and an allocation in one pass (`is_dir()` of the target, `samepath_move()`'s three
`f_stat()`s, `f_rename()`'s two lookups, then `dir_alloc()`; `src/files/files.c`, `samepath.c`):
three misses, three hits on the source, and an allocation that may scan to the end.

Per-sector cost: 0.85 ms today, about 0.575 ms with #1007 (0.55-0.6). Directory sizes below are
in sectors, entries (16 per sector) and files of 37 characters (5 entries, as on dev-1: 638
sectors for 2,000 files, so 3.13 files per sector). "Limit" is where one pass reaches 8 s; a
comfortable size is about half.

| What one pass does | Today | With #1007 |
|---|---|---|
| shell `mv`, worst case: 7 scans (source near the end, no free run before the end) | 1,345 sectors, 21,500 entries, ~4,200 files | 1,990 sectors, 31,800 entries, ~6,200 files |
| shell `mv` as measured on dev-1 (2.2 s at 638 sectors: 3.45 ms per directory sector) | 2,320 sectors, 37,100 entries, ~7,300 files | ~3,430 sectors, 54,900 entries, ~10,700 files |
| `f_rename()` alone, worst case: 3 scans | 3,140 sectors, 50,200 entries, ~9,800 files | 4,640 sectors, 74,200 entries, ~14,500 files |
| **with a table: the build, one scan** (plus the key's CPU, assumed ≤ 5 %) | ~9,000 sectors, ~143,000 entries, ~28,000 files | ~13,200 sectors, ~212,000 entries, ~41,000 files |

#357 put the ceiling at ~24,000 entries, and #1007 at ~38,000 with read-ahead. The rows above
bracket those figures: where the ceiling is depends on the command and on where its file is.

- **With a table, the worst pass is the build:** one scan, once per mount or eviction. Every
  later pass is a few sectors per lookup.
- **But the budget comes first:** 32 KB holds a table for about 5,800 files (5.6 B each). A
  larger directory gets no table and keeps today's limits (the first two rows). So with the
  proposed budget the table moves the practical ceiling from ~4,000-7,000 files (depending on the
  command) to "anything under ~5,800 files is fast, and above that it's today's behaviour".
  Raising the ceiling further means a larger budget, not a different design.

## 8. Expected gains

Inputs (dev-1, #357's 2026-12-05 comment): a scanned sector 0.85 ms today, 0.575 ms with #1007;
a lone sector read 0.9 ms (0.78 ms through the layer, plus FatFs). S = 638 at 2,000 files; at
5,000 files S ≈ 638 × 2.5 = 1,595. Positions average S/2 for a random existing file.

### 8.1 Why a create on dev-1 cost one scan, not two

Today a create reads S in `dir_find()` (the miss) and then `dir_alloc()` reads from entry 0 to
the first n free entries. In a directory filled by plain creates, the first free entries are at
the end, so that is a second S: 2S, which is what #342's host counts show. dev-1 measured about
one S.

The difference is how the test directory was made. `tar xf` writes each file to `<name>.part`
and renames it into place (`src/files/tar.c` `end_file()`). The first `.part` takes entries 0-4;
its rename puts the name after it, at 5-9, and frees 0-4; the next `.part` takes the hole at 0-4
again, and so on. After extraction, entries 0-4 are a free run (a 37-character name plus `.part`
is 42 characters: still 5 entries). `echo x > new` needs 3 entries, `dir_alloc()` finds them in
the first sector, and the create costs S + 1. A host run confirms it (a scratch program on
`fatfs_host`'s ff.c and `tests/fsck_disk.c`'s read hook, 2,000 files of 36-character names, not
committed):

| directory made by | f_stat, missing name | create `new` | rename of the first file | f_unlink, middle file |
|---|---|---|---|---|
| `.part` then rename (as `tar xf`) | 636 sectors | **637** | 1,284 | 326 |
| plain creates | 636 | **1,281** | 1,284 | 324 |

The renames cost 2S in both: the 3-entry create used up most of the hole, so the new 5-entry
name went to the end. Once a create or rename leaves a hole that fits, the next one is cheap
again: a 41-character create after the middle file's delete cost 960 = S + the hole's position.
So today's create costs S plus the position of the first hole that fits the name: anywhere from
S + 1 to 2S. The table makes the "first hole" part 1-2 sectors whatever the history.

The console figures fit the same counting: `mv` makes three misses, three lookups of its source and
an allocation (§7). With the front hole used up by the create, the allocation scans to the end, so
2.2 s ≈ 4 scans means its source was near the start of the directory. `rm` makes four lookups of the
file (`within()`'s `samepath_move()` twice, `f_stat()`, `f_unlink()`), so its 2.2 s means a file
near the end. Neither file was recorded, so this is inference. Counting reads per command on the
board (`sd rbench`, #1005, extended to count sectors around one command) would settle it.

### 8.2 Per FatFs operation

Sectors read in the directory itself (path components above it, FAT and bitmap reads, and all
writes are the same with and without the table and left out). "Table" assumes the table exists;
the first operation on a directory after a mount pays one scan to build it (today's cost of a
miss). Table reads: a hit 1.25 sectors, a free-run hint 1.25, a key collision 1.25 more with
probability N/65,536.

| Operation (FatFs) | Today, sectors | Today, ms at 2,000 / 5,000 | #1007, ms | Table, sectors | Table, ms |
|---|---|---|---|---|---|
| `f_stat()` / open of an existing file | S/2 | 271 / 678 | 183 / 459 | 1.3 | ~1.2 |
| `f_stat()` of a missing name | S | 542 / 1,356 | 367 / 917 | 0.04 / 0.1 | ~0.1 |
| create (`f_open()` new) | S + first hole: S+1 to 2S | 542-1,085 / 1,356-2,711 | 367-734 / 917-1,834 | 1.3 | ~1.2 |
| rename in place (`f_rename()`) | S/2 + S + hole: 1.5S to 2.5S | 813-1,356 / 2,033-3,389 | 550-917 / 1,376-2,293 | 2.6 | ~2.4 |
| rename across (`tmp/` → `cur/`) | ~0 + S + hole | 542-1,085 / 1,356-2,711 | 367-734 / 917-1,834 | 1.3 | ~1.2 |
| delete (`f_unlink()`) | S/2 | 271 / 678 | 183 / 459 | 1.3 | ~1.2 |
| list (`f_readdir()` to the end) | S | 542 / 1,356 | 367 / 917 | S | unchanged |

Arithmetic: ms = sectors × 0.85 (today) or × 0.575 (#1007); e.g. a create at 2,000 files with no
early hole is 2 × 638 × 0.85 = 1,085 ms. Table rows: 1.3 × 0.9 = 1.2 ms. A hit's sectors are
lone reads: #1007's read-ahead doesn't speed them up (and see §8.4).

### 8.3 Commands

| Command | Today at 2,000 (measured or computed) | Table at 2,000 | Today at 5,000 (computed) | Table at 5,000 |
|---|---|---|---|---|
| `echo x > new` | ~0.57 s measured | ~1 ms + writes | 1.4-2.7 s | same |
| `mv` in place | ~2.2 s measured | 6 lookups and an allocation, ~5 ms + writes | 5.4 s (source near the start) to 9.5 s (near the end: past the watchdog) | same |
| `rm` one file | ~2.2 s measured | ~5 ms + writes | 2.7 s (middle) to 5.4 s (end) | same |
| `rm -r` of N files | 565 s measured | ~26 s | ~57 min | ~65 s |
| mail delivery (`f_stat()` miss + rename `tmp/` → `cur/`) | ~1.6 s per message (3S; mail's shorter names make S ≈ 500, so ~1.3 s) | a few ms | ~4 s | a few ms |

`rm -r` arithmetic: each `f_unlink()` scans from entry 0 to its file, and deleted entries are
still scanned past, so the average lookup is S/2: 2,000 × 319 × 0.85 ms = 542 s of scanning; the
measured 565 s leaves ~23 s (11.5 ms per file) for everything else (the walk's `f_readdir()`,
bitmap and FAT writes, `sync_fs()`). With a table: one build (0.54 s) + 2,000 × (1.2 + 11.5) ms ≈
26 s. At 5,000: 5,000 × 798 × 0.85 ms ≈ 3,390 s (~57 min) today; 1.4 s + 5,000 × 12.7 ms ≈ 65 s
with a table. The 11.5 ms per file is inferred from one measurement.

Mail note: since the email design's P2, flags are never renamed (`.state` holds them), so mail's
directory work is delivery, expunge (delete) and adoption checks (`f_stat()` misses in
`src/mail/sync.c`). All three become table answers.

### 8.4 How it combines with #1007

- **They help different things.** #1007 makes every scan ~1.5× faster: the build, listings,
  directories without a table, and every operation while no table exists. The table removes the
  scans from single-file operations. After both, the remaining cost of a large directory is the
  build (one scan at 0.575 ms per sector) and listings.
- **Read-ahead on a hit.** A hit or hint that reads two consecutive sectors (25 % of 5-entry
  sets) looks sequential to #1007, which then fetches 8 sectors in one command: ~0.78 + 3.7 ms
  instead of ~1.6 ms. Across `rm -r` of 2,000 files, ~500 such reads add ~1.5 s to ~26 s. Not
  worth a special case at first; if the prototype shows it matters, #1007 could start reading
  ahead at the third sequential read instead of the second (a scan loses 2 sectors of benefit).
  §12, question 6.
- **Coherence is separate.** #1007 caches below FatFs and drops on any overlapping write and at
  `crypt_off()`; the table sits above FatFs and is kept by FatFs's own hooks. Neither relies on
  the other. Both are dropped at `crypt_off()` (§5.4).
- **Write-then-read:** after a hint, `store_xdir()` writes the same sector(s) the hint read;
  #1007 drops or updates the overlapping cached run, as it must for any write.

## 9. Verification

### 9.1 The module alone

`tests/test_dirtable.c` (pure C): insert, remove by position, lookup by key with duplicates in
position order, the first-fit hint over the bitmap and `end`, growth, trimming, the budget and
LRU eviction across several tables, and every allocation failing in turn (the host's
`heap_alloc_reserved()` stub made to fail at the n-th call). Fuzzed against a naive model (a
plain array of (key, position, length) scanned linearly) with random operation sequences.

### 9.2 The prototype in host FatFs: sector counts

The patch applied to `fatfs_host`, with a run-time switch in the module (`dirtable_enable(bool)`)
so that one binary runs with and without tables. `maildir_bench.c` revived from #342
(`git show 75802742:tests/maildir_bench.c`, with `fsck_disk.c`'s read hook for the counters) at
500, 2,000 and 5,000 files: create, move (`tmp/` → `cur/`), flag rename, stat, delete, list, plus
two cases it lacks: a `.part`-then-rename fill (§8.1) and `rm -r` in directory order. Expected,
per operation once the table exists: a miss ≤ 0.2 sectors on average, a hit or create ≤ 1.5,
a rename ≤ 3, a full listing unchanged; and the build costing exactly one scan. A run by hand, as
#342's was, with the results posted on #1008. The same runs record the key's collision rate on
the bench's names and on mail names (§6).

### 9.3 Differential test

`tests/test_dirtable_diff.c`, a ctest: a seeded sequence of operations applied to two identical
RAM disks, one with tables enabled and one without, compared after every step:
- **Operations:** create (new and existing, `FA_CREATE_NEW` and `FA_CREATE_ALWAYS`), open, write
  and close, `f_stat()` of present and missing names, rename in place, across directories, onto
  an existing name (`FR_EXIST`), to the same name in another case, and of directories; delete of
  files, of empty and non-empty directories; `f_mkdir()`, including a new directory right after
  deleting one (the cluster reuse of §5.3); listings; an unmount and mount in the middle.
- **Names:** drawn to stress the key: case variants of the same name, digit-heavy names (§6),
  lengths 1-255, lengths that put a set across a sector boundary, and names whose sets just fit
  or just miss a hole.
- **Sizes:** directories up to a few thousand entries, so tables are built, grown, evicted (a
  small budget in the test) and rebuilt.
- **Compared:** every `FRESULT`, every `FILINFO`, every listing, and at the end the two images
  byte for byte (`fsck_disk_equal()`), then `fsck` (`src/files/fsck.c`) on the result. Byte
  equality is the strong check: it holds only if every hint chose the same free run as the scan
  (§4.3).
- **Disabled means unpatched:** one more ctest compares an image made with tables disabled against
  the same sequence on a second host FatFs built without the patch, so the switch can't hide a
  change in the disabled path.
- **Faults:** failing reads and writes (`fsck_disk_reads_left`, `fsck_disk_cut_after`) can't be
  compared step for step, because the two sides read different sectors, so a fault at "the n-th
  read" lands in different operations. Fault runs use the self-check (§9.4) on one side only:
  after each fault, every later table answer is checked against a scan.

The same driver, fed by bytes instead of a seed, becomes a fuzz target (`sos_fuzz(dirtable ...)`,
as `mail_sync`'s).

### 9.4 Self-check mode

`SOS_DIRTABLE_VERIFY` (on in the host tests; available on the board in a debug image): every
table answer is repeated with the original scan code before it is used. "Absent" must match a
scan's `FR_NO_FILE`; a hit must match the scan's position; a hint must match the first free run
from entry 0. A mismatch fails the host test with the operation and the name; on the board it
logs an error line, drops all tables and uses the scan's answer. Every operation then costs what
it costs today, so it is a test mode, not a default.

### 9.5 On dev-1

After the host work passes review, in one slot, on a Release image with test commands
(`SOS_TEST_COMMANDS=ON`, the table on, `sd rbench` from #1005 if it is merged or carried on the
branch):
1. Extract a generated 2,000-file tar (as on 2026-12-05) into a new directory; time it.
2. `sd rbench dir <dir>`: one scan's time; then again (with a table now, it should read nothing).
3. Time `echo x > new`, `cat` of a file, `mv` in place, `rm` of one file at the console.
4. `rm -r` of the directory, timed (expected ~30 s, against 565 s).
5. `mem` during step 3 (the table's size), `sd unmount`, `sd check` (no damage), `sd mount`,
   smoke.

The self-check mode runs once on the host's 5,000-file differential case rather than on the
board, where it would be as slow as today.

## 10. Alternatives considered

- **Persisting the index on the card** (a hidden file per large directory). The card is
  readable on a computer when plain, and anything else may change the directory without updating
  the index; exFAT has no journal (#357 §3), so the index and the directory can disagree after a
  reset; and a format nothing else knows. A RAM table rebuilds from the card with one scan, so
  persistence would save only that one scan per mount.
- **A sector cache below FatFs** (#357's "directory-sector cache"). It makes each sector cheaper,
  not fewer: a lookup still walks all S sectors through FatFs, with its per-sector CPU, and a
  2,000-file directory is 320 KB, more than the free heap. #1007 is the bounded, cheap form of
  this idea.
- **Sharding directories** (subdirectories by UID range, say). Each shard is smaller, but the
  costs stay O(shard), Maildir readers on a computer don't expect it, and the email design chose
  a per-folder cap instead (P1). It can still complement the table for stores SOS designs itself.
- **Another file system** (#357's table: lwext4, littlefs). License and RAM questions, `sd check`
  and every FatFs caller would change, and plain cards would lose computer readability. Far more
  work than a ~70-line patch and a module.
- **Fewer lookups in SOS's commands.** `mv` looks up the source three times and the target three
  times before its allocation (§7), `rm` the file four times. That is a separate, cheap change worth
  making whatever happens here, but it divides the cost by a constant; it doesn't remove the scans.

## 11. Phases

1. **This note**, reviewed.
2. **The module** (`src/files/dirtable.c`, `.h`; `tests/test_dirtable.c`): pure C, no FatFs.
   About 300 lines plus 400 of tests.
3. **The FatFs patch and host proof** (`fatfs-dir-table.patch` in the CMake patch list,
   `maildir_bench` revived, the differential test, the fuzz target, the self-check mode). The
   sector counts go on #1008. **Gate:** the numbers in §9.2 and a clean differential run before
   any board work.
4. **Firmware behind a build option** (`SOS_FEATURE_DIRTABLE`, off by default at first): the
   SOS-side calls (`crypt_off()`, the idle release in `sdcard_poll()`), `src/files/README.md`,
   then the board run of §9.5. Needs #1007 merged for the combined figures.
5. **On by default** after a soak on dev-1; #357, [email-sync.md](email-sync.md)'s cost text
   (§5: "a rename takes about 0.7 s") and the mail cap's reasoning updated.

Carrying the patch: ~70 lines in about ten places of ff.c, inside `#if SOS_HAVE_DIRTABLE`. A
FatFs update (R0.16, say) means making the patch again (the file's lines end in CR LF, as the
mount-checks patch notes); the differential test is what shows the result still behaves as
plain FatFs. If upstream's `dir_find()`, `dir_alloc()`, `dir_register()` or `dir_remove()`
change shape, the hooks move with them.

## 12. Open questions

1. **Budget and tag:** 32 KB and 4 tables, from `HEAP_FILES` through `heap_alloc_reserved()`?
   Or a tag of its own, so `mem` shows it apart from `ls`, `cat` and `sd check`?
2. **Build on a hit (§4.6):** finish the scan on a hit, so that hit-only workloads (`rm -r`, many
   `cat`s) get a table, at the cost of the rest of one scan once?
3. **Idle release:** free a table after 10 minutes unused, or keep it until unmount or eviction?
   Should a refused TLS handshake (`tls_admit`) also drop the tables?
4. **The key (§6):** a 16-bit hash of our own instead of NameHash, as proposed? Or 24 bits (6 B
   per record, ~20 % more RAM, 256 times fewer collisions)?
5. **Threshold:** 32 sectors (~100 files) before a directory gets a table?
6. **#1007's trigger (§8.4):** leave it at the second sequential read, or wait for the third so
   a table's two-sector reads don't fetch eight?
7. **Default:** on by default after the board run and a soak (phase 5)? Self-check on in Debug
   board images, or host only?
8. **Fewer lookups in `mv` and `rm` (§10):** worth its own issue now?
9. **Building from listings:** let a complete `f_readdir()` pass (`ls`, the `rm -r` walk) build a
   table, later?
