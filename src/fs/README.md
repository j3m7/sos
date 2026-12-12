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
- **Readers give way to the log** (`fs_table_yield()`), the rule `files/logreaders.c` keeps over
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
  says console or system: today's `files_write_allowed()`, which no caller can forget now.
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
  `FS_REVOKED`. A rename's destination revokes no one, as in `logreaders.c`.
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

## `fs_gets.c`: one line (pure C)

`fs_gets()`, a helper over `fs_read()` with `f_gets()`'s exact rules in SOS's FatFs build (UTF-8
both ways, no CR conversion): filling stops once fewer than 4 bytes of room are left, so a long
line comes in pieces of `cap - 4` bytes, and invalid UTF-8 is dropped as `ff.c` drops it. Unlike
`f_gets()`, it returns a read error rather than taking it for the end of the file.

## `fs_mem.c`: the backend in memory (host tests only)

An exFAT card as SOS's FatFs backend shows it, so that the layer's tests, and later the callers'
(#1196), give the same results over both: names without case (ASCII), trailing dots and spaces
dropped, names up to 255 UTF-16 units, `FS_NOPATH` for a missing directory on the way, a short
write as `FS_NOSPC`, FAT's 2-second times from 1980, and a file's identity as its first cluster
(0 while empty). The file's head comment lists each choice made where FatFs's answer had to be
read from `ff.c`.

- **Its own lock, on request:** `fs_mem_own_lock(true)` gives the backend with `own_lock` set,
  which then refuses conflicts as FatFs's lock does (16 objects; a writer excludes everything;
  a remove or rename of an open file is `FS_BUSY`), with `logreaders.c`'s release of the log's
  readers. `test_fs_layer_own_lock` runs the layer's tests that way.
- **Limits:** 64 entries (one more is `FS_NOSPC`), files' bytes up to a capacity (1 MiB unless
  set), on the heap.
- **Hooks** (`fs_mem.h`): `fs_mem_reset()`; `fs_mem_fail()`, the nth call of a backend call
  fails with a given code; `fs_mem_calls()`; `fs_mem_set_capacity()`; `fs_mem_put()` and
  `fs_mem_get()`, a file in and back out, directories made as needed; `fs_mem_card_change()`,
  the same card mounted again or another; `fs_mem_set_time()`, the clock that stamps a written
  file when it closes.
