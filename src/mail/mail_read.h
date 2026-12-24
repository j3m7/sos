// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `mail` subcommands that read only the card (docs/design/email-sync.md §6): no network.
//   mail list <account> [<folder>]       the folder's messages, newest first, numbered 1, 2, ...
//   mail read [-r] <account> <n> [<folder>]   message n of that list, decoded (mime_view.h), in
//                                        the pager; -r: as stored
// The folder is INBOX unless named (as the server names it, or as `mail folders` shows it).

#ifndef SOS_MAIL_READ_H
#define SOS_MAIL_READ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "mail/folderlist.h"
#include "mail/mailpath.h"
#include "shell/shell.h"

// The account's saved folder list (folderlist.h) whole, read as `who`: NULL when there is none or
// it breaks a rule, and with *failed when it is there and couldn't be read, or there is no memory
// for it (12 KB while it is held; give it back with heap_release(HEAP_MAIL, ...)).
typedef struct {
    fs_file_t f;                                // open only while it is read
    int n;
    bool more;                                  // the server has folders not in it
    mail_flist_item_t item[MAIL_FLIST_MAX];
    char text[MAIL_FLIST_FILE_MAX];             // the file's bytes: the items' names are in it
} mail_flist_t;
mail_flist_t *mail_flist_load(const fs_cred_t *who, const mail_ref_t *ref, bool *failed);

// What the saved list says of the folder with this card name ("" is INBOX, always known).
typedef enum {
    MAIL_FOLDER_UNKNOWN,                        // no list, or one that isn't whole and hasn't it
    MAIL_FOLDER_LISTED,
    MAIL_FOLDER_GONE,                           // a whole list hasn't it: the server has it no more
    MAIL_FOLDER_UNREAD,                         // the list is there and couldn't be read: ask again
} mail_standing_t;
// `name`: the server's name of a listed one (IMAP_TOKEN_MAX + 1 bytes), untouched otherwise.
mail_standing_t mail_folder_standing(const fs_cred_t *who, const mail_ref_t *ref,
                                     const char *mapped, char *name, size_t cap);

// Where a folder is, as `mail list` finds it (the mail reader opens a folder the same way): from
// what the user typed (INBOX, the server's name in modified UTF-7, or the name as shown; by the
// saved folder list, else with '/' or '.' between levels), the folder's card name into `mapped`
// ("" for INBOX) and its state file into `state`, as `who` (the account's owner's credential).
// Keep the name as it was typed for anything sent to the server (`mail sync`'s folder argument
// accepts the server's name, the shown name or INBOX, mail_cmd.c only_matches()), not `mapped`,
// which is the card's.
typedef enum {
    MAIL_FIND_OK,
    MAIL_FIND_NOT_SYNCED,       // `mapped` is the card name it will have if the list has it, else ""
    MAIL_FIND_LIST_UNREAD,      // the saved list couldn't be read: nothing is guessed without it
} mail_find_t;
#define MAIL_LIST_UNREAD "the saved folder list can't be read now (memory or the card): try again"
mail_find_t mail_folder_resolve(const fs_cred_t *who, const mail_ref_t *ref, const char *folder,
                                char *mapped, size_t cap, char *state, size_t state_cap);
// The folder's Maildir ("/var/mail/<uid>/<account>[/<mapped>]") from the account and `mapped`.
// False if it doesn't fit in `cap`.
bool mail_folder_maildir(const mail_ref_t *ref, const char *mapped, char *out, size_t cap);

void mail_list_cmd(shell_t *sh, const char *account, const char *folder);
void mail_read_cmd(shell_t *sh, const char *account, const char *number, const char *folder,
                   bool raw);

// What the mail reader needs of a message by its UID, where `mail read`, `reply` and `move` take
// a number (the reader never does: a row isn't a number, mail-reader.md §3). Both read the
// folder's state and free it again at once; both say why on failure (and shell_job_failed()),
// so they are for work run under a capture (shell_capture_call()), which keeps what is said.
//
// The stored file of message `uid`, as mail_msg_path() gives a number's. The message must be on
// the card (a record that is STORED): one that is gone, deleted, moved or not downloaded yet is
// "no message with UID <n> on the card". The caller holds the mail lock.
bool mail_msg_path_uid(shell_t *sh, const char *cmd, const char *account, uint32_t uid,
                       const char *folder, char *out, size_t cap, bool *header_only);
// The UID of message <number> as `mail list` numbers it, and the folder's UIDVALIDITY now: for a
// command that goes to the network before it changes anything (`mail move`), so that the number
// is resolved when the command is typed and not after the wait.
bool mail_msg_uid(shell_t *sh, const char *cmd, const char *account, const char *number,
                  const char *folder, uint32_t *uid, uint32_t *uidvalidity);
// Whether there is room to read a message (its render and the pager over it): NULL, or in `why`
// the refusal "not enough free memory to read this message (<N> KB needed, <F> KB free; closing
// an SSH session may help)", N with the reserve. Called before the lock is taken.
const char *mail_read_admission(char *why, size_t cap);

// The stored file of message <number> (as `mail list` numbers it) of the folder: its full Maildir
// path (/var/mail/<uid>/<account>[/<folder>]/cur/<name>) into out, and whether only its header is
// stored. The folder's state is loaded and freed again at once. False after saying why (and
// shell_job_failed()). The caller holds the mail lock (docs/design/email-mime.md §8).
bool mail_msg_path(shell_t *sh, const char *cmd, const char *account, const char *number,
                   const char *folder, char *out, size_t cap, bool *header_only);

// 2d (email-sync.md §6a): changes made here, pushed at the next sync. Each takes the board's
// mail lock (mail_lock_take()) for its few card operations.
//   mail flag <account> <n> seen|unseen|flagged|unflagged [<folder>]
//   mail delete <account> <n> [<folder>]      (in Trash: permanent, after a question)
void mail_flag_cmd(shell_t *sh, const char *account, const char *number, const char *what,
                   const char *folder);
void mail_delete_cmd(shell_t *sh, const char *account, const char *number, const char *folder);
// Before `mail move` connects, for a message chosen by its UID: the folder's state fits in memory
// and has the message, under that UIDVALIDITY. (mail_msg_uid() is as much for a number.) Nothing
// is held. False after saying why.
bool mail_move_check(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                     uint32_t uidvalidity);
// `mail move`'s local half, once mail_cmd.c has checked the target against LIST and closed the
// connection, whose memory this may need (the caller holds the lock): message `uid` of the
// folder, chosen when the folder's UIDVALIDITY was `uidvalidity` (a folder reset since refuses
// the move), to the server's folder `target`, which goes in the account's targets file if it is
// new there. A move refused for the message or the memory of its state adds no target; one that
// fails while it is saved may have. False after saying why.
bool mail_move_local(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                     uint32_t uidvalidity, const char *target);

#endif
