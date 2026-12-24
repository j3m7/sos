// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The server's folders as the last sync's LIST gave them, kept on the card for the mail reader's
// folder browser (docs/design/mail-reader-2.md §2): <state dir>/<account>/server-folders. Pure C,
// host-tested and fuzzed. The directory is writable from the owner's shells, so the file is
// parsed strictly, and one that breaks a rule is no list at all. Nothing sent to the server
// follows from it: a sync's push takes its folders from its own LIST.
//
//   SOSFLD1\n
//   aaaa dd name\n         a line a folder, in LIST's order:
//     aaaa   its attributes, IMAP_LIST_* bits (imap.h), four lower-case hex digits
//     dd     the hierarchy delimiter's byte, two such digits; 00 for NIL
//     name   1 to IMAP_TOKEN_MAX bytes as sent (modified UTF-7), none a control byte
//   +\n                   last, only if the server has folders that aren't here (more than fit, or
//                         a name the file doesn't take): a name not found proves nothing then

#ifndef SOS_MAIL_FOLDERLIST_H
#define SOS_MAIL_FOLDERLIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAIL_FLIST_NAME      "server-folders"
#define MAIL_FLIST_HEADER    "SOSFLD1\n"
#define MAIL_FLIST_MAX       200            // folders: what a sync's LIST table holds
#define MAIL_FLIST_NAMES_MAX 8192           // ... and the bytes of their names
#define MAIL_FLIST_LINE_MAX  (8 + 255 + 1)  // a whole line, its '\n' included
#define MAIL_FLIST_MORE      "+\n"
#define MAIL_FLIST_FILE_MAX  (8 + 2 + MAIL_FLIST_MAX * 9 + MAIL_FLIST_NAMES_MAX)

typedef struct {
    uint16_t off;               // the name in the file's text (not NUL-terminated)
    uint8_t len;
    char delim;                 // '\0' for NIL
    uint16_t attrs;             // IMAP_LIST_*
} mail_flist_item_t;

// One folder's line into out. Its length, or 0 for a folder the file doesn't take (an empty or
// too long name, or one with a control byte), which the caller leaves out.
size_t mail_flist_line(char out[MAIL_FLIST_LINE_MAX], unsigned attrs, char delim,
                       const char *name, size_t n);

// The file's lines one at a time, for a reader that doesn't hold it whole: start from {0}, give
// each line without its '\n'. False if it breaks a rule (the file is then no list). *it is the
// line's folder (`off` in the line), or has len 0 for the header and the last mark. A list whose
// every line passed is one if `header`; `more`: the server has other folders.
typedef struct {
    unsigned n;                 // folders so far
    size_t names;               // ... and the bytes of their names
    bool header, more;
} mail_flist_scan_t;
bool mail_flist_scan(mail_flist_scan_t *s, const char *line, size_t len, mail_flist_item_t *it);

// The file's n bytes into items[]. How many folders, or -1 if a rule is broken; *more: the
// server has others.
int mail_flist_parse(const char *text, size_t n, mail_flist_item_t items[MAIL_FLIST_MAX],
                     bool *more);

#endif
