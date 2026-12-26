// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// layer_files.h: a test's own files through the file layer.

#include "layer_files.h"

#include "fs/fs.h"

uint8_t layer_pattern(const char *path, uint32_t salt, uint32_t pos) {
    uint32_t h = 2166136261u ^ salt;
    for (const char *p = path; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    uint32_t x = h ^ (pos * 0x9E3779B1u) ^ (pos >> 7);
    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 12;
    return (uint8_t)x;
}

bool layer_put_file(const char *path, uint32_t size, uint32_t salt, int64_t mtime) {
    static uint8_t buf[4096];
    fs_file_t f;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) != FS_OK)
        return false;
    bool ok = true;
    for (uint32_t done = 0; ok && done < size;) {
        size_t n = size - done < sizeof(buf) ? size - done : sizeof(buf), wrote = 0;
        for (size_t i = 0; i < n; i++)
            buf[i] = layer_pattern(path, salt, done + (uint32_t)i);
        ok = fs_write(&f, buf, n, &wrote) == FS_OK && wrote == n;
        done += (uint32_t)n;
    }
    fs_err_t err = mtime ? fs_close_at(&f, fs_time_s(mtime)) : fs_close(&f);
    return err == FS_OK && ok;
}

int layer_entries(const char *path) {
    fs_dir_t d;
    fs_stat_t st;
    if (fs_opendir(&d, &FS_SYSTEM, path) != FS_OK)
        return -1;
    int n = 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}
