// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The reply mark (see reply.h): apart from reply.c so that mail send can read it without the
// MIME decoders.

#include <stdio.h>
#include <string.h>

#include "mail/maildir.h"
#include "mail/reply.h"

// --- the mark ------------------------------------------------------------------------------------

static bool folder_ok(const char *f) {
    size_t n = strlen(f);
    if (n == 0)
        return true;
    if (n > MAIL_FOLDER_MAX || f[0] != '.' || !strcmp(f, ".") || !strcmp(f, ".."))
        return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)f[i];
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\')
            return false;
    }
    return true;
}

static bool one_id(const char *id) {
    return !strchr(id, ' ') && draft_ids_ok(id, strlen(id));
}

size_t mail_reply_mark_format(const mail_reply_mark_t *m, char *out, size_t cap) {
    if (!folder_ok(m->folder) || !m->uid || !m->uidvalidity || !one_id(m->message_id))
        return 0;
    int k = snprintf(out, cap, "v 1\nfolder %s\nuid %lu\nuv %lu\nid %s\n", m->folder,
                     (unsigned long)m->uid, (unsigned long)m->uidvalidity, m->message_id);
    return k > 0 && (size_t)k < cap ? (size_t)k : 0;
}

// The value of line `key` at *s ("key value\n"), moving past it.
static bool field(const char **s, const char *e, const char *key, char *out, size_t cap) {
    size_t kn = strlen(key);
    const char *p = *s;
    if ((size_t)(e - p) <= kn || memcmp(p, key, kn) != 0 || p[kn] != ' ')
        return false;
    p += kn + 1;
    const char *nl = memchr(p, '\n', (size_t)(e - p));
    if (!nl || (size_t)(nl - p) >= cap || memchr(p, '\0', (size_t)(nl - p)))
        return false;
    memcpy(out, p, (size_t)(nl - p));
    out[nl - p] = '\0';
    *s = nl + 1;
    return true;
}

static bool number(const char *s, uint32_t *v) {
    uint64_t x = 0;
    if (!*s || (s[0] == '0' && s[1]))
        return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return false;
        x = x * 10 + (uint64_t)(*s - '0');
        if (x > UINT32_MAX)
            return false;
    }
    *v = (uint32_t)x;
    return true;
}

bool mail_reply_mark_parse(const char *text, size_t n, mail_reply_mark_t *m) {
    memset(m, 0, sizeof(*m));
    const char *s = text, *e = text + n;
    char v[4], uid[12], uv[12];
    if (!field(&s, e, "v", v, sizeof(v)) || strcmp(v, "1") != 0 ||
        !field(&s, e, "folder", m->folder, sizeof(m->folder)) ||
        !field(&s, e, "uid", uid, sizeof(uid)) || !field(&s, e, "uv", uv, sizeof(uv)) ||
        !field(&s, e, "id", m->message_id, sizeof(m->message_id)) || s != e ||
        !number(uid, &m->uid) || !number(uv, &m->uidvalidity) || !folder_ok(m->folder) ||
        !m->uid || !m->uidvalidity || !one_id(m->message_id)) {
        memset(m, 0, sizeof(*m));
        return false;
    }
    return true;
}

bool mail_reply_mark_of_path(const char *mail_dir, const char *account, const char *path,
                             mail_reply_mark_t *m) {
    size_t dn = strlen(mail_dir), an = strlen(account);
    if (strncmp(path, mail_dir, dn) != 0 || path[dn] != '/' ||
        strncmp(path + dn + 1, account, an) != 0 || path[dn + 1 + an] != '/')
        return false;
    const char *rest = path + dn + an + 2;
    const char *slash = strrchr(rest, '/');
    if (!slash || slash - rest < 3 || memcmp(slash - 3, "cur", 3) != 0)
        return false;
    const char *cur = slash - 3;            // "<folder>/cur/<name>" or "cur/<name>"
    if (cur != rest && cur[-1] != '/')
        return false;
    size_t flen = cur == rest ? 0 : (size_t)(cur - rest) - 1;
    if (flen > MAIL_FOLDER_MAX || memchr(rest, '/', flen))
        return false;
    memcpy(m->folder, rest, flen);
    m->folder[flen] = '\0';
    return folder_ok(m->folder) && mail_maildir_parse(slash + 1, &m->uid, &m->uidvalidity) &&
           m->uid && m->uidvalidity;
}
