// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's lwext4 backend (docs/design/ext4.md §4.5, §5, §15; #1267). Callers use fs.h;
// what is here is for the card's code (attaching the device it opened) and the tests. No lwext4
// header: the device is a forward-declared struct.

#ifndef SOS_FS_FS_EXT4_H
#define SOS_FS_FS_EXT4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/ext4_format.h"
#include "fs/ext4_shape.h"
#include "fs/fs_backend.h"

struct ext4_blockdev;

extern const fs_backend_t fs_ext4_backend;

// What the backend mounts and formats, given by the card's code before fs_mount() or
// fs_format(): the block device over the card it opened, the parameters `sd format` makes a
// volume with (and the shape check accepts), the volume's size, and the shape check's reader.
// `random` fills a format's UUID and directory hash seed (NULL: fixed values, for tests); `now`
// is the clock (NULL: 0); `ticks_ms` counts milliseconds, wrapping, for a
// group's age; `flush` finishes what the card's driver still holds of the writes it was given
// (an SD card's multi-block write stays open after its last block), false when that failed
// (NULL: the device holds nothing). The device's read and write calls are wrapped so the
// backend can tell a card that failed (FS_IO) from damage lwext4 found (FS_CORRUPT).
typedef struct {
    struct ext4_blockdev *bd;
    const ext4_format_params_t *params;
    uint64_t bytes;
    ext4_shape_read_fn read;
    void *read_ctx;
    void (*random)(void *buf, size_t n);
    fs_time_t (*now)(void);
    uint32_t (*ticks_ms)(void);         // a running clock for a group's age; NULL: none (below)
    bool (*flush)(void);                // a sync's last step; NULL: nothing to finish
} fs_ext4_device_t;

// Copied; NULL lets go of the device (fs_mount() then fails with the no-card words). Call it
// while nothing is mounted.
void fs_ext4_attach(const fs_ext4_device_t *dev);

// Why the card is read-only until the next mount (decisions 32 and 34), for `sd info` and the
// log line the card's code writes (the layer never writes the log, §4.6).
typedef enum {
    FS_EXT4_WRITABLE,
    FS_EXT4_RO_WRITE_ERROR,             // a transaction failed partway, or the journal did
    FS_EXT4_RO_REFUSED_PARTWAY,         // memory ran out inside a transaction, or the budget
                                        // refused a later one of a call
    FS_EXT4_RO_DAMAGE,                  // damage found inside a call that writes
} fs_ext4_ro_t;
fs_ext4_ro_t fs_ext4_read_only(void);

// What the last mount found (`sd check`, design §7): a log in the journal that it replayed (the
// board reset or the card came out while writing), and, as read before lwext4 changed it, the
// superblock's error flag (set by Linux or a computer's check after damage; lwext4 keeps it as
// it finds it, lib/lwext4/SOS-CHANGES.md).
typedef struct {
    bool recovered;
    bool error_flag;
} fs_ext4_mount_info_t;
fs_ext4_mount_info_t fs_ext4_mount_info(void);

// Blocks of changes dropped unwritten while read-only, since the mount (kept after the unmount,
// until the next): the first time a read needs room in the cache while read-only, the whole
// cache goes, unwritten, and from then on it matches the card (decision 32). The card's code
// logs it when it moves from 0.
uint32_t fs_ext4_dropped(void);
bool fs_ext4_drained(void);             // the cache was emptied so (the log line's trigger)

// A removal step (decision 29): a file whose blocks reach past it is removed in the background,
// by fs_background(), which cuts this much from it each call. lwext4's truncation step too.
#define FS_EXT4_STEP (1024u * 1024u)

// fs_background()'s steps refused in a row since the last that went through (0 then): by the
// budget at a step's start (decision 33), or by the card. Each refusal doubles the calls let
// pass before the next try, up to 64. The card's code logs it once when it moves from 0.
uint32_t fs_ext4_removal_refused(void);

// The reserve the budget keeps for one transaction (decision 33): a transaction starts only
// while the bytes lwext4 holds plus this stay within the budget (ext4_mem.h), and the heap can
// give as much (ext4_mem_hold()). Measured over
// the host workload (tests/test_fs_ext4.c, `--reserve`), from a cold cache (lwext4's clean blocks
// are given back first when the room is short); see the figure's comment there.
#define FS_EXT4_RESERVE (48u * 1024u)
// What a call that joins a group (below) asks for before it starts. Most ask for nearly all the
// Pico 2 W's 64 KB, so there a group is committed before them: a mkdir in a full directory five
// deep takes 53 KB, a create that splits a large directory's index between 53 and 57, and the
// delete of a file spread over five block groups 48.5. Two kinds change fewer blocks,
// and may join a group that has left them less: a write (one that allocates nothing changes the
// inode at most; it asks again for each block it allocates, below) and one inode's mode, owner or
// time (13 KB). An rmdir takes 44 KB but holds two
// blocks before it asks, which with the largest reserve is past the 64 KB: it asks for
// FS_EXT4_RESERVE. With one reserve for all of them a
// group had no room there, and each 4 KB of a copy was committed by itself.
// Tests: each_kind_of_call_fits_its_reserve, a_spread_file_is_removed_under_the_boards_budget.
#define FS_EXT4_RESERVE_JOIN  (58u * 1024u)
// What an open group must leave of the budget for such a call to join it, else the group is committed
// first. Less than the reserve: the heap holds all that the call can take (call_needs()), and a call
// that joins isn't refused by the budget. With the reserve here no such call ever joined on the Pico
// 2 W. Tests: small_calls_share_commits, small_grouped_failures, fs_ext4_cuts_*_small.
#define FS_EXT4_ROOM_JOIN     FS_EXT4_ROOM_LOOKUP
#define FS_EXT4_RESERVE_WRITE (24u * 1024u)
// What the heap holds for a call from its start to its end, where that is more than its reserve
// (#1662): the most such a call was measured to take, with every new block in another block group
// of a card over 16 GB. By what the name it adds does to the directory (name_hold()):
//   NAME        a create or a rename that splits a block of names, or a mkdir that doesn't; it
//               fits in the heap's reserve alone. Also the last step of a long file's removal.
//   MKDIR_SPLIT a mkdir that does
//   the others  the split makes the directory's index or its extent tree grow too: at some 5,000
//               to 11,000 names of 250 bytes, or many more short ones. For both at once, and for
//               each further block of the tree, FS_EXT4_RESERVE_TREE more.
// Tests: a_call_needs_no_more_than_it_holds, a_large_directory_grows_in_what_is_held_*.
#define FS_EXT4_HOLD_NAME        (62u * 1024u)  // 14 blocks and 6 KB
#define FS_EXT4_HOLD_MKDIR_SPLIT (82u * 1024u)  // 19 blocks and 6 KB
#define FS_EXT4_HOLD_GROW        (76u * 1024u)  // 18 blocks and 6 KB
#define FS_EXT4_HOLD_MKDIR_GROW  (100u * 1024u) // 24 blocks and 6 KB
// More for each level of the directory's extent tree past the first (1,360 scattered blocks).
#define FS_EXT4_HOLD_LEVEL       (8u * 1024u)
#define FS_EXT4_RESERVE_INODE (24u * 1024u)
// What the commit of an open group takes by itself, asked of the heap alone (the budget's part is
// in the reserve of each call that joined): three blocks of the journal at once and their records.
#define FS_EXT4_RESERVE_COMMIT (12u * 1024u)
// What an open group leaves of the budget: a lookup holds a directory's inode, the index's two
// levels, a leaf and, in a very large directory, two blocks of its extent tree at once. On the Pico 2 W
// a group is then committed at 9 blocks at the latest (8 by default).
#define FS_EXT4_ROOM_LOOKUP (28u * 1024u)
// A write asks for FS_EXT4_RESERVE_WRITE, and again before each block it allocates (#1537, #1544).
// Its first block takes up to 30 KB with the commit, the inode's block and the first of the
// descriptors among them: FS_EXT4_RESERVE_FIRST, also after a part written into a block the file
// had already. Without that room the open group is committed and the write starts again, or goes on
// from what it has written. Asking for the most at the start instead
// (44 KB) left no room for a group of four blocks on the Pico 2 W: each 4 KB was committed alone.
// The further ones: on a card whose free blocks are scattered every one
// changes another group's bitmap and, on a card over 16 GB, another block of descriptors. A block
// takes up to 22 KB with its commit, one that makes the file's extent tree grow by one or two
// blocks 31 or 44, each new block having a bitmap and descriptors of its own. Without the room the
// write goes on in a transaction of its own. Test: a_blocks_room_is_what_it_takes.
#define FS_EXT4_RESERVE_FIRST (32u * 1024u)
#define FS_EXT4_RESERVE_BLOCK (24u * 1024u)
#define FS_EXT4_RESERVE_TREE  (12u * 1024u)     // more for each new block of the tree
#define FS_EXT4_RESERVE_AGAIN (5u * 1024u)      // more at the start of the second try: the inode's
                                                // block, held by the time the first block asks

// --- write grouping (docs/design/ext4.md §16; decisions 35 to 46) -----------------------------
//
// Calls share one journal transaction, a group, committed at a limit, at a sync, at a call that
// doesn't join, and at unmount. File data goes to the card in the call; what waits is the
// bookkeeping. A write is on the card once it is synced (fs_sync() on any handle, or
// fs_sync_all()), or within the limits.
typedef enum {
    FS_EXT4_GROUP_OFF,                  // one transaction a call
    FS_EXT4_GROUP_CLOSE,                // grouped; the close of a written handle commits
    FS_EXT4_GROUP_SYNC,                 // grouped; only a sync or a limit commits (the default)
} fs_ext4_group_mode_t;

typedef struct {
    fs_ext4_group_mode_t mode;
    uint32_t kb;                        // file data written into a group
    uint32_t ms;                        // its age
    uint32_t blocks;                    // changed blocks it may hold in memory
} fs_ext4_group_t;

#define FS_EXT4_GROUP_KB        256u
#define FS_EXT4_GROUP_KB_MIN    16u
#define FS_EXT4_GROUP_KB_MAX    4096u
#define FS_EXT4_GROUP_MS        1000u
#define FS_EXT4_GROUP_MS_MIN    100u
#define FS_EXT4_GROUP_MS_MAX    30000u
#define FS_EXT4_GROUP_BLOCKS    16u     // the Plus 2 W's; the Pico 2 W's is 8 (the card's code)
#define FS_EXT4_GROUP_BLOCKS_MIN 4u
#define FS_EXT4_GROUP_BLOCKS_MAX 64u

// The settings, each limit brought into its range. They are read when a call joins, so a change
// needs no remount; a group open under the old ones ends at the next limit, sync or call that
// doesn't join. Until set: FS_EXT4_GROUP_SYNC with the defaults above.
void fs_ext4_group_set(const fs_ext4_group_t *g);
fs_ext4_group_t fs_ext4_group_get(void);

// Milliseconds until the open group reaches its age and fs_background() commits it: 0 when it
// has, or when the device has no clock; UINT32_MAX when no group is open. The card's code asks
// to be woken then.
uint32_t fs_ext4_group_wait_ms(void);
// An open group is past its age because the heap has no room for its commit: tried again an age
// later. False again once it is committed. The card's code logs it when it becomes true.
bool fs_ext4_group_late(void);

// Since the mount (kept after the unmount, until the next): groups committed; and what was in
// groups that were lost when the card went read-only (decision 45): bytes of file data written
// by calls that had returned FS_OK, and the other changes such calls made (names made, removed
// or renamed, times). The card's code logs the loss when either moves.
typedef struct {
    uint32_t commits;
    uint64_t lost_bytes;
    uint32_t lost_changes;
} fs_ext4_group_stats_t;
fs_ext4_group_stats_t fs_ext4_group_stats(void);

// The longest path the backend takes, its terminator included: one longer is FS_NAMETOOLONG.
#define FS_EXT4_PATH_MAX 512

#ifdef FS_EXT4_CHECK_NAMES
// The host tests': every directory the backend remembers is compared with the card's at each use.
// Off while a test counts reads.
extern bool fs_ext4_check_names;
#endif

#endif
