// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See mailpath.h. docs/design/permissions.md §9.

#include "mail/mailpath.h"

#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "files/files.h"

bool mail_uid_name(const char *name, uint16_t *uid) {
    unsigned long v = 0;
    if (!*name || (name[0] == '0' && name[1]))
        return false;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9' || v > 65535)
            return false;
        v = v * 10 + (unsigned long)(*p - '0');
    }
    if (v > 65535)
        return false;
    *uid = (uint16_t)v;
    return true;
}

const fs_cred_t *mail_owner_cred(uint16_t uid) {
    return uid == 0 ? &FS_ROOT : files_cred_own(uid);
}

const char *mail_ref_make(uint16_t uid, const char *name, mail_ref_t *ref) {
    memset(ref, 0, sizeof(*ref));
    if (!mail_name_ok(name))
        return "an account name is 1-16 of a-z, 0-9 and '-'";
    if (uid == MAIL_UID_NOBODY)                 // every nobody shell (cron's, Lua's) would share it
        return "\"nobody\" has no mail accounts";
    ref->uid = uid;
    memcpy(ref->name, name, strlen(name) + 1);
    ref->who = mail_owner_cred(uid);
    return NULL;
}

const char *mail_ref_parse(uint16_t caller, const char *spec, mail_ref_t *ref) {
    const char *slash = strchr(spec, '/');
    if (!slash)
        return mail_ref_make(caller, spec, ref);
    if (caller != 0)
        return "an account is named by its name alone (only root names another user's)";
    char who[24];
    size_t n = (size_t)(slash - spec);
    if (n == 0 || n >= sizeof(who))
        return "name an account <user>/<name>, or <uid>/<name> for a user who is gone";
    memcpy(who, spec, n);
    who[n] = '\0';
    uint16_t uid;
    int named = files_user_uid(who);
    if (named >= 0)
        uid = (uint16_t)named;
    else if (!mail_uid_name(who, &uid))
        return "no such user (name an account <user>/<name>, or <uid>/<name> for a user who is gone)";
    return mail_ref_make(uid, slash + 1, ref);
}

void mail_ref_label(const mail_ref_t *ref, uint16_t caller, char *out, size_t cap) {
    if (ref->uid == caller) {
        snprintf(out, cap, "%s", ref->name);
        return;
    }
    const char *user = files_user_name(ref->uid);
    if (user)
        snprintf(out, cap, "%s/%s", user, ref->name);
    else
        snprintf(out, cap, "%u/%s", (unsigned)ref->uid, ref->name);
}

bool mail_dir_conf(uint16_t uid, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/%u", CARD_MAIL_ACCOUNTS, (unsigned)uid);
    return n > 0 && (size_t)n < cap;
}

bool mail_dir_data(uint16_t uid, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/%u", CARD_MAIL, (unsigned)uid);
    return n > 0 && (size_t)n < cap;
}

bool mail_path(mail_path_t kind, const mail_ref_t *ref, const char *sub, char *out, size_t cap) {
    const char *mid = "";
    switch (kind) {
    case MAIL_P_ACCOUNT:
        if (!mail_dir_conf(ref->uid, out, cap))
            return false;
        break;
    case MAIL_P_MAILDIR:
        if (!mail_dir_data(ref->uid, out, cap))
            return false;
        break;
    case MAIL_P_STATE:
        mid = "/" CARD_MAIL_STATE_NAME;
        goto data;
    case MAIL_P_DRAFTS:
        mid = "/" CARD_MAIL_DRAFTS_NAME;
        goto data;
    case MAIL_P_OUT:
        mid = "/" CARD_MAIL_OUT_NAME;
        goto data;
    case MAIL_P_SAVED:
        mid = "/" CARD_MAIL_SAVED_NAME;
    data:
        if (!mail_dir_data(ref->uid, out, cap))
            return false;
        break;
    default:
        return false;
    }
    size_t len = strlen(out);
    bool has_sub = sub && sub[0];
    int n = snprintf(out + len, cap - len, "%s/%s%s%s", mid, ref->name, has_sub ? "/" : "",
                     has_sub ? sub : "");
    return n > 0 && (size_t)n < cap - len;
}

bool mail_path_folder(const mail_ref_t *ref, const char *mapped, char *maildir, size_t maildir_cap,
                      char *state, size_t state_cap) {
    if (maildir && !mail_path(MAIL_P_MAILDIR, ref, mapped, maildir, maildir_cap))
        return false;
    if (!state)
        return true;
    char dir[96];
    if (!mail_path(MAIL_P_STATE, ref, NULL, dir, sizeof(dir)))
        return false;
    int n = snprintf(state, state_cap, "%s/%s.state", dir, mapped[0] ? mapped : "INBOX");
    return n > 0 && (size_t)n < state_cap;
}

// Whether something is at `path`; the fs_stat_t on its own frame.
static __attribute__((noinline)) bool there(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK;
}

fs_err_t mail_make_dirs(const fs_cred_t *who, const char *path) {
    char buf[128];
    size_t n = strlen(path);
    if (n >= sizeof(buf))
        return FS_INVAL;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (buf[i] != '/' && buf[i] != '\0')
            continue;
        char c = buf[i];
        buf[i] = '\0';
        fs_err_t err;
        uint16_t uid;
        if (!strncmp(buf, CARD_MAIL "/", sizeof(CARD_MAIL)) && !strchr(buf + sizeof(CARD_MAIL), '/') &&
            mail_uid_name(buf + sizeof(CARD_MAIL), &uid)) {
            // A user's own /var/mail/<uid>: private, and theirs even when root makes it for them.
            err = fs_mkdir_flags(who, buf, FS_O_PRIVATE);
            if (err == FS_OK && who->uid != uid)
                err = fs_set_owner(&FS_SYSTEM, buf, uid, uid);
        } else {
            err = fs_mkdir(who, buf);
        }
        if (err == FS_ACCES && there(who, buf))
            err = FS_EXIST;                 // a name the layer protects, refused before it looks
        buf[i] = c;
        if (err != FS_OK && err != FS_EXIST)
            return err;
    }
    return FS_OK;
}
