// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>` on the SD card: the FatFs side of shell scripts (shell/script.h).

#include "files/script_fs.h"

#include "ff.h"

#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "shell/script.h"

static bool script_resolve(shell_t *sh, const char *name, char *path, size_t size) {
    if (!path_resolve(sh->cwd, name, path, size)) {
        shell_eprintf(sh, "sh: path too long\n");
        return false;
    }
    return sdcard_mount(sh);
}

// Open, read, close: no FIL is held between two lines (FF_FS_LOCK, script.h).
static int script_read_at(const char *path, uint32_t off, char *buf, size_t len, script_id_t *id,
                          const char **why) {
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr == FR_OK && (fi.fattrib & AM_DIR)) {
        *why = "is a directory";
        return -1;
    }
    FIL *f = NULL;
    if (fr == FR_OK) {
        // DMA target: a FIL (psram.md §3.2)
        f = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*f));
        if (!f) {
            *why = "out of memory";
            return -1;
        }
        fr = f_open(f, path, FA_READ);
    }
    if (fr != FR_OK) {
        *why = files_error(fr);
        heap_release(HEAP_FILES, f);
        return -1;
    }
    id->card = files_card();
    id->cluster = (uint32_t)f->obj.sclust;
    FSIZE_t size = f_size(f);                   // 64-bit on exFAT: past 4 GiB, said as
    id->size = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;    // the most (over the cap)
    id->date = (uint32_t)fi.fdate << 16 | fi.ftime;
    UINT br = 0;
    fr = f_lseek(f, off);
    if (fr == FR_OK)
        fr = f_read(f, buf, (UINT)len, &br);
    f_close(f);
    heap_release(HEAP_FILES, f);
    if (fr != FR_OK) {
        *why = files_error(fr);
        return -1;
    }
    return (int)br;
}

static const script_fs_t script_fs = {script_resolve, script_read_at};

static void run_sh(shell_t *sh, int argc, char **argv) {
    script_command(sh, argc, argv, &script_fs);
}

const shell_cmd_t script_commands[] = {
    {"sh", NULL, run_sh, NULL, SHELL_PATH},
    {0},
};
