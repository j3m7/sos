// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Message file names in the Maildir (see maildir.h).

#include "mail/maildir.h"

#include <stdio.h>
#include <string.h>

#include "mail/imap.h"

size_t mail_maildir_name(uint32_t uid, uint32_t uv, unsigned flags, char *out, size_t cap) {
    if (uid == 0 || uv == 0)
        return 0;
    char f[8];
    size_t k = 0;
    if (flags & IMAP_FLAG_DRAFT)
        f[k++] = 'D';
    if (flags & IMAP_FLAG_FLAGGED)
        f[k++] = 'F';
    if (flags & IMAP_FLAG_ANSWERED)
        f[k++] = 'R';
    if (flags & IMAP_FLAG_SEEN)
        f[k++] = 'S';
    if (flags & IMAP_FLAG_DELETED)
        f[k++] = 'T';
    f[k] = '\0';
    int n = snprintf(out, cap, "%u.%u.sos:2,%s", (unsigned)uid, (unsigned)uv, f);
    return n < 0 || (size_t)n >= cap ? 0 : (size_t)n;
}

bool mail_maildir_path(const char *maildir, uint32_t uid, uint32_t uv, unsigned flags, char *out,
                       size_t cap) {
    char name[MAIL_FILE_NAME_MAX + 1];
    if (!mail_maildir_name(uid, uv, flags & 0x1f, name, sizeof(name)))
        return false;
    int n = snprintf(out, cap, "%s/cur/%s", maildir, name);
    return n > 0 && (size_t)n < cap;
}

// A decimal number 1..2^32-1 without leading zeros, ending at `end`; *s moves to `end`.
static bool number(const char **s, char end, uint32_t *out) {
    const char *p = *s;
    uint64_t v = 0;
    if (*p < '1' || *p > '9')
        return false;
    for (; *p >= '0' && *p <= '9'; p++) {
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > UINT32_MAX)
            return false;
    }
    if (*p != end)
        return false;
    *out = (uint32_t)v;
    *s = p + 1;
    return true;
}

unsigned mail_maildir_flags(const char *name) {
    uint32_t uid, uv;
    const char *info = strstr(name, ":2,");
    if (!mail_maildir_parse(name, &uid, &uv) || !info)
        return 0;
    unsigned flags = 0;
    for (const char *p = info + 3; *p; p++)
        flags |= *p == 'D' ? IMAP_FLAG_DRAFT : *p == 'F' ? IMAP_FLAG_FLAGGED
               : *p == 'R' ? IMAP_FLAG_ANSWERED : *p == 'S' ? IMAP_FLAG_SEEN
               : *p == 'T' ? IMAP_FLAG_DELETED : 0;
    return flags;
}

bool mail_maildir_parse(const char *name, uint32_t *uid, uint32_t *uv) {
    const char *p = name;
    uint32_t u, v;
    if (!number(&p, '.', &u) || !number(&p, '.', &v) || strncmp(p, "sos:2,", 6) != 0)
        return false;
    p += 6;
    // The flags: a subset of DFRST, in that order, each at most once.
    static const char order[] = "DFRST";
    const char *o = order;
    for (; *p; p++) {
        const char *at = strchr(o, *p);
        if (!at)
            return false;
        o = at + 1;
    }
    *uid = u;
    *uv = v;
    return true;
}
