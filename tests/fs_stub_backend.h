// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEMPORARY: deleted with tests/stubs/ff.h (#1198), once no host test keeps a card behind FatFs's
// calls.
//
// The file layer's backend over the FatFs stand-in (tests/stubs/ff.h), for the host tests whose
// card in memory is made of their own f_open(), f_stat() and the rest (test_files, test_sftp_fs,
// test_gzip, test_tar, tests/fuzz/memcard.c, ...). While a module still calls f_*() and the
// helpers it uses call the layer (docs/design/ext4.md §8, phase 2), both have to reach the same
// card: the layer's calls come here and go to the test's f_*(). A test gives it to fs_init()
// where it sets its card up.
//
// It answers as the FatFs backend (src/fs/fs_fat.c) does, without FatFs's internals: the same
// FRESULT to fs_err_t mapping, the same paths refused, the same look again at FR_DENIED. What a
// stand-in can't give: a file's identity (0), a directory's size (0), the card's space.

#ifndef SOS_TESTS_FS_STUB_BACKEND_H
#define SOS_TESTS_FS_STUB_BACKEND_H

#include "fs/fs_backend.h"

extern const fs_backend_t fs_stub_backend;

#endif
