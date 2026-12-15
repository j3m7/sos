// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cron_port.h's files on the board: /var/conf/cron.tab and its .part and .old, through the file
// layer (src/fs). Apart from cron_board.c so that a host test runs it over the FatFs backend.

#include <stdint.h>

#include "core/heaptag.h"
#include "cron/cron_port.h"
#include "files/sdcard.h"
#include "fs/fs.h"

// The table's files are the console's: /var/conf is protected, and only the console changes the
// table (`cron add`, `del`, `enable` and `disable` need an admin shell, whose files_cred() is
// FS_CONSOLE), or cron itself on the console's behalf when no shell is in reach (a load, an
// entry disabled after a crash). So every call below asks as FS_CONSOLE.
#define CRON_CRED (&FS_CONSOLE)

int cron_port_read(const char *path, char *buf, size_t size, const char **why) {
    // DMA target: embeds a FIL in its file handle (psram.md §3.2)
    fs_file_t *f = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(fs_file_t));
    if (!f) {
        *why = "not enough memory";
        return -1;
    }
    int n = -1;
    fs_err_t err = fs_open(f, CRON_CRED, path, FS_O_READ);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR || err == FS_ISDIR) {
        n = CRON_FILE_NONE;
    } else if (err != FS_OK) {
        *why = "can't be opened";
    } else {
        size_t got = 0;
        uint64_t len = fs_size(f);
        if (len > size)
            *why = "too long";
        else if (fs_read(f, buf, (size_t)len, &got) != FS_OK || got != len)
            *why = "can't be read";
        else
            n = (int)got;
        fs_close(f);
    }
    heap_release(HEAP_SHELL, f);
    return n;
}

const char *cron_port_write(const char *path, const char *buf, size_t len) {
    if (!sdcard_mounted())
        return "no card";
    fs_err_t err = fs_mkdir(CRON_CRED, "/var");
    if (err != FS_OK && err != FS_EXIST)
        return "/var can't be made";
    err = fs_mkdir(CRON_CRED, "/var/conf");
    if (err != FS_OK && err != FS_EXIST)
        return "/var/conf can't be made";
    // DMA target: embeds a FIL in its file handle (psram.md §3.2)
    fs_file_t *f = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(fs_file_t));
    if (!f)
        return "not enough memory";
    const char *why = NULL;
    size_t put = 0;
    if (fs_open(f, CRON_CRED, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) != FS_OK) {
        why = "can't be written";
    } else {
        if (fs_write(f, buf, len, &put) != FS_OK || put != len)
            why = "the card is full or failed";
        if (fs_close(f) != FS_OK && !why)
            why = "the card failed";
    }
    heap_release(HEAP_SHELL, f);
    return why;
}

// 0, CRON_FILE_NONE for a name that isn't there (or a directory on the way, missing or a file:
// FS_NOPATH over FatFs, FS_NOTDIR for a file over ext4), or -1.
static int name_result(fs_err_t err) {
    if (err == FS_OK)
        return 0;
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR ? CRON_FILE_NONE : -1;
}

int cron_port_rename(const char *from, const char *to) {
    return name_result(fs_rename(CRON_CRED, from, to, 0));
}

int cron_port_unlink(const char *path) {
    return name_result(fs_remove(CRON_CRED, path));
}
