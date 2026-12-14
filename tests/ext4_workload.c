// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The H1 workload (ext4_workload.h).

#include "ext4_workload.h"

#include <stdint.h>
#include <stdio.h>

#include <ext4.h>

#define MP EXT4_WORKLOAD_MP

static ext4_workload_t *wl;

static bool failed(int r, const char *call)
{
    if (r == EOK)
        return false;
    if (!wl->failed++) {
        wl->first_error = r;
        wl->first_call = call;
    }
    if (!wl->stop_on_fail)
        fprintf(stderr, "workload: %s: %d\n", call, r);
    return wl->stop_on_fail;
}

// A call in the workload: its failure is counted; with stop_on_fail the workload ends there.
#define DO(call) do { if (failed((call), #call)) return false; } while (0)

static bool put(const char *path, const char *mode, size_t len, unsigned seed)
{
    ext4_file f;
    DO(ext4_fopen(&f, path, mode));
    uint8_t buf[4096];
    for (size_t at = 0; at < len;) {
        size_t n = len - at < sizeof buf ? len - at : sizeof buf;
        for (size_t i = 0; i < n; i++)
            buf[i] = (uint8_t)(seed + at + i);
        size_t done = 0;
        int r = ext4_fwrite(&f, buf, n, &done);
        if (failed(r, "ext4_fwrite")) {
            ext4_fclose(&f);
            return false;
        }
        at += n;
    }
    DO(ext4_fclose(&f));
    return true;
}

#define PUT(...) do { if (!put(__VA_ARGS__)) return false; } while (0)

static bool run(unsigned files)
{
    char path[64], to[64];
    DO(ext4_dir_mk(MP "var"));
    DO(ext4_dir_mk(MP "var/d"));
    for (unsigned i = 0; i < 20; i++) {
        snprintf(path, sizeof path, MP "var/d/a%u", i);
        PUT(path, "wb", i * 10240 + i, i);
    }
    DO(ext4_frename(MP "var/d/a0", MP "var/b0"));
    // Replace: the new file over an old one in one transaction, the old one displaced and then
    // removed (lib/lwext4/SOS-CHANGES.md); one small, one over a truncation step.
    DO(ext4_dir_mk(MP "var/.displaced"));
    PUT(MP "var/d/a1.new", "wb", 5000, 99);
    DO(ext4_frename_replace(MP "var/d/a1.new", MP "var/d/a1", MP "var/.displaced/1"));
    DO(ext4_fremove(MP "var/.displaced/1"));
    PUT(MP "var/d/a2.new", "wb", 1500000, 98);
    DO(ext4_frename_replace(MP "var/d/a2.new", MP "var/d/a2", MP "var/.displaced/2"));
    DO(ext4_fremove(MP "var/.displaced/2"));
    for (unsigned i = 3; i < 6; i++) {
        snprintf(path, sizeof path, MP "var/d/a%u", i);
        DO(ext4_fremove(path));
    }
    ext4_file f;
    DO(ext4_fopen(&f, MP "var/d/a6", "r+b"));
    int r = ext4_ftruncate(&f, 1000);
    int r2 = ext4_fclose(&f);
    DO(r);
    DO(r2);
    PUT(MP "var/d/a7", "ab", 20000, 7);
    DO(ext4_dir_mk(MP "var/d/sub"));
    PUT(MP "var/d/sub/x", "wb", 100, 1);
    DO(ext4_fremove(MP "var/d/sub/x"));
    DO(ext4_dir_rm(MP "var/d/sub"));
    DO(ext4_dir_mk(MP "var/many"));
    for (unsigned i = 0; i < files; i++) {
        snprintf(path, sizeof path, MP "var/many/file%05u.txt", i);
        PUT(path, "wb", 20 + i % 50, i);
    }
    for (unsigned i = 0; i < files; i += 2) {
        snprintf(path, sizeof path, MP "var/many/file%05u.txt", i);
        DO(ext4_fremove(path));
    }
    for (unsigned i = 1; i < files; i += 10) {
        snprintf(path, sizeof path, MP "var/many/file%05u.txt", i);
        snprintf(to, sizeof to, MP "var/many/moved%05u.txt", i);
        DO(ext4_frename(path, to));
    }
    return true;
}

void ext4_workload_run(ext4_workload_t *w)
{
    wl = w;
    w->failed = 0;
    w->first_error = 0;
    w->first_call = NULL;
    run(w->files);
    wl = NULL;
}
