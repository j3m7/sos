// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// extract_card.h in the firmware. Nothing else calls the file layer between two calls of one pass (fs.c: core 0 alone calls it, a
// job step at a time), so a look and the change after it are one thing here. Each function that holds an fs_stat_t (296 bytes)
// keeps a frame of its own, so that it is on core 0's stack only while it is needed.

#include "files/extract_card.h"

#include "files/files.h"
#include "files/rm.h"

// FS_OK: it is `id`, of this kind. FS_NOENT: the name leads to something else, or to nothing. Else why the card didn't say.
static __attribute__((noinline)) fs_err_t is_still(const fs_cred_t *who, const char *path, uint8_t kind, const fs_id_t *id) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return err;
    return st.kind == kind && st.id.ino == id->ino && st.id.gen == id->gen ? FS_OK : FS_NOENT;
}

static __attribute__((noinline)) fs_err_t which(const fs_cred_t *who, const char *path, fs_id_t *id) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err == FS_OK)
        *id = st.id;
    return err;
}

fs_err_t extract_dir_make(const fs_cred_t *who, const char *path, bool is_private, fs_id_t *id, fs_err_t *look) {
    fs_err_t err = is_private ? fs_mkdir_flags(who, path, FS_O_PRIVATE) : fs_mkdir(who, path);
    *look = err == FS_OK ? which(who, path, id) : err;
    return err;
}

extract_ours_t extract_dir_finish(const fs_cred_t *who, const char *path, const fs_id_t *id, const fs_time_t *date, unsigned mode) {
    switch (is_still(who, path, FS_KIND_DIR, id)) {
    case FS_OK:
        break;
    case FS_NOENT:
    case FS_NOPATH:
    case FS_NOTDIR:
        return EXTRACT_OTHER;
    default:                            // a directory above it that its own mode has closed by now, or the card
        return EXTRACT_UNKNOWN;
    }
    if (date)
        fs_set_times(who, path, *date);
    if (mode != EXTRACT_KEEP_MODE)
        fs_set_mode(who, path, mode);
    return EXTRACT_OURS;
}

__attribute__((noinline)) void extract_dir_narrow(const fs_cred_t *who, const char *path, unsigned mode) {
    fs_stat_t st;
    if (fs_stat(who, path, &st) != FS_OK || st.kind != FS_KIND_DIR ||
        st.uid != (fs_cred_is_root(who) ? 0 : who->uid))      // the uid it makes as
        return;
    unsigned was = st.mode & 07777u, want = was & mode;
    if (want != was)
        fs_set_mode(who, path, want);
}

fs_err_t extract_dir_remove(shell_t *sh, const char *path, const char **in_use) {
    const char *user;
    *in_use = rm_cwd_refusal(sh, path, &user);
    return *in_use ? FS_BUSY : fs_remove(files_cred(sh), path);
}

fs_err_t extract_file_remove(const fs_cred_t *who, const char *path) {
    return fs_remove(who, path);
}

fs_err_t extract_part_place(const fs_cred_t *who, const char *part, const char *dest, const fs_id_t *id, bool look, bool replace,
                            extract_ours_t *ours) {
    *ours = EXTRACT_OURS;
    if (look || replace) {
        fs_err_t err = is_still(who, part, FS_KIND_FILE, id);
        if (err != FS_OK) {
            *ours = err == FS_NOENT ? EXTRACT_OTHER : EXTRACT_UNKNOWN;
            return err;
        }
    }
    return fs_rename(who, part, dest, replace ? FS_RENAME_REPLACE : 0);
}

void extract_far_mode(const fs_cred_t *who, const char *dest, const fs_id_t *id, unsigned mode) {
    (void)id;                           // the pass of the rename: it is that file
    fs_set_mode(who, dest, mode);
}

fs_err_t extract_part_drop(const fs_cred_t *who, const char *part, const fs_id_t *id) {
    fs_err_t err = is_still(who, part, FS_KIND_FILE, id);
    return err == FS_OK ? fs_remove(who, part) : err;
}
