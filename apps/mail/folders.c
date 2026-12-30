// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See folders.h.

#include "folders.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "proto/imap.h"

#define SHOWN (3 * IMAP_TOKEN_MAX + 8)

static uint32_t hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    while (n--)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

// The name on the card; "" is INBOX. NULL, or why there is none.
static const char *mapped(const folders_t *f, const folder_row_t *r, char out[MAIL_FOLDER_MAX + 1]) {
    out[0] = '\0';
    const mail_flist_item_t *it = r->item < 0 ? NULL : &f->item[r->item];
    return r->inbox || !it ? NULL : mail_folder_map(f->text + it->off, it->len, it->delim, out, MAIL_FOLDER_MAX + 1);
}

static void shown(const folders_t *f, const folder_row_t *r, char *out, size_t cap) {
    if (r->inbox || r->item < 0)
        snprintf(out, cap, "INBOX");
    else
        mail_folder_display(f->text + f->item[r->item].off, f->item[r->item].len, out, cap);
}
void folders_shown(const folders_t *f, unsigned i, char *out, size_t cap) { shown(f, &f->row[i], out, cap); }

static bool state_path(const folders_t *f, const folder_row_t *r, char out[STORE_PATH]) {
    char name[MAIL_FOLDER_MAX + 1];
    return !mapped(f, r, name) &&
           snprintf(out, STORE_PATH, "%s/_state/%s/%s.state", f->home, f->account, name[0] ? name : "INBOX") < STORE_PATH - 8;
}

static const folders_t *sorting;
static int by_name(const void *a, const void *b) {
    static char x[SHOWN], y[SHOWN];
    const folder_row_t *p = a, *q = b;
    if (p->inbox != q->inbox)
        return p->inbox ? -1 : 1;
    if (p->synced != q->synced)
        return p->synced ? -1 : 1;
    shown(sorting, p, x, sizeof x);
    shown(sorting, q, y, sizeof y);
    int c = strcasecmp(x, y);
    return c ? c : strcmp(x, y) ? strcmp(x, y) : p->item - q->item;
}

// Which are here: by the names in the state's directory, then a look at those that seem to be.
static void find_synced(folders_t *f) {
    static uint32_t there[2 * FOLDERS_MAX];
    unsigned n = 0;
    char path[STORE_PATH], name[MAIL_FOLDER_MAX + 1];
    if (snprintf(path, sizeof path, "%s/_state/%s", f->home, f->account) >= (int)sizeof path)
        return;
    DIR *d = opendir(path);
    for (struct dirent *e; d && n < sizeof there / sizeof *there && (e = readdir(d));) {
        size_t k = strlen(e->d_name);
        if (k > 6 && !strcmp(e->d_name + k - 6, ".state"))
            there[n++] = hash(e->d_name, k - 6);
    }
    if (d)
        closedir(d);
    for (unsigned i = 0; i < f->n; i++) {
        folder_row_t *r = &f->row[i];
        struct stat st;
        if (mapped(f, r, name))
            continue;
        const char *file = name[0] ? name : "INBOX";
        uint32_t h = hash(file, strlen(file));
        for (unsigned k = 0; k < n && !r->synced; k++)
            r->synced = there[k] == h && state_path(f, r, path) && stat(path, &st) == 0;
    }
}

void folders_none(folders_t *f, const char *home, const char *account) {
    memset(f, 0, sizeof *f);
    f->home = home;
    f->account = account;
    f->row[f->n++] = (folder_row_t){ .item = -1, .inbox = true };
}

bool folders_load(folders_t *f, const char *home, const char *account) {
    char path[STORE_PATH];
    size_t n = 0;
    ssize_t k = 0;
    int e = 0, items = -1;
    folders_none(f, home, account);
    if (snprintf(path, sizeof path, "%s/_state/%s/" MAIL_FLIST_NAME, home, account) >= (int)sizeof path)
        return errno = ENAMETOOLONG, false;
    int fd = open(path, O_RDONLY);
    if (fd < 0 && errno != ENOENT)
        e = errno;
    if (fd >= 0) {
        while (n < sizeof f->text && (k = read(fd, f->text + n, sizeof f->text - n)) > 0)
            n += (size_t)k;
        if (k < 0)
            e = errno;
        else
            items = mail_flist_parse(f->text, n, f->item, &f->more);
        close(fd);
    }
    f->have_list = items >= 0;
    for (int i = 0; i < items; i++) {
        const mail_flist_item_t *it = &f->item[i];
        if (it->len == 5 && !strncasecmp(f->text + it->off, "INBOX", 5))
            f->row[0].item = (int16_t)i;
        else if (!(it->attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT)))
            f->row[f->n++] = (folder_row_t){ .item = (int16_t)i };
    }
    find_synced(f);
    sorting = f;
    qsort(f->row, f->n, sizeof *f->row, by_name);
    errno = e;
    return !e;
}

unsigned folders_find(const folders_t *f, const char *folder) {
    size_t n = strlen(folder);
    for (unsigned i = 0; i < f->n; i++) {
        const folder_row_t *r = &f->row[i];
        if (r->inbox ? !strcasecmp(folder, "INBOX")
                     : f->item[r->item].len == n && !memcmp(f->text + f->item[r->item].off, folder, n))
            return i;
    }
    return f->n;
}

const char *folders_place(const folders_t *f, unsigned i, folder_place_t *to) {
    const folder_row_t *r = &f->row[i];
    char name[MAIL_FOLDER_MAX + 1];
    const char *why = mapped(f, r, name);
    if (why)
        return why;
    // The bounds are the sync's (account.c), for what it adds to them.
    if (!state_path(f, r, to->state) ||
        snprintf(to->maildir, sizeof to->maildir, "%s/%s%s%s", f->home, f->account, name[0] ? "/" : "", name) >= STORE_PATH - 64 ||
        snprintf(to->requests, sizeof to->requests, "%s/_state/%s/requests", f->home, f->account) >= STORE_PATH - 64)
        return "the name is too long for the card";
    // INBOX in one way, however the server writes it: requests are found by the name.
    if (r->inbox || r->item < 0)
        strcpy(to->folder, "INBOX");
    else
        snprintf(to->folder, sizeof to->folder, "%.*s", f->item[r->item].len, f->text + f->item[r->item].off);
    to->at = (box_place_t){ .folder = to->folder, .maildir = to->maildir, .state = to->state, .requests = to->requests,
                            .trash = r->item >= 0 && f->item[r->item].attrs & IMAP_LIST_TRASH };
    return NULL;
}

bool folders_count(folders_t *f) {
    static folder_place_t at;
    for (unsigned i = 0; i < f->n; i++) {
        folder_row_t *r = &f->row[i];
        if (!r->synced || r->counted)
            continue;
        unsigned unread, total;
        r->counted = true;
        if (folders_place(f, i, &at) || !store_count(at.maildir, at.state, &unread, &total))
            r->synced = false;                  // shown as a folder that isn't here: a sync settles it
        else {
            r->unread = (uint16_t)unread;
            r->total = (uint16_t)total;
        }
        return true;
    }
    return false;
}

void folders_text(const folders_t *f, unsigned i, char *out, size_t cap) {
    static const struct { unsigned attr; const char *use; } U[] = {
        { IMAP_LIST_SENT, "sent" }, { IMAP_LIST_TRASH, "trash" }, { IMAP_LIST_DRAFTS, "drafts" }, { IMAP_LIST_JUNK, "junk" },
        { IMAP_LIST_ARCHIVE, "archive" }, { IMAP_LIST_ALL, "all mail" }, { IMAP_LIST_FLAGGED, "flagged" },
    };
    static char name[SHOWN];
    const folder_row_t *r = &f->row[i];
    char head[24], unread[8] = "";
    const char *use = NULL;
    for (unsigned k = 0; k < sizeof U / sizeof *U && !use && !r->inbox && r->item >= 0; k++)
        if (f->item[r->item].attrs & U[k].attr)
            use = U[k].use;
    if (r->unread)
        snprintf(unread, sizeof unread, "%u", r->unread);
    if (r->synced && r->counted)
        snprintf(head, sizeof head, "%6s%6u", unread, r->total);
    else
        snprintf(head, sizeof head, "%12s", r->synced ? "..." : "not synced");
    shown(f, r, name, sizeof name);
    snprintf(out, cap, "%s  %s%s%s%s", head, name, use ? "  (" : "", use ? use : "", use ? ")" : "");
}
