// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A test's own files on the card, made and read through the file layer as FS_SYSTEM, whatever
// backend is behind it (fs_mem, ext4, FatFs): for a test source built over more than one. The
// bytes are fsck_disk_pattern()'s, so a file made here holds what fsck_disk_put_file() would.

#ifndef SOS_TESTS_LAYER_FILES_H
#define SOS_TESTS_LAYER_FILES_H

#include <stdbool.h>
#include <stdint.h>

// The byte at `pos` of a file made with `salt` at `path`.
uint8_t layer_pattern(const char *path, uint32_t salt, uint32_t pos);

// `path` made or emptied, then `size` bytes of layer_pattern() written; closed with `mtime` as
// its time unless it is 0 (then the backend's clock).
bool layer_put_file(const char *path, uint32_t size, uint32_t salt, int64_t mtime);

// Entries in the directory at `path`, -1 if it can't be listed.
int layer_entries(const char *path);

#endif
