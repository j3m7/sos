// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Whose an account is, and where its files are (docs/design/permissions.md §9). An account is a
// user's and a name: its file is /var/conf/mail/<uid>/<name>, and everything else of it is in the
// user's own /var/mail/<uid>/, one level down from today's shape (the Maildir <name>/, then
// _state/<name>/, _drafts/<name>/, _out/<name>/ and _saved/<name>/). Every path of an account is
// built here from (uid, name), from nowhere else: no other code puts "/var/mail" and a name
// together.
//
// The resolver turns what a caller typed into (uid, name):
//   - "work" is the caller's own account;
//   - "alice/work" or "1000/work" (a user's name, or a uid for a user who is gone) is another
//     user's, and only root may type it. "root/work" and "0/work" are root's own.
// A user names only their own accounts: another user's doesn't exist for them, and they are not
// told that it does. The uid in a path always comes from this, never from the typed name, and
// the name is checked by mail_name_ok(), so nothing a user types chooses a directory.
//
// Every file call for an account runs with its owner's credential (the one in the reference),
// whoever typed the command.
//
// Pure C over files.h's users and credentials, host tested (tests/test_mail_path.c).

#ifndef SOS_MAIL_MAILPATH_H
#define SOS_MAIL_MAILPATH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "mail/account.h"

#define MAIL_UID_NOBODY 65534u                  // shell.h's SHELL_UID_NOBODY

typedef struct {
    uint16_t uid;                       // the account's owner
    char name[MAIL_NAME_MAX + 1];
    const fs_cred_t *who;               // the owner's credential, for every file call of the account;
                                        // NULL when the layer has none for them (mail_owner_cred())
} mail_ref_t;

// The longest an account is typed: "<user>/<name>" with a user's name or a uid.
#define MAIL_SPEC_MAX 64

// `spec` as typed by the caller whose uid is `caller` (0 is root), into *ref (with its owner's
// credential, NULL if there is none). NULL, or what is wrong. The words never say whether another user's account exists.
const char *mail_ref_parse(uint16_t caller, const char *spec, mail_ref_t *ref);

// The reference for (uid, name), as the store and the sweeps know it: the name is checked, the
// credential is the owner's. NULL, or what is wrong.
const char *mail_ref_make(uint16_t uid, const char *name, mail_ref_t *ref);

// How a caller sees an account: "work" for their own, "alice/work" for another's (the uid's
// number where no user has it), so that what is shown can be typed again.
void mail_ref_label(const mail_ref_t *ref, uint16_t caller, char *out, size_t cap);

// The owner's credential: root's for uid 0, the user's own record for another, or NULL when
// there is none (files_cred_own(): none for a user removed in this run). Root acting for a user
// who is gone uses its own.
const fs_cred_t *mail_owner_cred(uint16_t uid);

typedef enum {
    MAIL_P_ACCOUNT,                     // /var/conf/mail/<uid>/<name>: the account's file
    MAIL_P_MAILDIR,                     // /var/mail/<uid>/<name>: the INBOX's Maildir
    MAIL_P_STATE,                       // /var/mail/<uid>/_state/<name>: sync state, a directory
    MAIL_P_DRAFTS,                      // /var/mail/<uid>/_drafts/<name>
    MAIL_P_OUT,                         // /var/mail/<uid>/_out/<name>
    MAIL_P_SAVED,                       // /var/mail/<uid>/_saved/<name>
} mail_path_t;

// The path of `kind` for the account, followed by "/<sub>" when `sub` is neither NULL nor "".
// False if it doesn't fit in `cap`.
bool mail_path(mail_path_t kind, const mail_ref_t *ref, const char *sub, char *out, size_t cap);

// A user's directories: /var/conf/mail/<uid> (conf) and /var/mail/<uid> (data).
bool mail_dir_conf(uint16_t uid, char *out, size_t cap);
bool mail_dir_data(uint16_t uid, char *out, size_t cap);

// The folder's Maildir ("<Maildir>[/<mapped>]") and its state file ("<state dir>/<mapped or
// INBOX>.state") for `mapped` as mail_folder_map() gives it ("" for INBOX).
bool mail_path_folder(const mail_ref_t *ref, const char *mapped, char *maildir, size_t maildir_cap,
                      char *state, size_t state_cap);

// Each directory of `path` (absolute, at most 127 bytes) that isn't there, made as `who`: FS_OK,
// or why not. A name that is there passes, a file in the way too (the next call on it fails).
fs_err_t mail_make_dirs(const fs_cred_t *who, const char *path);

// A uid as a directory's name ("1000"): the digits of mail_dir_data(), or false for a name that
// isn't one (no sign, no leading zero, at most 65535).
bool mail_uid_name(const char *name, uint16_t *uid);

#endif
