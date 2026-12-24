// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IRC settings on the card (see irc_store.h).

#include "irc/irc_store.h"

#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/keyprov.h"
#include "core/random.h"
#include "files/files.h"
#include "fs/fs.h"
#include "irc/irc_secret.h"
#if SOS_HAVE_MAIL
#include "mail/mailkey.h"
#endif

#define NAME     "/irc.conf"
#define STORE_PATH_MAX (SHELL_PATH_MAX + 16)         // with ".new" after it

// The file's path. NULL, or why there is none.
static const char *path_of(const shell_t *sh, char *out, size_t cap) {
    if (!sh->uid) {
        snprintf(out, cap, "%s", CARD_CONF NAME);
        return NULL;
    }
    char home[SHELL_PATH_MAX];
    files_home_dir(sh->uid, sh->user, home, sizeof(home));
    if (!strcmp(home, "/"))
        return "you have no home directory on the card to keep settings in";
    snprintf(out, cap, "%s" NAME, home);
    return NULL;
}

const char *irc_store_load(shell_t *sh, irc_conf_t *c, bool *found) {
    char path[STORE_PATH_MAX], text[IRC_CONF_FILE_MAX];
    fs_file_t f;
    size_t n = 0;
    memset(c, 0, sizeof(*c));
    *found = false;
    if (path_of(sh, path, sizeof(path)))
        return NULL;                            // no place for them: there are none
    fs_err_t err = fs_open(&f, files_cred(sh), path, FS_O_READ);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOCARD)
        return NULL;
    if (err == FS_OK) {
        err = fs_read(&f, text, sizeof(text), &n);
        fs_close(&f);
    }
    if (err != FS_OK)
        return fs_strerror(err);
    *found = true;
    return n == sizeof(text) ? "larger than a settings file" : irc_conf_parse(sh->uid, text, n, c);
}

const char *irc_store_save(shell_t *sh, const irc_conf_t *c) {
    char path[STORE_PATH_MAX], part[STORE_PATH_MAX + 4], text[IRC_CONF_FILE_MAX];
    const fs_cred_t *who = files_cred(sh);
    const char *why = path_of(sh, path, sizeof(path));
    size_t n = irc_conf_write(c, text, sizeof(text)), put = 0;
    if (why || !n)
        return why ? why : "the settings don't fit";
    snprintf(part, sizeof(part), "%s.new", path);
    fs_err_t err = fs_remove(who, part);        // left by a save that was cut off
    if (err != FS_OK && err != FS_NOENT)
        return fs_strerror(err);
    fs_file_t f;
    err = fs_open(&f, who, part, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err != FS_OK)
        return fs_strerror(err);
    err = fs_write(&f, text, n, &put);
    if (err == FS_OK && put != n)
        err = FS_NOSPC;
    if (err == FS_OK)
        err = fs_sync(&f);
    fs_err_t closed = fs_close(&f);
    if (err == FS_OK)
        err = closed;
    if (err == FS_OK)
        err = fs_rename(who, part, path, FS_RENAME_REPLACE);
    if (err == FS_OK)
        return NULL;
    fs_remove(who, part);
    return fs_strerror(err);
}

const char *irc_store_forget(shell_t *sh, bool *found) {
    char path[STORE_PATH_MAX];
    const char *why = path_of(sh, path, sizeof(path));
    *found = false;
    if (why)
        return NULL;
    fs_err_t err = fs_remove(files_cred(sh), path);
    *found = err == FS_OK;
    return err == FS_OK || err == FS_NOENT || err == FS_NOPATH ? NULL : fs_strerror(err);
}

// --- the password --------------------------------------------------------------------------------------

#if SOS_HAVE_MAIL
_Static_assert(MAIL_KEY_LEN == SEAL_KEY_LEN, "key sizes");

const char *irc_store_no_secrets(void) {
    return mailkey_unavailable();
}

bool irc_store_seal(irc_conf_t *c, const char *pw, size_t n) {
    uint8_t key[SEAL_KEY_LEN];
    c->sealed_len = 0;
    if (!mailkey_derive(MAILKEY_IRC, key))
        return false;
    bool ok = irc_secret_seal(key, random_bytes, NULL, c, pw, n);
    keyprov_wipe(key, sizeof(key));
    return ok;
}

bool irc_store_open(const irc_conf_t *c, char *out) {
    uint8_t key[SEAL_KEY_LEN];
    memset(out, 0, IRC_PASS_MAX + 1);
    if (!c->sealed_len || !mailkey_derive(MAILKEY_IRC, key))
        return false;
    bool ok = irc_secret_open(key, c, out);
    keyprov_wipe(key, sizeof(key));
    return ok;
}
#else
const char *irc_store_no_secrets(void) {
    return "this firmware is built without mail, whose key seals passwords";
}

bool irc_store_seal(irc_conf_t *c, const char *pw, size_t n) {
    (void)pw;
    (void)n;
    c->sealed_len = 0;
    return false;
}

bool irc_store_open(const irc_conf_t *c, char *out) {
    (void)c;
    memset(out, 0, IRC_PASS_MAX + 1);
    return false;
}
#endif
