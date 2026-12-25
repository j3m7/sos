// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cron_port.h's files on the board: /var/conf/cron.tab and its .part and .old, through the file
// layer (src/fs). Apart from cron_board.c so that a host test runs it over the card in memory.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "cron/cron_port.h"
#include "files/sdcard.h"
#include "fs/fs.h"

// The table's files are root's: /var/conf is protected, and no user opens them (permissions.md
// §8.1). cron writes the table on behalf of whoever ran `cron add`, `del`, `enable` or `disable`
// (their own entries, or root's for any), as it writes a mail account's file, and on its own when
// no shell is in reach (a load, an entry disabled after a crash). So every call below asks as
// FS_ROOT. The scripts cron runs are another matter: they are opened as the entry's user.
#define CRON_CRED (&FS_ROOT)

// A script an entry names runs as the entry's user (permissions.md §3, §8.1): read and execute
// for `who`, wherever the file is. The same test the run makes at its open, so that a mistake
// shows at `cron add`; the test that counts is the one at the run.
const char *cron_port_may_run(const fs_cred_t *who, const char *path) {
    fs_file_t *f = heap_alloc_in(HEAP_SHELL, HEAP_FAST, sizeof(fs_file_t));
    if (!f)
        return "not enough memory";
    fs_err_t err = fs_open(f, who, path, FS_O_READ | FS_O_EXEC);
    if (err == FS_OK)
        fs_close(f);
    heap_release(HEAP_SHELL, f);
    return err == FS_OK ? NULL : fs_strerror(err);
}

// A user's task output: one line appended to <home>/cron.log as the user (private), the file
// turned into cron.log.1 first once it holds CRON_USER_LOG_MAX bytes. The user's own credential
// does all of it: their home is theirs to write, and nothing else is reached.
const char *cron_port_user_log(const fs_cred_t *who, const char *home, const char *line) {
    char path[160], old[168];
    if (!who || !home || strlen(home) + sizeof("/" CRON_USER_LOG ".1") > sizeof(path))
        return "no home";
    snprintf(path, sizeof(path), "%s/" CRON_USER_LOG, home);
    snprintf(old, sizeof(old), "%s.1", path);
    fs_file_t *f = heap_alloc_in(HEAP_SHELL, HEAP_FAST, sizeof(fs_file_t));
    if (!f)
        return "not enough memory";
    const char *why = NULL;
    for (int pass = 0; pass < 2 && !why; pass++) {
        fs_err_t err = fs_open(f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_APPEND | FS_O_PRIVATE);
        if (err != FS_OK) {
            why = err == FS_ACCES ? "permission denied" : "can't be opened";
            break;
        }
        if (pass == 0 && fs_size(f) >= CRON_USER_LOG_MAX) {
            fs_close(f);
            if (fs_rename(who, path, old, FS_RENAME_REPLACE) != FS_OK)
                why = "can't be turned over";
            continue;                   // the new file, pass 1
        }
        size_t len = strlen(line), put = 0;
        if (fs_write(f, line, len, &put) != FS_OK || put != len ||
            fs_write(f, "\n", 1, &put) != FS_OK || put != 1)
            why = "the card is full or failed";
        if (fs_close(f) != FS_OK && !why)
            why = "the card failed";
        break;
    }
    heap_release(HEAP_SHELL, f);
    return why;
}

int cron_port_read(const char *path, char *buf, size_t size, const char **why) {
    // Small (80 B): stays in SRAM, not worth the pool (psram.md §5)
    fs_file_t *f = heap_alloc_in(HEAP_SHELL, HEAP_FAST, sizeof(fs_file_t));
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
    // Small (80 B): stays in SRAM, not worth the pool (psram.md §5)
    fs_file_t *f = heap_alloc_in(HEAP_SHELL, HEAP_FAST, sizeof(fs_file_t));
    if (!f)
        return "not enough memory";
    const char *why = NULL;
    size_t put = 0;
    // The table is private (0600, docs/design/permissions.md §5), and so is every file written
    // for it. A .part takes the mode of the table it is renamed over (0600 for a new one).
    if (fs_open(f, CRON_CRED, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_PRIVATE) !=
        FS_OK) {
        why = "can't be written";
    } else {
        if (fs_write(f, buf, len, &put) != FS_OK || put != len)
            why = "the card is full or failed";
        if (fs_close(f) != FS_OK && !why)
            why = "the card failed";
    }
    heap_release(HEAP_SHELL, f);
    size_t n = strlen(path);
    char dest[48];
    if (!why && n > 5 && n - 5 < sizeof(dest) && !strcmp(path + n - 5, ".part")) {
        memcpy(dest, path, n - 5);
        dest[n - 5] = '\0';
        // It stays root's. A failure leaves it private, which is what the table is anyway: the
        // rename that follows is cron's own (cron_port_rename()).
        fs_take_mode(&FS_SYSTEM, path, dest, FS_MODE_FILE_PRIVATE);
    }
    return why;
}

// 0, CRON_FILE_NONE for a name that isn't there (or a directory on the way, missing or a file:
// FS_NOPATH, FS_NOTDIR for a file), or -1.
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
