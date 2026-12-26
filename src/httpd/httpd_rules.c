// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_rules.h"

#include <stdio.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "fs/fs.h"

// /var/conf is root's alone, and the file is read for the server, whoever asks.
#define RULES_CRED (&FS_ROOT)

static httpd_rules_t bad(char *why, const char *what) {
    snprintf(why, HTTPD_RULES_WHY_MAX, CARD_HTTPD_CONF ": %s", what);
    return HTTPD_RULES_BAD;
}

static httpd_rules_t later(char *why, const char *what) {
    bad(why, what);
    return HTTPD_RULES_LATER;
}

// Whether the file may be believed. The fs_stat_t (296 bytes) is this frame's alone.
static __attribute__((noinline)) httpd_rules_t look(char *why) {
    fs_stat_t st;
    fs_err_t err = fs_stat(RULES_CRED, CARD_HTTPD_CONF, &st);
    if (err == FS_NOENT || err == FS_NOPATH)
        return HTTPD_RULES_NONE;
    if (err == FS_NOCARD || err == FS_STALE)
        return HTTPD_RULES_NO_CARD;
    if (err != FS_OK)
        return later(why, fs_strerror(err));
    if (st.kind != FS_KIND_FILE)
        return bad(why, "isn't a file");
    if (st.uid != 0)
        return bad(why, "isn't root's");
    if (st.mode & 022u)
        return bad(why, "group or others can write it");
    if (st.size > HTTPD_CONF_FILE_MAX)
        return bad(why, "is over 4 KB");
    return HTTPD_RULES_READ;
}

typedef struct {
    fs_file_t f;
    char text[HTTPD_CONF_FILE_MAX];
} work_t;

httpd_rules_t httpd_rules_read(httpd_conf_t **out, char why[HTTPD_RULES_WHY_MAX]) {
    *out = NULL;
    httpd_rules_t r = look(why);
    if (r != HTTPD_RULES_READ)
        return r;
    work_t *w = heap_alloc_reserved_in(HEAP_HTTP, FS_HEAP_FILES, sizeof(*w));
    httpd_conf_t *conf = w ? heap_alloc_reserved(HEAP_HTTP, sizeof(*conf)) : NULL;
    if (!conf) {
        heap_release(HEAP_HTTP, w);
        return later(why, "out of memory");
    }
    size_t n = 0;
    fs_err_t err = fs_open(&w->f, RULES_CRED, CARD_HTTPD_CONF, FS_O_READ);
    if (err == FS_OK) {
        err = fs_read(&w->f, w->text, sizeof(w->text), &n);
        fs_close(&w->f);
    }
    if (err != FS_OK) {
        r = later(why, fs_strerror(err));
    } else {
        unsigned line;
        const char *what = httpd_conf_parse(w->text, n, conf, &line);
        if (what) {
            snprintf(why, HTTPD_RULES_WHY_MAX, CARD_HTTPD_CONF " line %u: %s", line, what);
            r = HTTPD_RULES_BAD;
        }
    }
    heap_release(HEAP_HTTP, w);
    if (r == HTTPD_RULES_READ)
        *out = conf;
    else
        heap_release(HEAP_HTTP, conf);
    return r;
}
