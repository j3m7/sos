// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4 on the board's card (docs/design/ext4.md §5.3, §5.4), for phase 1's test command
// (fs/ext4_test_board.c): the block device over the card layer. The allocator's backend and the
// fatal path for lwext4's asserts are ext4_mem_board.c's, shared with the ext4 build.
//
// The block device covers the volume's first partition when sector 0 holds a partition table
// with one, else the whole volume (the layer's sectors: decrypted on an encrypted card). Every
// call's sectors must lie inside it, else EIO. A buffer in PSRAM goes through an SRAM buffer
// in both directions (§5.3); one in SRAM is used as it is. The watchdog is fed on every call.

#ifndef SOS_FS_EXT4_BOARD_H
#define SOS_FS_EXT4_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ext4_blockdev;

typedef struct {
    uint32_t reads, writes;             // calls
    uint64_t read_sectors, write_sectors;
    uint64_t read_us, write_us;         // time inside the card calls
    uint32_t longest_read_us, longest_write_us;
    uint32_t bounced;                   // calls through the SRAM buffer
    uint32_t refused;                   // outside the partition
    uint32_t failed;                    // the card said no
} ext4_board_io_t;

// Opens the unmounted card for lwext4 (files/sdcard.h's test functions) and describes the
// partition. NULL with `why` when it can't. Registered with lwext4 by the caller.
struct ext4_blockdev *ext4_board_open(char *why, size_t why_len);
// Closes: the card left unmounted by hand, as `sd unmount` leaves it.
void ext4_board_close(void);
uint64_t ext4_board_bytes(void);        // the partition's size
// Only the partition's first `bytes` (a multiple of 4096, at least 64 MB) until closed: a
// smaller volume for a test. False (nothing changes) outside those bounds.
bool ext4_board_limit(uint64_t bytes);
uint64_t ext4_board_start(void);        // its first sector in the volume

void ext4_board_io(ext4_board_io_t *out);
void ext4_board_io_reset(void);

// Where the allocator's big blocks go (ext4.md §5.4: HEAP_BULK), or forced into SRAM, for
// E3's comparison of the two on a board with PSRAM (ext4_mem_board.c).
void ext4_board_big_in_sram(bool sram);

// The cache's blocks referenced at most since mount (lwext4's max_ref_blocks).
uint32_t ext4_board_cache_high(struct ext4_blockdev *bd);

#endif
