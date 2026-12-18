// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>` on the SD card: the card's side of shell scripts (shell/script.h), through the file
// layer.

#include "files/script_fs.h"

#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/script.h"

// A root shell runs a script only from where only root writes, /sys and /var/conf (users.md §8.3).
// The check is on the path after path_resolve(): relative to the working directory, "." and ".."
// gone, no doubled or trailing '/'. The file layer follows no link of its own (a symbolic link
// is refused at open, ext4.md §4.7), so the resolved path is the file that is read. Every `sh`
// comes through here, a script's nested ones too. A user's shell runs a file from anywhere.
static bool script_resolve(shell_t *sh, const char *name, char *path, size_t size) {
    if (!path_resolve(sh->cwd, name, path, size)) {
        shell_eprintf(sh, "sh: path too long\n");
        return false;
    }
    if (shell_is_root(sh) && !path_is_root_only(path)) {
        shell_eprintf(sh, "sh: %.64s: a root shell runs scripts only from /sys or /var/conf, where "
                          "only root writes: copy it there first\n", name);
        return false;
    }
    return sdcard_mount(sh);
}

// What `path` is: FS_OK and whether it is a directory and its time, or why not. The fs_stat_t
// (288 bytes) is this frame's alone, not under the open and the read that follow.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  bool *dir, int64_t *mtime) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return err;
    // A directory named by itself, which after path_resolve() is the root alone: FatFs's f_stat()
    // reads no entry for it and said FR_INVALID_NAME ("invalid name", not "is a directory"),
    // where the layer gives an unnamed directory.
    if (st.kind == FS_KIND_DIR && !st.name[0])
        return FS_INVAL;
    *dir = st.kind == FS_KIND_DIR;
    *mtime = st.mtime;
    return FS_OK;
}

// Open, read, close: no handle is held between two lines (FF_FS_LOCK, script.h). Read as the
// shell the script runs in (files_cred()): the cred says whose handle it is; reading needs no
// right.
static int script_read_at(const shell_t *sh, const char *path, uint32_t off, char *buf,
                          size_t len, script_id_t *id, const char **why) {
    const fs_cred_t *who = files_cred(sh);
    bool dir = false;
    int64_t mtime = 0;
    fs_err_t err = stat_at(who, path, &dir, &mtime);
    if (err == FS_OK && dir) {
        *why = "is a directory";
        return -1;
    }
    if (err != FS_OK) {
        *why = fs_strerror(err);
        return -1;
    }
    // SRAM until PSRAM phase 4 (psram.md §7): a handle is no DMA target (fs.h FS_HEAP_FILES)
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*f));
    if (!f) {
        *why = "out of memory";
        return -1;
    }
    err = fs_open(f, who, path, FS_O_READ);
    if (err != FS_OK) {
        *why = fs_strerror(err);
        heap_release(HEAP_FILES, f);
        return -1;
    }
    // The identity (decision 23): over FatFs the first data cluster, 0 for an empty file, and
    // gen 0; with the size and the time, which FatFs keeps to 2 s.
    fs_id_t fid;
    fs_file_id(f, &fid);
    id->card = files_card();
    id->ino = fid.ino;
    id->gen = fid.gen;
    uint64_t size = fs_size(f);                 // 64-bit on exFAT: past 4 GiB, said as
    id->size = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;    // the most (over the cap)
    id->mtime = mtime;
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
