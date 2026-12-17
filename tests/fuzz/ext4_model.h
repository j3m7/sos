// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How SOS reads a path on an ext4 card, for the fuzz targets that check what reaches the card
// (fuzz_sftp_fs.c, fuzz_path.c, and memcard.c, the SFTP targets' card). Written from the file
// layer's check (src/fs/fs.c, path_ok()) and the ext4 backend's walk (src/fs/fs_ext4.c, walk()),
// not from src/files/path.c, which it judges, nor from src/fs/fs_mem.c, the card it guards. Its
// loop has the shape path.c's resolve() has, so a misreading could be common to both: what
// holds it to the card is tests/test_ext4_model.c, which runs it against the ext4 backend.
//
//   - a path that doesn't start with a separator, or has a control character, DEL or one of
//     "*:<>?| in it, stops at the layer, which lets nothing of it reach the card (FS_INVAL; a
//     cred that may not write there is told FS_ACCES first);
//   - '/' and '\' both separate (the second until phase 4's step 7 takes it out,
//     docs/design/ext4.md §17), and an empty name is skipped;
//   - "." stays; ".." goes up by the text, and the root's is the root ("/var/log/../x" is
//     /var/x, where FatFs on exFAT stays: fat_model.h);
//   - a name is its bytes: no case folded, no dot or space dropped from its end;
//   - a path may name a directory itself (its last name "." or "..", or a separator at its
//     end): the calls that set a time, a mode or an owner act on that directory.
//
// Not modelled, each on the judge's side (a path read here as one the card acts on, where the
// backend would refuse it and change nothing): the length limits (255 bytes a name, 512 a
// path), /.removing, a missing directory or a file on the way, the calls that refuse a
// directory named by itself (open, mkdir, remove, rename), a name that is there or isn't where
// the call needs the other, a link or a special file at an open, and a read-only card.
//
// Not modelled, and not on the judge's side: a second name for an entry. The model reads the
// path's text, so a hard link under /home to a file under /sys, made on another system, is to
// it a path under /home, where the card would open the protected file to write. So is a
// damaged directory entry that points at the root's inode: the backend's ".." after it stays
// at the root, the model's goes up by the text. path.c reads text too and is as blind. Neither
// can happen on the fuzzers' card (fs_mem.c has no links and no damage), and SOS makes no hard
// link: a card written elsewhere is outside what this judge covers.

#ifndef SOS_EXT4_MODEL_H
#define SOS_EXT4_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static inline bool ext4_model_sep(char c) {
    return c == '/' || c == '\\';
}

// The path the card would act on, written to out (n bytes; strlen(p) + 2 always suffices) as
// "/a/b", "/" for the root. False where nothing reaches the card (the layer's refusals), or
// out is too small.
static inline bool ext4_model_path(const char *p, char *out, size_t n) {
    if (n < 2 || !ext4_model_sep(*p))
        return false;
    for (const unsigned char *c = (const unsigned char *)p; *c; c++)
        if (*c < 0x20 || *c == 0x7f || (*c < 0x80 && strchr("\"*:<>?|", *c)))
            return false;
    size_t len = 0;                       // out holds "" for "/" while building
    for (;;) {
        while (ext4_model_sep(*p))
            p++;
        if (!*p)
            break;
        const char *name = p;
        while (*p && !ext4_model_sep(*p))
            p++;
        size_t nlen = (size_t)(p - name);
        if (nlen == 1 && name[0] == '.')
            continue;
        if (nlen == 2 && name[0] == '.' && name[1] == '.') {
            while (len && out[len - 1] != '/')
                len--;                    // the last name goes
            if (len)
                len--;                    // ... and its '/'
            continue;
        }
        if (len + 1 + nlen + 1 > n)
            return false;
        out[len++] = '/';
        memcpy(out + len, name, nlen);
        len += nlen;
    }
    if (len == 0)
        out[len++] = '/';
    out[len] = '\0';
    return true;
}

// Is an ext4_model_path() result protected (docs/design/fs-layout.md §3): /sys and below, /var
// itself, /var/conf and below? By the names' bytes: /SYS is another directory on this card.
static inline bool ext4_model_protected(const char *ep) {
    const char *first = ep + 1;
    size_t first_len = strcspn(first, "/");
    if (first_len == 3 && !strncmp(first, "sys", 3))
        return true;
    if (first_len != 3 || strncmp(first, "var", 3))
        return false;
    if (!first[3])
        return true;
    return !strncmp(first + 4, "conf", 4) && (first[8] == '\0' || first[8] == '/');
}

// Would the card act on a protected path for p?
static inline bool ext4_model_path_protected(const char *p) {
    size_t n = strlen(p) + 2;             // all ext4_model_path() ever needs
    char *ep = malloc(n);
    if (!ep)
        abort();
    bool hit = ext4_model_path(p, ep, n) && ext4_model_protected(ep);
    free(ep);
    return hit;
}

#endif
