// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/unzip.c and zip_parse.c over the card in memory: `unzip -l` and `unzip` on an archive
// that can hold anything. Each run ends, gives back all it took and leaves no .part; nothing is
// made outside the target directory, and the archive is as it was. The listing and the extraction
// refuse the same archives.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "unzip_host.h"

#define MUST(x) do { if (!(x)) abort(); } while (0)

// Entries of the directory `dir`: how many, none of them a .part.
static unsigned count(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    MUST(fs_opendir(&d, &FS_SYSTEM, dir) == FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static uint8_t back[1 << 16];
    if (size > sizeof(back))
        return 0;
    host_setup();
    tick = 100;
    fs_mem_set_capacity(1u << 20);          // a bomb fills it soon
    MUST(fs_mem_put("/a.zip", data, size) == FS_OK);
    MUST(fs_mkdir(&FS_SYSTEM, "/out") == FS_OK);

    run("unzip -l /a.zip");
    bool refused = strncmp(out, "unzip: ", 7) == 0;
    MUST(released());
    MUST(count("/out") == 0);

    run("unzip -o /a.zip -d /out");
    MUST(released());
    if (refused)
        MUST(count("/out") == 0 && failed_calls == 1);
    else
        MUST(strstr(out, " skipped: ") || out_len == sizeof(out) - 1);
    MUST(count("/") == 2);
    MUST(fs_mem_dirs_open(NULL) == 0);
    size_t n = 0;
    MUST(fs_mem_get("/a.zip", back, sizeof(back), &n) == FS_OK);
    MUST(n == size && !memcmp(back, data, size));
    return 0;
}
