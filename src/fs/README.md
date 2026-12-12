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
