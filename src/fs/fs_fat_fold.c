// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs backend's case fold for names (fs_fat.h; fs_name_fold() in fs.h, decision 28).
// FatFs compares exFAT names through ff_wtoupper()'s table (ffunicode.c, the one f_mkfs makes
// the volume's up-case table from; FatFs never loads the volume's own), one UTF-16 unit at a
// time, so a code point above U+FFFF (a surrogate pair) has no case. Phase 4 deletes it (§6).

#include "fs/fs_fat.h"

#include "ff.h"

uint32_t fs_fat_name_fold(uint32_t c) {
    return c > 0xffff ? c : (uint32_t)ff_wtoupper((DWORD)c);
}
