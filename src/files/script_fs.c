// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>` on the SD card: the card's side of shell scripts (shell/script.h), through the file
// layer.

#include "files/script_fs.h"

#include "core/heaptag.h"
#include "cron/cron.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/script.h"

// The path after path_resolve(): relative to the working directory, "." and ".." gone, no doubled or
// trailing '/'. The file layer follows no link of its own (a symbolic link is refused at open,
// ext4.md §4.1), so the resolved path is the file that is read. Every `sh` comes through here, a
// script's nested ones too. A file runs where whoever runs it may execute it, wherever it is
// (permissions.md §3, §7): the test is the layer's, at each open (script_read_at()).
static bool script_resolve(shell_t *sh, const char *name, char *path, size_t size) {
    if (!path_resolve(sh->cwd, name, path, size)) {
        shell_eprintf(sh, "sh: path too long\n");
        return false;
    }
    if (!sdcard_mount(sh))
        return false;
    fs_err_t err = asdir_check(files_cred(sh), sh->cwd, name, path);
    if (err != FS_OK) {
        shell_eprintf(sh, "sh: %s: %s\n", name, fs_strerror(err));
        return false;
    }
    if (cron_refuses(sh, path))               // root's schedule: said in the log
        return false;
    files_warn_untrusted(sh, "sh", path);     // root's shell runs it with root's rights
    return true;
}

// What `path` is: FS_OK and whether it is a directory, its time, owner and mode, or why not. The
// fs_stat_t (296 bytes) is this frame's alone, not under the open and the read that follow.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  bool *dir, script_id_t *id) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return err;
    // A directory named by itself, which after path_resolve() is the root alone: FS_INVAL
    // ("invalid name", not "is a directory"), as FatFs's f_stat() said, which read no entry for
    // it; the layer gives an unnamed directory.
    if (st.kind == FS_KIND_DIR && !st.name[0])
        return FS_INVAL;
    *dir = st.kind == FS_KIND_DIR;
    id->mtime = st.mtime.sec;
    id->mtime_nsec = st.mtime.nsec;
    id->owner = (uint32_t)st.uid | (uint32_t)st.gid << 16;
    id->mode = st.mode;
    return FS_OK;
}

// Open, read, close: no handle is held between two lines (the open-file table, script.h). Opened
// to run, as the shell the script runs in (files_cred(), permissions.md §3, §4): the layer tests
// read and execute at each of these opens, the check pass's and the run pass's alike, so a file
// swapped, given away or unmarked between two lines stops the script (its identity says so too).
static int script_read_at(const shell_t *sh, const char *path, uint32_t off, char *buf,
                          size_t len, script_id_t *id, const char **why) {
    const fs_cred_t *who = files_cred(sh);
    bool dir = false;
    fs_err_t err = stat_at(who, path, &dir, id);
    if (err == FS_OK && dir) {
        *why = "is a directory";
        return -1;
    }
    if (err != FS_OK) {
        *why = fs_strerror(err);
        return -1;
    }
    // Small (80 B): stays in SRAM, not worth the pool (psram.md §5)
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f));
    if (!f) {
        *why = "out of memory";
        return -1;
    }
    err = fs_open(f, who, path, FS_O_READ | FS_O_EXEC);
    if (err != FS_OK) {
        *why = fs_strerror(err);
        heap_release(HEAP_FILES, f);
        return -1;
    }
    // The identity (decision 23): the inode number and generation; with the size and the time.
    fs_id_t fid;
    fs_file_id(f, &fid);
    id->card = files_card();
    id->ino = fid.ino;
    id->gen = fid.gen;
    uint64_t size = fs_size(f);                 // 64-bit: past 4 GiB, said as
    id->size = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;    // the most (over the cap)
    size_t got = 0;
    err = fs_seek(f, off);
    if (err == FS_OK)
        err = fs_read(f, buf, len, &got);
    fs_close(f);
    heap_release(HEAP_FILES, f);
    if (err != FS_OK) {
        *why = fs_strerror(err);
        return -1;
    }
    return (int)got;
}

static const script_fs_t script_fs = {script_resolve, script_read_at};

static void run_sh(shell_t *sh, int argc, char **argv) {
    script_command(sh, argc, argv, &script_fs);
}

const shell_cmd_t script_commands[] = {
    {"sh", NULL, run_sh, NULL, SHELL_PATH},
    {0},
};
