// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The keys trusted to sign packages, /var/conf/pkg/keys (docs/design/packages.md §7): what a package's signature
// is worth, and `pkg key`.

#ifndef SOS_PKGKEYS_H
#define SOS_PKGKEYS_H

#include <stddef.h>

#include "fs/fs.h"
#include "pkg/sshsig.h"
#include "shell/shell.h"

#define PKGKEYS_MAX (8 * 1024)      // the file at most: about 80 keys
#define PKGKEYS_NS  "sos-package"   // ssh-keygen -Y sign's -n

typedef struct {
    char *text;                     // on the heap (HEAP_FILES); NULL: no file, so nobody is trusted
    size_t len;
} pkgkeys_t;

// Read them, for whoever asks: which keys are trusted is no secret. FS_OK too when there is no file.
fs_err_t pkgkeys_load(const fs_cred_t *who, pkgkeys_t *k);
void pkgkeys_free(pkgkeys_t *k);

typedef enum {
    PKGSIG_GOOD,                    // a trusted key's, over this PKG
    PKGSIG_NONE,                    // not signed
    PKGSIG_UNKNOWN,                 // a good signature, by a key that isn't trusted
    PKGSIG_BAD,                     // there is one, and it is wrong: refused whatever is asked
} pkgsig_t;

typedef struct {
    pkgsig_t is;
    const char *why;                // PKGSIG_BAD
    char by[SSHSIG_KEY_NAME_MAX + 1];   // GOOD: the key's name; UNKNOWN, or a key with no name: its fingerprint
} pkgsig_verdict_t;

// What `sig` (`sig_len` bytes; 0: none) says of the PKG `text`.
void pkgkeys_judge(const pkgkeys_t *k, const char *sig, size_t sig_len, const char *text, size_t len,
                   pkgsig_verdict_t *v);

// As ssh-keygen -l shows it.
void pkgkeys_fingerprint(const uint8_t key[32], char *out, size_t cap);

// files_say() for what may come from a package, a repository or a key's file: each piece is text of
// one line, letters of every language as they are (shell/termtext.h). A piece that is "\n" alone is
// a new line.
void pkg_say(shell_t *sh, int err, ...) __attribute__((sentinel));

// `pkg key [add <file> | remove <name>]`; argv[0] is "key". False: not one of these, and nothing was done.
bool pkgkeys_command(shell_t *sh, int argc, char **argv);

#endif
