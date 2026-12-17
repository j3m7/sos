# fs: the file layer

`src/fs` is the file layer ([design](../../docs/design/ext4.md) §4): one interface between SOS's
callers and the file system on the card, so that the card can move from FatFs to ext4 without
every caller changing twice. It is built in parts (#1195); each part gets its section here.

It also holds phase 1's ext4 test code (`ext4_*`: lwext4's allocator, the board's block device,
`sd format`'s parameters and the shape check), built only with `SOS_EXT4_TEST`.

## `fs_table.c`: the open-file table (pure C, host tested)

Which files are open: 16 entries (as FatFs's `FF_FS_LOCK` gives today), each one file with the
number of handles that read it and whether one writes it. Readers of one file share an entry.

- **Conflicts:** an open to read is refused while the file has a writer; an open to write while
  it has a writer or a reader that blocks one (`FS_BUSY` in the layer). A new file with every
  entry taken is refused too (`FS_NFILE`). A remove or rename over an open file asks
  `fs_table_busy()` first: ext4 would free the inode under the handle.
- **The identity is the backend's** (`fs_key_t`, two 32-bit halves the table only compares):
  over FatFs where the file's directory entry is, as FatFs's own lock keys its slots; over ext4
  the inode number and generation. However a caller spelled the path (case, `..`, doubled
  slashes), the file's key is the same, so no open slips past another.
- **Readers give way to the log** (`fs_table_yield()`), the rule `fs/fat/logreaders.c` keeps over
  FatFs today: the log writer never waits for a reader. Before it opens, removes, renames or
  cuts a file in `/sys/log`, the file's readers stand aside: an append lets them read on (they no
  longer block a writer, but still block a remove); anything that frees or rewrites what they
  read revokes them as well, and the layer answers their next call with `FS_REVOKED`. The layer
  decides from the writer's path when this applies; readers set no flag, so none can forget one
  (#493). A reader that opens after a yield is an ordinary reader again.
- **Tickets, not pointers:** an open returns a small ticket the handle keeps (the entry, and the
  entry's generations at open). A yield moves the entry's counts and generations in one step;
  a handle whose ticket differs from its entry has stood aside or been revoked, and its close
  takes it off the right count. The table never holds a pointer to a handle (§4.6, rule 2).
- **The card changing:** `fs_table_reset()` empties the table and outdates every ticket (an
  epoch in each), so a close of a handle from the old card does nothing. The handles themselves
  go stale by the layer's mount count.
- **Not here:** each handle's owner (kept in the handle, since readers of one file may have
  different owners) and any lock (the layer's entry lock covers the table, §4.6).

## `fs.c`: the layer (pure C, host tested)

The calls of `fs.h`, over one backend at a time (`fs_backend.h`), chosen at run time by
`fs_init()`. What the layer does itself, so that every backend gets it alike:

- **The entry pair:** every call goes in and out through `fs_enter()` and `fs_leave()`. They
  are empty while only core 0 calls the layer; once core 1 does, they hold the layer's recursive
  mutex (§4.6).
- **The write check:** `fs_open()` with anything but `FS_O_READ`, `fs_remove()`, `fs_rename()`
  (both names), `fs_mkdir()`, `fs_set_times()`, `fs_set_mode()` and `fs_set_owner()` refuse a
  protected path (`path_is_protected()`) with `FS_ACCES` before anything else, unless the cred
  has `FS_CRED_ROOT` or `FS_CRED_SYSTEM` (`fs_may_change()`; the flag, never the uid):
  `files_write_allowed()` asks the same rule first, which no caller can forget now. Who has
  which credential: `files_cred()` and `files_cred_of()` (`src/files`, docs/design/users.md §7).
  `FS_ROOT` is root's, `FS_USER` is "nobody" (uid and gid 65534), every other user has a record of
  their own with no flag. Nothing reads `uid` or `gid` yet, and the backends don't record them
  on a file they make (FatFs shows 0; lwext4 makes every inode with uid 0, and `fs_set_owner()` is the only call that sets one).
- **The table:** files, not directories. An open that the table refuses changes nothing: when
  files are open, the layer asks the backend for the path's key first (`key_of()`) and takes the
  open in the table before the backend creates or empties anything. With nothing open it skips
  that lookup, which costs a directory search over FatFs. A remove or rename (either name) of an
  open file is `FS_BUSY`.
- **A backend with its own lock** (`own_lock`: FatFs, whose lock stays the referee while
  callers move) refuses those conflicts itself before it changes anything. The layer then skips
  the lookups, lets the backend's `FS_BUSY` stand, and enters an open in the table after the
  backend's, from the open's key: `tar x`, its archive open all along, pays no extra lookup per
  entry. Only a path in `/sys/log` is still looked up, for the log's rule.
- **The log's rule:** before an open for writing, a remove, a rename (its source) or a truncate
  of a path in `/sys/log`, the file's readers give way (`fs_table_yield()`): an append lets them
  read on, anything else revokes them, and their next read, seek or `fs_gets()` says
  `FS_REVOKED`. A rename's destination revokes no one, as in `logreaders.c`. With a backend
  that has its own lock, a lookup for the yield that fails (over FatFs it opens the file, and
  needs a lock slot) skips the yield and lets the call run, as `logreaders.c` does today;
  without one, it stops the call.
- **Card changes:** the layer remembers the backend's card id; when it moves on, the table and
  the records are forgotten, and every handle from before answers `FS_STALE` without reaching
  the backend. Closing one is harmless.
- **Owners:** 32 records for open handles, files and directories together (`FS_HANDLES`; more
  is `FS_NFILE`, above FatFs's own 16). Each holds the owner (from the cred), the card id, a
  cookie, and the handle's address, which only `fs_close_owner()` follows. Handles are not linked
  to each other, so a handle dropped on a stale card leaves nothing the layer walks.
- **Handles** are the caller's memory: the layer's part, then the backend's state in storage of
  a fixed size (640 bytes for a file, 128 for a directory, to hold FatFs's `FIL` and `DIR` until
  phase 4). The layer knows an open handle by its address: a copy of one is stale. A file
  handle holds its table key and ticket, whose types are in `fs_types.h`, so `fs.h` doesn't
  include `fs_table.h`: nothing outside the layer reads the table (§4.6, rule 1).
- **The case fold** (`fs_name_fold()`, decision 28): one character folded as the backend
  compares names, from its `name_fold`, for callers that must agree with the card on which
  names are one (`mail_folder_same()`, the shell's patterns) without including `ff.h`. A
  backend without one (ext4's names are case-sensitive), or no backend yet, gives the character
  unchanged. It skips the entry pair: it reads only the backend pointer, set once at start, and
  is called once a character. Phase 4 deletes it with the folding.

## `fs_gets.c`: one line (pure C)

`fs_gets()`, a helper over `fs_read()` with `f_gets()`'s exact rules in SOS's FatFs build (UTF-8
both ways, no CR conversion): filling stops once fewer than 4 bytes of room are left, so a long
line comes in pieces of `cap - 4` bytes, and invalid UTF-8 is dropped as `ff.c` drops it. Unlike
`f_gets()`, it returns a read error rather than taking it for the end of the file.

## `fs_fat.c`: the FatFs backend (the firmware's)

SOS's exFAT card through FatFs, until phase 4 deletes it: each call one FatFs call, or two where
one result hides two causes. `fs_init(&fs_fat_backend)` runs once at start (`main.c`); the
callers move onto the layer one module at a time (#1196), `files.h`'s helpers and `samepath`
first. The FIL and DIR live in the handles' storage (decision 14).

- **Errors** (§4.2's table): `FR_NO_FILE`/`FR_NO_PATH` to `FS_NOENT`/`FS_NOPATH`, `FR_EXIST`,
  `FR_LOCKED`, `FR_TOO_MANY_OPEN_FILES` to `FS_EXIST`, `FS_BUSY`, `FS_NFILE`, `FR_INVALID_OBJECT`
  to `FS_STALE`, `FR_DISK_ERR` to `FS_IO`, `FR_INT_ERR` to `FS_CORRUPT`, `FR_NOT_ENOUGH_CORE` to
  `FS_NOMEM`, `FR_INVALID_PARAMETER` to `FS_INVAL`, `FILES_ROTATED` (a log reader the wraps
  revoked) to `FS_REVOKED`. No card: `FR_NOT_ENABLED` (unmounted), `FR_NOT_READY`,
  `FR_NO_FILESYSTEM` and `FR_INVALID_DRIVE` are `FS_NOCARD`. `FR_WRITE_PROTECTED` is `FS_ACCES`.
- **Asked again:** `FR_DENIED` by a look at the path (`fs_fat_denied.h`): a removal of a
  read-only entry is `FS_ACCES`, of a directory `FS_NOTEMPTY`; a create or write over a
  directory `FS_ISDIR`, over a read-only entry `FS_ACCES`, and otherwise `FS_NOSPC`: the card full and an exFAT directory that can't take
  another entry alike (decision 16), so the backend never counts free space for an error.
  `FR_INVALID_NAME` is `FS_NAMETOOLONG` when a name in the path is over 255 UTF-16 units (a
  character above U+FFFF counting 2), else `FS_INVAL`. A short `f_write()` is `FS_NOSPC` with
  `*put` short, and a seek that can't extend a file open to write is `FS_NOSPC` too.
- **Paths:** FatFs reads some its own way, which the backend refuses with `FS_INVAL` first: one
  without a leading `/` or `\` (relative to FatFs's current directory), a `:` anywhere (a drive
  name, `FR_INVALID_DRIVE`), a control character (FatFs ends the path there).
- **Opens:** `CREATE` is `FA_OPEN_ALWAYS`, with `EXCL` `FA_CREATE_NEW`, with `TRUNC`
  `FA_CREATE_ALWAYS`, with `APPEND` `FA_OPEN_APPEND`. `FA_OPEN_APPEND` creates, so an append
  without `CREATE` checks the file is there first (`f_stat()`) and keeps `FA_OPEN_APPEND`, by
  which `logreaders.c`'s wrap lets the log's readers read on; a reader with `APPEND` seeks to the
  end after opening.
- **The lock:** `own_lock`: FatFs's `FF_FS_LOCK` refuses conflicts while callers move, and the
  wraps keep the log readers' rule under it for everyone. FatFs's lock knows a directory handle
  by the directory's own first cluster, which a remove or rename never matches: an open
  directory can be removed under its handle (the layer's table holds files only).
- **The key:** where the file's directory entry is, as FatFs's lock and `logreaders.c` know a
  file: the sector and the offset in it, from the open FIL, or for `key_of()` from
  `logreaders_entry_at()`, which opens the file to read and closes it (`FS_BUSY` for a file open
  to write). `hi` is the sector's low 32 bits; `lo` the offset (9 bits) with the sector's higher
  bits above it: exact for any card, no folding.
- **Identities** (decision 23): `fs_file_id()` is the FIL's first cluster, 0 while the file is
  empty; `fs_dir_id()` the DIR's, 0 for the root, kept as the directory grows (Lua's listing
  compares it between pages). `fs_stat()` and `fs_readdir()` give 0: a FILINFO has no cluster.
- **Stat and listing:** kind file or directory (exFAT has no links), mode 0644 or 0755, owner
  0. A directory's size is 0, as `f_stat()` gives it today; `fs_dir_size()` is the entry's
  size (0 for the root, whose size FatFs doesn't keep), which `walk_dir_size()` gives `du`. The
  root, or a path ending in `.` or `..`, which `f_stat()` refuses, is opened as a directory to
  check it and answered unnamed, without a date. The FILINFO is on the backend's stack
  (decision 24).
- **Times:** UTC seconds from FAT's date and time (`timeconv_from_tm()`, as `lua_host.c`); a date
  of 0 (a file created and not closed yet) is 0. A close with a time does what `tar.c` does: a
  write of nothing marks the file changed, and the date is pinned (`fattime_pin()`) around
  `f_close()` alone; a date FAT can't hold closes plainly. `fs_set_times()` is `f_utime()`;
  outside 1980 to 2107, `FS_INVAL`. Directories are never stamped (decision 21).
- **Directory places:** `fs_dir_tell()` is the DIR's byte offset (past the last entry set read);
  `fs_dir_seek()` goes there by the cluster chain (`ffx_dir_seek()`). A place at or past the last
  cluster rewinds the DIR, as `lua_held.c` did before it moved onto the layer, and then reads as
  the end, as a place past the last entry inside the last cluster does. Lua's listing
  (`lua_held.c`) keeps the place after each entry and comes back to it this way.
- **Space:** as `sd` counts it: the volume's clusters, and the free ones through
  `freecount_get()` (the watchdog fed). FatFs keeps the count after the first one, so only the
  first call after a mount reads the allocation bitmap.
- **Wraps:** the backend calls `f_open()`, `f_close()` and the rest by their names, and in the
  firmware gets `logreaders.c`'s, `fclose_wrap.c`'s (a close lets go of the file even when its
  sync fails, #494) and `fattime.c`'s wraps, as every caller does.
- **The disk glue** (`fat/disk_ioctl.c`): the link wraps `disk_ioctl`, and `CTRL_SYNC` answers
  `sdcard_sync()`'s result, which the library's glue drops (#494). The rest of the glue is the
  library's (`lib/sdcard/src/glue.c`). `src/fs/fat/` holds FatFs's own code as it moves behind
  the backend (#1198): so far the glue, the link wraps (`logreaders.c`, `fclose_wrap.c`,
  `fattime.c`), `freecount.c`, `ffx.h`, the exFAT rule (`cardfs.c`) and the directory tables.
- **The volume** (`fs_fat_vol.c`, `fs_vol.h`): the backend owns the one `FATFS` (no longer in
  the driver's `sd_card_t`) and mounts, unmounts and formats drive `0:` for `sdcard.c`, which
  opens the card first and says what happened. A mount that fails, or finds a volume that isn't
  exFAT (`cardfs_usable()`), is unregistered before it returns, so no later path call mounts a
  card behind `sdcard.c` (#445); a good one counts a mount (`sdcard_count_mount()`), so the card
  id moves on. The words are FatFs's (`FRESULT_str()` and the FRESULT, as `sd` printed them).
  `fs_volume()` gives the kind, the clusters and, asked, the free ones (`freecount_get()`), and
  the card events reach the directory tables (`dirtable_board.c`). Not in `test_fs_layer_fatfs`'s
  volume tests (`HOOK_VOLUME` is 0 there: the RAM disk is mounted with its own `FATFS`); the
  board runs check it.
- **Names' case** (`fs_fat_fold.c`): `name_fold` is `fs_fat_name_fold()`, FatFs's
  `ff_wtoupper()` for a code point in the BMP and one above it unchanged, as exFAT compares
  names. A file of its own, so that host tests of a caller that folds but reads no card link it
  with `ffunicode.c` alone (`tests/fs_fold_fat.h`).
- **What it can't do:** modes and owners (`fs_set_mode()` and `fs_set_owner()` check the name and
  change nothing), links, an identity from `fs_stat()`, directory dates, an atomic replace
  (`FS_RENAME_REPLACE` is `FS_INVAL`).
- **Tests:** `test_fs_layer_fatfs` runs `tests/test_fs_layer.c` over it on an exFAT RAM disk,
  FatFs wrapped as in the firmware (`tests/fs_layer_fat_hooks.h`); the two tests that set a
  capacity in bytes are compiled out there, and `test_fs_fat` has their versions in clusters
  and what the shared tests don't reach.

## `fs_ext4.c`: the lwext4 backend (host tested; the firmware's, in every image with a card)

The card as ext4 through lwext4 (§5, §15), `own_lock` false: lwext4 has no lock, so the layer's
table is the referee. The card's code gives it the block device it opened, the format
parameters and the shape check's reader (`fs_ext4_attach()`) before `fs_mount()` or
`fs_format()`. The file's head comment lists each choice; in short:

- **Paths are walked by the backend first**, entry by entry, and lwext4 is called only with a
  canonical path (`/a/b`) and a call whose answer is known: lwext4 would make a create's
  missing directories, say yes to a mkdir of a directory that is there, and can fail halfway
  along a path after changing something. Names are case-sensitive and kept as given, up to 255
  bytes; a file on the way is `FS_NOTDIR`. Links and special files are listed and never
  followed or opened (§4.7).
- **Read-only after an error** (decisions 32 to 34): after every lwext4 call the device's
  `write_error` is read, since lwext4 can return `EOK` after its writes were refused. The card is
  then read-only until the next mount (`FS_ROFS`; `fs_ext4_read_only()` says why), the unmount
  writes nothing, and the next mount replays the journal. A later transaction of a call refused
  by the budget, and damage found by a call that writes, do the same. Reads go on: the first
  that needs room in the cache empties it, unwritten, and reads then see the card;
  `fs_ext4_drained()` and `fs_ext4_dropped()` say so for the card's log line.
- **The budget's reserve** (decision 33): a transaction starts only while the bytes lwext4
  holds plus `FS_EXT4_RESERVE` fit the budget (`ext4_mem.h`). `test_fs_ext4 --reserve` measures
  the most one transaction takes over a workload through the layer.
- **Write grouping** (§16, decisions 35 to 46; #1324): calls that write share one journal
  transaction, a group, instead of each paying a commit's 11 card writes. A write, a create, a
  time stamp, `mkdir`, the removal of a short file or an empty directory and a plain rename
  join it; every other writing call commits it first and runs alone. It is committed at a
  limit (`fs_ext4_group_t`: file data in KB, age in ms, changed blocks held; checked after
  each joined call, the age by `fs_background()`), at `fs_sync()` on any handle and
  `fs_sync_all()` (which then have the card's driver finish its open write: the device's
  `flush`), at the close of a written handle in the mode where closes commit, when the
  budget is short of the reserve, and at unmount. A group that holds blocks a removal freed is
  committed before a call that may allocate: lwext4 would hand them out again, and the new
  data would reach the card before the commit that frees them. A failure inside a joined call
  loses the whole group and leaves the card read-only; `fs_ext4_group_stats()` counts what
  was lost for the card's log line. Off: `FS_EXT4_GROUP_OFF`, one transaction a call.
- **Errors:** an `EIO` is `FS_IO` when the card failed a read or write during the call (the
  device's calls are wrapped and counted), `FS_CORRUPT` when lwext4 or SOS's checks found damage.
- **Times:** new inodes and a directory whose entries change take the clock's time inside
  lwext4; a written file is stamped at its sync or close. 1970 to 2038, to the second.
- **Directories** are read by a cursor (inode, generation, the last entry's hash key) in the
  128-byte store, one entry at a time straight into the caller's `fs_stat_t`, in hash order: an
  entry that a creation moves to another block keeps its key, so a listing open across
  creations gives each entry that was there once. `fs_dir_tell()` is the key (64 bits). Only an
  empty directory is removed.
- **A long removal in the background** (decision 29): a file whose blocks reach past 1 MB
  (`FS_EXT4_STEP`) is renamed into `/.removing` and the call returns; `fs_background()`, from
  the card poll, cuts it 1 MB a call until it is gone, and every mount looks there again. The
  directory is the backend's: out of the root's listing, every path into it `FS_ACCES`. Its
  space comes back as the steps run. A step refused backs off (2 calls, doubling to 64), and
  `fs_ext4_removal_refused()` counts the refusals in a row for the card's log line.
- **Replace on rename:** `fs_rename()` with `FS_RENAME_REPLACE` replaces a file in one
  transaction (`ext4_frename_replace()`); the file it displaces goes to `/.removing`, and is
  removed at once when it is short. `fs_mem` replaces too (there is nothing to displace
  later). FatFs can't: `FS_INVAL`.
- **Emptying a long file** (#1297): an `FS_O_TRUNC` open of a file of one name whose blocks
  reach past 1 MB makes a new empty file with its mode, owner and time, and replaces it in one
  transaction; the old one goes to `/.removing`. The file's identity changes (a new inode), and
  its directory's time moves. On a full card, or a file with a second name or flags that keep it
  from being cut (append-only, immutable), it is cut in the call as before. `fs_truncate()`
  refuses a cut that would free more than 1 MB (`FS_INVAL`): a cut keeps the identity, so it
  can't swap.

`test_fs_layer_ext4` runs the layer's tests over it on an ext4 RAM disk, `e2fsck -fn` on every
test's image; the tests split where exFAT's and ext4's rules differ, by `fs_name_fold()`.
`test_fs_ext4` covers what they can't: read-only after write failures, after each allocation of
a spread of calls failed in turn (the background removal's among them), after the budget
refused partway and after damage; the reserve; the volume calls; the background removal,
the replace, and emptying a long file; and grouping: each limit, each mode's close, the syncs,
the freed-blocks rule, a group lost to an error, and allocation failures inside a group. Its
older cases run with grouping off (they count one transaction a call). `test_fs_ext4_cuts`
cuts three workloads through the layer after every block-device write, in each mode and at
the limits' ends: staged files with deletes among them, appends, and files rewritten in place;
every cut is mounted, checked against what a sync had promised, and given to `e2fsck`.

## `ext4_card.c`, `ext4_mem_board.c`: lwext4 on the board (#1271)

An image with a card gives `fs_init()` the ext4 backend (the sources see `SOS_FS_EXT4`). An
image built with `-DSOS_FS_FATFS=ON` gives it FatFs's instead, until that backend is deleted.

- **`ext4_card.c`:** lwext4's block device over the card layer's volume (`sdcard_volume_*()` in
  `files/sdcard.h`), over the first partition when sector 0 has one, else the whole volume.
  - `sdcard.c`'s mount attaches it (`ext4_card_attach()`) before `fs_mount()`, with this board's
    format parameters, cache threshold and budget (`core/memlimit.h`'s `ext4-cache` and
    `ext4-budget`: 8 blocks and 64 KB on the Pico 2 W, 64 and 512 KB on the Plus 2 W; `mem
    limit` changes them in test builds, read at the next mount).
  - Write grouping's settings come from the configuration (`ext4_card_group()`: an unset field
    is the board's default, 16 blocks on the Plus 2 W and 8 on the Pico 2 W), given to the
    backend at each mount and when `sd group` changes one; the group's age clock is the time
    since boot. The card poll's `ext4_background()` asks the loop for a pass at a group's age,
    and logs what a lost group held (`sd: not saved: ...`).
  - Sectors outside the partition are `EIO` and a log line.
  - The watchdog is fed from the layer through a recovery inside the mount (a long call), not on
    every block, so I/O that loops still meets it.
  - `sd format` (#1272): after the layer starts the card (plain, or encrypted with its new key),
    `ext4_card_format_prepare()` writes the partition table (`ext4_part_table()` in
    `ext4_format.c`: one partition from 4 MB to the card's end, type 0x83, as the glue's
    `ext4_part_find()` reads it), clears the partition's first 4 KB and the volume's last sector
    (a computer's backup GPT), and attaches the device with the mount's budget. `fs_format()`
    then makes ext4 inside it (§5.6), the watchdog fed from the layer's reads and writes while
    formatting. A card too small (68 MB plain, 72 MB encrypted) is refused before the question.
  - `sd check` reports what the mount found (§7): the journal replayed or not
    (`fs_ext4_mount_info()`, read from the superblock before lwext4 changes it), writable or
    read-only after an error and why, and the superblock's error flag; `sd check fix` points to
    `e2fsck` on a computer. `sd info` adds a `state:` line. lwext4 keeps the error flag as it
    finds it, as Linux does (lib/lwext4/SOS-CHANGES.md).
  - The card's poll (`sdcard_poll()`) runs `fs_background()` a step at a time while a long
    removal waits, and logs, each once when it starts: read-only after an error, the cache
    dropped unwritten while read-only, a removal held back.
  - A buffer in PSRAM goes through SRAM in the layer (`files/bounce.h`).
- **`ext4_mem_board.c`:** lwext4's allocator on the SOS heap under its own tag, `ext4` in `mem`
  (`HEAP_EXT4`; block-sized blocks `HEAP_BULK`), and its asserts on SOS's fatal path. It is
  shared with phase 1's test command (`ext4_board.c`, `ext4_test_board.c`, `SOS_EXT4_TEST`);
  the two options are one or the other.

## `fs_mem.c`: the backend in memory (host tests only)

An ext4 card as SOS's ext4 backend shows it, so that a host test gives the same results in
memory and on the card: names are their bytes (case counts, and a dot or a space at the end is
part of the name), up to 255 bytes and a whole path under 512; `FS_NOPATH` for a missing
directory on the way and `FS_NOTDIR` for a file on the way; `..` goes up; times in whole seconds
from 1970 to 2038; a file stamped when it is made and when a handle that changed it syncs or
closes, a directory whenever an entry in it changes; an identity (a number and a generation)
from the moment an entry is made, the same from open, stat and a listing; modes and owners kept;
replace on rename; `/.removing` refused. It has no `name_fold`. The file's head comment lists
each rule.

- **Held to ext4 by a test:** `tests/test_fs_diff.c` runs the same random calls through the
  layer on `fs_mem` and on an ext4 RAM disk and compares them call by call (decision 51). A
  rule changed in one backend and not the other fails there, for the calls and names the test
  draws; its head comment lists what it doesn't.
- **What it doesn't model** (a test that needs one runs on the ext4 RAM disk, as a twin through
  `tests/fs_mem_ext4.c`): `lost+found`; listings in hash order (here: the order of its slots);
  space in blocks; the background removal of large files and the new identity of an emptied
  long one; read-only after an error; the memory budget; the size of a directory past a block
  of entries; links; the ext4 backend's own volume calls.
- **Its own lock, on request**, until FatFs goes (§17 step 7): `fs_mem_own_lock(true)` gives
  the backend with `own_lock` set, which then refuses conflicts as FatFs's lock does (16
  objects, the root directory not one of them; a writer excludes everything; a remove or rename
  of an open file is `FS_BUSY`, of an open directory not), with `logreaders.c`'s release of the
  log's readers and its 24 records of readers, and without replace on rename.
  `test_fs_layer_own_lock` runs the layer's tests that way.
- **Limits:** 64 entries unless a target defines `FS_MEM_ENTRIES` (one more is `FS_NOSPC`),
  files' bytes up to a capacity (1 MiB unless set), on the heap.
- **Hooks** (`fs_mem.h`): `fs_mem_reset()`; `fs_mem_fail()`, the nth call of a backend call
  fails with a given code; `fs_mem_calls()`; `fs_mem_set_capacity()`; `fs_mem_put()` and
  `fs_mem_get()`, a file in and back out, directories made as needed; `fs_mem_card_change()`,
  the same card mounted again or another; `fs_mem_set_time()`, the clock that stamps files and
  directories. And for the tests that had FatFs stand-ins (#1198): `fs_mem_fail_from()`,
  a failure that repeats; `fs_mem_read_max()`, short reads; `fs_mem_watch()`, a callback on each
  file call;
  `fs_mem_dirs_open()`, `fs_mem_open_files()` and `fs_mem_write_opens()`, what is open; and
  `fs_mem_set_size()`, a size with no bytes behind it. `fs_mem_reset()` turns them all off.
