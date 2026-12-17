// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/folder.c with any server name. Input: [delimiter][name...]. Checked: a name that maps
// gives "" (INBOX) or "." + levels that pass path_name_check() and hold no '/' or '\'; and the
// mapping is reversible: undoing the %XX escapes level by level gives back the decoded server
// name, levels joined with its delimiter (so two server names never share a directory).
// mail_folder_same() is reflexive, and the same only when the bytes are: ext4 names are their
// bytes.

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "files/path.h"
#include "mail/folder.h"
#include "mail/mutf7.h"

#include "fuzz.h"

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char delim = (char)fuzz_byte(&data, &size);
    if (delim && (delim < 0x20 || delim > 0x7e))
        delim = '/';
    if (size > 255)
        size = 255;
    char out[MAIL_FOLDER_MAX + 1], decoded[800], back[800];
    const char *err = mail_folder_map((const char *)data, size, delim, out, sizeof(out));
    if (err) {
        if (out[0])
            abort();
        return 0;
    }
    if (!mail_folder_same(out, out))
        abort();
    // Against the name with its ASCII letters' case swapped: the same, both ways round, only
    // when the bytes are (a name with no letter); ext4 keeps the two as two directories.
    char swapped[MAIL_FOLDER_MAX + 1];
    for (size_t i = 0;; i++) {
        char c = out[i];
        swapped[i] = (char)((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ? c ^ 0x20 : c);
        if (!c)
            break;
    }
    bool same = strcmp(out, swapped) == 0;
    if (mail_folder_same(out, swapped) != same || mail_folder_same(swapped, out) != same)
        abort();
    if (out[0] == '\0')
        return 0;                               // INBOX
    if (out[0] != '.' || strchr(out, '/') || strchr(out, '\\') || path_name_check(out))
        abort();
    size_t u = mutf7_decode((const char *)data, size, decoded, sizeof(decoded));
    if (u == 0)
        abort();
    // Undo the mapping: '.' separates levels, %XX is a byte.
    size_t k = 0;
    for (const char *p = out + 1; *p; p++) {
        if (*p == '.') {
            if (!delim)
                abort();                        // NIL delimiter: one level only
            back[k++] = delim;
        } else if (*p == '%') {
            int hi = hexval(p[1]), lo = hi < 0 ? -1 : hexval(p[2]);
            if (lo < 0)
                abort();
            back[k++] = (char)(hi << 4 | lo);
            p += 2;
        } else {
            back[k++] = *p;
        }
    }
    if (k != u || memcmp(back, decoded, u) != 0)
        abort();
    return 0;
}
