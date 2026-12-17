// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/path.c as the shell's file commands use it on a path someone typed: files.c's
// resolve() makes path_resolve(sh->cwd, arg, out, PATH_LEN) of it, the command checks
// files_write_allowed(), that is path_is_protected(out), and hands `out` to the card. An SSH
// session isn't admin, so for it that check is all that stands between a typed path and
// /sys, /var or /var/conf.
//
// Input: [cwd length][cwd][the argument...]. The working directory is what `cd` would have
// made of the cwd bytes from "/" (path_resolve() into SHELL_PATH_MAX; whether it exists aside).
// Checked:
//   - path_resolve()'s contract, in buffers of exactly their size: the result fits in n bytes
//     with its NUL, is absolute, has no empty, "." or ".." names and no trailing '/'; a smaller
//     buffer gives the same result or false, and false where the result doesn't fit;
//   - when path_is_protected() lets a resolved path through, the card doesn't act on a
//     protected path for it: not the ext4 card (tests/fuzz/ext4_model.h: written apart from
//     path.c, from the layer's check and the ext4 backend's walk), and not an exFAT card while
//     FatFs is still built (tests/fuzz/fat_model.h, from ff.c), as a path to change and as an
//     f_rename's new name;
//   - the same for the argument as typed, unresolved: path_is_protected() reads ".." both ways
//     (up, as ext4 does; staying, as FatFs does on exFAT), so a caller that hands the card a
//     path without resolving it is still kept out (#299).

#include <stdlib.h>
#include <string.h>

#include "files/path.h"

#include "ext4_model.h"
#include "fat_model.h"
#include "fuzz.h"

#define PATH_LEN       256              // src/files/files.c
#define SHELL_PATH_MAX 128              // src/shell/shell.h: sh->cwd

static char *dup_exact(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (!p)
        abort();
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

// path_resolve() into a buffer of exactly n bytes; the result (copied) or NULL if it failed.
static char *resolve(const char *cwd, const char *arg, size_t n) {
    char *out = malloc(n);
    if (!out)
        abort();
    char *r = NULL;
    if (path_resolve(cwd, arg, out, n)) {
        size_t len = strnlen(out, n);
        if (len == n)
            abort();                    // not terminated within n
        r = dup_exact(out, len);
    }
    free(out);
    return r;
}

// Absolute, normalized: "/" or "/a/b", no empty, "." or ".." names, and no '\\', which FatFs
// would split on (#299).
static void check_normal(const char *p) {
    if (p[0] != '/' || strchr(p, '\\'))
        abort();
    if (!p[1])
        return;
    for (const char *c = p; *c;) {
        c++;                            // past the '/'
        size_t n = strcspn(c, "/");
        if (n == 0 || (n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.'))
            abort();
        c += n;
    }
}

// Would either card act on a protected path for p: ext4, or exFAT through FatFs (as a path to
// change, or as a rename's new name)?
static bool card_protected(const char *p) {
    return ext4_model_path_protected(p) || fat_path_protected(p, false) ||
           fat_path_protected(p, true);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t cn = fuzz_byte(&data, &size) % 160;
    if (cn > size)
        cn = size;
    // (A NUL inside either ends it there, as it would a C string.)
    char *raw_cwd = dup_exact((const char *)data, cn);
    char *arg = dup_exact((const char *)data + cn, size - cn);

    char *cwd = resolve("/", raw_cwd, SHELL_PATH_MAX);
    if (!cwd)
        cwd = dup_exact("/", 1);
    check_normal(cwd);

    char *out = resolve(cwd, arg, PATH_LEN);
    if (out) {
        check_normal(out);
        size_t len = strlen(out);
        // Smaller buffers: just big enough gives the same result or false (path_resolve() needs
        // room for a name that a later ".." drops), one byte less gives false.
        char *fits = resolve(cwd, arg, len + 1), *short_ = resolve(cwd, arg, len);
        if ((fits && strcmp(fits, out)) || short_)
            abort();
        free(fits);
        free(short_);
        if (!path_is_protected(out) && card_protected(out))
            abort();                    // path.c lets through what a card reads as protected
    }
    if (!path_is_protected(arg) && card_protected(arg))
        abort();                        // the same, for a path no one resolved

    free(out);
    free(cwd);
    free(arg);
    free(raw_cwd);
    return 0;
}
