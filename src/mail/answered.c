// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Kept \Answered marks (answered.h).

#include "mail/answered.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "files/files.h"
#include "mail/change.h"
#include "mail/imap.h"
#include "mail/store.h"
#include "mail/sync.h"

static const char OOM[] = "out of memory";              // not final: kept
static const char PATH_LONG[] = "the path is too long";  // final
static const char INVALID[] = "not a valid mark";        // final
static const char TOO_MANY[] = "too many kept already (2000)";
_Static_assert(MAIL_ANSWERED_MAX == 2000, "TOO_MANY names MAIL_ANSWERED_MAX");

bool mail_answered_final(const char *why) {
    return why == PATH_LONG || why == INVALID || mail_change_final(why);
}

// <MAIL_STATE_DIR>/<account>/answered, then, with m, the kept mark's file in it.
static bool kept_dir(const char *account, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/%s/answered", MAIL_STATE_DIR, account);
    return n > 0 && (size_t)n < cap;
}

static bool kept_file(const char *account, const mail_reply_mark_t *m, char *out, size_t cap) {
    uint32_t h = 2166136261u;                       // FNV-1a of the folder: a number in the name
    for (const char *p = m->folder; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    int n = snprintf(out, cap, "%s/%s/answered/%08lx-%lu-%08lx.re", MAIL_STATE_DIR, account,
                     (unsigned long)m->uidvalidity, (unsigned long)m->uid, (unsigned long)h);
    return n > 0 && (size_t)n < cap;
}

const char *mail_answered_apply(const char *account, const mail_reply_mark_t *m) {
    struct {
        char maildir[MAIL_SYNC_PATH_MAX], state[MAIL_SYNC_PATH_MAX];
    } *w = heap_alloc_reserved(HEAP_MAIL, sizeof(*w));     // off the stack, for the call only
    if (!w)
        return OOM;
    const char *why;
    int a = snprintf(w->maildir, sizeof(w->maildir), "%s/%s%s%s", MAIL_DIR, account,
                     m->folder[0] ? "/" : "", m->folder);
    int b = snprintf(w->state, sizeof(w->state), "%s/%s/%s.state", MAIL_STATE_DIR, account,
                     m->folder[0] ? m->folder : "INBOX");
    if (a <= 0 || (size_t)a >= sizeof(w->maildir) || b <= 0 || (size_t)b >= sizeof(w->state)) {
        why = PATH_LONG;
    } else {
        mail_change_t c = {.maildir = w->maildir, .state_file = w->state,
                           .uidvalidity = m->uidvalidity};
        why = mail_change_flag(&c, m->uid, IMAP_FLAG_ANSWERED, true);
    }
    heap_release(HEAP_MAIL, w);
    return why;
}

// The kept marks in dir: at most `cap`, with the first `most` names copied out (if names).
typedef char kept_name_t[32];               // "<8 hex>-<10 digits>-<8 hex>.re" and its NUL

static unsigned kept_list(DIR *d, FILINFO *fi, const char *dir, kept_name_t *names,
                          unsigned most) {
    unsigned n = 0;
    if (f_opendir(d, dir) != FR_OK)
        return 0;
    while (f_readdir(d, fi) == FR_OK && fi->fname[0]) {
        size_t len = strlen(fi->fname);
        if ((fi->fattrib & AM_DIR) || len < 4 || len >= sizeof(kept_name_t) ||
            strcmp(fi->fname + len - 3, ".re") != 0)
            continue;
        if (names && n < most)
            memcpy(names[n], fi->fname, len + 1);
        n++;
    }
    f_closedir(d);
    return n;
}

const char *mail_answered_keep(const char *account, const char *mark, const mail_reply_mark_t *m,
                               mail_answered_work_t *w) {
    const char *why = NULL;
    if (!kept_dir(account, w->dir, sizeof(w->dir)) ||
        !kept_file(account, m, w->to, sizeof(w->to))) {
        why = PATH_LONG;
    } else {
        FRESULT fr = f_mkdir(w->dir);
        if (fr != FR_OK && fr != FR_EXIST) {
            why = files_error(fr);
        } else {
            FILINFO *fi = &w->fi;
            if (f_stat(w->to, fi) == FR_OK) {
                f_unlink(mark);                     // the same message, kept already
            } else if (kept_list(&w->d, fi, w->dir, NULL, 0) >= MAIL_ANSWERED_MAX) {
                why = TOO_MANY;
            } else {
                fr = f_rename(mark, w->to);
                if (fr != FR_OK)
                    why = files_error(fr);
            }
        }
    }
    if (why)
        f_unlink(mark);
    return why;
}

const char *mail_answered_flush(const char *account, mail_answered_result_t *r) {
    memset(r, 0, sizeof(*r));
    struct {
        DIR d;
        FILINFO fi;
        FIL f;
        char dir[MAIL_SYNC_PATH_MAX], path[MAIL_SYNC_PATH_MAX];
        kept_name_t names[MAIL_ANSWERED_PER_SYNC];
        char text[MAIL_REPLY_MARK_MAX + 1];
        mail_reply_mark_t m;
    } *w = heap_alloc_reserved(HEAP_MAIL, sizeof(*w));
    if (!w)
        return OOM;
    if (!kept_dir(account, w->dir, sizeof(w->dir))) {
        heap_release(HEAP_MAIL, w);
        return PATH_LONG;
    }
    unsigned total = kept_list(&w->d, &w->fi, w->dir, w->names, MAIL_ANSWERED_PER_SYNC);
    unsigned n = total < MAIL_ANSWERED_PER_SYNC ? total : MAIL_ANSWERED_PER_SYNC;
    for (unsigned i = 0; i < n; i++) {
        int k = snprintf(w->path, sizeof(w->path), "%s/%s", w->dir, w->names[i]);
        if (k <= 0 || (size_t)k >= sizeof(w->path))
            continue;
        UINT got = 0;
        bool read = f_open(&w->f, w->path, FA_READ) == FR_OK;
        if (read) {
            read = f_read(&w->f, w->text, sizeof(w->text), &got) == FR_OK;
            f_close(&w->f);
        }
        if (!read)
            continue;                               // the card: left for the next sync
        bool valid = got <= MAIL_REPLY_MARK_MAX && mail_reply_mark_parse(w->text, got, &w->m);
        const char *why = valid ? mail_answered_apply(account, &w->m) : INVALID;
        if (why && !mail_answered_final(why))
            continue;                               // memory or the card again: kept
        f_unlink(w->path);
        if (!why) {
            r->applied++;
        } else {
            r->dropped++;
            log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                    "mail: %s: a kept \\Answered mark (UID %lu) was dropped: %s", account,
                    valid ? (unsigned long)w->m.uid : 0ul, why);
        }
    }
    r->left = total - r->applied - r->dropped;
    heap_release(HEAP_MAIL, w);
    return NULL;
}

unsigned mail_answered_drop_all(const char *account, DIR *d, FILINFO *fi, char *path, size_t cap) {
    char dir[MAIL_SYNC_PATH_MAX];
    if (!kept_dir(account, dir, sizeof(dir)) || f_opendir(d, dir) != FR_OK)
        return 0;
    unsigned n = 0;
    while (f_readdir(d, fi) == FR_OK && fi->fname[0]) {
        if (fi->fattrib & AM_DIR)
            continue;
        int k = snprintf(path, cap, "%s/%s", dir, fi->fname);
        if (k > 0 && (size_t)k < cap && f_unlink(path) == FR_OK)
            n++;
    }
    f_closedir(d);
    return n;
}
