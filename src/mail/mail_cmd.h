// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `mail` command (docs/design/email-sync.md; man/mail.txt): accounts so far (phase 2a):
//   mail accounts          the accounts on the card (never their passwords)
//   mail add <name>        the caller's own account: asks for the server, user, From and app
//                          password, logs in to check them, then seals the password and saves it
//   mail check <name>      log in with the stored password and out again
//   mail folders <name>    the account's folders (LIST, STATUS), and which can't be kept on the card
//   mail remove <name>     the account owner's (and root's): delete the account file (the mail on
//                          the card stays)

#ifndef SOS_MAIL_CMD_H
#define SOS_MAIL_CMD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/mailpath.h"
#include "shell/shell.h"

extern const shell_cmd_t mail_commands[];

// The board's one mail lock (a sync, a login, a local change): false if it is taken.
bool mail_lock_take(void);
void mail_lock_release(void);
void mail_help(shell_t *sh);

// Whose account the shell names with `spec` (mail/mailpath.h): the shell's user is the caller, and
// only root may name another user's. Into *ref, with the owner's credential (the one every file
// call of the account runs with). False after saying why (and shell_job_failed()). A shell with
// no user, cron's runner, names root's accounts until a schedule is per user (permissions.md §15,
// step 8): its entries are root's, as only the console writes the table.
bool mail_ref_for(shell_t *sh, const char *cmd, const char *spec, mail_ref_t *ref);
// The same without a word: NULL, or why not (for the jobs the reader runs, which keep what is said).
// An account whose mail on the card is an older SOS's is refused here (mail_old_store()), so every
// command that names an account is.
const char *mail_ref_resolve(const shell_t *sh, const char *spec, mail_ref_t *ref);

// Whether the account's mail on the card was stored by another version of SOS: NULL if not, else
// the words that refuse it. An SOS from before #1230 (message files named ";2,", the state's
// form before this one, mail/state.h): the words name the two directories to remove; then a sync
// fetches the mail again. Any other form of state (a later SOS's): the words say so and name
// nothing to remove. Nothing is converted, and nothing of such a store is read, changed or
// deleted, nor a connection made for it: every entry point asks first (mail_ref_resolve(), and
// sos.mail's lookup, script/script_mail.c).
// It reads the first bytes of the INBOX's state, one open and one read with no memory taken, or
// without one those of the first state file in the account's state directory: one firmware wrote
// them all. With no state file at all it looks at the first entries of the INBOX's cur/ (32 at
// most, up to the first name of SOS's): old names with their state directory removed are still
// an older SOS's mail. An account never synced pays one stat for that. What the card won't give
// is refused too, in the card's words. A folder met later in another form (a store put together
// by hand, another folder's files with no state) is refused where it is read, with
// MAIL_OLD_STATE or MAIL_OTHER_STATE.
// The words are in one static buffer, which also holds the paths looked at meanwhile: use them
// before the next call.
const char *mail_old_store(const mail_ref_t *ref);
// Whether `why` is one of mail_old_store()'s refusals, as mail_ref_resolve() returns them: then
// (and for no other refusal of the resolve) the ref was filled in.
bool mail_old_refusal(const char *why);

// The uid mail takes the shell's accounts to be: its user's (cron's runner is nobody's: none).
uint16_t mail_caller_uid(const shell_t *sh);

// What the mail reader (docs/design/mail-reader.md) runs, one implementation for it and for the
// commands of the same name. The jobs below print what the command prints and are run under
// shell_capture_call() (shell.h): the output goes to the capture, which tells whether the job
// failed. Each takes the mail lock itself and releases it when its job ends.

// `mail sync <account> <folder>`: one folder, as the server names it, as `mail folders` shows
// it, or INBOX (NULL: what plain `mail sync` syncs, INBOX and Sent). The folder is a word,
// never quoted: a name with a space is fine.
void mail_sync_run(shell_t *sh, const char *account, const char *folder);
// While that sync runs: false if none does, else its progress in `out` ("syncing: 37 new, 1.2
// MB"), at most `cap` bytes. Never takes anything, safe to call every pass.
bool mail_sync_progress(char *out, size_t cap);
// How many syncs have ended since the boot, any shell's, cron's, of any account and however they
// ended. For a reader that keeps what it read of a folder: a count that moved says to read it
// again. Safe to call every pass.
uint32_t mail_sync_count(void);

// `mail move`: message `uid` of `folder` (as for mail_sync_run(); NULL: INBOX), chosen when the
// folder's UIDVALIDITY was `uidvalidity`, to `target`, a folder the server lists (as the server
// names it or as `mail folders` shows it). A folder reset since refuses the move; a
// `uidvalidity` of 0 is refused up front, as it would switch that check off. The command
// resolves its number to a UID before it goes to the network; the reader has the UID from its
// list.
void mail_move_run(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                   uint32_t uidvalidity, const char *target);

// The admission of every mail command (#1369, #1373): NULL if `need` bytes of SRAM (what it takes at
// its most and what it leaves: the reserve, or a connection's room) are free and its largest single
// block there, `block` bytes (0: not asked), fits in one free piece; else into `why` "not enough
// free memory <what> (<N> KB needed, <F> KB free; closing an SSH session may help)", or for the
// piece "(<N> KB needed in one piece, <F> KB the largest free; ...)". `what`: "for a sync",
// "to reply".
const char *mail_admission(size_t need, size_t block, const char *what, char *why, size_t cap);
// The same for a command that needs little more than its account read (compose, drafts, sent,
// owner): the account, its file's text and the reserve, "to read the account".
const char *mail_account_admission(char *why, size_t cap);
// SRAM's part of an FS_HEAP_FILES block of n bytes about to be taken: none when it will be in the
// PSRAM pool.
size_t mail_files_sram(size_t n);

// What a long mail job (a sync, a send) leaves free for everything else while it runs: the shells,
// SSH, the log. The file system's own growth meanwhile is counted apart (fs_heap_growth(), #1372).
#define MAIL_HEAP_KEEP (32u << 10)

#endif
