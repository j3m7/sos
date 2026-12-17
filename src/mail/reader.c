// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The mail reader's list (reader.h, docs/design/mail-reader.md): a client of the full-screen list
// (edit/fslist.h) over a mailbox_t (mailbox.h), the card's view of one folder. Enter reads a
// message: the render `mail read` runs, under shell_capture_call(), writes the text to the
// shell's view file, and the pager opens on it over the list. The pager's client only closes it
// with the key it was given (d, N, F, J, K) and the list, which is the one view a job drives,
// acts on that key in its `result`. A change (a flag, a delete, an undelete) is mail_change_*()
// under the mail lock, taken for the call and given back: the lock is free at rest. After every
// change the state is read again, not patched (design §3), and the cursor follows its message by
// UID.
//
// `$` syncs the folder shown and `s` moves a message: each runs the command's own code
// (mail_sync_run(), mail_move_run()) under the same capture, the list stepping it a pass at a time
// with the progress in the status row (a sync) and Ctrl-C ending it. When it ends the state is
// read again, the cursor following its message by UID. Nothing else in the reader holds the mail
// lock beyond a call, so a stopped job leaves it free.
//
// The card: the reader remembers files_card_last() at open. Unmounted (sdcard_mounted() false),
// it keeps showing the rows it has and says so; mounted again as another card it closes, saying
// "the card changed". The two are told apart because files_card_changed() is true for both.

#include "mail/reader.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/fshost.h"
#include "edit/fslist.h"
#include "edit/fspager.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/change.h"
#include "mail/folder.h"
#include "mail/imap.h"
#include "mail/mail_cmd.h"
#include "mail/mail_read.h"
#include "mail/mailbox.h"
#include "mail/mime_view.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "shell/keys.h"

#define CTRL_C        0x03
#define READER_SRAM   (12u << 10)   // the host, the list and this block: internal RAM (design §6)
#define READ_CAPTURE  1024          // the render's words, if it fails: one line
#define SYNC_CAPTURE  4096          // a one-folder sync's report: about 2 KB at most (design §4)
#define MOVE_CAPTURE  1024          // a move's one line
#define TITLE_MAX     47            // what a list's status row holds of its title (list.h)
#define ASK_TRASH     1             // a delete in Trash is permanent
#define ASK_MOVE      2             // the folder a message moves to
#define EMPTY_RETRY_US 2000000u     // an empty list is read again this often

// The program's own keys in the list: d u N F (the keys string), and these.
static const int codes_first[] = {'\t', KEY_RIGHT, CTRL_C, 0};
static const int codes_over[] = {'\t', KEY_RIGHT, KEY_LEFT, CTRL_C, 0};   // Left is back, as q

// change.c's refusals that mean the list is out of date (change.h).
#define WHY_GONE  "no such message here"
#define WHY_RESET "the folder was reset since"

// The work the list steps under the capture, one at a time.
typedef enum {
    JOB_NONE,
    JOB_READ,                       // the render of a message
    JOB_SYNC,                       // `$`
    JOB_MOVE,                       // `s`, after its folder was asked for
} job_t;

typedef struct {
    shell_t *sh;
    fslist_t *view;
    mailbox_t *mb;
    char account[MAIL_NAME_MAX + 1];
    char shown[TITLE_MAX + 1];      // the folder as the user typed it (INBOX), cut for the title
    char folder[IMAP_TOKEN_MAX + 1];    // ... whole, for the sync and the move ("": INBOX)
    char title[TITLE_MAX + 1];      // "<account> <folder>"
    char empty[2][96];              // what the list says with no rows: two, as it keeps the pointer
    unsigned empty_cur;
    uint64_t empty_at;              // when an empty list is read again (shell_now_us())
    files_card_t card;              // files_card_last() when the folder was opened
    const char *parting;            // why the reader is closing, said as the view closes
    bool window_failed;             // the card couldn't be read for a window: said once
    bool stale;                     // a job ended with the card out: the list is read when it's back
    uint32_t ask_uid;               // the message a question in the bottom row is about
    uint32_t ask_uv;                // ... and the folder's UIDVALIDITY when it was chosen
    char target[PROMPT_TEXT_MAX + 1];   // the folder `s` asked for, shown again next time
    // The work under the capture: the list's step follows it. Reading runs the render.
    job_t job;
    bool render_called;
    mime_view_status_t render;
    unsigned render_flags;
    uint32_t read_uid;              // the message being read, then shown in the pager
    char msg_path[MAIL_SYNC_PATH_MAX];
    char view_path[MIME_VIEW_PATH_MAX];
    char note[96];                  // said on the pager's bottom line once it is open
} reader_t;

static void free_reader(reader_t *r) {
    mailbox_close(r->mb);
    heap_release(HEAP_MAIL, r);
}

// --- the card ------------------------------------------------------------------------------------

typedef enum {
    CARD_SAME,
    CARD_UNMOUNTED,             // none now: what is on the screen stays, nothing is read
    CARD_OTHER,                 // another one: the reader's folder is not on it
} card_state_t;

static card_state_t card_of(const reader_t *r) {
    if (!sdcard_mounted())
        return CARD_UNMOUNTED;
    return files_card_last() == r->card ? CARD_SAME : CARD_OTHER;
}

static void part(fshost_t *h, reader_t *r, const char *why) {
    r->parting = why;
    fshost_close(h, 0);
}

// Before any call that reads or changes the card. False after saying why (the reader closes if
// the card is another one).
static bool card_ready(fshost_t *h, reader_t *r) {
    switch (card_of(r)) {
    case CARD_SAME:
        return true;
    case CARD_UNMOUNTED:
        list_message(fslist_list(r->view), "the card isn't mounted (sd mount)");
        return false;
    case CARD_OTHER:
        break;
    }
    part(h, r, FILES_CARD_CHANGED);
    return false;
}

// --- the rows --------------------------------------------------------------------------------

static size_t src_count(void *ctx) {
    return mailbox_rows(((reader_t *)ctx)->mb);
}

// Rows not in the cache while the card is out are not asked for: they show why they are blank.
static void src_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    reader_t *r = ctx;
    if (card_of(r) != CARD_SAME && !mailbox_row_cached(r->mb, i))
        snprintf(out, cap, "(card %s)", sdcard_mounted() ? "changed" : "not mounted");
    else
        mailbox_row_text(r->mb, i, out, cap, cols);
}

static unsigned src_attr(void *ctx, size_t i) {
    return mailbox_attr(((reader_t *)ctx)->mb, i);
}

static void src_window(void *ctx, size_t first, size_t n) {
    reader_t *r = ctx;
    if (card_of(r) == CARD_SAME && !mailbox_window(r->mb, first, n))
        r->window_failed = true;
}

// What the list says with no rows, by how the folder was read (design §7). The words go in the
// buffer not shown and the pointer moves only when they differ: list_set_empty() takes a string
// that isn't changed in place.
static void set_empty(reader_t *r) {
    char *next = r->empty[!r->empty_cur];
    switch (mailbox_status(r->mb)) {
    case MAILBOX_NOT_SYNCED:
        snprintf(next, sizeof(r->empty[0]), "not synced yet: $ syncs %s", r->shown);
        break;
    case MAILBOX_INVALID:
        snprintf(next, sizeof(r->empty[0]), "the folder's state isn't valid; sync it again");
        break;
    case MAILBOX_UNREADABLE:
        snprintf(next, sizeof(r->empty[0]), "the folder can't be read from the card");
        break;
    default:
        snprintf(next, sizeof(r->empty[0]), "no messages");
        break;
    }
    if (strcmp(next, r->empty[r->empty_cur]))
        r->empty_cur = !r->empty_cur;
    list_set_empty(fslist_list(r->view), r->empty[r->empty_cur]);
}

// The state read again after a change (or a read that renamed a file): the cursor stays on its
// message, found by UID; if the message is gone it stays at its index and says so.
static void refresh(reader_t *r) {
    list_t *l = fslist_list(r->view);
    size_t was_rows = mailbox_rows(r->mb), was_at = list_cursor(l), row;
    uint32_t cur = mailbox_uid(r->mb, was_at), uv = mailbox_uidvalidity(r->mb);
    mailbox_reload(r->mb);
    set_empty(r);
    // After a reset of the folder a UID is another message: it is gone, whatever the number.
    if (cur && uv == mailbox_uidvalidity(r->mb) && mailbox_find(r->mb, cur, &row)) {
        if (row == was_at && mailbox_rows(r->mb) == was_rows)
            list_redraw(l);
        else
            list_changed(l, row);
    } else {
        list_changed(l, LIST_KEEP);
        if (cur)
            list_message(l, "the message you were on is gone");
    }
}

// Why row `row` can't be read or acted on, in the design's words: NULL for a message on the card.
static const char *unavailable(const reader_t *r, size_t row) {
    if (mailbox_deleted(r->mb, row))
        return "deleted: u undeletes";
    if (!mailbox_on_card(r->mb, row))
        return "not on the card: $ fetches it";
    return NULL;
}

// The sync's progress for the status row, with how to stop it when that fits (47 bytes).
static const char *sync_words(char *out, size_t cap) {
    static const char stop[] = ", Ctrl-C stops";
    if (!mail_sync_progress(out, cap))
        return "syncing";
    size_t n = strlen(out);
    if (n + sizeof(stop) <= TITLE_MAX + 1)
        memcpy(out + n, stop, sizeof(stop));
    return out;
}

// The status row's words for what the cursor is on, or for the card being out.
static void show_status(reader_t *r, list_t *l) {
    const char *words = "";
    char progress[48];
    size_t row = list_cursor(l);
    if (!sdcard_mounted())
        words = "the card isn't mounted";
    else if (r->job == JOB_READ)
        words = "reading: Ctrl-C stops it";
    else if (r->job == JOB_SYNC)
        words = sync_words(progress, sizeof(progress));
    else if (r->job == JOB_MOVE)
        words = "moving: Ctrl-C stops it";
    else if (row != LIST_NO_ROW && unavailable(r, row))
        words = unavailable(r, row);
    list_set_status(l, words);
}

// --- changes: d u N F ----------------------------------------------------------------------------

static mail_change_t change_of(const reader_t *r) {
    mail_change_t c = {.who = files_cred(r->sh),
                       .maildir = mailbox_maildir(r->mb),
                       .state_file = mailbox_state_file(r->mb),
                       .uidvalidity = mailbox_uidvalidity(r->mb)};
    return c;
}

// The words for a change's refusal: the list is out of date for two of them, and said so.
static const char *refusal(const char *why) {
    if (!strcmp(why, WHY_GONE))
        return "that message is gone";
    if (!strcmp(why, WHY_RESET))
        return "the folder was reset since; the list is refreshed";
    return why;
}

// Message `uid` changed as `key` says, under the mail lock for the call; `permanent`: a delete in
// Trash, confirmed. The reason for a refusal goes to the message line; nothing else is printed.
static void apply(reader_t *r, int key, uint32_t uid, bool permanent) {
    list_t *l = fslist_list(r->view);
    size_t row;
    if (!mailbox_find(r->mb, uid, &row)) {
        refresh(r);
        list_message(l, "that message is gone");
        return;
    }
    if (!mail_lock_take()) {
        list_message(l, "busy: a mail command is running in another shell");
        return;
    }
    mail_change_t c = change_of(r);
    unsigned fl = mailbox_flags(r->mb, row);
    const char *why;
    switch (key) {
    case 'd':
        why = permanent ? mail_change_delete_permanent(&c, uid, c.uidvalidity)
                        : mail_change_delete(&c, uid);
        break;
    case 'u':
        why = mail_change_undelete(&c, uid);
        break;
    case 'N':
        why = mail_change_flag(&c, uid, IMAP_FLAG_SEEN, !(fl & IMAP_FLAG_SEEN));
        break;
    default:                            // 'F'
        why = mail_change_flag(&c, uid, IMAP_FLAG_FLAGGED, !(fl & IMAP_FLAG_FLAGGED));
        break;
    }
    mail_lock_release();
    refresh(r);
    if (why) {
        list_message(l, refusal(why));
    } else if (key == 'd' && mailbox_find(r->mb, uid, &row)) {
        list_goto(l, row + 1);          // on to the next, as mutt's `d` does; the last stays
    }
}

static void ask_move(reader_t *r, uint32_t uid);

// A change key for message `uid`: the design's words for a marked or due row, the question for a
// delete in Trash or a move's folder, else the change.
static void act(fshost_t *h, reader_t *r, int key, uint32_t uid) {
    list_t *l = fslist_list(r->view);
    size_t row;
    if (!card_ready(h, r))
        return;
    if (!mailbox_find(r->mb, uid, &row)) {
        refresh(r);
        list_message(l, "that message is gone");
        return;
    }
    bool deleted = mailbox_deleted(r->mb, row);
    const char *why = unavailable(r, row);
    if (why && !(deleted && key == 'u')) {
        list_message(l, why);
        return;
    }
    if (key == 'u' && !deleted) {
        list_message(l, "that message isn't marked deleted");
        return;
    }
    if (key == 's') {
        ask_move(r, uid);
        return;
    }
    if (key == 'd' && mailbox_is_trash(r->mb)) {
        r->ask_uid = uid;
        if (!list_choose(l, ASK_TRASH, "delete permanently? (y/N)", "yn"))
            list_message(l, "answer the question first");
        return;
    }
    apply(r, key, uid, false);
}

// --- sync and move: $ and s ----------------------------------------------------------------------

// What a captured run said last: its final line (a report, or why it failed), trimmed, in `out`.
static void last_line(const char *text, size_t len, char *out, size_t cap) {
    while (len && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' '))
        len--;
    size_t from = len;
    while (from && text[from - 1] != '\n')
        from--;
    len -= from;
    snprintf(out, cap, "%.*s", (int)(len < cap - 1 ? len : cap - 1), text + from);
}

static const char *wait_words(const reader_t *r) {
    switch (r->job) {
    case JOB_SYNC:
        return "syncing: wait, or Ctrl-C stops it";
    case JOB_MOVE:
        return "moving: wait, or Ctrl-C stops it";
    default:
        return "reading: wait, or Ctrl-C stops it";
    }
}

// A folder that was never synced is read at the path its own name maps to; once it exists, where
// the sync (this one, or another shell's) put it by the server's delimiter, the mailbox is pointed
// there.
static void retarget(reader_t *r) {
    if (!r->folder[0] || mailbox_status(r->mb) != MAILBOX_NOT_SYNCED)
        return;
    char mapped[MAIL_FOLDER_MAX + 1], state[MAIL_SYNC_PATH_MAX], maildir[MAIL_SYNC_PATH_MAX];
    if (mail_folder_resolve(files_cred(r->sh), r->account, r->folder, mapped, sizeof(mapped),
                            state, sizeof(state)) &&
        mail_folder_maildir(r->account, mapped, maildir, sizeof(maildir)))
        mailbox_retarget(r->mb, maildir, state);
}

// The folder's state again, and the list: new mail on top with the cursor and its screen row kept
// (by UID), the messages the server dropped gone, the summaries a sync made records for read
// anew. A folder that had never been synced lives at a path the sync decided (the server's
// delimiter), so the mailbox is pointed there once it exists. False if the message the cursor
// was on is gone. Not with the card out (the rows on the screen stay, as for any key) or another
// one in (the reader closes): the job may have ended because of it.
static bool reload_after(fshost_t *h, reader_t *r, bool sync) {
    if (card_of(r) != CARD_SAME) {
        if (card_of(r) == CARD_OTHER)
            part(h, r, FILES_CARD_CHANGED);
        else
            r->stale = true;                    // read when the card is back
        return true;
    }
    r->stale = false;
    list_t *l = fslist_list(r->view);
    size_t row, was = mailbox_rows(r->mb);
    uint32_t cur = mailbox_uid(r->mb, list_cursor(l)), uv = mailbox_uidvalidity(r->mb);
    if (sync)
        retarget(r);
    if (sync)
        mailbox_drop_summaries(r->mb);
    refresh(r);
    if (!was && mailbox_rows(r->mb))
        list_goto(l, mailbox_first_unread(r->mb));      // the first mail of a folder: the unread
    return !cur || (uv == mailbox_uidvalidity(r->mb) && mailbox_find(r->mb, cur, &row));
}

// A sync's end: the list as it is now, and the report (or the failure) on the message line.
static void sync_done(fshost_t *h, reader_t *r, const char *text, size_t len, bool failed,
                      bool stopped) {
    char said[PROMPT_MSG_MAX], msg[PROMPT_MSG_MAX];
    if (stopped)
        snprintf(said, sizeof(said), "sync stopped; what it downloaded is kept");
    else
        last_line(text, len, said, sizeof(said));
    if (!said[0])
        snprintf(said, sizeof(said), failed ? "the sync failed" : "synced");
    bool here = reload_after(h, r, true);
    const char *gone = here ? "" : "the message you were on is gone; ";
    snprintf(msg, sizeof(msg), "%s%.*s", gone, (int)(sizeof(msg) - 1 - strlen(gone)), said);
    list_message(fslist_list(r->view), msg);
}

static void sync_job(shell_t *sh, void *arg) {
    reader_t *r = arg;
    mail_sync_run(sh, r->account, r->folder[0] ? r->folder : "INBOX");
}

// `$`: a sync of the folder shown, which takes the mail lock for its length (the job's, so a
// lock another shell holds is the sync's own "busy" line) and ends when the capture does.
static void start_sync(fshost_t *h, reader_t *r) {
    if (!card_ready(h, r))
        return;
    const char *refused = shell_capture_call(r->sh, sync_job, r, SYNC_CAPTURE);
    if (refused) {
        list_message(fslist_list(r->view), refused);
        return;
    }
    r->job = JOB_SYNC;                          // the step shows the progress: not now, when the
}                                                       // entry was refused and another shell syncs

// `s`: the folder to move message `uid` to, asked in the bottom row, the last answer to start
// from. The UIDVALIDITY it is chosen under goes with it, so a folder reset meanwhile refuses.
static void ask_move(reader_t *r, uint32_t uid) {
    list_t *l = fslist_list(r->view);
    r->ask_uid = uid;
    r->ask_uv = mailbox_uidvalidity(r->mb);
    if (!list_ask(l, ASK_MOVE, "Move to folder: ", r->target, PROMPT_TEXT_MAX))
        list_message(l, "answer the question first");
}

static void move_job(shell_t *sh, void *arg) {
    reader_t *r = arg;
    mail_move_run(sh, r->account, r->folder[0] ? r->folder : NULL, r->ask_uid, r->ask_uv,
                  r->target);
}

// The folder was typed: the move, by the message's UID and the folder's UIDVALIDITY as `s` found
// them, not by a row or a number the list may have changed since.
static void start_move(fshost_t *h, reader_t *r, const char *typed) {
    list_t *l = fslist_list(r->view);
    size_t n = strlen(typed);
    while (n && typed[n - 1] == ' ')
        n--;
    while (n && *typed == ' ') {
        typed++;
        n--;
    }
    if (!n) {
        list_message(l, "no folder given");
        return;
    }
    snprintf(r->target, sizeof(r->target), "%.*s", (int)n, typed);
    if (!card_ready(h, r))
        return;
    // The list is as old as its last read: the message may be gone since `s` (another shell's
    // sync or delete), or its folder reset. Refused here, nothing has yielded since `s` was seen.
    size_t row;
    refresh(r);
    if (mailbox_uidvalidity(r->mb) != r->ask_uv || !mailbox_find(r->mb, r->ask_uid, &row)) {
        list_message(l, refusal(mailbox_uidvalidity(r->mb) != r->ask_uv ? WHY_RESET : WHY_GONE));
        return;
    }
    const char *refused = shell_capture_call(r->sh, move_job, r, MOVE_CAPTURE);
    if (refused) {
        list_message(l, refused);
        return;
    }
    r->job = JOB_MOVE;
    show_status(r, l);
}

// A move's end. The command prints "moved here" when, and only when, it changed the record, so that
// line is what says it was done, even if a failed logout came after it. A row that is gone proves
// nothing: another shell may have taken the message. Except after Ctrl-C, which throws the text
// away: the row was there when the job took the lock (start_move read the list), and nothing
// else changes the folder under the lock, so a row gone since is the move.
static bool says_moved(const char *text, size_t len) {
    // The command's own line (mail_cmd.c, move's last step): looked for from a line's start, so a
    // refusal that says a typed folder's name back can't read as it.
    static const char head[] = "mail: message", done[] = " moved here;";
    for (size_t at = 0; at < len;) {
        const char *nl = memchr(text + at, '\n', len - at);
        size_t n = nl ? (size_t)(nl - (text + at)) : len - at;
        if (n >= sizeof(head) - 1 && !memcmp(text + at, head, sizeof(head) - 1))
            for (size_t i = sizeof(head) - 1; i + sizeof(done) - 1 <= n; i++)
                if (!memcmp(text + at + i, done, sizeof(done) - 1))
                    return true;
        at += n + 1;
    }
    return false;
}

static void move_done(fshost_t *h, reader_t *r, const char *text, size_t len, bool failed,
                      bool stopped) {
    char said[PROMPT_MSG_MAX], msg[PROMPT_MSG_MAX];
    size_t row;
    bool had = mailbox_find(r->mb, r->ask_uid, &row), moved = says_moved(text, len);
    last_line(text, len, said, sizeof(said));
    reload_after(h, r, false);
    if (stopped && had && mailbox_uidvalidity(r->mb) == r->ask_uv)
        moved = !mailbox_find(r->mb, r->ask_uid, &row);
    if (moved)
        snprintf(msg, sizeof(msg), "moved to %.60s; the server follows at the next sync",
                 r->target);
    else
        snprintf(msg, sizeof(msg), "%s", said[0] ? said : failed ? "the move failed" : "moved");
    list_message(fslist_list(r->view), msg);
}

// Ctrl-C while a sync or a move runs: it is ended, its own cancel path saving what it keeps and
// giving the lock back.
static void stop_job(fshost_t *h, reader_t *r) {
    char *text;
    size_t len;
    bool failed;
    const char *why;
    job_t was = r->job;
    shell_capture_feed(r->sh, true, &text, &len, &failed, &why);
    r->job = JOB_NONE;
    if (was == JOB_SYNC)
        sync_done(h, r, "", 0, false, true);
    else
        move_done(h, r, "stopped", 7, true, true);
}

// --- reading: Enter, Right and J K ---------------------------------------------------------------

// The captured work: the render, which takes over the mail lock the caller holds.
static void render_job(shell_t *sh, void *arg);

static void rendered(shell_t *sh, mime_view_status_t status, const char *out_path, void *arg) {
    (void)sh;
    (void)out_path;
    ((reader_t *)arg)->render = status;
}

static void render_job(shell_t *sh, void *arg) {
    reader_t *r = arg;
    r->render_called = true;
    mime_view_render(sh, "mail read", r->msg_path, r->view_path, r->render_flags, rendered, r);
}

// Left, and the keys the list acts on: the pager's client closes the view with the key as the
// result (design §5), and it says the reader's keys for `h`. `u` is the pager's own (a message
// that is open is not deleted), and r g m are not claimed until they act.
static bool pager_key(fshost_t *h, void *arg, int key) {
    (void)arg;
    switch (key) {
    case 'd':
    case 'N':
    case 'F':
    case 's':
    case 'J':
    case 'K':
        fshost_close(h, key);
        return true;
    case KEY_LEFT:
        fshost_close(h, 0);             // back
        return true;
    case 'h':
    case '?':                           // the pager's help says `d` pages: here it deletes
        fshost_message(h, "j/k line, Space/b page, d delete, N unread, F flag, s move, J/K other, q back");
        return true;
    default:
        return false;
    }
}

static const fspager_client_t pager_client = {.key = pager_key};

// The rendered text, in the pager over the list.
static void open_pager(fshost_t *h, reader_t *r) {
    char name[64];
    size_t row = 0;
    mailbox_find(r->mb, r->read_uid, &row);
    snprintf(name, sizeof(name), "%s %zu/%zu", r->title, row + 1, mailbox_rows(r->mb));
    if (edit_view_file_show(h, r->sh, r->view_path, name, &pager_client, r) && r->note[0])
        fshost_message(h, r->note);
    r->note[0] = '\0';
}

// The last line of what the render said, for the message line.
static void say_failure(reader_t *r, const char *text, size_t len) {
    char msg[PROMPT_MSG_MAX];
    while (len && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' '))
        len--;
    size_t from = len;
    while (from && text[from - 1] != '\n')
        from--;
    if (from == len) {
        snprintf(msg, sizeof(msg), "can't read this message");
    } else {
        len -= from;
        snprintf(msg, sizeof(msg), "%.*s", (int)(len < sizeof(msg) - 1 ? len : sizeof(msg) - 1),
                 text + from);
    }
    list_message(fslist_list(r->view), msg);
}

// One step of the render's capture. When it ends, the pager over the list, or why not.
static void pump(fshost_t *h, reader_t *r) {
    char *text = NULL;
    size_t len = 0;
    bool failed = false;
    const char *why = NULL;
    list_t *l = fslist_list(r->view);
    switch (shell_capture_feed(r->sh, false, &text, &len, &failed, &why)) {
    case SHELL_CAPTURE_MORE:
        return;
    case SHELL_CAPTURE_GONE:
        r->job = JOB_NONE;
        list_message(l, why ? why : "it stopped");
        return;
    case SHELL_CAPTURE_DONE:
        break;
    }
    job_t was = r->job;
    r->job = JOB_NONE;
    if (was == JOB_SYNC || was == JOB_MOVE) {
        if (was == JOB_SYNC)
            sync_done(h, r, text ? text : "", text ? len : 0, failed, false);
        else
            move_done(h, r, text ? text : "", text ? len : 0, failed, false);
    } else if (r->render == MIME_VIEW_DONE)
        open_pager(h, r);
    else if (r->render == MIME_VIEW_STOPPED)
        list_message(l, "stopped");
    else
        say_failure(r, text ? text : "", text ? len : 0);
    heap_release(HEAP_EDIT, text);
}

// Ctrl-C while the render runs.
static void stop_read(reader_t *r) {
    char *text;
    size_t len;
    bool failed;
    const char *why;
    shell_capture_feed(r->sh, true, &text, &len, &failed, &why);
    r->job = JOB_NONE;
    list_message(fslist_list(r->view), "stopped");
}

// Read row `row`: the seen mark first (a change under the lock), the state read again so the
// path is the one after the mark's rename, then the render under the capture, handed the lock.
static void read_message(fshost_t *h, reader_t *r, size_t row) {
    list_t *l = fslist_list(r->view);
    uint32_t uid = mailbox_uid(r->mb, row);
    char why[160];
    if (!card_ready(h, r))
        return;
    const char *no = unavailable(r, row);
    if (!no)
        no = mail_read_admission(why, sizeof(why));
    if (!no && !mime_view_path(r->sh, r->view_path))
        no = MIME_VIEW_BUSY;
    if (no) {
        list_message(l, no);
        return;
    }
    if (!mail_lock_take()) {
        list_message(l, "busy: a mail command is running in another shell");
        return;
    }
    bool header_only = mailbox_header_only(r->mb, row);
    r->note[0] = '\0';
    if (!(mailbox_flags(r->mb, row) & IMAP_FLAG_SEEN) && !header_only) {
        mail_change_t c = change_of(r);
        const char *refused = mail_change_flag(&c, uid, IMAP_FLAG_SEEN, true);
        if (refused && (!strcmp(refused, WHY_GONE) || !strcmp(refused, WHY_RESET))) {
            mail_lock_release();
            refresh(r);
            list_message(l, refusal(refused));
            return;
        }
        if (refused)
            snprintf(r->note, sizeof(r->note), "not marked seen: %s", refused);
    }
    refresh(r);                                 // the mark renamed the file: its path is new
    if (!mailbox_find(r->mb, uid, &row) || unavailable(r, row) ||
        !mailbox_msg_path(r->mb, uid, r->msg_path, sizeof(r->msg_path))) {
        mail_lock_release();
        list_message(l, "that message is gone");
        return;
    }
    r->read_uid = uid;
    r->render = MIME_VIEW_FAILED;
    r->render_called = false;
    r->render_flags = header_only ? MIME_VIEW_HEADER_ONLY : 0;
    const char *refused = shell_capture_call(r->sh, render_job, r, READ_CAPTURE);
    if (refused) {
        if (!r->render_called)                  // the render never had the lock to give back
            mail_lock_release();
        list_message(l, refused);
        return;
    }
    r->job = JOB_READ;
    show_status(r, l);
}

// J and K: on to the next message below or above the one that was read, over the ones that can't
// be (a marked or due row), and read that one.
static void neighbour(fshost_t *h, reader_t *r, bool next) {
    list_t *l = fslist_list(r->view);
    size_t row, n = mailbox_rows(r->mb);
    if (!mailbox_find(r->mb, r->read_uid, &row)) {
        list_message(l, "that message is gone");
        return;
    }
    for (size_t k = next ? row + 1 : row - 1; k < n; k = next ? k + 1 : k - 1) {
        if (unavailable(r, k))
            continue;
        list_goto(l, k);
        read_message(h, r, k);
        return;
    }
    list_goto(l, row);
    list_message(l, next ? "no more messages" : "no earlier messages");
}

// Tab: the next message not read, after the cursor, round the end.
static void next_unread(reader_t *r, list_t *l) {
    size_t n = mailbox_rows(r->mb), at = list_cursor(l);
    for (size_t k = 1; n && k <= n; k++) {
        size_t row = (at + k) % n;
        unsigned a = mailbox_attr(r->mb, row);
        if ((a & LIST_BOLD) && !(a & LIST_DIM)) {
            list_goto(l, row);
            return;
        }
    }
    list_message(l, "no unread messages");
}

// --- the list's client ---------------------------------------------------------------------------

static void client_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    reader_t *r = arg;
    if (r->job)
        list_message(fslist_list(v), wait_words(r));
    else
        read_message(h, r, i);
}

static void client_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    reader_t *r = arg;
    list_t *l = fslist_list(v);
    if (key == CTRL_C) {
        if (r->job == JOB_READ)
            stop_read(r);
        else if (r->job)
            stop_job(h, r);
    } else if (tagged) {
        list_message(l, "the mail reader has no tagged rows");
    } else if (r->job) {
        list_message(l, wait_words(r));
    } else if (key == KEY_LEFT) {
        fshost_close(h, 0);
    } else if (key == '\t') {
        next_unread(r, l);
    } else if (key == '$') {
        start_sync(h, r);
    } else if (i != LIST_NO_ROW && key == KEY_RIGHT) {
        read_message(h, r, i);
    } else if (i != LIST_NO_ROW) {
        act(h, r, key, mailbox_uid(r->mb, i));
    }
}

static void client_answer(fshost_t *h, fslist_t *v, void *arg, const list_answer_t *a, size_t i) {
    reader_t *r = arg;
    (void)v;
    (void)i;
    if (a->id == ASK_TRASH && !a->cancelled && a->choice == 'y' && card_ready(h, r))
        apply(r, 'd', r->ask_uid, true);
    else if (a->id == ASK_MOVE && !a->cancelled && a->text)
        start_move(h, r, a->text);
}

// Once a pass: the card, the render's capture, the words in the status row.
static uint64_t client_step(fshost_t *h, fslist_t *v, void *arg) {
    reader_t *r = arg;
    list_t *l = fslist_list(v);
    if (card_of(r) == CARD_OTHER) {
        part(h, r, FILES_CARD_CHANGED);
        return FSHOST_NOW;
    }
    if (r->job)
        pump(h, r);
    if (r->window_failed) {
        r->window_failed = false;
        list_message(l, "the folder's index can't be read from the card");
    }
    show_status(r, l);
    if (r->job)                                 // a sync, a move or a render runs: nothing else
        return FSHOST_NOW;
    if (r->stale) {                             // a job ended with the card out
        if (card_of(r) != CARD_SAME)
            return shell_now_us() + EMPTY_RETRY_US;     // looked at again while it is out
        reload_after(h, r, true);
    }
    if (mailbox_rows(r->mb) || card_of(r) != CARD_SAME)
        return FSHOST_NONE;
    // An empty list is read again now and then: another shell's sync, or a read that failed once,
    // would otherwise leave it a dead end (no key acts on no row). No handle is kept between.
    uint64_t now = shell_now_us();
    if (now >= r->empty_at) {
        retarget(r);
        refresh(r);
        if (mailbox_rows(r->mb))
            list_goto(l, mailbox_first_unread(r->mb));
        r->empty_at = now + EMPTY_RETRY_US;
    }
    return r->empty_at;
}

// The pager closed: its key is the list's to act on (design §5).
static void client_result(fshost_t *h, fslist_t *v, void *arg, int result) {
    reader_t *r = arg;
    (void)v;
    if (result == 'J' || result == 'K')
        neighbour(h, r, result == 'J');
    else if (result)
        act(h, r, result, r->read_uid);
}

// Closing: end a render under way (the session ended, or q), and say why the reader is leaving.
static void client_stop(fshost_t *h, fslist_t *v, void *arg, bool cancel) {
    reader_t *r = arg;
    (void)v;
    if (r->job) {
        char *text;
        size_t len;
        bool failed;
        const char *why;
        shell_capture_feed(r->sh, true, &text, &len, &failed, &why);
        r->job = JOB_NONE;
    }
    if (!cancel && r->parting)
        fshost_say(h, true, "mail: %s", r->parting);
}

static void client_closed(void *arg, bool cancelled) {
    (void)cancelled;
    free_reader(arg);
}

static const fslist_client_t reader_client = {
    .open = client_open,
    .key = client_key,
    .answer = client_answer,
    .step = client_step,
    .result = client_result,
    .stop = client_stop,
    .closed = client_closed,
};

// --- opening a folder ----------------------------------------------------------------------------

// `s` copied into `out` (`cap` bytes), cut at a character boundary.
static void cut_copy(char *out, size_t cap, const char *s) {
    size_t n = strlen(s);
    if (n >= cap) {
        n = cap - 1;
        while (n && ((unsigned char)s[n] & 0xc0) == 0x80)   // the cut fell inside a character
            n--;
    }
    memcpy(out, s, n);
    out[n] = '\0';
}

// A reader for `account`'s `folder`, its view made and not shown; NULL after the reason in `why`
// (`cap` bytes). `back`: the list is shown over the account list, where Left goes back.
static reader_t *build(shell_t *sh, const char *account, const char *folder, bool back, char *why,
                       size_t cap) {
    bool inbox = !folder || !strcasecmp(folder, "INBOX");
    char what[24];
    snprintf(what, sizeof(what), inbox ? "open INBOX" : "open the folder");
    if (mail_admission(mailbox_open_need() + READER_SRAM, what, why, cap))
        return NULL;
    const fs_cred_t *who = files_cred(sh);
    char mapped[MAIL_FOLDER_MAX + 1], state[MAIL_SYNC_PATH_MAX], maildir[MAIL_SYNC_PATH_MAX];
    if (!inbox && strlen(folder) > IMAP_TOKEN_MAX) {
        snprintf(why, cap, "the folder's name is too long");
        return NULL;
    }
    bool synced = mail_folder_resolve(who, account, folder, mapped, sizeof(mapped), state,
                                      sizeof(state));
    if (!synced && !inbox) {
        // Never synced: the list is empty, and `$` makes the folder, at the path the sync gives it
        // once it knows the server's delimiter (reload_after()). Until then this name's own path,
        // which has no state, never one that is another folder's.
        int n = -1;
        if (!mail_folder_map(folder, strlen(folder), '/', mapped, sizeof(mapped)) && mapped[0])
            n = snprintf(state, sizeof(state), "%s/%s/%s.state", MAIL_STATE_DIR, account, mapped);
        if (n < 0 || (size_t)n >= sizeof(state)) {
            snprintf(why, cap, "%s: that folder's name can't be kept on the card", account);
            return NULL;
        }
    }
    if (!mail_folder_maildir(account, mapped, maildir, sizeof(maildir))) {
        snprintf(why, cap, "the folder's name is too long");
        return NULL;
    }
    reader_t *r = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*r));
    if (!r) {
        snprintf(why, cap, "out of memory");
        return NULL;
    }
    r->sh = sh;
    r->card = files_card_last();
    snprintf(r->account, sizeof(r->account), "%s", account);
    cut_copy(r->shown, sizeof(r->shown), folder ? folder : "INBOX");
    if (!inbox)
        snprintf(r->folder, sizeof(r->folder), "%s", folder);
    char both[MAIL_NAME_MAX + 1 + 2 * TITLE_MAX];
    snprintf(both, sizeof(both), "%s %s", account, r->shown);
    cut_copy(r->title, sizeof(r->title), both);
    mailbox_result_t m = mailbox_open(&r->mb, who, maildir, state);
    if (m == MAILBOX_NO_MEMORY || m == MAILBOX_BAD_PATH) {
        snprintf(why, cap, m == MAILBOX_BAD_PATH ? "the folder's name is too long"
                                                 : "out of memory");
        heap_release(HEAP_MAIL, r);
        return NULL;
    }
    list_source_t src = {.count = src_count, .row = src_row, .attr = src_attr,
                         .window = src_window, .ctx = r};
    r->view = fslist_new(&reader_client, r, r->title, src, "dNFus$");
    if (!r->view) {
        snprintf(why, cap, "out of memory");
        free_reader(r);
        return NULL;
    }
    list_t *l = fslist_list(r->view);
    list_bind(l, back ? codes_over : codes_first);
    set_empty(r);
    r->empty_at = shell_now_us() + EMPTY_RETRY_US;
    list_goto(l, mailbox_first_unread(r->mb));
    return r;
}

// --- the account list ----------------------------------------------------------------------------

typedef struct {
    unsigned n;                         // accounts that can be used
    unsigned total;                     // ... and every file in the accounts directory
    files_card_t card;                  // files_card_last() when the list was made
    const char *parting;                // why the list is closing: the card changed
    char name[MAIL_ACCOUNTS_MAX][MAIL_NAME_MAX + 1];
    char from[MAIL_ACCOUNTS_MAX][48];
} accounts_t;

static void collect(const char *name, const mail_account_t *a, const char *err, void *arg) {
    accounts_t *s = arg;
    s->total++;
    if (err || s->n >= MAIL_ACCOUNTS_MAX)
        return;
    snprintf(s->name[s->n], sizeof(s->name[0]), "%s", name);
    cut_copy(s->from[s->n], sizeof(s->from[0]), a->from);
    s->n++;
}

static size_t accounts_count(void *ctx) {
    return ((accounts_t *)ctx)->n;
}

static void accounts_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    accounts_t *s = ctx;
    (void)cols;
    size_t n = list_cell(out, cap, 0, s->name[i], MAIL_NAME_MAX + 2);
    list_cell(out, cap, n, s->from[i], sizeof(s->from[0]));
}

// Enter, or Right, on an account: its INBOX over the list.
static void accounts_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    accounts_t *s = arg;
    char why[160];
    if (!sdcard_mounted()) {
        list_message(fslist_list(v), "the card isn't mounted (sd mount)");
        return;
    }
    if (files_card_last() != s->card) {         // the names on the screen are the old card's
        s->parting = FILES_CARD_CHANGED;
        fshost_close(h, 0);
        return;
    }
    reader_t *r = build(fshost_shell(h), s->name[i], NULL, true, why, sizeof(why));
    if (!r) {
        list_message(fslist_list(v), why);
        return;
    }
    if (!fslist_show(r->view, h)) {             // a full stack: the host has said so
        fslist_discard(r->view);
        free_reader(r);
    }
}

static void accounts_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    (void)tagged;
    if (key == KEY_RIGHT && i != LIST_NO_ROW)
        accounts_open(h, v, arg, i);
}

// A card put in meanwhile ends the list too (the folder's reader does the same over it).
static uint64_t accounts_step(fshost_t *h, fslist_t *v, void *arg) {
    accounts_t *s = arg;
    (void)v;
    if (sdcard_mounted() && files_card_last() != s->card) {
        s->parting = FILES_CARD_CHANGED;
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    return FSHOST_NONE;
}

static void accounts_stop(fshost_t *h, fslist_t *v, void *arg, bool cancel) {
    accounts_t *s = arg;
    (void)v;
    if (!cancel && s->parting)
        fshost_say(h, true, "mail: %s", s->parting);
}

static void accounts_closed(void *arg, bool cancelled) {
    (void)cancelled;
    heap_release(HEAP_MAIL, arg);
}

static const fslist_client_t accounts_client = {
    .open = accounts_open,
    .key = accounts_key,
    .step = accounts_step,
    .stop = accounts_stop,
    .closed = accounts_closed,
};

static const int accounts_codes[] = {KEY_RIGHT, 0};

// --- the command ---------------------------------------------------------------------------------

static void failed_with(shell_t *sh, const char *what, const char *why) {
    shell_eprintf(sh, "mail: %s%s%s\n", what ? what : "", what ? ": " : "", why);
    shell_job_failed(sh);
}

// One folder as the host's first view.
static void run_folder(shell_t *sh, const char *account, const char *folder) {
    fshost_t *h = fshost_new();
    if (!h) {
        failed_with(sh, NULL, "out of memory");
        return;
    }
    char why[160];
    reader_t *r = build(sh, account, folder, false, why, sizeof(why));
    if (!r) {
        fshost_discard(h);
        failed_with(sh, NULL, why);
        return;
    }
    fslist_run(r->view, h, sh);
}

// Several accounts: their list is the first view; Enter opens one's INBOX on top.
static void run_accounts(shell_t *sh, accounts_t *s) {
    fshost_t *h = fshost_new();
    s->card = files_card_last();
    list_source_t src = {.count = accounts_count, .row = accounts_row, .ctx = s};
    fslist_t *v = h ? fslist_new(&accounts_client, s, "mail accounts", src, "") : NULL;
    if (!v) {
        fshost_discard(h);
        heap_release(HEAP_MAIL, s);
        failed_with(sh, NULL, "out of memory");
        return;
    }
    list_bind(fslist_list(v), accounts_codes);
    fslist_run(v, h, sh);                       // `closed` gives `s` back
}

void mail_reader_run(shell_t *sh, const char *account, const char *folder) {
    if (shell_in_background(sh)) {
        failed_with(sh, NULL, "the reader runs only in the foreground");
        return;
    }
    if (shell_output_piped(sh) || sh->job.chain) {
        failed_with(sh, NULL, "the reader draws the whole screen: not in a line with |, ; or &&");
        return;
    }
    if (!shell_has_terminal(sh)) {
        failed_with(sh, NULL, "the reader needs a terminal");
        return;
    }
    if (!sdcard_mount(sh)) {
        shell_job_failed(sh);
        return;
    }
    if (account) {
        if (!mail_name_ok(account) || !mail_store_exists(account))
            failed_with(sh, account, "no such account (mail accounts lists them)");
        else
            run_folder(sh, account, folder);
        return;
    }
    accounts_t *s = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*s));
    if (!s) {
        failed_with(sh, NULL, "out of memory");
        return;
    }
    const char *err = mail_store_each(collect, s);
    if (err && *err) {
        failed_with(sh, NULL, err);
    } else if (!s->n) {
        failed_with(sh, NULL, s->total ? "no mail account that works (mail accounts says why)"
                                       : "no mail account (mail add <name>)");
    } else if (s->n == 1) {
        char one[MAIL_NAME_MAX + 1];
        snprintf(one, sizeof(one), "%s", s->name[0]);
        heap_release(HEAP_MAIL, s);
        run_folder(sh, one, NULL);
        return;
    } else {
        run_accounts(sh, s);
        return;
    }
    heap_release(HEAP_MAIL, s);
}
