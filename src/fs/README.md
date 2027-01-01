# fs: the file layer

`src/fs` is the file layer ([design](../../docs/design/ext4.md) §4): one interface between SOS's
callers and the file system on the card. It was built in parts (#1195) so that the card could
move from FatFs to ext4 without every caller changing twice; since ext4 phase 4 (§17) the card's
backend is ext4 alone, with `fs_mem` for the host tests. Each part has its section here.

It also holds SOS's code over lwext4 (`ext4_*`: the allocator, the board's block device,
`sd format`'s parameters and the shape check), below.

## `fs_table.c`: the open-file table (pure C, host tested)

Which files are open: 16 entries (as FatFs's `FF_FS_LOCK` gave), each one file with the
number of handles that read it and whether one writes it. Readers of one file share an entry.

- **Conflicts:** an open to read is refused while the file has a writer; an open to write while
  it has a writer or a reader that blocks one (`FS_BUSY` in the layer). A new file with every
  entry taken is refused too (`FS_NFILE`). A remove or rename over an open file asks
  `fs_table_busy()` first: ext4 would free the inode under the handle. A rename of an open file to
  another name asks `fs_table_written()`: its readers read on.
- **The identity is the backend's** (`fs_key_t`, two 32-bit halves the table only compares): over
  ext4 the inode number and generation (over FatFs it was where the file's directory entry was, as
  FatFs's own lock keyed its slots). However a caller spelled the path (`..`, doubled slashes), the
  file's key is the same, so no open slips past another.
- **Readers give way to the log** (`fs_table_yield()`), the rule FatFs's link-time wraps kept
  before (`fs/fat/logreaders.c`, deleted): the log writer never waits for a reader. Before it
  opens, removes, renames or cuts a file in `/sys/log`, the file's readers stand aside: an
  append lets them read on (they no longer block a writer, but still block a remove); anything
  that frees or rewrites what they read revokes them as well, and the layer answers their next
  call with `FS_REVOKED`. The layer decides from the writer's path when this applies; readers
  set no flag, so none can forget one (#493). A reader that opens after a yield is an ordinary
  reader again.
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
- **The test of owner and mode** (docs/design/permissions.md §3, §4): every call takes the
  caller's credential and the backend tests it against the owner and mode of each directory on
  the way (search) and of the file (read, write, or execute), with the one comparison function
  `fs_access_ok()` (and `fs_sticky_ok()` for a sticky directory); a refusal is `FS_ACCES`, before
  `FS_BUSY`. A cred with `FS_CRED_ROOT` or `FS_CRED_SYSTEM` (the flag, never the uid: an unflagged
  uid 0 owns nothing of root's) passes all of it but running a file without any execute bit
  (`FS_O_EXEC` with no x bit: `FS_NOEXEC`). `who == NULL` in a backend is no test, for the
  firmware's own calls through the layer. **A card that isn't
  adopted** (docs/design/permissions.md §6; `fs_set_card_owners()` in `fs_vol.h`, set by
  `files/owners.c` at mount, for that card alone): `fs_open()`, `fs_stat()`, `fs_opendir()` and
  every changing call refuse every cred without either flag with `FS_ACCES` (`card_refuses()`),
  whatever the path, and `fs_strerror(FS_ACCES)` gives §6's words while it is mounted. Who has
  which credential: `files_cred()` and `files_cred_of()` (`src/files`, docs/design/users.md §7).
  `FS_ROOT` is root's, `FS_USER` is "nobody" (uid and gid 65534), every other user has a record of
  their own with no flag. A file or directory the backend makes is its maker's: the layer gives
  the backend the cred, and `fs_made_owner()` the uid, gid and mode (FS_MODE_FILE or FS_MODE_DIR,
  or the private ones with FS_O_PRIVATE), which lwext4 writes into the new inode
  (`ext4_fopen_owned()`, `ext4_dir_mk_owned()`). `fs_set_mode()` is the owner's and root's,
  `fs_set_owner()` root's (fs.h). `fs_close_as()` closes a file with a date and a mode, the
  mode by `fs_set_mode()`'s rules and given to the open file: no name is looked up, and over
  ext4 both are the close's one write of the inode. `fs_set_open()` does the same to a file that stays open.
- **The table:** files, not directories. An open that the table refuses changes nothing: when
  files are open, the layer asks the backend for the path's key first (`key_of()`) and takes the
  open in the table before the backend creates or empties anything. With nothing open it skips
  that lookup, which costs a directory search. A remove of an open file, or a rename over one,
  is `FS_BUSY`; so is a rename of one open to write, while readers of the source read on (`clear_to_move()`). The table is the only referee: lwext4 has no lock of its own.
- **Who goes first:** root, the system and the file's owner change a file while other ordinary users
  read it (`may_take()`); the readers' next read or seek says `FS_REVOKED`. Root's and the system's
  readers, the owner's own to the owner, and any writer still make it `FS_BUSY`. A remove, a rename over it or a
  `chown` that is refused takes nothing from anyone (`changed()`).
- **The log's rule:** before an open for writing, a remove, a rename (its source) or a truncate
  of a path in `/sys/log`, the file's readers give way (`fs_table_yield()`): an append lets them
  read on, anything else revokes them, and their next read, seek or `fs_gets()` says
  `FS_REVOKED`. A rename's destination revokes no one, as in `logreaders.c`. A lookup for the
  yield that fails stops the call.
- **Card changes:** the layer remembers the backend's card id; when it moves on, the table and
  the records are forgotten, and every handle from before answers `FS_STALE` without reaching
  the backend. Closing one is harmless.
- **Room kept for root** (permissions.md §11): of the 16 table entries and 32 records the last 4
  and 8 are for root's and the system's opens (`FS_ROOT_FILES`, `FS_ROOT_HANDLES`); an
  ordinary credential's open past the rest is `FS_NFILE` (`fs_table_open_within()` for a file
  that needs an entry of its own; one already open shares its entry). Of the card, the larger
  of 16 MB (`FS_RESERVE_FLOOR`) and 1% is root's, and the same share of its inodes, as the
  backend's `room()` counts them (`fs_room_t`; NULL: no reserve): an ordinary credential's
  `fs_write()`, `fs_seek()` past the end, create and `mkdir` that would cut into it is `FS_NOSPC`. `fs_write()` has no
  credential, so the handle keeps one bit from its open (`fs_file_t.ordinary`). The counts are
  cached (`room` in `fs.c`) and read again at a card change, when the estimate (the cached
  free count less what every credential's calls used since) is within twice the reserve of the
  line, and after 1 MB (counted in blocks, a write at least one) or 64 files, so the cache errs on the side of a fresh read, never of a
  refusal that wasn't owed. A card under 4 times the floor keeps none (tests; `fs_reserve_floor()`
  sets the floor for them).
- **Owners:** 32 records for open handles, files and directories together (`FS_HANDLES`; more
  is `FS_NFILE`, and of those at most 16 distinct files, the table's). Each holds the owner (from
  the cred), the card id, a cookie, and the handle's address, which only `fs_close_owner()`
  follows. Handles are not linked to each other, so a handle dropped on a stale card leaves
  nothing the layer walks.
- **Handles** are the caller's memory: the layer's part, then the backend's state in storage of
  a fixed size: 40 bytes for a file and 24 for a directory, the ext4 backend's state exactly
  (lwext4's `ext4_file` and two fields; a directory is a cursor), which `fs_ext4.c` asserts.
  Neither holds a buffer, so a handle is no DMA target and may lie in PSRAM (`FS_HEAP_FILES`).
  The layer knows an open handle by its address: a copy of one is stale. A file handle holds
  its table key and ticket, whose types are in `fs_types.h`, so `fs.h` doesn't include
  `fs_table.h`: nothing outside the layer reads the table (§4.6, rule 1).
- **Names** are their bytes: case counts, a dot or a space at the end is part of the name, and
  `/` alone separates, as on Linux: `\`, `:`, `"*<>?|`, control characters and invalid UTF-8 are
  bytes of a name (#1426). The layer refuses only a path that isn't absolute (`FS_INVAL`,
  decision 25), in every backend; the case fold (`fs_name_fold()`, decision 28) went in
  phase 4 (§17, step 7).

## `fs_gets.c`: one line (pure C)

`fs_gets()`, a helper over `fs_read()` with the exact rules `f_gets()` had in SOS's FatFs build
(UTF-8 both ways, no CR conversion): filling stops once fewer than 4 bytes of room are left, so a
long line comes in pieces of `cap - 4` bytes, and invalid UTF-8 is dropped as `ff.c` drops it.
Unlike `f_gets()`, it returns a read error rather than taking it for the end of the file.

## The FatFs backend (deleted)

`fs_fat.c` and `src/fs/fat/` (the link-time wraps, the disk glue's sync, the free count, the exFAT
rule) were the firmware's backend until ext4 phase 4 deleted them (docs/design/ext4.md §17,
step 5). The last commit that builds a FatFs image is in §17's risks.

## `fs_ext4.c`: the lwext4 backend (host tested; the firmware's, in every image with a card)

The card as ext4 through lwext4 (§5, §15). lwext4 has no lock, so the layer's table is the
referee. The card's code gives it the block device it opened, the format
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
  holds plus the call's reserve fit the budget (`ext4_mem.h`): `FS_EXT4_RESERVE`, or for a call
  that joins a group `FS_EXT4_RESERVE_JOIN`, with less for a write and an inode's change,
  so that writes can share a group on the Pico 2 W's 64 KB. A write asks again before each block
  it allocates (`write_room_hook()`): without the room it goes on in a transaction of its own, or
  is refused with nothing of that block changed. `test_fs_ext4 --reserve` measures
  the most one transaction takes over a workload through the layer, from a cold cache: what
  only saves a read is given back (`ext4_cache_trim()`): the cache's clean blocks before any
  request the budget would refuse, and those and the blocks waiting for their checkpoint (written
  to their places first) at the start of a call, before the reserve. The heap must give the
  same reserve, or what fs_ext4.h's `FS_EXT4_HOLD_*` say, and it is held until the call's end
  (`ext4_mem_hold()`): blocks may use what `heap_reserve()` keeps for
  others, and what they took of it goes back at the end of the layer's call (`fs_leave()`, the
  backend's `call_done`). The commit of an open group holds
  `FS_EXT4_RESERVE_COMMIT`; refused, the group stays open (`fs_ext4_group_late()` once past its
  age). `fs_sync_for_reset()` and an unmount don't ask.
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
  device's calls are wrapped and counted), `FS_CORRUPT` when lwext4 or SOS's checks found damage. A
  call that found no room because the card failed a write is `FS_IO` too, not `FS_NOMEM`. A mount
  tells the two kinds of `EIO` apart in its words; the code is `EIO` for both.
- **Times:** new inodes and a directory whose entries change take the clock's time inside
  lwext4; a written file is stamped at its sync or close. 1970 to 2038, in
  nanoseconds where the inode has room for them (every card SOS formats). The clock is `fs_now()`, good to
  a microsecond: compare a file's time with that, not with `time()`, which is behind it by a fraction.
- **Directories** are read by a cursor (inode, generation, the last entry's hash key) in the
  128-byte store, one entry at a time straight into the caller's `fs_stat_t`, in hash order: an
  entry that a creation moves to another block keeps its key, so a listing open across
  creations gives each entry that was there once. `fs_dir_tell()` is the key (64 bits). Only an
  empty directory is removed.
- **A long removal in the background** (decision 29): a file whose blocks take more than one
  step is renamed into `/.removing` and the call returns; `fs_background()`, from
  the card poll, cuts it a step a call until it is gone, and every mount looks there again. The
  directory is the backend's: out of the root's listing, every path into it `FS_ACCES`. Its
  space comes back as the steps run. A step refused backs off (2 calls, doubling to 64), and
  `fs_ext4_removal_refused()` counts the refusals in a row for the card's log line. A step
  (`ext4_fs_truncate_step()`) is 1 MB (`FS_EXT4_STEP`), or less when the blocks lie in several
  block groups: each group's bitmap is one more block in the transaction, and the Pico 2 W's
  memory holds few (#1513). An empty directory of many scattered blocks goes to
  `/.removing` too.
- **Replace on rename:** `fs_rename()` with `FS_RENAME_REPLACE` replaces a file in one
  transaction (`ext4_frename_replace()`), with the group that is open, and commits it before it
  returns; the file it displaces goes to `/.removing`, and is
  removed in the same call when it is short, in the next group. `fs_mem` replaces too (there is nothing to displace
  later).
- **Emptying a long file** (#1297): an `FS_O_TRUNC` open of a file of one name whose blocks
  take more than one step makes a new empty file with its mode, owner and time, and replaces it in one
  transaction; the old one goes to `/.removing`. The file's identity changes (a new inode), and
  its directory's time moves. On a full card the first step is cut in the call, for a
  removal too, which makes the room for the rest. A file with a second name, or with flags that
  keep it from being cut (append-only, immutable), is cut in the call. `fs_truncate()`
  refuses a cut that would free more than 1 MB (`FS_INVAL`): a cut keeps the identity, so it
  can't swap.

`test_fs_layer_ext4` runs the layer's tests over it on an ext4 RAM disk, `e2fsck -fn` on every
test's image.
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

An image with a card gives `fs_init()` the ext4 backend; one with no carrier has no file system.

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
  - `sd check` on a mounted card reports what the mount found (§7): the journal replayed or not
    (`fs_ext4_mount_info()`, read from the superblock before lwext4 changes it), writable or
    read-only after an error and why, and the superblock's error flag; `sd check fix` points to
    `e2fsck` on a computer. `sd info` adds a `state:` line. lwext4 keeps the error flag as it
    finds it, as Linux does (lib/lwext4/SOS-CHANGES.md).
  - The card's poll (`sdcard_poll()`) runs `fs_background()` a step at a time while a long
    removal waits, and logs, each once when it starts: read-only after an error, the cache
    dropped unwritten while read-only, a removal held back.
  - A buffer in PSRAM goes through SRAM in the layer (`files/bounce.h`).
- **`ext4_mem_board.c`:** lwext4's allocator on the SOS heap under its own tag, `ext4` in `mem`
  (`HEAP_EXT4`; block-sized blocks `HEAP_BULK`, from the heap's reserve only when nothing else is
  left), and its asserts on SOS's fatal path. The records of the cache's blocks share one block
  from the mount on (`ext4_mem_records()` in `ext4_mem.c`; ext4.md §5.4).

## `fs_mem.c`: the backend in memory (host tests only)

An ext4 card as SOS's ext4 backend shows it, so that a host test gives the same results in
memory and on the card: names are their bytes (case counts, and a dot or a space at the end is
part of the name), up to 255 bytes and a whole path under 512; `FS_NOPATH` for a missing
directory on the way and `FS_NOTDIR` for a file on the way; `..` goes up; times
from 1970 to 2038, with nanoseconds; a file stamped when it is made and when a handle that changed it syncs or
closes, a directory whenever an entry in it changes; an identity (a number and a generation)
from the moment an entry is made, the same from open, stat and a listing; modes and owners kept;
replace on rename; `/.removing` refused. The file's head comment lists each rule.

- **Held to ext4 by a test:** `tests/test_fs_diff.c` runs the same random calls through the
  layer on `fs_mem` and on an ext4 RAM disk and compares them call by call (decision 51). A
  rule changed in one backend and not the other fails there, for the calls and names the test
  draws; its head comment lists what it doesn't.
- **What it doesn't model** (a test that needs one runs on the ext4 RAM disk, as a twin through
  `tests/fs_mem_ext4.c`): `lost+found`; listings in hash order (here: the order of its slots);
  space in blocks; the background removal of large files and the new identity of an emptied
  long one; read-only after an error; the memory budget; the size of a directory past a block
  of entries; links; the ext4 backend's own volume calls.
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
