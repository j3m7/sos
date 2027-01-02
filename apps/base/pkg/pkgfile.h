// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A package's PKG file (docs/design/packages.md §3): its name, version and needs, and every file it
// holds with its SHA-256. Pure C, no allocation: tests/test_pkg.c, tests/fuzz/fuzz_pkg.c. The text comes
// from an archive anyone can make, so it is read whole and refused whole.

#ifndef SOS_PKGFILE_H
#define SOS_PKGFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKG_TEXT_MAX  (32 * 1024)   // a PKG file at most
#define PKG_NAME_MAX  32
#define PKG_ABOUT_MAX 80
#define PKG_NEEDS_MAX 8
#define PKG_PATH_MAX  200           // a listed path: with /home/<name>/apps/.new/ before it, a card's path
#define PKG_VERSION_TEXT 18         // "65535.65535.65535" and its NUL

typedef struct {
    uint16_t part[3];               // 1.2 is 1.2.0
} pkg_version_t;

typedef struct {
    char name[PKG_NAME_MAX + 1];
    pkg_version_t least;            // 0.0.0: any
} pkg_need_t;

typedef struct {
    char name[PKG_NAME_MAX + 1];
    char about[PKG_ABOUT_MAX + 1];  // "" for none; printable UTF-8 as it was written
    pkg_version_t version;
    bool psram;                     // "board: psram"
    uint8_t needs_n;
    pkg_need_t needs[PKG_NEEDS_MAX];
    unsigned files;                 // "file:" lines, at least 1
    bool library;                   // one of them is in lib/: pkg_read() makes sure that the name says so too
} pkg_t;

typedef struct {
    uint8_t sha256[32];
    char path[PKG_PATH_MAX + 1];    // "apps/<name>/...", "bin/<name to type>", "tab/<the same>", "man/<topic>.txt"
                                    // "sys/man/<topic>.txt", or "lib/<name>.so.<number>"
} pkg_file_t;

// A page of SOS's own manual: the one place that isn't below the area's top. It goes to /sys/man, and nothing else goes into /sys.
#define PKG_SYSTEM_MAN "sys/man/"
bool pkg_path_system(const char *path);

// Read the PKG file `text`. NULL, or why it can't be used (static text), with *line the line it is in.
const char *pkg_read(const char *text, size_t len, pkg_t *p, unsigned *line);
// The same for one that has no files yet: `pkg pack` checks what it will write before it reads them.
const char *pkg_read_head(const char *text, size_t len, pkg_t *p, unsigned *line);

// The files listed, in order: *at is 0 at first. False when there are no more. Only for a text that
// pkg_read() took.
bool pkg_next_file(const char *text, size_t len, size_t *at, pkg_file_t *f);

// The repository's index (§6): a block for each archive, an empty line between two. A block has PKG's keys but
// for `file`, and `archive` and `size`. It only says what to fetch; the archive's own PKG is what counts.
#define PKG_ARCHIVE_MAX 64
typedef struct {
    pkg_t pkg;                      // files is 0
    char archive[PKG_ARCHIVE_MAX + 1];  // a file name of letters, digits, '.', '-' and '_', ending in ".tgz"
    uint32_t size;                  // bytes, at least 1
} pkg_offer_t;
// The next block: *at and *line are 0 at first. False when there are no more, or with *why set (static text)
// when the one at *line can't be read; nothing after it is.
bool pkg_next_offer(const char *text, size_t len, size_t *at, unsigned *line, pkg_offer_t *o,
                    const char **why);

bool pkg_name_ok(const char *name);
// Whether a package of this name has a shared library (docs/design/packages.md §4): its name begins with "lib", and no other's
// does. So a need says it too, and the index, and root alone installs it.
bool pkg_name_library(const char *name);
// "airfoils >= 1.0.0, tui" into need[0..PKG_NEEDS_MAX): NULL, or why not. `self`: the package's own name, which can't be there.
const char *pkg_needs_read(const char *s, size_t n, const char *self, pkg_need_t *needs, uint8_t *count);
bool pkg_version_read(const char *s, size_t n, pkg_version_t *v);
int pkg_version_cmp(const pkg_version_t *a, const pkg_version_t *b);     // < 0, 0, > 0
const char *pkg_version_text(const pkg_version_t *v, char buf[PKG_VERSION_TEXT]);

#endif
