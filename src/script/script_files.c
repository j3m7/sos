// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See script_files.h.

#include "script/script_files.h"

#include "core/heap.h"
#include "core/heaptag.h"

// What a call says no to by itself, without the file layer.
static const char *words(int32_t e) {
    switch (e) {
    case SOS_EBADF:        return "not an open file";
    case SOS_EMFILE:       return "too many open files";
    case SOS_EFBIG:        return "too far past the end of the file";
    case SOS_ENAMETOOLONG: return "path too long";
    case SOS_ENOSYS:       return "unknown request";
    default:               return "invalid argument";
    }
}

// Both in one piece: a script's record is its own (docs/design/psram.md).
typedef struct {
    openfiles_t files;                  // first: it is what the caller has
    openfiles_paths_t paths;
} script_open_t;

bool script_files_serve(openfiles_t **files, const fs_cred_t *who, const openfiles_req_t *req,
                        uint8_t *data, openfiles_ans_t *ans, const char **why, openfiles_told_t *changes, void *of) {
    *why = NULL;
    if (!*files) {
        script_open_t *o = heap_zalloc(HEAP_LUA, sizeof *o);
        if (!o) {
            *ans = (openfiles_ans_t){ .value = -SOS_ENOMEM };
            *why = "out of memory";
            return true;
        }
        *files = &o->files;
        openfiles_begin(*files, &o->paths, who, "/");      // a script's paths come resolved
        (*files)->changes = changes;
        (*files)->changes_of = of;
    }
    if (!openfiles_serve(*files, req, data, ans))
        return false;
    if (ans->value < 0)
        *why = ans->err != FS_OK ? fs_strerror(ans->err) : words(-ans->value);
    return true;
}

bool script_files_close_one(openfiles_t **files, const char **why) {
    fs_err_t err = FS_OK;
    *why = NULL;
    if (*files && openfiles_close_one(*files, &err)) {
        if (err != FS_OK)
            *why = fs_strerror(err);
        return true;
    }
    heap_release(HEAP_LUA, *files);
    *files = NULL;
    return false;
}
