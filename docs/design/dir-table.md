# Directory table: design note for an in-RAM index of large exFAT directories

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

> **History (ext4 phase 4, 2026-12-17):** the tables, `SOS_FEATURE_DIRTABLE` and the removal
> trace went in ext4 phase 4, step 4 (PR #1389; [ext4.md](ext4.md) §17), with FatFs after
> them (steps 5 and 6). ext4 indexes large directories itself (`dir_index`). This note is kept
> as written, as the record of the design.

Status (2026-12-16): built and on by default (phase 5, #1078); #1008 is closed, and so is the
read-ahead change #1007 (#357 option 1) it assumed; §7 and §8 give figures with and without it.
The tables go when FatFs does: ext4 phase 4 removes them (ext4.md §6, #1350), and this note then
becomes history (#1355).
The open questions were answered by the user on 2026-12-05; §12 records the decisions.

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
  the mount checks applied (then `build/fatfs_patched/ff.c`; now `lib/fatfs/source/ff.c`).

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
| Configuration: exFAT, `FF_USE_LFN 3` (name buffers on the heap), `FF_MAX_LFN 255`, `FF_FS_RPATH 2`, `FF_FS_REENTRANT 0`, `FF_FS_TINY 0` | `lib/fatfs/source/ffconf.h` | One volume; FatFs runs on core 0 only (core 1's Lua asks core 0, `script_host.c`). No locking needed. |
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
| records | 5 B per entry set | sorted by (key, position): a 16-bit **name key** (§6) and a 24-bit position |
| used-entry bitmap | 1 bit per entry, up to `end` | which entries have bit 7 set (in use), for allocation |
| `end` | 4 B | position of the first type-0x00 entry (end of directory); everything from there on is free |
| cluster map | 0 or one 512 B chunk | cluster numbers of the directory's chain, so seeks skip the FAT (§4.7) |
| bookkeeping | ~40 B + 256 B | record count, last-use stamp, flags; 64 chunk pointers (§3.2) |

- **Why 24 bits of position:** exFAT directories are at most 256 MB (`MAX_DIR_EX`), 2^23
  entries. 3 bytes cover that; a 4-byte position would make records 6 B, 20 % more.
- **Why sorted records:** a lookup is a binary search on the name key (13 steps at 5,000); an
  insert or delete shifts the records after it (up to 25 KB at 5,000 files: about 0.1-0.3 ms on
  the RP2350, against ~0.8 ms for one sector read). Equal keys are ordered by position, so
  candidates are tried in directory order (§5.1).
- **Why a bitmap and not a list of holes:** it is exact and needs no merging of neighbouring
  holes. At 5 entries per file it costs 0.63 B per file, an eighth of the records.

### 3.2 Storage: 512-byte chunks

Records and bitmap are kept in **chunks of 512 bytes** (102 records, or 4,096 bitmap bits, per
chunk), each its own allocation; the records form one array indexed across the chunks. The
table's header holds **a fixed array of 64 chunk pointers** (256 B), enough for the whole budget
(64 × 512 B = 32 KB), so no part of a table is ever reallocated:
- **No growth peak.** A table grows by one 512 B chunk at a time; it never holds an old and a new
  copy of its arrays at once, as a `realloc()` that moves would (at 5,000 sets, ~17 KB growing to
  ~25.6 KB, ~42 KB held together for a moment).
- **No large long-lived blocks.** 512 B blocks and a ~300 B header fit into holes of the heap
  and don't split the large free block a TLS handshake needs (`heap_largest_free()`, §3.5).
- **Sorted at the end of a build.** A build (§4.6) appends records in position order, which is
  the order the scan meets them, then sorts them in place once the scan is done (heapsort over the
  chunked array: no extra memory; about 5,000 × 13 × 2 compares, a few ms at 5,000). After that,
  an insert shifts the records after it by one, taking a new chunk when the last is full, and a
  delete shifts them back, freeing the last chunk when it empties.

Sizes, 37-character names (5 entries each), counting whole chunks, 8 B of allocator overhead per
chunk and a ~300 B header:

| files | entries | record chunks | bitmap chunks | total |
|---|---|---|---|---|
| 500 | 2,500 | 5 | 1 | **3.3 KB** |
| 2,000 | 10,000 | 20 | 3 | **12.0 KB** |
| 5,000 | 25,000 | 50 | 7 | **29.2 KB** |
| 20,000 | 100,000 | 197 | 25 | **113 KB** (over budget: no table) |

That is about 5.7 B per file, so the 32 KB budget (§3.3) holds a table for at most ~5,700 files.
Mail names (`<uid>.<uidvalidity>.sos:2,<flags>`, `src/mail/maildir.c`, about 25 characters)
take 4 entries: the records are the same, the bitmap a fifth smaller.

### 3.3 Which directories, how many, and the budget

- **A table is kept when a full scan of a non-root directory moved the window over at least 32
  sectors** (`DT_MIN_SECTORS`; ~100 files of 37 characters; a scan of ~27 ms today). Counted in
  window moves (`move_window()` loading a new sector), not card reads, since #1007 reads ahead.
  The directory's recorded size (`objsize`) can't decide it: SOS's `sd format` lets FatFs pick the
  cluster size, which is 128 KB on cards of 32 GB and more (ff.c:6041), so there every directory
  is at least 128 KB. The decision is made at the end of the scan, from what it read (§4.6).
- **At most 4 tables** (`DT_MAX`) and **32 KB in all** (`DT_BUDGET`, headers included), under a heap
  tag of their own, `HEAP_DIRTABLE` (named "dirtable" in `mem`; §12, decision 1). 32 KB holds one
  5,000-file directory, or two at mail's 2,000 maximum (P1 in [email-sync.md](email-sync.md) §8)
  with room to spare. Larger directories get no table and behave as today. **The total never passes
  the budget, not even during a build** (§4.6).
- **Eviction:** least recently used, whole tables. A build that needs a chunk when the budget is
  used up evicts the least recently used other table; a finished build that would make a fifth
  table evicts one too, so there are never more than `DT_MAX`.
- **Idle release:** a table unused for 10 minutes is freed, from `sdcard_poll()` (main loop,
  outside any FatFs call). §12, decision 4.
- **Marks: a directory where a build failed.** A failed build leaves a mark (`fs->id`, start
  cluster, kind). While it is marked, no build is tried there, so it behaves exactly as today.
  Three kinds, which go at different times:
  - **too big:** the records passed the budget with every other table evicted. The mark keeps
    the record count the failed build reached (a lower bound on the directory's sets). Each
    `dir_remove()` in that directory (hook 5: a delete, or a rename out of it) lowers the count by
    one, and each `dir_register()` there (hook 4) raises it. The mark goes at the next mount, or
    when the count's records plus a bitmap for `objsize` / 32 entries fit in three quarters of the
    budget (about 4,000 files of 37 characters, 24,000 entries; `tests/test_dirtable.c`). So a delete-then-miss cycle
    in a directory too big for the budget (`rm` then `ls x`, an expunge then a check for a missing
    name) doesn't retry the build, and evict every other table, on every delete: a retry comes
    only after about a quarter of the budget's worth of deletes, and if it fails again, the new
    mark keeps the new count.
  - **no memory:** a chunk couldn't be had (§3.5's rules). Goes at the next mount, when
    `sdcard_poll()` finds the pressure gone (no pressure flag pending, and `heap_largest_free()`
    at least `heap_reserve()` + 20 KB: §3.5's 16 KB margin plus 4 KB, so a cleared mark isn't
    met again at the first chunk), or after 10 minutes, whichever comes first. So a
    directory that is mostly read (`/sys/man`, a mail folder without expunges) isn't left without
    a table for weeks because one build met a TLS handshake.
  - **off-spec:** an in-use entry after the end-of-directory entry (§4.3). Goes at the next mount
    (`sd check fix` unmounts, so a repaired card starts clean).

  Up to 8 marks (24 B each), the oldest replaced; losing one costs at most a build attempt,
  which §4.6 bounds. §12, decision 2.
- `mem` and the health checks show the tables on their own line (`HEAP_DIRTABLE`), so the cache
  is never mistaken for `ls`'s or `cat`'s buffers (§12, decision 1).

### 3.4 Memory running out

Every allocation may fail, and every failure means "no table", never a wrong answer:
- **During a build** (§4.6) a chunk that can't be had ends the build: its chunks are freed, the
  directory gets a "no memory" mark, and the scan that carried the build goes on and answers as
  today. A build whose records pass the budget with nothing left to evict ends the same way with
  a "too big" mark. A build on a hit also stops its extra scan at that point.
- **An insert that needs a chunk when the budget is used up** first evicts the least recently
  used other table. With none left, it drops its own table and marks the directory "too big",
  with the table's record count (§3.3); not "no memory", which would clear at once and bring
  back the cycle that §3.3's count prevents.
- **An insert whose chunk the heap refuses (§3.5's rules) drops the table** (and marks the
  directory "no memory"). So does a bitmap that can't grow.
- **The same create may need other memory:** when `dir_alloc()` stretches a directory,
  `dir_clear()` asks `ff_memalloc()` for up to 32 KB (`MAX_MALLOC`, ff.c:1675) to zero the new
  cluster, halving down to one sector if that fails. That block is freed before `dir_register()`
  returns, so it and a new table chunk are never held at the same time, but the two compete for
  the same heap within one call.

Dropping a table is always safe: every operation falls back to today's scan.

### 3.5 Giving memory back

The tables are a cache that the rest of SOS can't see, so they must never be the reason
something else fails:
- **A chunk is taken only if the heap keeps its reserve plus a 16 KB margin afterwards** (§12,
  decision 5), so the tables stop growing before anything else feels the pressure. Before every block
  it takes (a chunk, or a table's header, under 512 B on the board), the module checks that
  `heap_largest_free()` is at least `heap_reserve()` + 16 KB + 512 B, and then calls the allocator
  SOS gives it (`dirtable_env_t`: `heap_alloc_reserved(HEAP_DIRTABLE, n)`). The one check covers both measures: total free
  is never less than the largest free block, so after the chunk both the largest block (what a
  TLS handshake needs) and total free (what `heap_alloc_reserved()` and Lua's `may_grow()`
  check) stay at least the reserve + 16 KB. `heap_largest_free()` costs a few microseconds; a
  chunk is taken at most once per 102 records.
- **Pressure elsewhere drops the tables.** These raise a pressure flag:
  - a failed `heap_alloc_reserved()` or `heap_realloc_reserved()` from anyone but the tables:
    the heap code raises the flag for any tag except `HEAP_DIRTABLE`;
  - TLS admission refusing a connection for heap (`tls_admit_setup()` in
    `src/tls/tls_admit.c`, from `tls.c`), which also polls at once (admissions, below);
  - a Lua script refused memory on core 1. Lua's allocator checks the heap itself
    (`may_grow()` in `src/lua/lua_mem.c`: `heap_free()` against `heap_reserve()`), not through
    `heap_alloc_reserved()`, so its refusal sets the flag directly; the flag is an atomic store,
    safe from core 1.

  Soft failures count too: a refused `heap_alloc_reserved()` that its caller gets by without
  (`bg_put()` growing a background job's ring, `src/shell/shell_core.c`:1846-1851) also raises
  the flag, so a chatty background job near the reserve drops the tables on every pass. That is
  harmless: near the reserve, the first rule above refuses the chunks and the "no memory" marks
  stop further builds until the pressure is gone.

  The main loop (`sdcard_poll()`) reads and clears the flag with one atomic exchange
  (`atomic_exchange()` from `<stdatomic.h>`), so a flag raised on core 1 meanwhile is never lost,
  and if it was set drops every table (not the marks: a "too big" mark cleared by pressure would
  let its directory retry the build, and evict the other tables, as soon as memory came back).
  Never from inside a FatFs hook, and never
  inside a FatFs call (§5.4's rule). A request refused through the flag isn't retried for its
  caller; the next one finds the memory.
- **Admissions give the tables back first, at once.** Jobs that judge the heap themselves before
  they start (`heap_free()` against what they need) don't go through `heap_alloc_reserved()`, so
  the flag alone would leave the tables as the only reason for a refusal for as long as they are
  in use: a cron script every 10 minutes refused for 24 hours while the soak keeps `/soak`'s
  table alive. On core 0's main loop, each such admission asks first:
  `heap_admits(need)` (`core/heaptag.c`) returns true if `heap_free()` is enough. Otherwise it
  calls `heap_reclaim()`, which raises the flag and polls at once (`dirtable_reclaim()`: the
  tables freed, the marks kept), and then looks again. `heap_reclaim()` frees nothing on core 1
  or in an interrupt handler (lwIP's callbacks): it raises the flag there, for the next poll
  (#1088). Nor while a table is in use, a build or a lookup inside a FatFs call: the poll keeps
  the flag for after it. Otherwise it may run inside a FatFs call too (§5.4). The ones that do
  this:
  - `tar` (x and c, the gzip decoder), `gzip`/`gunzip`, `man install`, `time zone install`;
  - `mail sync`, `mail send`;
  - a Lua script's start (`lua_mem_start_admit()`, core 1's stack and the first block);
  - the editor's room for a file;
  - TLS admission refusing for heap: it reclaims, then judges the connection again;
  - every allocation that fails an operation when refused (#1081, #1088), through
    `heap_alloc_or_reclaim()` and `heap_realloc_or_reclaim()`: a refusal reclaims and tries once
    more. Pattern expansion (its reader and names), the names `cat`, `ls`, `tail` and the like
    copy, the shell's capture, pipes and output buffers, the console hold, the editor's
    clipboard, the pager's window, `time zone install`'s buffers, mail's work blocks and chat's
    ring. Not Lua's two blocks (taken right after its admission), the read-ahead buffer (at mount,
    before any table) or the tables' own chunks.

  Lua's allocator on core 1 only raises the flag, as above. This is part of the design, not an
  option: without it, a table could be the reason a script or a connection fails.
- Together with the budget, which holds during builds too (§4.6), this bounds the cost to the
  rest of SOS at 32 KB of heap, taken only while 16 KB more than the reserve stays free, and
  given back as soon as anything else is short. §12, decision 5.
- **On a board with a PSRAM pool (the Pico Plus 2 W) the tables are all in it** (psram.md §7,
  phase 2b; `src/fs/fat/dirtable_board.c` picks the pool once, at `dirtable_board_init()`). The
  rules above hold against that pool: a block is taken only while its largest free block keeps
  16 KB after it (the pool has no reserve), from that pool only (`heap_alloc_from()`, no fallback
  to SRAM: a table it can't hold isn't made, as when SRAM is short). SRAM's pressure and
  reclaims leave them alone (`dirtable_env_t.own_pool`): dropping them would free no SRAM, so a
  TLS connection or a Lua script short of SRAM no longer costs the next `ls` its table. They
  cost SRAM nothing; the idle timeout, the budget and a card change still free them.

## 4. Hooks in ff.c

The data structure lives in SOS's own module, `src/files/dirtable.c` (pure C, no FatFs types beyond
integers, host tested on its own). The FatFs patch (now SOS's change to `lib/fatfs/source/ff.c`, `lib/fatfs/SOS-CHANGES.md`) adds
calls at the points below, each inside `#if SOS_HAVE_DIRTABLE`. The candidate loop that reads
entries (§4.2) has to be in ff.c, because it uses ff.c's static functions (`dir_sdi()`,
`dir_read()`); the module only hands out positions. Estimated size: ~80 changed lines in ff.c.

Two rules hold for every hook:
- **A hook looks its table up by key** (`fs->id`, start cluster; §4.1) each time it runs. No hook
  keeps a pointer to a table across another hook or across disk I/O, since a build in the same
  call may evict that table in between (§4.6).
- **A build never evicts itself.** Eviction picks among the other tables only; the table being
  built is held by the module until the build keeps it or frees it.

| # | Where | Hook |
|---|---|---|
| 1 | `dir_find()` exFAT branch, after `hash` (:2402) | Lookup (§4.2); build during the scan (§4.6) |
| 2 | `dir_read()`, where it reads the entry type (:2322) | Only for the `DIR` being built: note in-use entries that aren't file entries (§4.6) |
| 3 | `dir_alloc()`, `dir_sdi(dp, 0)` (:1817) and its loop | Start at the table's hint; compare each entry read with the bitmap (§4.3) |
| 4 | `dir_register()` exFAT branch, after `create_xdir()` (:2507) | Insert the new set (§4.4) |
| 5 | `dir_remove()` loop (:2587) | Remove the set (§4.5) |
| 6 | `f_unlink()` after `dir_remove()` of a directory (:5034); `f_mkdir()` after `create_chain()` (:5081) | Drop any table or mark keyed by that start cluster (§5.3) |
| 7 | `mount_volume()` where it invalidates (:3428); `f_mount()` (:3684, :3702); `f_mkfs()` (:5911) | Drop all tables and marks |
| 8 | `LEAVE_FF` (:245), plus a per-call "wrote" flag set where FatFs changes metadata (§5.4) | An error that can follow a change drops all tables (§5.4) |
| 9 | `dir_sdi()`, before it follows the chain; `dir_next()`, after a stretch's `dir_clear()` | Jump to a cluster from the table's cluster map; extend the map by the new cluster (§4.7) |

Hook 9's jump also serves `ffx_dir_seek()` (`fatfs-dir-seek.patch` then, now a change in `lib/fatfs/source/ff.c`; #1036), which is `dir_sdi()`
behind a public call: Lua listings reopen a directory at their place with it.

### 4.1 Which table

`dp->obj.sclust` is the directory's start cluster (0 for the root, which never gets a table).
A table is used only if its key matches (`fs->id`, `sclust`). FatFs makes relative paths start
at `fs->cdir`, a start cluster too, so a directory reached by any spelling of its path finds
the same table. Renaming or moving a directory keeps its start cluster, so its table stays
valid. `fs->id` comes from one counter for all volumes (`Fsid`), so two volumes mounted at once
(the host test of §9.3) never share a key.

### 4.2 Lookup (`dir_find()`)

With a table for the directory, before the scan:
1. Compute the name key of `fs->lfnbuf` (§6).
2. **No record with that key: the name is absent.** Set `dp->sect = 0` (as `dir_read()` does at
   the end of a scan, :2373) and return `FR_NO_FILE`. No card read.
3. **Records with that key: try each, in position order.** `dir_sdi(dp, pos * 32)` and
   `move_window()` to its sector, then check the entry's type byte there: it must be 0x85.
   Only then `DIR_READ_FILE(dp)`, exactly as the scan reads a set, so `blk_ofs`, `dptr`,
   `dirbuf` and the window end up as the scan would leave them (that matters for `FF_FS_LOCK`'s
   key and for the callers that use `dirbuf`). Then the scan's own test: NameHash equal to
   `xname_sum()` of the name, and the name equal up to case. A match returns `FR_OK`.
4. **A candidate that isn't what the table says** is a stale table: the type byte at `pos` isn't
   0x85, or `DIR_READ_FILE()` reports an error, or the set's name doesn't have the record's key
   (computed from `dirbuf`). Drop the table and run the original scan from entry 0, which answers
   (and may rebuild, §4.6). The type check comes first because `dir_read()` started on anything
   but a file entry skips forward to the next one (:2331-2338), which could read far past `pos`
   before the mismatch showed.
5. **Every candidate a different name with the same key** (a genuine key collision): absent.
   Set `dp->sect = 0`, as a scan's miss leaves it, and return `FR_NO_FILE`.

A hit reads the 1-2 sectors of the set (a 5-entry set crosses a sector boundary for 4 of the
16 starting slots, so 1.25 sectors on average). Directories FatFs made contiguous
(`GenFlags` NoFatChain, as `f_mkdir()` makes them) need no FAT read to find the sector; a
fragmented one makes `dir_sdi()` follow the cluster chain, about one FAT sector more.

### 4.3 Allocation (`dir_alloc()`)

The table gives a hint: the position of the first run of n free entries in the bitmap, where
everything at or after `end` counts as free. Under completeness (§5) the bitmap is exact, so that
is the very run `dir_alloc()` would find from entry 0, and the card gets the same bytes as
without the table. `dir_alloc()` starts there instead of 0 and still reads every entry it takes:
- **Each entry read before `end` is compared with its bitmap bit.** They agree: the run is
  taken, 1-2 sector reads, the same sectors `store_xdir()` writes next.
- **Any disagreement drops the table** and restarts `dir_alloc()` from entry 0 (`dir_sdi(dp, 0)`,
  count reset), so the result is exactly an unpatched allocation. An exact bitmap can't disagree
  with the card, so a disagreement proves the table out of step with the directory, and a record
  may be missing as well: a false "absent" waiting to happen. The same rule as §4.2 step 4 and
  §4.5.
- **An in-use entry at or after `end` also drops the table, and marks the directory
  "off-spec"** (§3.3). By the exFAT specification every entry after the first type 0x00 is
  unused. A card that breaks the rule can have the 0x00 at E and an in-use entry at E+1. Plain
  `dir_alloc()` resets its count there (ff.c:1823-1828) and may take E+2 onward, leaving E as
  0x00, and plain `dir_find()` stops at E (:2323) and never sees the new file. A table that moved
  `end` past the new set (§4.4) would find it and answer `FR_OK` where FatFs answers
  `FR_NO_FILE`, which breaks §2's "same answers". Dropping the table and restarting from entry 0
  gives the unpatched result; the mark keeps the directory on plain scans until the next mount.
  Only off-spec cards get here, so it costs nothing in practice.
- A hint at or past the directory's allocated size would make `dir_sdi()` fail (it follows the
  chain and returns `FR_INT_ERR` past its end). The hint is clamped below that, and if
  `dir_sdi()` fails anyway, `dir_alloc()` starts at 0.

**Growth:** when `dir_alloc()` runs off the end, `dir_next()` adds a cluster, zeroes it
(`dir_clear()`, which may borrow up to 32 KB for a moment, §3.4) and `dir_register()` updates the
directory's size. Nothing to do in the table: entries past `end` were already free in it, and the
insert (§4.4) moves `end` past the new set. The bitmap grows by one 512 B chunk (4,096 entries)
when it needs to; if it can't, the table is dropped.

### 4.4 Register (`dir_register()`)

After `create_xdir()`: the new set's position (`dp->blk_ofs`), its length (`n_ent`) and its name
(`fs->lfnbuf`, the name just looked up) are known. Insert the record, set the bitmap bits, move
`end` past the set if it reaches beyond. The set isn't on the card yet: the caller writes it with
`store_xdir()` (`f_open()`, `f_mkdir()`, `f_rename()`). If that write fails, the call returns an
error and hook 8 drops the table (§5.4). If the table outlived it anyway, the record would be
a false "present": the hit path would find no such set and drop the table (§4.2, step 4).

### 4.5 Remove (`dir_remove()`)

`dir_remove()` walks the set from `blk_ofs` to `dptr`, clearing bit 7 of each entry. The hook
clears the same bitmap bits and removes the record **by position** (`blk_ofs`). By position, not
by name, because in `f_rename()` `fs->dirbuf` already holds the new set when the old one is
removed, and because a rename that only changes case gives both names the same key.

Finding the record: a remove nearly always follows a lookup of the same set in the same call
(`f_unlink()`, `f_rename()`), so the table keeps the index of its last hit and checks that record's
position first; in `f_rename()` an insert came in between, which moves it by at most one, so the
record next to it is checked too. Otherwise a linear search over the positions: at 5,000 records
about 25 KB read from RAM, ~0.3 ms. If no record has that position, or a bitmap bit of the set was
already clear, the table didn't match the card: drop it. A delete in a directory with a "too big"
mark lowers the mark's count, with or without a table (§3.3); it leaves the other marks alone.

### 4.6 Building a table

A table is built from a full scan of the directory:
- **On a miss** (`dir_find()` reaching the end) in a directory with no table and no mark (§3.3).
  The scan is today's, so the build costs no card reads: the hook starts a build (one record
  chunk and one bitmap chunk) and the scan feeds it. Each set `DIR_READ_FILE()` returns gives a
  record (name key from `dirbuf`, `blk_ofs`) and its bits (`XDIR_NumSec` + 1 entries). Hook 2
  marks in-use entries that aren't file entries (a stray secondary entry left by an interrupted
  delete, for instance), which `dir_alloc()` treats as in use; it acts only on the `DIR` the
  build belongs to (a pointer kept by the module, cleared on every exit from `dir_find()`), so
  other `dir_read()` callers, `f_readdir()` among them, are never seen. When the scan ends at a
  type-0x00 entry or at the end of the chain, `end` is set; the records are sorted (§3.2); and
  the table is kept if the scan moved the window over at least `DT_MIN_SECTORS` sectors and fits
  the budget once older tables are evicted. Otherwise its chunks are freed, and if it was too big
  or ran out of memory the directory is marked.
- **On a hit** in a directory with no table and no mark, once the scan has already moved over
  `DT_MIN_SECTORS` sectors. This costs card reads that today's hit doesn't make (the rest of the
  directory), so it is bounded before it starts:
  - **A size check first.** A set takes at least 3 entries, so the directory holds at most `objsize`
    / 32 / 3 sets. If that many records (plus the bitmap for `objsize` / 32 entries, about 1.83 B
    per entry with the chunks' overhead) can't fit in the budget, there is no build and the hit
    returns as today. The check costs nothing (`objsize` is in `dp->obj`), so it sets no mark: a
    later miss, whose scan is paid for anyway, may still build the table. The check also caps the
    extra scan: a directory that passes it is at most ~545 KB (~17,400 entries, ~1,090 sectors, by
    the module's count of headers and 520-byte chunks on the board; `dirtable_fits()`), so ~0.93 s
    of extra reading at 0.85 ms per sector, once. It is pessimistic (a 5,000-file directory
    of 37-character names, ~800 KB, fails it), which is why misses still build.
  - **Then the rest of the scan**, on a copy of the `DIR`, feeding the build as above. If a chunk
    can't be had with nothing left to evict, the extra scan stops at once and the directory is
    marked.
  - **Then `dp` back on the match** with `dir_sdi(dp, blk_ofs)` and `DIR_READ_FILE(dp)` (1-2
    sectors), so the caller sees exactly the state of a plain hit.

  Without builds on hits, a workload made only of hits never gets a table: `rm -r` deletes in
  directory order, so each `f_unlink()` finds its file before the end. §12, decision 3.
- **A build evicts only once its scan has shown the directory large.** Until the scan has moved
  over `DT_MIN_SECTORS` sectors, the build may not evict another table. A chunk that only an
  eviction would make room for ends the build there, without a mark (`TAKE_WAIT`). The scan goes
  on, as it would anyway; if it then passes `DT_MIN_SECTORS`, the directory is remembered
  (`DT_MAX` such entries, the oldest replaced; counted as `waits` in the stats), and its next build
  may evict from its first chunk. A large new directory therefore pays one extra scan, once,
  when the budget is full. A small one never costs a table: on the host bench, before this rule,
  each create in a 64-file `tmp/` began a build whose first chunks (~1.6 KB, header included)
  evicted the 5,000-file `cur/` table, and the next miss in `cur/` rebuilt it with a full scan.
  The `objsize` of a directory doesn't tell small from large in advance: it is at least one
  cluster (64 sectors at 32 KB).
- **A build stays inside the budget.** Its chunks count against `DT_BUDGET` with the existing
  tables from the first one. When it needs a chunk and the budget is used up, it evicts the least
  recently used other table (once the rule above allows it) and takes the chunk; with no other table left, the build ends with a
  "too big" mark. So the tables never hold more than 32 KB in all, even for a moment within a
  call. Evicting inside a FatFs call is safe here: the only table in use is the one being built
  (a lookup in another directory earlier in the same call, as in `f_rename()`, holds nothing
  afterwards; if that table goes, the later `dir_remove()` simply finds none). A finished build
  that would make a fifth table evicts one too (`DT_MAX`). The cost of an eviction that turns out
  useless (a build that then fails "too big") is a rebuild of the evicted table later, once,
  since the mark stops further attempts until deletes bring its count down (§3.3).
- **Anything else ends the build without a table:** a disk error, `FR_INT_ERR` from a damaged
  set (the scan returns it as today), no memory, or the budget. The scan's answer is unchanged in
  every case.

**`objsize` never shrinks.** FatFs never truncates a directory, so a directory that once grew
past ~545 KB (about 3,500 files of 37 characters, or 4,350 mail names) and was emptied to 100
files still fails the size check: from then on only misses build its table, and a hit-only
workload there (`rm -r`, many `cat`s) gets none. Recreating the directory resets it.

Why the mark and the size check matter: without them, a directory too big for the budget would
pay a full scan on every hit past `DT_MIN_SECTORS`, for a table that is then thrown away. At
6,500 files (~2,030 sectors) an `rm` of the first file (four lookups) would take ~6.9 s instead of
next to nothing today, and past ~7,500 files more than the watchdog's 8 s, possibly inside
`f_rename()`'s critical section. With them, such a directory costs what it costs today.

Not built from `f_readdir()`: a listing spreads over many calls, with other calls in between.
Decided by the user (§12, decision 11): not in the first version; evaluated once the table is
built and stable ([#1008 comment](https://github.com/j3m7/sos/issues/1008#issuecomment-7446804723)).

### 4.7 The cluster map

**Why.** `dir_sdi()` reaches an offset by following the directory's chain from its start cluster
in the FAT, one `get_fat()` per cluster. A directory filled by `tar xf` or a mail sync is
fragmented (its clusters are interleaved with the files' data), so each link may be in another
FAT sector, and the walk grows with the directory. A table removes the scan, but a hit still
seeks to the found set (`dir_sdi(dp, blk_ofs)`), a create seeks to the hint, then
`store_xdir()` and `f_sync()`'s `load_obj_xdir()` seek to the set again. On the host bench
(§9.2) at 5,000 files that left a create at 104 sectors, 96 of them FAT sectors. The cluster map
removes the walk.

**What it is.** Each table may hold a map from cluster index to cluster number: one 512-byte
chunk (`DT_CHUNK`, counted in `DT_BUDGET` as every chunk is, and in `sd dirtable stats`) of 128
cluster numbers. Slot *j* holds cluster index *j* × 2^`shift`. `shift` starts at 0. When a
cluster index would need slot 128, the odd slots are dropped, the even ones are moved down,
and `shift` goes up by one. So the map covers any directory with at most 2^`shift` − 1 FAT links
left to walk. A 5,000-file directory of 37-character names (~800 KB) is 25 clusters at 32 KB
(shift 0) and 200 at 4 KB (shift 1: at most one link). The largest directory a table can describe,
with the budget spent on bitmap (~245,000 entries, 7.5 MB), is 240 clusters at 32 KB (shift 1)
and 1,920 at 4 KB (shift 4). `ncl` counts the clusters known in sequence from the start; map[0]
is always the start cluster. A directory of one cluster gets no map, since it has no links to
walk.

**What fills it.** The build scan (§4.6), the only full walk of the directory: each time the
scan's `DIR` enters a cluster (`dptr` a multiple of the cluster size), the glue passes
(index, `dp->clust`) to the module, in increasing order. An index out of sequence discards the
map. The scan stops at the end-of-directory entry, so the map may describe only a prefix of the
chain. The rest is walked as today, from the last known cluster.

**What extends it.** A stretch in `dir_next()`: after `create_chain()` and `dir_clear()`
succeed, hook 9 passes the new cluster's index and number. It is recorded only if the index is
`ncl` (the map knows every cluster before it); otherwise the map stays the prefix it is. A
stretch whose call then fails drops every table through hook 8 (`FR_DENIED` after a change, or
any error).

**What drops it.** It is part of its table and goes with it: the table dropped, evicted or
forgotten (hook 6: rmdir of the directory, `f_mkdir()` taking its start cluster), a mount, an
unmount or `f_mkfs()` (hook 7), `crypt_off()`, hook 8, the idle and pressure releases (§3.5), and
a build that ends without a table. A map that can't get its chunk is simply not made: the table
works without it.

**Why nothing else changes a directory's chain while it is mounted.** A cluster chain changes in
FatFs only through `create_chain()` (appends), `remove_chain()` (frees from a point on) and
`fill_first_frag()`/`fill_last_frag()` (writes FAT links). For a directory:
- `create_chain()` is called on a directory's chain only by `dir_next()`'s stretch, which hook 9
  sees, and by `f_mkdir()` for a new directory, which has no table and is forgotten by hook 6.
- `remove_chain()` on a directory's chain: `f_unlink()` of a directory (hook 6), and
  `f_mkdir()`'s cleanup of the cluster it just took. `f_truncate()`, `f_lseek()`, `f_expand()`,
  `f_write()` and `f_open(FA_CREATE_ALWAYS)` work on files. FatFs never shrinks a directory.
- `fill_first_frag()`/`fill_last_frag()`, from `dir_register()` after a stretch of a contiguous
  (`NoFatChain`) directory: this writes the FAT links for the clusters the directory already has,
  in the order it has them (contiguous: *c*, *c* + 1, ...). The sequence of cluster numbers, which
  is all the map holds, doesn't change, so the map is kept. The differential test turns
  contiguous directories into chained ones with maps in use, and the self-check compares every
  jump.
- Outside FatFs, only `sd check fix` writes the FAT, and only unmounted (§5.4).

**Checks in every build.** Hook 9 falls back to the plain walk unless the slot is below the
map's length, map[0] equals `obj.sclust`, and the mapped cluster is in 2..`n_fatent` − 1. With
`SOS_DIRTABLE_VERIFY`, every jump is compared with a plain walk from the start cluster, and a
difference is a mismatch (§9.4). The jump is skipped for a contiguous directory (`obj.stat` 2),
whose walk reads no FAT.

## 5. Correctness

Two kinds of answers come from the table:

| Answer | If the table is stale | Why |
|---|---|---|
| "The name is at position p" | **safe** | FatFs reads the set at p and makes the scan's own test (§4.2). A wrong position is noticed, the table dropped, and the scan answers. |
| "Allocate from position p" | **safe** | `dir_alloc()` reads every entry it takes (§4.3). An entry before `end` that disagrees with the bitmap proves the table out of step: the table is dropped and `dir_alloc()` starts again from entry 0, as unpatched. |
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
Marks (§3.3) carry the same key, and hooks 6 and 7 drop them as well.

### 5.4 Changes outside the hooks

| Path | What happens to the card | Table |
|---|---|---|
| `sd unmount`, a card taken out (card detect, or `settle_lost()` after a card stops answering), `config reset` | `drop_card()`, `forget_card()`, `sdcard_owner_gone()`: `f_unmount()`, layer off (`crypt_off()`) | hook 7 (`f_mount()`): all dropped |
| Remount by FatFs itself (`STA_NOINIT` after `sd speed`, a reinitialized card) | `mount_volume()` re-reads the volume; on the way, `disk_initialize()` → `init_layer()` → `detect()` → `crypt_off()` (`sdcard.c`:476-503) | hook 7 (:3428), `crypt_off()` (below) and a new `fs->id` |
| `sd format` | `f_unmount()`, `f_mkfs()` | hook 7 (`f_mount()`, and :5911 in `f_mkfs()`) |
| `sd check`, `sd check fix`, the `sd-check` health check | runs only unmounted (`check_begin()` calls `f_unmount()`), writes through the layer outside FatFs, leaves the card unmounted (`check_finish()`) | dropped at the start; the next mount has a new ID |
| Other writes through the layer that aren't FatFs's | `repair_after_mount()` rewrites the encryption header (sector 0 of the raw card, below the volume). SOS has no USB mass storage and no other raw writer (searched `disk_write` and the layer's callers) | no directory changes |
| A FatFs call that fails halfway (`FR_DISK_ERR`, `FR_INT_ERR`, `FR_DENIED` after a stretch, a write the card refused, `sd fault` in test builds) | possibly a partial set, a set in the window not yet written, a cluster chained but not zeroed | hook 8, below |
| Stale data below FatFs: #1007's read-ahead cache returning sectors older than the card | a scan reads entries that aren't the card's | not detected: a build would record it, and a missing set becomes a lasting false "absent" (§8.4). #1007 must be coherent; §9.4's self-check runs with it on |
| A write failure that surfaces in a later call | `sync_window()` writes a dirty window at the next `move_window()`, possibly inside an `f_stat()` | hook 8 runs on every API function, so it catches this too |
| `FF_FS_LOCK` | refuses to rename or delete an open file; changes no entries | lookups leave `dptr` as the scan does (§4.2), so lock keys match; `clear_share()` and hook 7 both run in `f_mount()` |
| Power loss, `sd fault reboot`, a watchdog reset | the card may hold a half-finished operation (e.g. both names after `f_rename()`'s window, #357 §3) | the tables were in RAM and are gone; the first scan after the mount builds from the card as it is, and answers as an unpatched FatFs would |
| A card swapped without FatFs noticing | not a case SOS handles today: a new card fails its first command (it needs initializing), which drops the mount; if it didn't, FatFs's own state (window, free-cluster hints, current directory) would already be wrong | `fs->id` unchanged, so the table would be stale like the rest |

**Hook 8.** `LEAVE_FF` ends every FatFs API function; with `FF_FS_REENTRANT 0` it is `return res`
(ff.c:245). The patch makes it `return dirtable_leave(fs, res)`. The codes fall into three groups:
- **`FR_OK` and the refusals FatFs gives before changing anything:** `FR_NO_FILE`, `FR_NO_PATH`,
  `FR_INVALID_NAME`, `FR_EXIST`, `FR_LOCKED`, `FR_TOO_MANY_OPEN_FILES`, `FR_WRITE_PROTECTED`,
  `FR_INVALID_OBJECT`, `FR_INVALID_DRIVE`, `FR_NOT_ENABLED`, `FR_NO_FILESYSTEM`,
  `FR_INVALID_PARAMETER`. Never a drop. `tar xf` and `mail sync` meet `FR_EXIST` and
  `FR_NO_FILE` in normal work, and a miss must not cost the tables.
- **`FR_DENIED`:** drops all tables only if **this call changed something**. A per-call "wrote"
  flag is set by the functions that change the volume's metadata: hooks 3 (a stretch), 4 and 5,
  `dir_clear()` (:1659), `create_chain()` (:1525), `change_bitmap()` (:1345), `put_fat()`
  (:1240), `store_xdir()` (:2229) and `dir_remove()` (:2572). Not by `sync_window()`: its flush
  may be of a window an earlier call left dirty (ff.c:1090; `f_write()`'s FAT and bitmap changes
  sit in the window until `f_close()`), which says nothing about this call. `FR_DENIED` means a
  full card or a full directory as well as a read-only file or a non-empty directory, and
  `src/core/logfile_fat.c` retries a write that got it on a timer, so dropping on every
  `FR_DENIED` would drop the tables again and again on a full card.
- **Everything else** (`FR_DISK_ERR`, `FR_INT_ERR`, `FR_NOT_READY`, `FR_NOT_ENOUGH_CORE` and the
  rarer codes): always a drop, whatever the flag says. A failed flush of an earlier call's window
  lands here as `FR_DISK_ERR`.

`dirtable_leave()` then clears the flag and returns `res`. Every API function that can write ends
in `LEAVE_FF` (`f_close()` writes through `f_sync()`); `f_mkfs()` has its own exit and hook 7
covers it. After a FatFs update, the first group is the one to check again: it is a claim that
those codes come before any change in every path.

**`crypt_off()`.** As a defence in depth, SOS also calls `dirtable_drop_all()` from `crypt_off()`
in `sdcard.c`, the place #1007 drops its read-ahead cache. Every path in the table above that
remounts or rewrites the card passes there, FatFs's own remount included: `mount_volume()` →
`disk_initialize()` → `init_layer()` → `detect()` → `crypt_off()`. So `dirtable_drop_all()` can
run inside a FatFs call, and the rule is: **it may run inside a FatFs call only while no table is
in use.** `mount_volume()` runs at the start of every API function, before any lookup, so that
holds there. The module counts a table as busy while a build is going on or a lookup's candidates are
being tried (between them FatFs reads the card); that suffices, because the hint, an insert and a
remove each finish inside one module call, with no disk I/O in them. A drop
that arrives while a table is busy is deferred to `dirtable_leave()` (and is an assertion failure in
host and Debug builds, since no such path exists today). The drops for memory pressure (§3.5)
run only from the main loop.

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
- **A stored name with a 0x0000 unit inside it** (only on a crafted card: no driver writes one).
  `dir_find()` compares `XDIR_NumName` units (:2410-2413), so past the searched name's
  terminator it compares against whatever is left in `fs->lfnbuf`, and its answer depends on
  those bytes. The table keys a stored name only up to its first 0 unit. Such a set is then a
  candidate for every lookup of its prefix, and the hit path runs the scan's own compare on the
  same `lfnbuf`, so it answers exactly as the scan does, whatever those bytes hold.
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
`ff_wtoupper()` UTF-16 units, folded to 16 bits; the 32-bit hash is `src/files/namehash.c`,
shared with `sd check`'s repeated-name check, #999). Completeness (§5) holds for any function of the
up-cased units, because the scan's match implies equal up-cased units. NameHash is still tested
on the hit path, as the scan tests it. The key costs CPU: about 37 `ff_wtoupper()` calls per
name, during the build (tens of ms at 5,000 files, against a 1.36 s scan) and once per lookup.
With a uniform key, the chance that a name not in the directory meets a record anyway is
1 − (1 − 1/65,536)^N: 0.8 % at 500 files, 3.0 % at 2,000, 7.3 % at 5,000, 26 % at 20,000. A
24-bit key would cut that about 256 times for 1 B more per record; the user chose 16 bits (§12,
decision 6).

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
  later pass is a few sectors per lookup. A build started by a hit adds the rest of the scan to
  that hit, at most ~0.93 s (§4.6's size check), once.
- **But the budget comes first:** 32 KB holds a table for about 5,700 files (5.7 B each, §3.2).
  A larger directory gets no table and keeps today's limits (the first two rows). It must also
  cost no more than today: without the mark and the size check of §4.6, every hit there would
  pay a full scan for a table that can't be kept, and at ~7,500 files an `rm` would pass 8 s.
  With them, the 32 KB budget moves the practical ceiling from ~4,000-7,000 files (depending
  on the command) to "anything under ~5,700 files is fast, and above that it's today's
  behaviour". Raising the ceiling further means a larger budget, not a different design.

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
and renames it into place (`src/files/extract.c` `extract_file_end()`). The first `.part` takes entries 0-4;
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
| `rm -r` of N files | 565 s measured | ~26 s | ~57 min | ~57 min; ~65 s only if a miss built the table first |
| mail delivery (`f_stat()` miss + rename `tmp/` → `cur/`) | ~1.6 s per message (3S; mail's shorter names make S ≈ 500, so ~1.3 s) | a few ms | ~4 s | a few ms |

`rm -r` arithmetic: each `f_unlink()` scans from entry 0 to its file, and deleted entries are
still scanned past, so the average lookup is S/2: 2,000 × 319 × 0.85 ms = 542 s of scanning; the
measured 565 s leaves ~23 s (11.5 ms per file) for everything else (the walk's `f_readdir()`,
bitmap and FAT writes, `sync_fs()`). With a table: one build (0.54 s) + 2,000 × (1.2 + 11.5) ms ≈
26 s. At 5,000: 5,000 × 798 × 0.85 ms ≈ 3,390 s (~57 min) today, and the same with the table
as designed: the directory (~800 KB) fails §4.6's size check, and `rm -r` makes only hits, so it
never builds one. If something missed there first (a create, a `stat` of a missing name), the
table exists and `rm -r` takes 1.4 s + 5,000 × 12.7 ms ≈ 65 s. The 11.5 ms per file is inferred
from one measurement.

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
  That is #1007's to decide (§12, decision 8: #1007 stays as it is for now).
- **Coherence: the table relies on #1007's.** #1007 caches below FatFs and drops on any
  overlapping write and at `crypt_off()`; the table sits above FatFs and is kept by FatFs's own
  hooks. #1007 doesn't rely on the table, but the table does rely on #1007: a stale sector served
  during a build (a set deleted on the card but still in the cache, or the reverse) is recorded,
  and a set missing from the table is a lasting false "absent", where today the same stale read
  would mislead one lookup. Hence #1007's random read/write comparison must pass before the table
  ships, and §9.4's self-check runs with #1007 on. Both are dropped at `crypt_off()` (§5.4).
- **Write-then-read:** after a hint, `store_xdir()` writes the same sector(s) the hint read;
  #1007 drops or updates the overlapping cached run, as it must for any write.

## 9. Verification

### 9.1 The module alone

`tests/test_dirtable.c` (pure C): insert, remove by position (with and without the last hit's
index), lookup by key with duplicates in position order, the first-fit hint over the bitmap and
`end`, the chunked array (appending, the in-place sort at the end of a build, shifting across chunk
boundaries, freeing an emptied chunk), the budget and LRU eviction across several tables (the total
never above `DT_BUDGET`, a build evicting others as it grows, never more than `DT_MAX` tables),
marks of each kind (set, matched, cleared by a mount, by the pressure going (largest free block at
the reserve + 20 KB) or by time; a "too big" mark's count following removes and inserts and clearing
at the margin; the oldest replaced), an insert at a full budget evicting others or marking "too
big", the 16 KB margin (a chunk refused with the largest free block one byte under the
reserve + 16 KB + 512 B, taken at it), a build never evicting itself, the pressure flag from each
source (including one raised from another thread, standing in for core 1) and its deferred drop,
the tables' own failed allocations not raising it, the "busy" rule for drops (§5.4), and every
allocation failing in turn (the host's `heap_alloc_reserved()` and `heap_largest_free()` stubs
made to fail or report little at the n-th call). Fuzzed against a naive model (a plain array of
(key, position, length) scanned linearly) with random operation sequences.

### 9.2 The prototype in host FatFs: sector counts

The patch applied to `fatfs_host`, with tables switched on per volume (`dirtable_ff_enable(pdrv,
on)`), so one binary measures with and without them. `tests/maildir_bench.c`, revived from #342
(`git show 75802742:tests/maildir_bench.c`, with `fsck_disk.c`'s read counter), at 500, 2,000,
5,000 and 6,500 files of dev-1's 37-character names on a 4 GiB exFAT image (32 KB clusters),
filled `.part`-then-rename (§8.1): stat of a missing and of a present name, create, flag rename,
move (`tmp/` → `cur/`), delete, a full listing, `rm -r` in directory order, and a directory past
the budget (6,500 files), where every operation must read what it reads without tables (the mark
and the size check of §4.6). A run by hand, as #342's was, with the results posted on #1008, and
the key's collision rate (§6).

The counts are of every sector an operation reads, so they include what the table can't remove:
the path's components (`/m`, `/m/cur`: 2 sectors here), the found set itself, and the FAT and
bitmap sectors of a new file's data cluster. The gate is on the **directory-attributable** reads,
the counts minus those: a miss ≤ 0.2 on average, a hit ≤ 1.5, a create or a rename ≤ 4 (restated
from 1.5 and 3 after the first runs; below), a listing unchanged, a build costing exactly one scan. The bench reports each operation's reads split into
FAT sectors and others, which shows the cluster walks of §4.7.

First run, before the cluster map (2,000 / 5,000 files, sectors per operation, tables off → on):

| | miss | hit | create | rename | move | delete |
|---|---|---|---|---|---|---|
| 2,000 | 637 → 2.06 | 320 → 7.8 | 1,314 → 44 | 1,951 → 46 | 1,348 → 29 | 648 → 24 |
| 5,000 | 1,589 → 3.2 | 746 → 14 | 3,247 → 104 | 4,805 → 107 | 3,266 → 58 | 1,600 → 54 |

At 5,000 files with tables, a hit is 11.0 FAT + 3.3 other sectors and a create 96 FAT + 8.1 other:
the non-FAT part is near the gate, and the FAT part is `dir_sdi()` walking the fragmented chain,
several times per create. Hence §4.7.

With the cluster map (and §4.6's rule that a build evicts only once its scan shows the directory
large), sectors per operation, tables on; FAT sectors among them in brackets:

| files | miss | hit | create | rename | move | delete |
|---|---|---|---|---|---|---|
| 500 | 2.00 (0) | 3.20 (0) | 6.50 (0) | 7.30 (0) | 7.89 (0.06) | 4.70 (0) |
| 2,000 | 2.02 (0) | 3.30 (0) | 6.59 (0.05) | 7.42 (0) | 7.78 (0) | 4.84 (0) |
| 5,000 | 2.08 (0) | 3.30 (0) | 6.66 (0) | 7.62 (0) | 7.91 (0.05) | 4.86 (0) |

Flat with the directory's size. At 2,000 files, by region:

| | miss | hit | create | rename | move (two directories) | delete |
|---|---|---|---|---|---|---|
| path (root, `/m`) | 1.98 | 2.00 | 2.02 | 4.00 | 6.00 | 2.00 |
| bitmap | 0 | 0 | 1.02 | 0 | 1.00 | 1.00 |
| the directories themselves | **0.02** | **1.30** | **3.52** | **3.42** | 5.78 | 1.84 |

A miss and a hit meet the gate. A create and a rename don't, literally. FatFs has one sector window
(`fs->win`): a create reads the set's sector in `dir_alloc()`, the new file's bitmap read takes the
window, and `f_close()`'s `f_sync()` reads the set again (`load_obj_xdir()`). A 5-entry set
crosses a sector boundary about 30 % of the time, adding to both. These reads are FatFs's own
structure, not the table's, and don't grow with the directory. Without tables the same create
costs 1,314 sectors at 2,000 files. **Decided (Reviewer, 2026-12-05):** the gate for a create and
a rename is ≤ 4 directory-attributable reads, for that reason. What the gate is for is a cost
flat with the directory's size, and that holds.

### 9.3 Differential test

`tests/test_dirtable_diff.c`, a ctest: a seeded sequence of operations applied to two identical
RAM disks **mounted at the same time** as two volumes, `0:` with tables enabled and `1:` without
(the library's `FF_VOLUMES` is 4; SOS itself only mounts volume 0). `tests/fsck_disk.c` today
serves physical drive 0 from one disk (`cur`); it gains a second slot so that `disk_read()` and
`disk_write()` serve drives 0 and 1, each counted separately. Both volumes stay mounted for the
whole sequence: a remount per step would drop every table (hook 7) and test nothing. Compared
after every step:
- **Operations:** create (new and existing, `FA_CREATE_NEW` and `FA_CREATE_ALWAYS`), open, write
  and close, `f_stat()` of present and missing names, rename in place, across directories, onto
  an existing name (`FR_EXIST`), to the same name in another case, and of directories; delete of
  files, of empty and non-empty directories; `f_mkdir()`, including a new directory right after
  deleting one (the cluster reuse of §5.3); listings; and, a few times per run, an unmount and
  mount of both volumes on purpose (hook 7).
- **Names:** drawn to stress the key: case variants of the same name, digit-heavy names (§6),
  lengths 1-255, lengths that put a set across a sector boundary, and names whose sets just fit
  or just miss a hole.
- **Sizes:** directories up to a few thousand entries, so tables are built, grown, evicted (a
  small budget in the test), marked and rebuilt.
- **Compared:** every `FRESULT`, every `FILINFO`, every listing, and at the end the two images
  byte for byte (`fsck_disk_equal()`), then `fsck` (`src/files/fsck.c`) on the result. Byte
  equality is the strong check: it holds only if every hint chose the same free run as the scan
  (§4.3).
- **Disabled means unpatched:** the same driver also builds as a second binary against a host
  FatFs compiled without the patch (a `fatfs_host_plain` library: one binary can't hold two
  copies of FatFs's symbols). It runs the same seed on one volume and writes the final image to a
  file; the ctest compares that file with the image of the patched binary's disabled volume.
- **Faults:** failing reads and writes (`fsck_disk_reads_left`, `fsck_disk_cut_after`) can't be
  compared step for step, because the two volumes read different sectors, so a fault at "the
  n-th read" lands in different operations. Fault runs use the self-check (§9.4) on the enabled
  volume only: after each fault, every later table answer is checked against a scan.

The same driver, fed by bytes instead of a seed, becomes a fuzz target (`sos_fuzz(dirtable ...)`,
as `mail_sync`'s).

**The cluster map (§4.7)** gets its own cases in both. Seeds alternate 4 KB clusters (maps of
many entries) and 32 KB (dev-1's), and the fuzz target adds 512 B (a map past 128 slots, its
stride doubled). Mid-run, the large directory is emptied, deleted and made again **at its old
start cluster** (the test points `last_clst` below it on both volumes alike). Another directory
is made again in free space and grown with empty files, which take no clusters, so its chain
stays contiguous while its table and map are built. Then files with data interleave with its
clusters, and the next stretch turns the chain into a FAT chain under the map. Remounts drop the
maps along with the tables. The test asserts that each case happened and counts the jumps; the
self-check compares every jump with a walk. Mutations it catches: hook 6 skipped (the images
differ), a stretch recorded with the wrong cluster (self-check), a jump to the wrong slot (the
images differ).

### 9.4 Self-check mode

`SOS_DIRTABLE_VERIFY` (on in the host tests and in Debug board images, off in Release images; §12,
decision 10): every table answer is repeated with the original scan code before it is used. "Absent"
must match a scan's `FR_NO_FILE`; a hit must match the scan's position; a hint must match the first
free run from entry 0. A mismatch fails the host test with the operation and the name; on the board
it logs an error line, drops all tables and uses the scan's answer. Every checked operation then
costs what it costs today plus the table's own work, so a Debug image gets the table's correctness
checked on every directory operation but none of its speed: large directories on a Debug image are
as slow as without the table, and timings (§9.5) come only from Release images. It also runs with
#1007's read-ahead module between FatFs and the RAM disk, since the table keeps whatever a build
reads (§8.4).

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

The self-check also runs on the board, in a second slot on a Debug image: steps 1, 3 and 4 with
a 500-file tar (a 2,000-file `rm -r` would take today's ~565 s), then `grep` the log for the
self-check's error line; there must be none. Times from that run are not compared. The host's
5,000-file differential case runs it as well.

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
  work than a ~80-line patch and a module.
- **Fewer lookups in SOS's commands.** `mv` looks up the source three times and the target three
  times before its allocation (§7), `rm` the file four times. That is a separate, cheap change worth
  making whatever happens here, but it divides the cost by a constant; it doesn't remove the scans.
  It is its own issue, [#1011](https://github.com/j3m7/sos/issues/1011) (§12, decision 12).

## 11. Phases

1. **This note**, reviewed.
2. **The module** (`src/files/dirtable.c`, `.h`; `tests/test_dirtable.c`): pure C, no FatFs:
   chunked records and bitmap, marks, budget and eviction, the pressure flag. About 400 lines
   plus 500 of tests.
3. **The FatFs patch and host proof** (`fatfs-dir-table.patch` in the CMake patch list,
   `maildir_bench` revived, `fsck_disk.c`'s second drive, `fatfs_host_plain`, the differential
   test, the fuzz target, the self-check mode). The
   sector counts go on #1008. **Gate:** the numbers in §9.2 and a clean differential run before
   any board work.
4. **Firmware behind a build option** (`SOS_FEATURE_DIRTABLE`, off by default until phase 5; the
   self-check on in Debug images, §9.4): the SOS-side calls (`crypt_off()`, the idle release and
   pressure drop in `sdcard_poll()`, the `HEAP_DIRTABLE` tag, the pressure flag in
   `heap_alloc_reserved()`, `tls.c` and `lua_mem.c`), `src/files/README.md`, then the board runs of
   §9.5 (Release, then Debug with the self-check). Needs #1007 merged for the combined figures.
5. **On by default** once the board runs of §9.5 and a soak on dev-1 pass (§12, decisions 9 and
   13: 24 h of normal use plus a scripted create/mv/rm loop in a 2,000-file directory; the
   procedure was dirtable-soak.md (deleted in step 4), the loop `tools/board/dirtable-soak.py`); #357,
   [email-sync.md](email-sync.md)'s cost text (§5: "a rename takes about 0.7 s") and the mail cap's
   reasoning updated (the cap itself stays at 2,000 for v0.2.0, revisited with the soak's data).
   If the soak isn't done when v0.2.0 is released, v0.2.0 ships with `SOS_FEATURE_DIRTABLE` built
   but off (decision 14). Phase 4 adds a test-builds-only `sd dirtable on|off|stats` for A/B
   timing on the board (decision 15).
   **On by default since 2026-12-06**, by the user's decision: the board runs passed, and the
   dev-1 soak was stopped early by the user, clean. A full soak runs before v0.2.0 is cut, from
   dirtable-soak.md (deleted in step 4). `-DSOS_FEATURE_DIRTABLE=OFF` built without the tables.

Carrying the patch: ~80 lines in about ten places of ff.c, inside `#if SOS_HAVE_DIRTABLE`. A
FatFs update (R0.16, say) means making the patch again (the file's lines end in CR LF, as the
mount-checks patch notes); the differential test is what shows the result still behaves as
plain FatFs. If upstream's `dir_find()`, `dir_alloc()`, `dir_register()` or `dir_remove()`
change shape, the hooks move with them.

## 12. Decisions

The user answered the open questions on 2026-12-05. The numbers are the questions' numbers, as
the issue comments use them.

1. **Heap tag: a tag of its own, `HEAP_DIRTABLE`; the budget stays 32 KB** (§3.3, §3.5). `mem`
   and the health checks show the cache apart from the files commands' buffers.
2. **A "too big" mark clears at three quarters of the budget** (about 4,000 files; §3.3). A
   retry, with the evictions it costs, comes only after a quarter of the budget's worth of
   deletes.
3. **Build on a hit, as proposed** (§4.6: size-checked, at most ~0.93 s once). Without it, work
   made only of finds (`rm -r`, many `cat`s) never gets a table: `rm -r` of 2,000 files would
   stay at ~565 s instead of ~26 s.
4. **Idle timeout: a table unused for 10 minutes is freed** (§3.3). Heap held by a directory
   nobody uses goes back without waiting for pressure.
5. **A 16 KB margin above the reserve** (§3.5): a chunk is taken only if the largest free block,
   and so total free, stays at least the reserve + 16 KB; a "no memory" mark clears at the
   reserve + 20 KB. The tables stop growing before anything else feels it.
6. **A 16-bit key** (§6): 5 B per record and the ~5,700-file ceiling; a name not in a 2,000-file
   directory meets a record 3 % of the time, at ~1.25 sector reads.
7. **A 32-sector threshold** (§3.3): directories of ~100 files and more, where a scan costs
   ~27 ms today.
8. **#1007 stays as it is** (§8.4): ~1.5 s more across `rm -r` of 2,000 files, out of ~26 s, is
   left to #1007 to revisit with its own measurements if it matters.
9. **On by default once the board runs and a soak pass (phase 5); off before that** (§11). The
   table changes how every large-directory operation runs, so it ships only once proven on the
   board.
10. **The self-check runs in Debug board images as well as in host tests** (§9.4, §9.5). Debug
    images check every table answer against a scan, at today's speed; Release images are the
    fast ones.
11. **Building from listings: not in the first version.** Once the table is built and stable,
    evaluate letting a complete `f_readdir()` pass (`ls`, the `rm -r` walk) build a table, for
    directories that fail §4.6's size check (the 5,000-file `rm -r` of §8.3). Measure on the board
    first, then decide whether it becomes its own issue. The follow-up is noted on
    [#1008](https://github.com/j3m7/sos/issues/1008#issuecomment-7446804723).
12. **Fewer lookups in `mv` and `rm`: yes, as its own issue,
    [#1011](https://github.com/j3m7/sos/issues/1011)** (§10). It divides today's cost by a
    constant whether or not the table lands.

Added by the user on 2026-12-05, after phase 2's decision scan (#1008 comment):

13. **The soak: 24 h on dev-1** with normal use plus a scripted create/mv/rm loop in a 2,000-file
    directory. Shorter than the 72 h proposed, since dev-1 is the only shared board; if it finds
    anything, the soak is extended after the fix.
14. **v0.2.0 doesn't wait for phase 5:** if the soak isn't done at release time, v0.2.0 ships with
    `SOS_FEATURE_DIRTABLE` built but off.
15. **A switch in test builds only:** `sd dirtable on|off|stats` (`SOS_TEST_COMMANDS`), for A/B
    timing and debugging. No setting in Release images unless the soak finds a reason for one.
