// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the ext4 twin of a test (tests/fs_mem_ext4.c, built with SOS_EXT4_TWIN_TEST) has beyond
// fs_mem.h's hooks: power cuts. The card in memory keeps no blocks and has none; ext4's image
// does, and a cut is the image with only the writes that reached it.
//
//   fs_mem_ext4_record();           // what is on the card now is the start
//   ... the work under test ...
//   fs_sync_all();                  // its last group written out: grouping holds it till then
//   unsigned n = fs_mem_ext4_recorded();
//   for (unsigned k = 0; k <= n; k++) {
//       fs_mem_ext4_cut(k);         // the card as the power going after write k left it
//       ... what must hold on it ...
//   }

#ifndef SOS_TEST_FS_MEM_EXT4_H
#define SOS_TEST_FS_MEM_EXT4_H

#include <stdbool.h>
#include <stdint.h>

// From now, every write the image takes is kept, in order. First everything the layer was
// given is written out (as `sync` does), so the start is the card as the test's setup left
// it, whole. A record already there is dropped; fs_mem_reset() drops it too.
void fs_mem_ext4_record(void);

// The writes kept so far (a write is one call to the block device, of one or more sectors).
unsigned fs_mem_ext4_recorded(void);

// The power goes after the first `k` recorded writes and comes back: the image is the start's
// with those writes and no others, mounted again (ext4 replays its journal), another card to
// the layer, with no file or directory open and no failure pending. Recording stops at the
// first cut, and the record serves every later one. The run stops if the image doesn't mount.
void fs_mem_ext4_cut(unsigned k);

// The free space ext4 itself counts (its free blocks, in bytes), everything the layer was given
// written out first: where fs_space() gives the ledger of the files' bytes, as the card in
// memory counts them, this is what the card lost. For a test that judges space against the
// card itself (du).
uint64_t fs_mem_ext4_free_bytes(void);

// The files in the ext4 backend's removal directory, /.removing (0 if there is none), read with
// lwext4 below the layer, which refuses every path into it: what a replace or a removal left for
// fs_background(). Everything is written out first; the run stops if it can't be read.
unsigned fs_mem_ext4_removing(void);

// The reads of the RAM disk so far (test_files: what a listing costs).
uint64_t fs_mem_ext4_reads(void);

// The blocks ext4 holds for the entry at `path` (its i_blocks, in bytes): its data blocks, the
// blocks of its extent tree past the four in the inode, and an extended-attribute block if it has
// one (none in the tests): what no size shows. Everything is written
// out first; the run stops if the entry can't be read.
uint64_t fs_mem_ext4_blocks(const char *path);

// Is the volume sound as it is on the image now? Unmounted, `e2fsck -fn` run over it, mounted
// again (another card to the layer). True too on a machine without e2fsck, where nothing can
// be said.
bool fs_mem_ext4_sound(void);

#endif
