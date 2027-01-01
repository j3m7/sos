// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/lslib_cmd.h"

#include <string.h>

#include "core/core1.h"
#include "fs/fs.h"
#include "native/codecopy.h"
#include "script/script_rights.h"
#include "shell/lslib_text.h"
#if CODECOPY
#include "shell/codecopy_cmd.h"
#define USAGE "usage: lslib [empty | flash on|off]\n"
#else
#define USAGE "usage: lslib\n"
#endif
#include "shell/ps_cmd.h"

typedef struct {
    shell_t *sh;
    core1_row_t row;                    // the last one asked for
} asks_t;

static bool who(void *arg, uint32_t id, lslib_who_t *w) {
    asks_t *a = arg;
    for (unsigned i = 0; core1_row(i, &a->row); i++)
        if (a->row.id == id) {
            *w = (lslib_who_t){ .user = ps_user(&a->row), .path = a->row.what, .mine = script_may_control(a->sh, a->row.uid) };
            return true;
        }
    return false;
}

static lslib_file_t file(void *arg, const part_file_t *f) {
    (void)arg;
    fs_stat_t st;
    fs_err_t err = fs_stat(&FS_SYSTEM, f->path, &st);       // SOS asks: whoever may see this line learns no more than is in it
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR)
        return LSLIB_GONE;
    if (err != FS_OK)
        return LSLIB_UNKNOWN;
    bool same = st.id.ino == f->ino && st.id.gen == f->gen && st.size == f->size && st.mtime.sec == f->mtime;
    return same ? LSLIB_SAME : LSLIB_REPLACED;
}

static void line(void *arg, const char *text) {
    shell_printf(((asks_t *)arg)->sh, "%s\n", text);
}

void lslib_command(shell_t *sh, int argc, char **argv) {
#if CODECOPY
    if (argc == 2 && !strcmp(argv[1], "empty")) {
        codecopy_cmd_empty(sh);
        return;
    }
    if (argc == 3 && !strcmp(argv[1], "flash") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
        codecopy_cmd_switch(sh, argv[2][1] == 'n');
        return;
    }
#endif
    if (argc > 1) {
        shell_eprintf(sh, "lslib: %.40s: unknown option\n" USAGE, argv[1]);
        shell_job_misused(sh);
        return;
    }
    asks_t a = { .sh = sh };
    lslib_text(&(lslib_ask_t){ .who = who, .file = file, .line = line, .arg = &a, .in_flash = CODECOPY ? codecopy_runs : NULL });
#if CODECOPY
    codecopy_cmd_list(sh);
#endif
}
