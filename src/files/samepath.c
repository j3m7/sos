// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Paths compared by what the card says they name (samepath.h).

#include "files/samepath.h"

#include <string.h>

#include "fs/fs.h"

#define SAMEPATH_MAX 512                // the file layer's longest path, 511 bytes (#1427):
                                        // SFTP renames such paths; the commands' are shorter

// `path` with its separators made single and no '/' at the end, into out; false if it doesn't
// fit. A name is its bytes on the card (ext4), so this is the path as the card names it.
static bool canonical(const char *path, char *out, size_t cap) {
    size_t in = 0, len = 0;
    if (cap < 2 || path[0] != '/')
        return false;
    out[len++] = '/';
    out[len] = '\0';
    while (path[in]) {
        while (path[in] == '/')
            in++;
        size_t n = strcspn(path + in, "/");
        if (n == 0)
            break;
        if (len > 1)
            out[len++] = '/';
        if (len + n >= cap)
            return false;
        memcpy(out + len, path + in, n);
        len += n;
        out[len] = '\0';
        in += n;
    }
    return true;
}

// canonical(), and what the card has there (st, if not NULL): its fs_stat_t when the path
// exists, one lookup. The root is found, a directory, without a lookup. The lookup is the
// caller's (`who`), as the rename that follows is: what it finds is what that caller may see
// (docs/design/permissions.md §8).
static bool stored_stat(const fs_cred_t *who, const char *path, char *out, size_t cap,
                        samepath_stat_t *st) {
    if (st) {
        memset(st, 0, sizeof(*st));
        st->found = true;
        st->st.kind = FS_KIND_DIR;
    }
    if (!canonical(path, out, cap))
        return false;
    if (st && strcmp(out, "/"))
        st->found = fs_stat(who, out, &st->st) == FS_OK;
    return true;
}

bool samepath_stored(const char *path, char *out, size_t cap) {
    return canonical(path, out, cap);
}

// Is the entry found at both paths one file (an inode under two names: a hard link made on a
// computer)? Only when the card gives identities (fs_stat_t.id: ext4's inode and generation).
static bool same_inode(const samepath_stat_t *a, const samepath_stat_t *b) {
    return a->found && b->found && a->st.id.ino && a->st.id.ino == b->st.id.ino &&
           a->st.id.gen == b->st.id.gen;
}

samepath_t samepath_move_stat(const fs_cred_t *who, const char *src, const char *dst,
                              samepath_stat_t *ss, samepath_stat_t *ds) {
    // The one scratch pair (samepath.h: used only inside this call; core 0, never re-entered).
    static char s[SAMEPATH_MAX], d[SAMEPATH_MAX];
    samepath_stat_t own, own_d;         // src's and dst's, when the caller doesn't want them
    samepath_stat_t *sst = ss ? ss : &own, *dst_st = ds ? ds : &own_d;
    if (!stored_stat(who, src, s, sizeof(s), sst) ||
        !stored_stat(who, dst, d, sizeof(d), dst_st)) {
        memset(sst, 0, sizeof(*sst));   // not looked at in full: nothing found
        memset(dst_st, 0, sizeof(*dst_st));
        return SAMEPATH_TOO_LONG;
    }
    if (!strcmp(s, "/"))
        return SAMEPATH_INSIDE;         // everything is below the root
    if (!sst->found)
        return SAMEPATH_APART;          // no source: the rename says so
    // One entry: the same path, or the same inode under another name.
    if (!strcmp(s, d) || same_inode(sst, dst_st))
        return SAMEPATH_SAME;
    // Below the source directory (one name each: ext4 has no links to directories, and the
    // layer follows none). Below a file isn't a place: the rename says so, not "into itself".
    size_t n = strlen(s);
    if (sst->st.kind == FS_KIND_DIR && !strncmp(s, d, n) && d[n] == '/')
        return SAMEPATH_INSIDE;
    return SAMEPATH_APART;
}

samepath_t samepath_move(const fs_cred_t *who, const char *src, const char *dst) {
    return samepath_move_stat(who, src, dst, NULL, NULL);
}

const char *samepath_refusal(samepath_t r) {
    switch (r) {
    case SAMEPATH_SAME:
        return "source and destination are the same";
    case SAMEPATH_INSIDE:
        return "can't move a directory into itself";
    case SAMEPATH_TOO_LONG:
        return "path too long";
    case SAMEPATH_APART:
        break;
    }
    return NULL;
}

// The fs_stat_t (296 bytes) is in this frame only.
__attribute__((noinline)) samepath_made_t samepath_made(const fs_cred_t *who, const char *path,
                                                        const fs_id_t *made, fs_err_t *err) {
    fs_stat_t st;
    *err = fs_stat(who, path, &st);
    if (*err != FS_OK)
        return *err == FS_NOENT || *err == FS_NOPATH || *err == FS_NOTDIR ? MADE_GONE : MADE_UNKNOWN;
    return st.kind == FS_KIND_FILE && st.id.ino == made->ino && st.id.gen == made->gen
               ? MADE_SAME : MADE_OTHER;
}

const char *files_not_made(const fs_cred_t *who, const char *path, const fs_id_t *made) {
    fs_err_t err;
    samepath_made_t at = samepath_made(who, path, made, &err);
    return at == MADE_SAME    ? NULL
           : at == MADE_GONE  ? "the temporary file is gone"
           : at == MADE_OTHER ? "another file is in the temporary file's place"
                              : fs_strerror(err);
}
