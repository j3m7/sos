// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The message of the day (motd.h). shell_write() filters what a terminal could act on, so the
// file can't draw or send escape sequences.

#include "files/motd.h"

#include "core/heaptag.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"

typedef struct {
    fs_file_t f;
    char text[MOTD_MAX];
} motd_t;

void motd_show(shell_t *sh) {
    if (!sdcard_mounted())              // never mounts one: a login doesn't wait for a card
        return;
    motd_t *m = heap_alloc_in(HEAP_SHELL, HEAP_FAST, sizeof(*m));
    if (!m)
        return;
    size_t len = 0;
    bool cut = false;
    sdcard_short_wait_begin();
    if (fs_open(&m->f, files_cred(sh), MOTD_PATH, FS_O_READ) == FS_OK) {
        cut = fs_size(&m->f) > MOTD_MAX;
        if (fs_read(&m->f, m->text, MOTD_MAX, &len) != FS_OK)
            len = 0;
        fs_close(&m->f);
    }
    sdcard_short_wait_end();
    if (len && cut) {
        size_t end = len;
        while (end && m->text[end - 1] != '\n')
            end--;
        if (end)                        // else one long line: as much of it as was read
            len = end;
    }
    if (len) {
        shell_write(sh, m->text, len);
        shell_term_flush(sh);           // half a character at the end
        if (m->text[len - 1] != '\n')
            shell_write(sh, "\n", 1);
        if (cut)
            shell_printf(sh, "[" MOTD_PATH " is cut here: %u bytes at most]\n", MOTD_MAX);
    }
    heap_release(HEAP_SHELL, m);
}
