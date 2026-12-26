// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_list.h"

#include <string.h>

#include "core/heaptag.h"
#include "time/tzshow.h"

_Static_assert(sizeof(((httpd_list_t *)0)->buf) >= HTTPD_PAGE_START_MAX, "a page's start fits");
_Static_assert(HTTPD_PAGE_ROW_MAX >= HTTPD_PAGE_END_MAX, "a page's end fits where a row does");
_Static_assert(HTTPD_PAGE_WHEN_MAX >= TZSHOW_LEN, "a date fits");
_Static_assert(HTTPD_PAGE_NAME_MAX == sizeof(((fs_stat_t *)0)->name) - 1, "a name is the card's");

fs_err_t httpd_list_open(httpd_list_t **out, const httpd_path_t *p, const fs_cred_t *who,
                         uint16_t owner, const char *path) {
    *out = NULL;
    httpd_list_t *l = heap_alloc_reserved_in(HEAP_HTTP, FS_HEAP_FILES, sizeof(*l));
    if (!l)
        return FS_NOMEM;
    memset(l, 0, sizeof(*l));
    fs_err_t err = fs_opendir(&l->dir, who, path);
    if (err != FS_OK) {
        heap_release(HEAP_HTTP, l);
        return err;
    }
    l->owner = owner;
    l->top = !p->user[0] && !p->path[0];
    l->base = (uint16_t)strlen(p->path);
    unsigned depth = l->base > 0;       // the directories down to this one
    for (const char *s = p->path; *s; s++)
        depth += *s == '/';
    l->deepest = depth >= HTTPD_DEPTH_MAX;
    l->len = httpd_page_start(p, l->buf, sizeof(l->buf));
    *out = l;
    return FS_OK;
}

// Whether a request for it would be given something: httpd_path.c's rules for the name, and §5's
// for the file or directory (httpd_file.c).
static bool published(const httpd_list_t *l) {
    const fs_stat_t *st = &l->st;
    if (st->name[0] == '.' || (l->top && st->name[0] == '~'))   // that one would be a user's
        return false;
    for (const char *s = st->name; *s; s++)
        if ((unsigned char)*s < ' ' || *s == 0x7F)
            return false;
    if ((l->base ? l->base + 1u : 0u) + strlen(st->name) > HTTPD_PATH_MAX)
        return false;
    if (st->uid != l->owner || (st->mode & 022u))
        return false;
    if (st->kind == FS_KIND_DIR)
        return !l->deepest;
    // Read with its owner's credential, whose own bit counts then; under /var/www with "nobody"'s.
    return st->kind == FS_KIND_FILE && (st->mode & 04u) && (!l->owner || (st->mode & 0400u));
}

fs_err_t httpd_list_read(httpd_list_t *l, uint64_t (*clock)(void)) {
    const uint64_t from = clock();
    for (unsigned i = 0; i < HTTPD_LIST_STEP && l->len < HTTPD_LIST_SEND && !l->ended; i++) {
        if (i && clock() - from >= HTTPD_LIST_US)
            break;
        fs_err_t err = fs_readdir(&l->dir, &l->st);
        if (err != FS_OK)
            return err;
        bool end = !l->st.name[0], full = !end && l->read == HTTPD_LIST_MAX;
        char *out = l->buf + l->len;
        size_t left = sizeof(l->buf) - l->len;
        if (end || full) {
            l->ended = true;
            l->len += httpd_page_end(l->rows, full ? HTTPD_LIST_MAX : 0, out, left);
            fs_closedir(&l->dir);
            break;
        }
        l->read++;
        if (!published(l))
            continue;
        char when[TZSHOW_LEN];
        tzshow(l->st.mtime.sec, TZSHOW_DATE_TIME, when, sizeof(when));
        l->rows++;
        l->len += httpd_page_row(l->st.name, l->st.kind == FS_KIND_DIR, l->st.size, when, out, left);
    }
    return FS_OK;
}

void httpd_list_sent(httpd_list_t *l, size_t n) {
    l->len -= n;
    memmove(l->buf, l->buf + n, l->len);
}

void httpd_list_close(httpd_list_t **l) {
    if (!*l)
        return;
    if (!(*l)->ended)
        fs_closedir(&(*l)->dir);
    heap_release(HEAP_HTTP, *l);
    *l = NULL;
}
