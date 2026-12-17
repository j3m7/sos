// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOS's configuration of lwext4 (lib/lwext4; docs/design/ext4.md §5.7). lwext4's own
// include/ext4_config.h includes this file and fills in what it leaves undefined; each value
// here can be overridden with -D, as the build with extended attributes for H3's comparison
// does (ext4.md §9).

#ifndef SOS_LWEXT4_CONFIG_H
#define SOS_LWEXT4_CONFIG_H

#ifndef CONFIG_EXT_FEATURE_SET_LVL
#define CONFIG_EXT_FEATURE_SET_LVL F_SET_EXT4
#endif

#ifndef CONFIG_JOURNALING_ENABLE
#define CONFIG_JOURNALING_ENABLE 1
#endif
#ifndef CONFIG_EXTENTS_ENABLE
#define CONFIG_EXTENTS_ENABLE 1
#endif
// Nothing in SOS uses extended attributes (ext4.md §12, 11), and with them off the GPL-only
// ext4_xattr.c isn't built.
#ifndef CONFIG_XATTR_ENABLE
#define CONFIG_XATTR_ENABLE 0
#endif

// One card, one mount.
#ifndef CONFIG_EXT4_BLOCKDEVS_COUNT
#define CONFIG_EXT4_BLOCKDEVS_COUNT 1
#endif
#ifndef CONFIG_EXT4_MOUNTPOINTS_COUNT
#define CONFIG_EXT4_MOUNTPOINTS_COUNT 1
#endif

// No printing from inside lwext4: it would write the log inside a file call (ext4.md §4.6).
#ifndef CONFIG_DEBUG_PRINTF
#define CONFIG_DEBUG_PRINTF 0
#endif
// Asserts stay on. On the host, as the C library's assert(): the tests and the fuzzer stop on
// one. The firmware builds with CONFIG_HAVE_OWN_ASSERT=1, so that a failed one reaches
// ext4_assert_failed(), SOS's fatal path (fs/ext4_mem_board.c; ext4.md §5.2, 1), whatever NDEBUG
// says.
#ifndef CONFIG_DEBUG_ASSERT
#define CONFIG_DEBUG_ASSERT 1
#endif
#ifndef CONFIG_HAVE_OWN_ASSERT
#define CONFIG_HAVE_OWN_ASSERT 0
#endif

// The cache's threshold in blocks; the mount can give another (ext4.md §5.4). The board's
// images read it from a variable at mount and format: the ext4 build's per board
// (core/memlimit.h, fs/ext4_card.c), the test build's from `ext4 set cache`
// (fs/ext4_test_board.c).
#if defined(SOS_EXT4_TEST) || defined(SOS_FS_EXT4)
extern unsigned ext4_cache_blocks;
#define CONFIG_BLOCK_DEV_CACHE_SIZE ext4_cache_blocks
#endif
#ifndef CONFIG_BLOCK_DEV_CACHE_SIZE
#define CONFIG_BLOCK_DEV_CACHE_SIZE 8
#endif

// The step a long truncation or removal is cut into: each step one transaction, its blocks
// written before the next (lib/lwext4/SOS-CHANGES.md). Upstream's 16 MB held up to 62 cache
// blocks for a fragmented file at 1 KB blocks; 1 MB held 12 (ext4.md §9.1). A file up to one
// step is removed in one transaction.
#ifndef CONFIG_MAX_TRUNCATE_SIZE
#define CONFIG_MAX_TRUNCATE_SIZE (1024ul * 1024ul)
#endif

// Allocations go through ext4_user_malloc() and the others (src/fs/ext4_mem.c): counted, and
// refused beyond a budget (ext4.md §5.4).
#ifndef CONFIG_USE_USER_MALLOC
#define CONFIG_USE_USER_MALLOC 1
#endif
#if CONFIG_USE_USER_MALLOC
#include <stddef.h>
// lwext4 maps ext4_malloc() and the others to these and declares none of them.
void *ext4_user_malloc(size_t n);
void *ext4_user_calloc(size_t count, size_t n);
void *ext4_user_realloc(void *p, size_t n);
void ext4_user_free(void *p);
#endif

#endif
