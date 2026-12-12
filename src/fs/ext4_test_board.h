// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ext4`: phase 1's board measurements of lwext4 (docs/design/ext4.md §9, E1 to E7), in test
// builds with -DSOS_EXT4_TEST=ON. It formats and mounts the card's first partition with lwext4,
// beside SOS's own file system, which must be unmounted (`sd unmount`); afterwards the card
// holds ext4 and SOS's mount refuses it until `sd format`. Not for a board in use.
//
//   ext4                       the state: open, mounted, memory, settings
//   ext4 format [1k] [MB]      E1: format (4 KB blocks, or 1 KB; the partition's first MB
//                              only, if given), timed; one blocking call
//   ext4 mount                 E2: shape check, mount, recovery, journal; timed; stays mounted
//   ext4 umount                journal stopped, unmounted, the card closed
//   ext4 files <n>             E3, E5: n files made, stat, renamed, listed and removed in one
//                              directory, each phase timed
//   ext4 write <MB> [KB]       E3, E4, E6: one file written, read back, removed; KB per call
//                              (32 by default, up to 256)
//   ext4 small <n>             E6: n files of 4 KB written, each closed, then removed
//   ext4 fill <percent>        E4: the card filled to that much with 64 MB files
//   ext4 load [next [n]]       E7: files written to a temporary name and renamed over, from
//                              number `next`, until Ctrl-C, or the reset before card write n
//                              from now (`sd fault reboot`'s hook)
//   ext4 verify                E7: every file `load` finished checked whole; temporaries removed
//   ext4 raw <MB>              E6: the partition's start read, then rewritten unchanged, through
//                              the block device without lwext4: the card path's own speed
//   ext4 set budget <KB>|cache <n>|wb on|off|sram on|off   the allocator's budget, the
//                              cache's threshold in blocks (unmounted), lwext4's write-back
//                              cache, big blocks forced into SRAM
//
// Each phase prints one line: calls, time, the longest call, the allocator's peak, the cache's
// high-water mark, and the card's reads and writes. The work runs as a shell job in steps of
// about 20 ms, except format, mount and umount, which are one call each; the watchdog is fed
// from the block device.

#ifndef SOS_FS_EXT4_TEST_BOARD_H
#define SOS_FS_EXT4_TEST_BOARD_H

#include "shell/shell.h"

void ext4_command(shell_t *sh, char *args);

#endif
