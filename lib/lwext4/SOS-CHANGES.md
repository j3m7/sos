# lib/lwext4: SOS's copy of lwext4

lwext4, at the commit `UPSTREAM` names, with upstream's `src/` and `include/` at their paths,
less the MBR and partition code SOS doesn't use (`src/ext4_mbr.c`, `src/ext4_partition.c`,
`include/ext4_mbr.h`, `include/ext4_partition.h`): SOS writes the card's partition table
itself (docs/design/ext4.md §5.6). Licence: BSD-3-Clause, but `src/ext4_extent.c` and
`src/ext4_xattr.c` are GPL-2.0-or-later, and `include/misc/queue.h` (BSD-3-Clause) and
`tree.h` (BSD-2-Clause) keep their own notices; each file's header says which. `LICENSE` is
upstream's.

SOS's configuration of lwext4 is SOS's own file, `config/lwext4/generated/ext4_config.h`, not a
change here. With it, extended attributes are compiled out and `src/ext4_xattr.c` isn't built.

To update from upstream, see docs/design/sd-vendor.md §4.

## Changes

Each change is marked in the code with `Changed by SOS` and this file's name.

docs/design/ext4.md §5.2 lists the ones expected; phase 1 (#1188) makes those its measurements
need, and those its fuzzing finds (§5.2, 6).

### `include/ext4_debug.h`: a failed assert goes to the user's handler

docs/design/ext4.md §5.2, 1. Not offered upstream as it is; an option upstream might take.

With `CONFIG_HAVE_OWN_ASSERT`, upstream's `ext4_assert()` printed the file and line and looped
forever: on SOS that stops the main loop until the watchdog resets the board, with no record of
why. Now it calls `ext4_assert_failed(file, line)`, which the user provides and which doesn't
return; SOS's (`src/fs/ext4_mem_board.c`) is the fatal path, which records the message and resets.
The file is `__FILE_NAME__` where the compiler has it, so the image doesn't hold build paths.
SOS's firmware builds set `CONFIG_HAVE_OWN_ASSERT=1`, so asserts stay on whatever `NDEBUG`
says; the host tests keep the C library's `assert()`.

### `src/ext4_fs.c`: a hole where a block must be is EIO, not an assert

Found by fuzzing (`tests/fuzz/fuzz_ext4.c`; the input is
`tests/fuzz/corpus/ext4/crash-hole-assert`). Upstream's issue tracker has no report of it as of
2026-12-11; offer it upstream.

`ext4_fs_get_inode_dblk_idx()` maps a file's block to the volume's. Its callers that pass
`support_unwritten` false (the directory index, the journal's map) need a real block back, and
read it at once. Upstream asserted that on the extent path and gave back 0 on the others (an
empty file, a hole in the block map), which the caller then read as block 0: the boot block and
the superblock. A damaged card could then stop the board at an assert, or have directory code
work on block 0. With the change, every path returns `EIO` for a hole the caller can't take,
and `ext4_fs_indirect_find_goal()`'s lookup, which handles a hole itself, passes true.

### `src/ext4_blockdev.c`, `src/ext4_fs.c`, `src/ext4_balloc.c`: block 0, groups, frees

Found by fuzzing (`tests/fuzz/corpus/ext4/crash-block-zero`); offer upstream.

The cache uses block id 0 for "no block": `ext4_bcache_free()` asserts that a buffer's id isn't
0, but `ext4_block_get()` accepted 0, so a metadata pointer of 0 on a damaged card got a buffer
that asserted when it was let go. The case found: an inode pointing past the volume's end, whose
removal freed that block; its block group didn't exist, and the group's descriptor, read from
beyond the table, named block 0 as the bitmap. With the changes:
- `ext4_block_get_noread()` (and so `ext4_block_get()`) refuses block 0 with `EIO`. The
  superblock, the only structure in block 0 at 4 KB blocks, is read and written directly, not
  through the cache.
- `ext4_fs_get_block_group_ref()` refuses a group past the volume's last with `EIO`.
- `ext4_balloc_free_block()` and `ext4_balloc_free_blocks()` free only blocks of the data area
  (after the first data block, before the end); another number is `EIO`. A run of 0 blocks is
  nothing to do.

### `src/ext4_balloc.c`, `src/ext4_extent.c`: file data only in the data area

Found by fuzzing (`tests/fuzz/corpus/ext4/crash-extent-block-zero`); offer upstream.

A damaged block bitmap showed block 0 free at 4 KB blocks, and the allocator handed it to a file
being appended to. An assert in `ext4_fs_append_inode_dblk()` stopped it; without the assert the
data would have gone over the superblock through `ext4_block_writebytes()`, which bypasses the
cache and so the block 0 check above. Linux guards the same with its "system zone" check. With
the changes:
- `ext4_balloc_alloc_block()` refuses, with `EIO`, a block that isn't in the data area or is one
  of its group's structures (superblock and descriptor copies, reserved descriptor blocks, the
  two bitmaps, the inode table). The transaction is dropped, so the bitmap isn't changed.
  Without flex_bg, which SOS's volumes don't have (§5.5 of docs/design/ext4.md), a group's
  structures are in the group, so the group's own are the ones to check.
- `ext4_balloc_try_alloc_block()` reports such a block as not free, so the caller searches.
- `ext4_extent_get_blocks()` refuses, with `EIO`, an extent covering the block asked for that isn't
  where a file's blocks can be (`ext4_balloc_can_be_files()`: inside the volume, and no superblock
  or group descriptor among them). The block map of a file without extents is held to the same, its
  indirect blocks too, and so are the pointers in an extent tree's index blocks. An extent is asked
  again before its blocks are freed: `ext4_balloc_free_block()` and `ext4_balloc_free_blocks()` hold
  every block to the rule, an attribute block and a block map's own too.
- `ext4_fs_can_be_blocks()` adds the bitmaps, the inode tables and, for every inode but the
  journal's own, the log's blocks (`jbd_holds()`: the first `JBD_RUNS` pieces
  of the log, and the indirect blocks its inode names; a log in more pieces isn't covered past them). It
  reads nothing: `ext4_fs_learn_layout()` reads each group's descriptor once, when the journal
  is started, and sets `plain_layout` if every group begins with its superblock and descriptors,
  the two bitmaps and the inode table, in that order, as each mkfs without flex_bg lays it out. On another
  layout, or with one damaged descriptor, bitmaps and inode tables aren't covered.
- From then on `ext4_fs_get_block_group_ref()` refuses, with `EIO`, a descriptor whose bitmaps or
  inode table can't be where it says: outside its group, on the superblock or the descriptors, or
  on one another. Not with flex_bg, and not in the recovery before it, so such a card still mounts.
- `ext4_block_group_cnt()` and `ext4_blocks_in_group_cnt()` (`src/ext4_super.c`) count from
  `first_data_block`. At 1 KB blocks, where it is 1, a volume whose last group is whole had one group
  more than it has descriptors. Offer upstream.
- `ext4_num_base_meta_clusters()` (`src/ext4_super.c`) counts all of a group's first blocks; at 4 KB
  it gave a quarter of them.

### `src/ext4.c`, `src/ext4_fs.c`, `src/ext4_extent.c`: truncation steps over holes

Found by fuzzing (`tests/fuzz/corpus/ext4/slow-trunc-holes`, `slow-trunc-journal`); offer
upstream.

`ext4_trunc_inode()` cuts a truncation into steps of `CONFIG_MAX_TRUNCATE_SIZE` counted from the
file's size, one transaction each. A damaged inode claiming a size far past its blocks was
removed in one transaction per megabyte of holes: 20 s on the host for one removal, inside one
call. And for a block-mapped file, `ext4_fs_truncate_inode()` looked up every block between the
two sizes, holes included. With the changes:
- `ext4_fs_mapped_end()` (with `ext4_extent_mapped_end()` for extents) gives an upper bound of
  the block after the last mapped one: the rightmost extent's end, or for a block map the
  rightmost non-zero pointer at each level, in at most three block reads.
- Each step starts from that bound when it is below the size, so the steps number at most the
  extents plus the mapped data in steps; the last step sets the size as before.
- The block map's release loop stops at the bound.
- A step that leaves blocks mapped past the size it set (found by fuzzing,
  `tests/fuzz/corpus/ext4/slow-trunc-stuck`: a damaged map the truncation can't free) ends the
  removal with `EIO`, rather than stepping down from that block a megabyte at a time.
- `ext4_fs_truncate_inode()` counts blocks in 64 bits (found by fuzzing,
  `tests/fuzz/corpus/ext4/slow-trunc-wrap`). In 32, a damaged size wrapped the old count below
  the new one, and the block map's release loop ran for about 4 billion blocks. Nor does it add to
  the size: within a block of 2^64 the sum wrapped to no blocks, and none were freed.
A sparse file SOS made (none so far) is removed in fewer transactions the same way.

A file's blocks may also reach past its size: another system preallocated them (`fallocate -n`). A
truncation, an emptying open and a removal cut from where they end (`ext4_fs_cut_from()`), in the same
steps; the size stays the smaller of the old and the new one. For a directory it is the size, as
before. `tests/test_ext4_alloc.c`.

### `src/ext4_fs.c`: a directory shorter than its blocks gets no new one

A directory's new block goes after its size. With a size below its blocks (a damaged card: SOS writes
both in one transaction) that was a block it had, and the new, empty one was written over the names in
it. `ext4_fs_append_inode_dblk()` now asks where a directory's blocks end (`ext4_fs_mapped_end()`) and
returns `EIO` if that is past the size. Offer upstream. `tests/test_ext4_alloc.c`.

### `src/ext4_dir.c`: a linear walk of a directory stops at 64 blocks

Found by fuzzing (`tests/fuzz/corpus/ext4/slow-dir-linear`); offer upstream as an option.

A lookup in a directory without an index, or with one found damaged (lwext4 then clears the flag
and searches linearly), read every block of the directory in one call: 13 s on the host for a
damaged directory whose extent claimed thousands of blocks, minutes on the board. On the volumes
SOS mounts a directory past one block has an index: lwext4 indexes every directory it makes, and
Linux and SOS (the next section) index one when it grows a second block. So `ext4_dir_find_entry()`
and `ext4_dir_add_entry()` refuse, with `EIO`, a linear walk of more than `EXT4_DIR_LINEAR_MAX` (64)
blocks; indexed lookups are unchanged.

### `src/ext4_dir_idx.c`, `src/ext4_dir.c`, `src/ext4.c`: a directory gets its index when its block is full

Linux makes a directory without an index and gives it one with its second block; lwext4 added plain
blocks to such a directory. Now `ext4_dir_add_entry()` gives it an index when its only block is full
(`ext4_dir_dx_convert()`): the names go to a second block, the first becomes the root, and the new
name is added through the index. A block that isn't sound is `EIO`, with nothing changed. One that
doesn't begin with `.` and `..` or has a record in use without a name, and a volume without the
feature, get a plain block as before. No block is added to a directory whose size isn't whole blocks:
`EIO`. Offer upstream.

A directory that has more plain blocks already stays without an index. With `EXT4_DIR_LINEAR_MAX` of
them, all full, it takes no more names: `ENOSPC`. `ext4_dir_room_for()` says so before a create, a
link or a rename changes anything, and asks `ext4_dir_dx_takes()` for a directory with an index. A
file put in another's place needs no more room there than the old name had.

### `src/ext4_dir.c`: a hole in a directory is EIO

Found by fuzzing (`tests/fuzz/corpus/ext4/slow-dir-holes`); offer upstream as an option.

`ext4_dir_iterator_seek()` skipped a hole in a directory, block by block. A directory whose size
a damaged card had set to 3.7 GB took one listing call through millions of blocks: 8 s on the
host, far more on the board, inside one call (docs/design/ext4.md §4.6: every call bounded).
Neither lwext4 nor Linux writes a directory with holes, so a hole is `EIO` here. Upstream's
skipping matches Linux's reading of plain directories, which SOS doesn't need: it mounts only
volumes of its own shape (§5.5).

### `src/ext4.c`, `include/ext4.h`: replace on rename (`ext4_frename_replace()`)

docs/design/ext4.md §5.2, 3. Upstream's `ext4_frename()` refuses an existing destination
(`EEXIST`), so a file can't be replaced in one step, and a cut between removing the old file and
renaming the new one leaves neither name. `ext4_frename_replace(path, new_path, displaced)`
does it in one transaction: the file at `new_path` moves to `displaced`, the file at `path`
takes its place, and `path` goes. The old file is moved rather than removed because removing a
file longer than one truncation step takes several transactions (below), which can't sit inside
the rename's; the caller removes `displaced` afterwards: SOS's backend names it in its removal
directory, which it looks in at every mount, so one a cut left is removed then. Only files: a directory on either side is `EISDIR`. No destination: a
plain rename. The same file on both names: nothing. Not for upstream as it stands (the displaced
name is SOS's way); upstream would want a rename that frees the old file in the same
transaction when it is short.

### `src/ext4.c`: a long truncation's steps written one at a time

docs/design/ext4.md §5.2, 7 and §9.1. `ext4_trunc_inode()` cuts a truncation or removal longer
than `CONFIG_MAX_TRUNCATE_SIZE` into one transaction per step, but kept every step's records in
memory until the journal filled: a fragmented file at 1 KB blocks held 62 cache blocks. After
each step's transaction now, `ext4_block_cache_flush()` writes its blocks, the journal lets go of
their records, and the memory held stays one step's. SOS sets the step to 1 MB
(`config/lwext4/generated/ext4_config.h`). Offer upstream as an option.

### `src/ext4_fs.c`, `src/ext4_extent.c`, `src/ext4.c`: a truncation step bounded by block groups

docs/design/ext4.md §12, 33 (#1513). A step of `ext4_trunc_inode()` was
`CONFIG_MAX_TRUNCATE_SIZE` of the file wherever its blocks were. Each block group they lie in
puts its bitmap in the transaction, so a megabyte scattered over a card took more memory than SOS
gives lwext4. `ext4_fs_truncate_step()` says how far one transaction may cut: at most that size,
and at most `EXT4_TRUNCATE_STEP_META` bitmaps and descriptor blocks, with those of the extent
tree's blocks the cut frees (`ext4_extent_at_or_before()`); always at least one block. A
truncation that takes one such step stays in the caller's transaction, as one below the size did.
A directory's removal stays one transaction whatever its blocks: `ext4_dir_cut()`, which the
backend calls first, shortens a long empty one a step at a time, its index flag cleared so that
what is left is a sound directory at every step. (One of over 64 blocks takes no lookup without
its index, above: the caller moves it out of reach first.) Offer upstream as an option.

### `src/ext4_extent.c`: a cut that starts in a hole

Found in review (#1513); offer upstream. `ext4_extent_remove_space()` did nothing when `from`
lay in a hole, before the first extent or between two: a sparse file's blocks past it stayed
mapped after a truncation, and leaked when the file was removed. It starts at the next extent now.

### `src/ext4_extent.c`: which blocks are joined in one extent (`ext4_ext_insert_leaf()`)

SOS's fix, a candidate for upstream.

A new block joins the extent beside it when both are written, or both unwritten
(`ext4_ext_can_append()`, `ext4_ext_can_prepend()`). An extent joined at its front starts at the new
block, in the file and on the volume, and the keys in the index blocks above follow it, as they do for
a new extent.

`tests/test_ext4_joins.c`: files with holes and unwritten ranges made by e2fsprogs' `debugfs`,
written at chosen and at random places and compared with a plain copy.

### `src/ext4.c`: a commit's error is returned

Found by fuzzing (`tests/fuzz/corpus/ext4/slow-dir-rm-name`); offer upstream.

`ext4_trans_stop()` returns the commit's result, and every caller in `ext4.c` dropped it. A
commit that fails (a card write error, or a damaged journal) frees the transaction with its
changes, so the call reported success for changes that were gone. `ext4_dir_rm()` then found
the same entry again and removed it again, without end: minutes on the host. Every caller now
returns the error. In `ext4_fwrite()` a failed commit reports no bytes written; the open file's
position and size are then ahead of the volume, so the file layer has to stop trusting a mount
after such an error (a phase 3 item, docs/design/ext4.md §9).

### `src/ext4.c`: a directory removal that leaves its entry is EIO

Found by fuzzing, with the change above; offer upstream.

`ext4_dir_rm()` walks a directory by position but removes each entry by name. In a damaged
directory (two entries with one name) the name finds the other entry, and the walk would come
back to this one and free its inode again. After the unlink, the entry under the walk must show
inode 0 (the removal clears it in the cached block both share); otherwise `EIO`.

### `src/ext4.c`: only an empty directory is removed

SOS's rule (docs/design/ext4.md §5.2). `ext4_dir_rm()` returns `ENOTEMPTY`, before it changes
anything, for a directory with an entry other than `.` and `..`; upstream's removes the tree under
it. `ext4_dir_is_empty()` gives the same answer by inode number, for the file layer to ask first: 256
blocks at a time, `EAGAIN` between them, so that its caller can do something in between.
The walk of the tree is left as it was, and no longer goes down. The directory the name is taken from
is the one the path led through, not what `..` says.

### `src/ext4_balloc.c`, `src/ext4_ialloc.c`: freeing what is free is EIO

Found by fuzzing, with the changes above; offer upstream.

`ext4_balloc_free_block()` and `ext4_balloc_free_blocks()` cleared bitmap bits without
looking, so a damaged extent that maps a free block, a group's structures, or another file's
block counted it free twice and dropped it from the cache. Each block must be in use and pass
`ext4_balloc_is_data()`; otherwise `EIO`, before anything changes in that group.
`ext4_ialloc_free_inode()` likewise refuses an inode its bitmap shows free.

### `src/ext4_journal.c`, `include/ext4_journal.h`: the journal's errors are returned

docs/design/ext4.md §5.2, 2, and decisions 32 to 34; `tests/test_ext4_journal_nomem.c` checks
it. Offer upstream.

- Allocation failures. Building the revoke tree, replaying a block and rolling a transaction's
  blocks back asserted when memory ran out, and an assert resets SOS's board. Each now returns
  `ENOMEM`. Recovery ends at the first error and runs the replay only after the revoke pass
  succeeded; the revoke tree is freed either way. A rollback that can't get its block leaves the
  block's record with the older transaction whose buffer it holds, as a finished one does;
  freed with the failing transaction, the record left that buffer pointing at freed memory.
- Recovery that leaves a block unreplayed. A block the replay couldn't read or write was
  skipped, and `ext4_recover()` returned `EOK` and cleared the needs-recovery flag, so the
  volume was left with half a transaction (the test found a block claimed twice). The first
  such error now ends the replay, is returned, and leaves the flag set for the next mount.
- Checkpoint writes that fail. A transaction's blocks are written to their places after it
  commits; a failed write was counted as written, the log's tail moved past the transaction,
  and its change was lost with no error. Now a failed write sets the journal's error: the tail
  doesn't move, no further transaction commits, and `ext4_journal_stop()` returns the error
  with the needs-recovery flag still set, so the next mount replays the log (decision 34).
- Log and replay writes that fail. `ext4_bcache_free()` drops the result of the write it makes
  when a dirty block is let go. The journal's own blocks (descriptor, data, revoke, commit) are
  written there, so a commit went on after one of them hadn't reached the log; and so are the
  replayed blocks, so a recovery cleared the needs-recovery flag with a block still not in its
  place. `jbd_block_write_set()` writes the block itself, returns the error and drops the block:
  the commit fails, or the recovery ends with the flag set. `ext4_bcache_free()` is as it was: a
  read that lets go of a block left dirty while writes are refused is no failure. A block of the
  log that a damaged volume also has as one of its own, in use or in a transaction, ends the
  commit with `EIO` (`a_block_of_the_log_in_a_directory` in `tests/test_ext4_checks.c`).
- The journal's superblock. A write of it that failed after a commit or a checkpoint was dropped,
  and the card's copy went on naming an older start of the log. The journal keeps that error now,
  as a checkpoint's, and `ext4_recover()` returns it. (`log_write_faults()` in the same test;
  `a_replay_that_cant_write_ends_the_mount` and `a_recovery_returns_every_failed_write` in
  `tests/test_ext4_checks.c`.)
- The flush's buffer. Writing a transaction's blocks from the log at the journal's stop needed
  a block-sized allocation then. It is now allocated by `ext4_journal_start()`, which fails
  with `ENOMEM` before writing anything, and freed at the stop (decision 33: as Linux does, the
  memory a commit needs is taken before it starts). With SOS's write-back off every block is
  written as its transaction commits, so the stop never has a block to flush; the path is kept
  correct, not tested.

### `src/ext4_journal.c`: what recovery reads from the log is checked

`tests/test_ext4_checks.c` checks it, against logs written by hand and by e2fsprogs. Offer
upstream. A failed check ends the recovery with `EIO`; the needs-recovery flag stays.

- A revoke block's count includes its header and lies in the block. With journal checksums lwext4's
  own writer counts the block's tail in, Linux's doesn't: both are taken, and the tail is never
  read as a record of a full block.
- A superblock in the log (block 0) has the layout of the mounted one, on which the block cache
  and the journal were set up (`jbd_same_layout()`): sizes, groups, inodes, the journal's inode, the
  features. What a mounted volume changes in it may differ: free counts, times, the large_file
  bit, and the volume's size, which Linux can grow while it is mounted; it then fits the partition
  and has its groups' inodes. With 1 KB blocks the superblock is block 1, which upstream replayed as
  any other block and then wrote over with the mounted one: block 1 is checked and taken as block
  0 is at 4 KB, and a logged block 0 is refused.
- A pass over the log ends once it has gone over more blocks than the log has.

SOS's mount also looks at the volume's shape again after a replay (`src/fs/fs_ext4.c`), and
refuses a journal whose start lies outside it (`src/fs/ext4_shape.c`).

### `src/ext4.c`, `include/ext4.h`: a transaction that doesn't start ends the call

docs/design/ext4.md decision 33. The first half is a fix to offer upstream; the hook is SOS's.

Every writing call in `ext4.c` started its transaction and dropped the result. When the start
failed (no memory) the call went on without a transaction, and its changes reached the volume
outside the journal, where a cut can leave them half done. Each call now returns the error
before it changes anything. A truncation that commits in steps returns the error if the
caller's transaction can't be started again after them.

`ext4_trans_start_hook`, if set, is asked before each transaction starts; a result other than
`EOK` refuses it and the writing call returns that result. SOS's backend uses it to refuse a
transaction when the memory left is below the reserve a commit needs, so that a commit doesn't
fail for memory halfway.

### `src/ext4_blockdev.c`, `src/ext4_trans.c`, `src/ext4.c`, `src/ext4_journal.c`: no writes after an error

docs/design/ext4.md decisions 32 and 34; `tests/test_ext4_journal_nomem.c` (the removal with
each allocation failed) checks it. Offer upstream: Linux's journal abort does the same.

lwext4 kept writing after an error inside a transaction, and what it wrote was half a change:

- An abort rolls back only the blocks an older transaction also holds; a block the aborted one
  changed first stays changed, and dirty, in the cache. With write-back on (`ext4_dir_rm()`
  turns it on), the call's own closing flush wrote it to the card.
- A block that couldn't join its transaction (`jbd_trans_set_block_dirty()`, ENOMEM) was left
  out of it, most callers drop that result, and the transaction committed without the change,
  which the flush then wrote outside the journal. The test found a block bitmap so written: a
  block marked used that nothing owns.

Now the block device's `write_error` refuses every write (`EROFS`) after any of: an abort of a
transaction that marked a block dirty (`ext4_fs.trans_changed`), a block that couldn't join its
transaction, a commit that failed, or an error the journal keeps (`jbd_journal_fail()`). A
refusal before any change (the budget's hook, a name that exists) leaves the card writable. The
next mount clears it. Since lwext4 drops some results (a flush's, among others), a call can
return `EOK` after its writes were refused: the caller reads `write_error` after each call, and
lets the mount go with `ext4_umount_drop()` (below) if it is set. `ext4_umount()` does the same
itself when the device refuses writes (it returns `EROFS`), and when the card fails the
superblock's write, its last one (it returns that error): it would otherwise fail halfway and leave
the mount registered.
The next `ext4_mount()` took that one for its own, whatever card was in by then, and wrote the old
card's superblock to it. A volume that isn't mounted is `ENODEV`. Offer upstream: letting go on
that failure. The test is `an_unmount_whose_writes_fail_lets_go` in `tests/test_fs_ext4.c`.

A full card mustn't count as an error. A create allocated its inode before finding no block for
the directory or the parent's growth, so `ENOSPC` came after a change and the card would refuse
writes. A call that adds names (`ext4_room_to_add()`) is now refused with `ENOSPC` before
it changes anything unless there are a free inode and 16 free blocks for each name it adds: a
create's missing parents, checked at the first, and both of `ext4_frename_replace()`'s names
(a new directory's index root and leaf, the parent's growth, an index split, extent nodes down a
deep tree). On a nearly full card (under 64 KB free at 4 KB blocks) a create is so refused a
little early; writing to an existing file isn't affected.

### `src/ext4.c`: a directory full of subdirectories is EMLINK

A directory's link count is 2 and one for each subdirectory, in 16 bits. At 65,000
(`EXT4_LINK_MAX`) upstream sets the count to 1 and turns on the volume's `dir_nlink` feature,
which `sd format` leaves off and SOS's shape check refuses (docs/design/ext4.md §5.5): the next
mount refused the whole card. Now a create or a rename that would take a directory's count
there, or that finds it at 1, is `EMLINK` before anything changes (`ext4_room_for_subdir()`), as
on Linux for a volume without the feature: 64,997 subdirectories at most, one fewer than Linux
allows, since lwext4 sets the feature on reaching 65,000 and Linux only past it. A subdirectory's
rename within such a directory is refused too, since the new name is added before the old one goes. Offer upstream:
the check for a volume without the feature. The test is `a_directory_full_of_subdirectories` in
`tests/test_fs_ext4.c`.

### `src/ext4.c`, `src/ext4_journal.c`, `src/ext4_bcache.c`: unmount without writing

docs/design/ext4.md decisions 32 and 34. SOS's addition.

After an error inside a transaction the card is read-only until the next mount, and that
unmount must write nothing: not the cache's dirty blocks, not the journal's stop, not the
superblock. `ext4_umount_drop()` frees the open transaction, the journal's transactions and
block records (`jbd_journal_drop()`: every buffer first, then every record, since a record
holds buffers of several transactions) and every cached block
(`ext4_bcache_drop_all()`), with no I/O, and lets go of the mount and its block device. A
mount that failed leaves nothing to let go (`ENODEV`). The
journal's needs-recovery flag stays as the card has it, so the next mount's recovery finishes
whatever the log holds.

### `src/ext4_blockdev.c`, `src/ext4_bcache.c`, `include/ext4_blockdev.h`, `include/ext4_bcache.h`: room for reads while writes are refused

docs/design/ext4.md decision 32 (amended 2026-12-14); `tests/test_fs_ext4.c`
(`readonly_after_write_failure`, and every read-only case of `allocation_failures`, which
compares what is cached with the card after the drain) checks it.

While `write_error` refuses writes, a dirty block can't go home, and the cache made room for a
read only by writing one: once the failed transaction's dirty blocks filled the cache (7 of 8
after a failed mkdir), every read that needed another block failed with `EROFS`.

Now, the first time a read needs room (`ext4_block_cache_shake()`) while writes are refused,
the whole cache goes, unwritten (`ext4_block_drain()`), so that what is cached matches the card
rather than a mix of the card and a transaction that will never reach it. Clean blocks go too:
a failed call can leave a changed block clean (`ext4_trans_set_block_dirty()` failing, an error
path that lets a block go unmarked). Blocks not in use go at once; those in use are marked
`BC_DROP` and go when let go (`ext4_bcache_free()`), as does any block dirty after the drain. A
block the journal waits on hears that its write failed, as from a failed flush. Nothing is
dropped until a read needs the room. The device says it happened (`drained`) and counts the
dirty blocks of the volume it dropped (`dropped_dirty`; journal blocks aren't counted), both
cleared when it is opened, for the caller's log line. The drain can happen inside the call that
met the error, which may go on changing blocks after it; the caller clears `drained` when that
call ends (SOS's backend does), so that the next read that needs room drains again. The next mount's recovery is unchanged:
it replays from the log, not from the cache.

### `src/ext4_fs.c`, `src/ext4_mkfs.c`, `include/ext4_fs.h`: a time hook

docs/design/ext4.md §5.2, 4. Offer upstream (lwext4 has no time source at all).

A new inode's access, change and modification times were 0, and so was the superblock's making
time. `ext4_time_hook`, if set, gives the time they take, and the creation time
too where the inode has room for it. Without it they stay 0. Later times are the file layer's
to set (§4.4). lwext4 writes no epoch bits, so from 2038 Linux reads its times as before 1970;
a limit kept for now.

### `src/ext4_inode.c`, `include/ext4_types.h` and the calls that set or give a time: nanoseconds

#1782. Offer upstream with the time hook.

lwext4 read and wrote only the 32-bit seconds of an inode's times. A file with nanoseconds
from Linux kept them when lwext4 gave it a new time, so the result was neither. Times are now a
`struct ext4_time` of seconds and nanoseconds everywhere: the hook (one reading of the clock), the
inode's setters and getters (which take the superblock, to see whether the inode has the extra fields,
`extra_isize`), `ext4_*time_set()`, `ext4_*time_get()`, `ext4_inode_mtime_set()` and
`ext4_inode_stamp()`. A new inode's `extra_isize` is set before its times. Nanoseconds of 1e9 or more
(a damaged inode) read as 0. The epoch bits are written as 0 and not read, as before (above).

### `src/ext4_mkfs.c`, `include/ext4_mkfs.h`: the directory hash's seed from the caller

docs/design/ext4.md §5.2, 5. Offer upstream.

`ext4_mkfs()` wrote the same four constants as every volume's hash seed, so anyone could
make names that land in one hash bucket. `ext4_mkfs_info` gains `hash_seed`: the caller's
words, or the old constants if all four are 0. `sd format` is to give random words (#1272);
the tests give none.

### `src/ext4_fs.c`: a new inode's generation

Found while adding the accessors below; offer upstream.

Every inode lwext4 made had generation 0, so the inode number and generation (what NFS and SOS's
file layer use to tell files apart, docs/design/ext4.md §4.1) named a file and whichever file
had that inode before it alike. A new inode now takes its slot's previous generation plus one.
Linux uses a random number instead; either differs from the last occupant's.

### `src/ext4.c`, `include/ext4.h`: accessors for a backend with its own cursors

docs/design/ext4.md §15. SOS's addition.

SOS's directory handle has 128 bytes for the backend, and `ext4_dir` (about 300) holds a whole
entry. The backend keeps the directory's inode, generation and an offset instead, and needs:

- `ext4_mount_fs()`: the mount's `struct ext4_fs`, for `ext4_fs.h`'s calls;
- `ext4_inode_generation()`: an inode's generation, by number;
- `ext4_dir_entry_at()`: the first used entry at or after an offset, its name written into the
  caller's 256 bytes, and the offset to look from next. The offset's block is read from its
  start. An offset given before the directory changed can fall inside a newer, longer record.
  Read there directly, the call returned `EIO` or a wrong entry. This is what Linux's readdir does
  when a directory changes under it.

### `src/ext4.c`: a directory stamped when its entries change

docs/design/ext4.md §4.4. Offer upstream with the time hook.

Linking or unlinking a name left the directory's modification and change times as they were
(upstream's TODO: lwext4 had no clock). With `ext4_time_hook` set, both now take its time, in
the transaction that changes the entry: a create, a removal, a rename (both directories, the
source's in `ext4_remove_orig_reference()`) and a new directory's parent. Without the hook
nothing changes.

### `src/ext4.c`, `include/ext4.h`: an inode's modification time, by number

docs/design/ext4.md §4.4. SOS's addition.

`ext4_mtime_set()` finds the inode by its path, but a file open for writing is known by its
inode, and its path may have changed since it opened (its directory renamed). The file layer
stamps a written file when it closes, so `ext4_inode_mtime_set()` sets the modification time of
an inode by number, in a transaction of its own; the change time becomes the time hook's.

`ext4_inode_stamp()` is the same call with a fourth argument that says what to set: the
modification time (`EXT4_STAMP_MTIME`), the permission bits (`EXT4_STAMP_MODE`, the bits in its
low 12), or both. A close that gives a file a mode (`fs_close_as()`) sets both through one
reference to the inode, written once in the one transaction. `ext4_inode_mtime_set()` calls it
with the time alone.

### `src/ext4_fs.c`: new files 0644, new directories 0755

docs/design/ext4.md §4.5. SOS's default; not for upstream.

lwext4 made files 0666 and directories 0777, as if no umask applied. SOS makes them as a umask
of 022 gives on Linux, the modes the FatFs backend reports, so a card read on a computer gives
nobody else write access. Symbolic links stay 0777 (SOS makes none).

### `src/ext4_fs.c`, `src/ext4.c`, `src/ext4_mkfs.c`, `include/ext4_fs.h`, `include/ext4.h`: a create takes its owner and mode

docs/design/ext4.md §5.2, 10; docs/design/permissions.md §3. Offer upstream as an addition.

Every inode lwext4 made had uid and gid 0 and the fixed mode above; a caller that wanted
another owner set it with `ext4_owner_set()` and `ext4_mode_set()`, each in a transaction of its
own, so for a moment, and after a power cut for good, the file had root's owner and the default
mode. `ext4_fs_alloc_inode()` gains `owner` (`struct ext4_inode_owner`: uid, gid and the bits
of 07777), written into the new inode with its other fields; NULL keeps the defaults above
(`ext4_mkfs()` passes NULL). `ext4_fopen_owned()` and `ext4_dir_mk_owned()` are
`ext4_fopen2()` and `ext4_dir_mk()` with an owner, which reaches the allocation through
`ext4_generic_open_owned()` (upstream's `ext4_generic_open2()`, which stays as the same with
none): the inode, its owner and mode, and the entry naming it are one transaction. A directory
the open makes on the way takes the same owner, with execute added where the bits give read.
Symbolic links keep 0777.

### `src/ext4.c`: a name of 255 bytes

Found by the file layer's tests over the backend (#1267); offer upstream.

`ext4_path_check()` looked for a name's end in its first 255 bytes only, so a name of exactly
255 bytes (the longest ext4 holds, `EXT4_DIRECTORY_FILENAME_LEN`) read as no name at all: an
open or a create of it was `ENOENT`. It now looks at one byte more.

### `src/ext4_dir_idx.c`, `src/ext4_extent.c`, `src/ext4_journal.c`: blocks taken without reading are zeroed

Found by the nightly MemorySanitizer run (#1284). Offer upstream.

Several places took a block from the cache without reading it, filled in part of it, and wrote
the whole block, so the rest went to the card holding stale heap:

- the dx root and its first leaf (`ext4_dir_dx_init`);
- a leaf added by a dx split (`ext4_dir_dx_append_block`);
- the journal's commit, descriptor and revoke blocks;
- a new extent block, from a split or from growing the tree's depth.

Each is now zeroed across the block size first, as Linux does at the same places. The other
no-read sites already fill their whole block.

### `src/ext4_dir_idx.c`, `src/ext4.c`, `include/ext4_dir_idx.h`, `include/ext4.h`: a listing in hash order

docs/design/ext4.md §15. SOS's addition; Linux's readdir of an indexed directory works the same
way.

`ext4_dir_entry_at()` gives entries by offset. A creation that splits an index leaf moves half
of its entries to a new block at the end, so a listing open across creations met them again.
`ext4_dir_entry_after()` (and `ext4_dir_entry_after_key()` on an inode reference) gives the used
entry with the smallest key (major hash, minor hash, inode) after a cursor: it walks the index
from the leaf the cursor's hash leads to, scanning each leaf and hashing its names, and goes on
to the next leaf only while that leaf could hold a smaller key (its first hash, the low bit
marking a leaf that continues the previous one's hash, isn't past the best found). A directory
without an index, or with one that can't be read, is scanned block by block, up to the linear
walk's 64 blocks. An entry keeps its key when it moves, so a cursor by key gives each once.

**The next entries of a leaf are remembered (#1335).** Hashing the leaf's names again at every
step was over half of a listing's time on the Plus 2 W while the directory was in the cache
(docs/design/ext4.md §9.5). One static window (`dir_win`, 1 KB, for all listings) holds the
64 smallest keys after a cursor in one block, sorted, so a leaf is hashed once for up to 64
entries. When no other leaf can hold a key between the cursor and the next leaf's first hash
(`sole`), the steps inside it don't walk the index either. The window is forgotten when its block
changes: `ext4_trans_set_block_dirty()` calls `ext4_dir_idx_block_changed()`, as does the
journal's rollback, which copies an older content back; `ext4_mount()` forgets it whatever it
holds. It is also tied to the directory's inode, its generation (a directory removed and made
again on the same inode) and its size (one without an index grows by a block without changing its
others), and only the leaf the cursor's hash leads to can be `sole`. It isn't used while writes are
refused, since a failed call can leave a cached block changed without marking it. **A new place
that changes a directory block must go through `ext4_trans_set_block_dirty()`.**

`ext4_dir_dx_next_block()`, which the walk calls on every step, now refuses an index node it
loads whose limit isn't its block's, or whose count is 0 or past that (`EXT4_ERR_BAD_DX_DIR`),
instead of reading past the block; upstream trusted it. A step that has gone over more leaves than
the directory has blocks refuses the index too: it names some twice.

### `src/ext4_fs.c`: the superblock's state bits as Linux keeps them

docs/design/ext4.md §7 (#1271). Upstream wrote the state as `ERROR_FS` at every mount and as
`VALID_FS` at a clean unmount, using the error bit to mean "mounted": after any reset the volume
said it had errors, and a clean unmount wiped an error Linux or `e2fsck` had recorded. Now, as
Linux does (`ext4_setup_super()`), the error bit is left as it was, so `sd check` can report it,
and the clean bit is cleared while mounted only on a volume without a journal; with one (SOS's),
the needs-recovery flag says the volume wasn't unmounted, and `e2fsck -p` on a computer replays
the journal without a full check. An unmount sets the clean bit and keeps the error bit.

### `src/ext4_journal.c`, `include/ext4_journal.h`: whether recovery replayed a log

`jbd_recover_replayed` is true after a `jbd_recover()` whose scan found one or more committed
transactions and replayed them. Neither the needs-recovery flag nor the journal superblock's
`start` can say so: lwext4 sets both at every writable mount (the journal start) and clears them
only at a clean journal stop, so a reset with nothing written, or SOS's teardown after an error
(which writes nothing), leaves them set with nothing to replay. `sd check` reports a replay from
this.

### `src/ext4_mkfs.c`, `include/ext4_mkfs.h`: the journal's first sequence from the caller

Found on dev-3 (phase 3, #1273); offer upstream.

`ext4_mkfs()` writes the journal's superblock and leaves the journal's other blocks as they
were, and it numbered every volume's transactions from 1. A new volume over an old one then
wrote its first transactions where the old volume's first ones were, with the same numbers;
after a reset, the replay went on from the new volume's last transaction into the old volume's
next ones, whose numbers follow, and wrote the old volume's blocks back. On dev-3 a reset
during `sd format`'s layout gave back the previous format's directories. `ext4_mkfs_info`
gains `journal_sequence`: the first transaction's number, or 1 if 0. `ext4_format()` gives the
UUID's first four bytes, random at each `sd format`, so an old volume's numbers don't follow
the new one's. Linux's `mke2fs` zeroes the journal by default instead.

### `src/ext4_mkfs.c`: the backup group descriptors go out without the UNINIT flags

Found with `e2fsck` on images whose main superblock was damaged (#1705); offer upstream.

`ext4_mkfs()` sets `BLOCK_UNINIT` and `INODE_UNINIT` in every group's descriptor and writes the
descriptors after the main superblock and after each backup. The flags are its note to itself:
`init_bgs()` then takes each group once, and `ext4_fs_get_block_group_ref()` makes the bitmaps of a
group that has them, zeroes its inode table, clears them and writes the descriptor back, to the main
copy only: nothing in lwext4 writes a backup copy after that first step. So every backup said for
good that no group had been used, on a volume without `uninit_bg` or `metadata_csum` (`ext4_mkfs()`
makes neither), where the flags aren't allowed. `e2fsck` reads a backup when the main superblock is
unusable. It said "Group descriptor N marked uninitialized without feature set" for each group, and
a look-only run (`-n`), which leaves the flags, then took every inode for unused and reported every
name in every directory. `write_bgroup_block()` now clears the two flags in each backup copy as it
writes it. The main copy is written as before, and nothing is written twice. `tests/test_ext4.c`
reads every copy of a new volume.

### `src/ext4.c`, `src/ext4_trans.c`, `include/ext4.h`, `include/ext4_fs.h`: a transaction held open across calls

docs/design/ext4.md §5.2, 8 and §16 (#1324). SOS's addition; Linux's jbd2 does the same with
its running transaction.

Every writing call starts a transaction and commits it when it stops: 11 card writes for one
block of file data. `ext4_trans_hold()` turns a hold on or off; the caller sets it around one
call. While it is on, `__ext4_trans_start()` joins the transaction left open (or starts one)
and `__ext4_trans_stop()` leaves it open (`group_open`) instead of committing: a group. A call
made with the hold off commits the group first, then runs in its own transaction as before, so
calls that don't know about groups keep their meaning. `ext4_trans_group_commit()` commits the
group now, `ext4_trans_group_blocks()` says how many blocks it holds (-1 when none is open),
and `ext4_trans_group_abort()` drops it as a failed call's transaction is dropped.

An abort under the hold: `ext4_trans_set_block_dirty()` now also sets `call_changed`, which
`ext4_trans_hold(true)` clears. A joining call that fails before it changed a block (a refusal:
no such file, no room) leaves the group as it was. One that fails after changing a block takes
the whole group with it, as the rule for one call's transaction already says (no writes after
an error, above): its blocks and the earlier calls' are in the cache with no way to take only
its own back. `ext4_umount_drop()` clears the hold and the group with the transaction.

`ext4_trunc_inode()` took any open transaction for its caller's and cut the file inside it.
A group left open by earlier calls is not the caller's unless the caller holds it: an emptying
open (`O_TRUNC` without `O_CREAT`, which starts no transaction of its own) cut the file inside
the group, with none of the care below for the blocks it freed. Now the transaction counts as
the caller's only when no group is open or the hold is on; otherwise the truncation starts its
own, which commits the group first. That commit and the truncation's are both made inside
`ext4_fopen2()`'s write-back bracket, which is what met the checkpoint fault below.

`ext4_trans_group_hook`, if set, is asked before that commit at a call's start; a result other
than `EOK` refuses the call and the group stays open. SOS's backend refuses there when the heap
can't hold the commit. `ext4_trans_abort()` then leaves the group alone: the call has no
transaction of its own.

What lwext4 doesn't know, and the caller must keep (SOS: `src/fs/fs_ext4.c`): a group that
holds blocks a removal freed is committed before a call that may allocate. lwext4 frees a block
in the bitmap at once and file data isn't journalled, so a new file's data written over a
freed block reaches the card before the commit that frees it; a reset in between leaves the
old file, not yet removed, with the new file's data.

### `src/ext4_journal.c`: the journal's superblock isn't written when it says the same

docs/design/ext4.md §5.2, 9 and §16 (#1324). Offer upstream.

`jbd_journal_write_sb()` wrote the journal's superblock whenever a commit or a checkpoint asked.
With write-back off (SOS's setting), each commit is followed at once by its checkpoint, whose
write leaves the superblock on the card with the start and sequence the next commit then sets
again: the same block written twice per transaction. Now the call returns when the copy in
memory isn't dirty and already holds the journal's start and sequence. A superblock that
differs in either, or that something else has changed (`dirty`), is written as before.

### `src/ext4_journal.c`, `include/ext4_journal.h`: where the log lies is kept

SOS's change; offer upstream. `jbd_inode_bmap()` looked up the place of each block of the log in its
inode as it was written. With a small block cache the block that says so was read from the card nearly
every time, about eight times a commit on the Pico 2 W, and a read between two writes ends the card's
write command. The place is now worked out once, when the journal is opened (`jbd_keep_place()`), and
kept as up to `JBD_RUNS` (4) runs of blocks. SOS's own format makes three at most. What doesn't fit
is looked up as before. What is written, and in which order, is the same.

`tests/test_ext4_journal_place.c`.

### `src/ext4_journal.c`: a transaction that completes inside another's last write leaves the queue

docs/design/ext4.md §16 (#1324). A fault upstream: offer the fix.

`jbd_trans_end_write()` asked whether its transaction was the first in the checkpoint queue at
its start, then called `jbd_trans_finish_callback()`, which ends the writes of older
transactions that hold the same block. When that completed the first in the queue, it left
the queue and this transaction became the first; when this one then completed too, the stale
answer said "not first", so it was never taken off. Every later transaction queued behind it,
and the log's start stayed where it was for the rest of the mount. Nothing showed until a
reset: the next mount then replayed every transaction since, and an old copy of a metadata
block (an extent block) went over a block that had since been freed, with no revoke record
(none is written for a block whose transaction lwext4 believes checkpointed), and given to a
file as data.

It needs two committed transactions waiting for their checkpoint that share a block, the
newer one's last write being of a shared block. With write-back off SOS checkpoints each
commit at once, so the queue never held two, until a group's commit and a truncation's were
both made inside `ext4_fopen2()`'s write-back bracket (an emptying open with a group open,
above). Found by the review's random workload with power cuts; the regression test is
`grouped_emptying_open_leaves_no_checkpoint_waiting` in `tests/test_fs_ext4.c`. Now the
question is asked where the answer is used, after the callback.

### `src/ext4_bcache.c`, `src/ext4.c`, `include/ext4_bcache.h`, `include/ext4.h`: the cache given back (`ext4_cache_trim()`)

docs/design/ext4.md §12, 33. SOS's addition; offer upstream as an option.

lwext4 keeps up to `CONFIG_BLOCK_DEV_CACHE_SIZE` blocks of what it read, and the blocks of
committed transactions that wait to be written to their place (the checkpoint, which lwext4 does
only when the cache is full by count). It drops one only then, never because an allocation was
refused. With the board's 64 KB budget and 4 KB blocks they held half of it, and a call that
changed eight blocks (a `mkdir` four directories deep) plus the commit of its group found the
other half too small: the commit's journal block was refused (`ENOMEM`), which sets
`write_error` and leaves the card read-only (found by the permissions soak on dev-1,
2026-12-20).
`ext4_bcache_trim(bc, write_home)` drops every buffer that nothing holds and that is clean; with
`write_home`, one that a committed transaction left dirty is written to its place first, as a
checkpoint is (not while writes are refused). A buffer in use or in the open transaction stays.
It does nothing inside a flush or a shake (`dont_shake`), and writes nothing inside the journal's
walk of a transaction (`journal_walk`, set by `jbd_journal_flush_trans()` and
`jbd_journal_purge_cp_trans()`, which also set `dont_shake` unless an outer one is in force): the
walk holds the next record of its list, and a write's callback frees records
(`jbd_trans_end_write()`, and the transaction itself); a clean drop is no danger to it.
`ext4_block_flush_buf()` puts `dont_shake` back as it found it. `ext4_cache_trim()` does it for a
mount. `ext4_cache_drain()` empties the whole cache unwritten while the device refuses writes, as
the first read that needs room does (`ext4_block_drain()`, no longer static): SOS calls it when a
call that used the heap's reserve left the card read-only. SOS's backend calls the trim from the
allocator when the budget or the heap would refuse a request (`ext4_mem_reclaim`, once, then the request is made again) with `write_home` false, so every
allocation lwext4 makes (a block read in a call, a journal's block in a commit, a transaction's
records) gets the clean blocks, and from `room_for()` with `write_home` true, at the start of a
call or a transaction, before it refuses one or commits a group early (`src/fs/fs_ext4.c`).

### `src/ext4.c`, `src/ext4_extent.c`, `include/ext4.h`, `include/ext4_extent.h`: room asked for before each block of a write (`ext4_write_room_hook`)

docs/design/ext4.md §12, 33. SOS's addition; offer upstream as an option.

`ext4_fwrite()` allocates all the blocks of its buffer in one transaction. On a card whose free
blocks are scattered each one changes another group's bitmap and, on a card over 16 GB, another
block of group descriptors, so what a call holds grows with its length and with the card's state.
With a small memory budget an allocation in the middle or in the commit was refused, which stops
all writes until the next mount.
The hook is asked before each block that isn't there yet, with how many blocks the file's extent
tree may take for it (`ext4_extent_new_blocks()`). On false the call ends as a short write: EOK and
the bytes written so far, the file's size set, and the caller writes the rest in a call of its
own. For the call's first block it is ENOMEM, before anything has changed. Without a hook nothing
is different.
A write whose first whole block is refused, or finds the card full, has none to hand to the device:
`ext4_blocks_set_direct()` was called with a count of 0, which the card's driver refuses. A full
card was then an I/O error, and the part block written before it was lost. It is no longer called.
(The missing check is upstream's too.)

### `src/ext4.c`, `src/ext4_extent.c`: writes into a file's holes (`ext4_write_part()`, `ext4_write_room()`)

SOS's fix, a candidate for upstream.

A file from another system can have holes, or extents allocated and not written, and
`ext4_fwrite()` gives such a block to what it writes there. When it writes a part of the new block,
the rest is now written with zeros, as a hole reads.
The card's free blocks are looked at before anything is changed for a block that may need more
blocks for the extent tree: with too few the call ends there with `ENOSPC`, and what was written
before it is kept and counted. It ended in the middle, with the transaction aborted, which stops
writes until the next mount. The count is of the most the tree may take, so the last blocks of a
card (up to three, more for a deeper tree) can be refused to a file whose tree is nearly full.
A hole of a file without extents is refused (`EPERM`) with nothing changed: the block map's code
never allocated one, and gave back block 0.
A call that is aborted counts no bytes and leaves the position where it was.
`ext4_ext_split_extent_at()` puts an extent back as it was, its unwritten mark too, when the insert
after it fails, and returns that error. `ext4_ext_insert_extent()` no longer uses the path a failed
lookup has freed.

### `src/ext4.c`: a file's size and what the format can count (`ext4_fwrite()`)

SOS's change. The format numbers a file's blocks with 32 bits. A write to a file whose size is more than
that counts is refused as damage (`EIO`), and one that would go past it is `EFBIG`, both before
anything is changed. A read that would go past it is `EIO`. A block added at the file's end is the
one the write is at, else `EIO`.

`ext4_fread()` from a position past the size gives nothing, as at the end.

`tests/test_ext4_alloc.c` (`a_size_the_format_cannot_count`, `a_read_past_the_size`).

### `src/ext4_dir_idx.c`, `src/ext4_dir.c`: a split known beforehand (`ext4_dir_dx_name_fits()`)

SOS's addition, #1662. `ext4_dir_dx_name_fits()` says whether a name goes into an indexed directory
without a split of its leaf or of the index, and `ext4_dir_block_has_room()` the same of one block.
`ext4_dir_plain_has_room()` asks it of a small directory without an index. None of
them changes anything. `index_full` says whether a split would grow the index as well, and
`ext4_extent_depth()` (`src/ext4_extent.c`) how many levels the extent tree has. The backend asks for
more memory before a call that splits.
The buffer in which a split sorts the names is one block, as the names' offsets take the place of
pointers: it was a third larger on a 64-bit machine, more than any block the backend holds for a
call.

### `src/ext4_balloc.c`: the place to look for a block first is a hint

SOS's fix, a candidate for upstream.

`ext4_balloc_alloc_block()` takes a goal, most often the block after the file's last one. A goal past
the volume's last group was `EIO`: on a volume that ends with a whole group (32,768 blocks of 4 KB),
that is the goal once the volume's last block belongs to the file. So the card was taken for damaged
and became read-only where it was only full, or not even that. A file with holes from another system
can have such a goal anywhere. The search now starts at the first data block then, and
`ext4_balloc_try_alloc_block()` answers that such a block isn't free.

`tests/test_ext4_alloc.c`.

### `src/ext4_fs.c`, `src/ext4_mkfs.c`, `include/ext4_fs.h`: "never used" counts only with checksums

SOS's fix, a candidate for upstream.

`ext4_fs_get_block_group_ref()` makes a group's bitmap, or its inode table, new and empty when the
group's descriptor has `BLOCK_UNINIT` or `INODE_UNINIT`. The flags belong to volumes whose descriptors
have checksums (`uninit_bg`, `metadata_csum`), and Linux passes over them elsewhere. On a volume
without checksums, as SOS makes them, such a flag comes from a damaged descriptor, and obeying it
emptied structures that were in use, at the mount already. The flags are now obeyed on volumes with
one of the two features and while `ext4_mkfs()` makes a volume (`fs->formatting`: they are its note to
itself, see below).

`tests/test_ext4_alloc.c`, with a volume of Linux's `mkfs.ext4 -O uninit_bg` for the first kind.

### `src/ext4_ialloc.c`: reserved inodes aren't given out

SOS's fix, a candidate for upstream.

`ext4_ialloc_alloc_inode()` took the first inode the bitmap showed free, also one of the reserved ones
below the superblock's `s_first_ino`: with a damaged bitmap a new file could become the root or the
journal. The search in the first group now starts after them, except in a format, which makes them.

`tests/test_ext4_alloc.c`.

### `src/ext4_mkfs.c`: the backup superblocks' places in 64 bits (`write_sblocks()`)

SOS's fix, a candidate for upstream.

The place was a product of 32-bit numbers. On a volume of more than 6 GB (4 KB blocks) the backups of
the groups from 49 on were written low in the volume, before anything else was there, and were missing
in their groups. The main superblock was right, and the first backups, but for the group
number in one or two of them on a volume of more than 90 GB. A volume made before the change keeps
its missing backups; nothing else is wrong with it.

`tests/test_ext4_alloc.c`.

### `src/ext4_dir_idx.c`: a full leaf is divided with the new name counted (`ext4_dir_dx_split_data()`)

SOS's fix, a candidate for upstream.

A leaf of a directory's index was divided where its names, in hash order, pass half of a block. A leaf
can be too full for a name with less than that in it: after deletions its free bytes lie between the
names, and none of the gaps is long enough. No place was found then, all names were copied to the new
block, and they stayed in the old one as well: each was in the directory twice, though a listing
showed it once, and the directory couldn't be removed once it was emptied. With more leaves, names
that nobody touched could also stop being found, while a listing still showed them. (The search also
read the hash before the first one.) `sd check` finds such a directory ("names in block N aren't
found", with an index of one level; and in the full check "a link count of 1, and 2 names found"), and
`e2fsck` repairs it.

The new name is now one of those that are divided, and the leaf is divided where the two parts are
nearest to the same size. Both blocks then have at least one name and room for all of theirs, with
names of any length in blocks of 1 KB or more. The division also says which block the new name goes
to. A leaf whose names are all gone, but whose empty entries are each too short (`e2fsck` clears names
in place), isn't divided: it becomes one empty entry.

`ext4_dir_dx_add_entry()` returned success when the name found no room after the division, which
could happen in blocks of 1 KB. It now returns the first error, and gives all its blocks back.

`tests/test_ext4_dir_names.c`: names of 1 to 255 bytes that come and go in one directory, in blocks
of 4 KB and 1 KB, with the real hash (judged by `sd check` and `e2fsck`) and with one that many names
share.

### `src/ext4_dir_idx.c`: each block on the way through an index is there once

The way to a name leads from the index's root through at most one node below it to a leaf. The walk
now takes a node only if it isn't on the way already (`dx_path_has()`), and an addition only a leaf
that isn't, and that isn't one of the root's nodes (`dx_root_names()`). A node on the way twice is a
damaged index, as a wrong limit is; a leaf that is one of the nodes is `EIO`. Before an entry is put
into a node, its count is compared with the size of a block (`dx_node_takes()`), and nothing is moved
when there is no place for it. A lookup looks at no more leaves than the directory has blocks, as a
listing does.

`tests/test_ext4_dir_paths.c`; `tests/fuzz/corpus/ext4/seed-4k-clean-dir-node`.

### `src/ext4_fs.c`: the inode search starts anew at a mount (`ext4_fs_init()`)

SOS's fix, a candidate for upstream.

`last_inode_bg_id`, the block group where the search for a free inode begins, was kept from one
mount to the next. When a larger card had got so many files that it was past the last group of a
smaller card mounted after it, the search there ended at once, and every new file or directory was
`ENOSPC` until a restart. It is 0 at each mount.

### `src/ext4_dir_idx.c`, `include/ext4.h`: how much of an index one call walks

A look-up, and a step of a listing, go on to the next leaf while names of one hash may be there: at
most `DX_CHAIN_MAX` (640) leaves. A directory takes no more names of a hash that has `DX_CHAIN_FULL`
(512) leaves: `ext4_dir_dx_takes()` says so, `ENOSPC`, before a call changes anything. A listing
expects the leaves in the order of their hashes, and passes at most `DX_STRAY_MAX` (8) whose names all
belong before them. Past either the index counts as damaged, as elsewhere. Blocks whose names were all
removed are ordinary: after `DX_EMPTY_STEP` (256) of them, leaves of a hash it has passed among them,
`ext4_dir_entry_after()` answers `EAGAIN` with the key to go on from, so that its caller can do
something in between; `fs_ext4.c` feeds the watchdog there.

`tests/test_ext4_bounds.c`.

### `src/ext4.c`: a write that stops keeps the blocks it wrote (`ext4_fwrite()`)

When a block can't be had, the call keeps what it wrote and the file's new size. It does so once
the data of those blocks is written; if that fails, the call ends with the error, as any other.

`tests/test_ext4_bounds.c`.

### `src/ext4_extent.c`: damage found while a file is cut is `EIO`

`ext4_extent_remove_space()` returns it to the caller.

`tests/test_ext4_bounds.c`.

### `src/ext4_dir_idx.c`: a read that fails isn't a damaged index

SOS's fix, a candidate for upstream.

`ext4_dir_dx_find_entry()` and `ext4_dir_dx_add_entry()` answered `EXT4_ERR_BAD_DX_DIR` for any
failure on the way to a leaf, a failed read or no memory too, and their callers then cleared the
directory's index flag for good: a directory of more than 64 blocks could no longer be read. The
error is now passed on and the directory left as it is. An index that names a block the directory
hasn't got, past its end or in a hole, is still damage in a directory of up to `EXT4_DIR_LINEAR_MAX`
blocks, whose names are then found without it; in a larger one, only the names below that entry are
`EIO` (`dx_named_block()`). A failure on the way from one leaf to the next, among names that share a
hash, is an error too; it was "no such name".

`tests/test_ext4_dir_reads.c`.

### `src/ext4.c`, `include/ext4.h`: a file opened by its inode (`ext4_fopen_inode()`)

SOS's addition, #1331. The backend has walked the path itself, with the rights of who asks, when it
opens a file that is there. `ext4_fopen2()` would walk it a second time.

### `src/ext4.c`, `include/ext4.h`: a walk that begins at a known directory (`struct ext4_walk_from`)

SOS's addition, #1695. `ext4_fopen_from()`, `ext4_fremove_from()` and `ext4_frename_from()` are the
calls without `_from`, which now call them, with a start for the walk: the inode of the directory the
last name is in, and that name's place in the path. The backend has just found both. A start that
isn't a directory in use, or that leaves more than one name, is `EIO` before anything changes. A
directory's rename walks to the new name from the root all the same, since that walk refuses to move
it into itself. `ext4_mode_set_inode()` and `ext4_owner_set_inode()` take the inode the path names.

### `src/ext4_blockdev.c`, `src/ext4.c`, `include/ext4_blockdev.h`: a sector written in part is read only when it must be

Not offered upstream yet.

`ext4_block_writebytes()` read a physical block (a card's 512-byte sector) before each write that
covered it in part, changed the bytes in `ph_bbuf` and wrote it back: one read at each ragged end
of every write. A file written piece by piece goes on in the sector it last wrote, so nearly all
of those reads fetched what `ph_bbuf` had just held; and behind a file's last bytes there is
nothing to keep. On a card each read also ends the driver's open multi-block write. With the
changes:
- `ph_bbuf` is known to hold a block as the device has it (`ph_bbuf_blk`, `ph_bbuf_held` in the
  interface): the one last read into it or written from it, set in `ext4_bdif_bread()` and
  `ext4_bdif_bwrite()`, the only two calls of lwext4's that reach the device. Any other write
  that covers that block, any write that fails, a read into `ph_bbuf` that fails,
  and `ext4_block_init()` end it. Code outside lwext4 that fills
  `ph_bbuf` itself, or writes the device past lwext4 while it is mounted, calls
  `ext4_block_forget()` (`src/fs/ext4_card.c` does). Tested by `tests/test_ext4_held.c`.
- `ext4_block_writebytes()` reads a block it covers in part only if `ph_bbuf` doesn't hold it.
  Nothing is held back: the same sectors are written in the same order as before.
- `ext4_block_writebytes_last()` takes `last`: nothing behind these bytes needs keeping up to the
  end of their physical block. Then the last block isn't read: the rest of it is written as it
  is held, or as zeros (before, as whatever the card had there). `ext4_fwrite()` says so for the
  bytes that end at or past the file's size, `ext4_write_part()` passes it on.

### `src/ext4.c`, `src/ext4_blockdev.c`: a read across blocks that follow each other is one read

Not offered upstream yet.

`ext4_fread()` read a request in three parts: up to the first block's end, the whole blocks, and
the rest in the last block, each a read of the device of its own, also where the blocks follow
each other on it. A 4 KB read that begins 512 bytes into a block was two reads, and one that
begins inside a sector three. With the changes:
- the first part takes with it the blocks that follow its block on the device, the request's
  last, partial one too; and the whole blocks take the last, partial one with them when it
  follows them. Holes are read as before (zeros, no device read).
- `ext4_block_readbytes()` doesn't read a sector that `ph_bbuf` holds (see the change above): a
  file read piece by piece goes on in the sector its last read ended in.

Tested by `tests/test_fs_ext4_ragged.c` (the reads counted and held to limits, files whose blocks
lie in turn on the device read in pieces of several sizes), `tests/test_ext4_held.c`, and
`tests/test_ext4_checks.c` (files with holes, blocks out of order and an unwritten range, made
by e2fsprogs).
