// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The mail reader's list (reader.h, docs/design/mail-reader.md): a client of the full-screen list
// (edit/fslist.h) over a mailbox_t (mailbox.h), the card's view of one folder. Enter reads a
// message: the render `mail read` runs, under shell_capture_call(), writes the text to the
// shell's view file, and the pager opens on it over the list. The pager's client only closes it
// with the key it was given (d, N, F, s, r, g, m, $, J, K) and the list, which is the
// one view a job drives, acts on that key in its `result`. A change (a flag, a delete, an
// undelete) is mail_change_*() under the mail lock, taken for the call and given back: the lock is
// free at rest. After every change the state is read again, not patched (design §3), and the
// cursor follows its message by UID.
//
// `$` syncs the folder shown, and `s` with no saved folder list to pick from moves a message to a
// folder typed: each runs the command's own code (mail_sync_run(), mail_move_run()) under the same
// capture, the list stepping it a pass at a time with the progress in the status row (a sync) and
// Ctrl-C ending it. When it ends the state is read again, the cursor following its message by UID.
// Nothing else in the reader holds the mail lock beyond a call, so a stopped job leaves it free.
//
// `r` and `g` answer the message under the cursor (from the list or the message view), `m` writes
// a new one: the draft is made under the capture (a reply: mail_reply_make(), the render and the
// quote of `mail reply`) or at once (mail_compose_make()), and the file editor opens on it over
// the list (edit_file_show()). Saved, the send is `mail send` split at its question:
// mail_send_make() builds the message under the capture and its `ready` callback hands the summary
// to the reader, which asks in its own bottom row: yes sends (mail_send_answer(), under the
// capture again), edit reopens the editor, later keeps the draft. A question left open (the
// session ends, Ctrl-C, the card pulled) is given up with mail_send_drop(), so nothing is left
// built or half sent.
//
// `c` lists the account's folders (browse.h) over the list; Enter there points the open list at the
// folder (switch_to()), into the same memory, and `$` syncs it besides. From then on the folder
// goes by the server's name, which every command the reader runs looks up by the saved folder list
// (mail_folder_resolve()). `s` and `;s` open the same list to pick where messages move to
// (browser_target()): the change is made here, with no login, and the next sync sends it. `h` opens
// a page of the keys, over the list or over a message.
//
// `t` and `T` tag messages (the mailbox keeps the tags, by UID) and `;` before d, u, N, F or s does
// that to all of them: mail_many_*() (change.h), stepped by the list a file a pass, with the mail
// lock and a hold on the card from its start to its end, whatever ends it (many_end()).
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
#include "core/log.h"
#include "core/utf8cut.h"
#include "edit/edit.h"
#include "edit/fsedit.h"
#include "edit/fshost.h"
#include "edit/fslist.h"
#include "edit/fspager.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/browse.h"
#include "mail/change.h"
#include "mail/folder.h"
#include "mail/imap.h"
#include "mail/mail_cmd.h"
#include "mail/mail_read.h"
#include "mail/mail_send.h"
#include "mail/limit.h"
#include "mail/mailbox.h"
#include "mail/mime_view.h"
#include "mail/outbox.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "shell/charwidth.h"
#include "shell/keys.h"
#include "shell/termtext.h"

#define CTRL_C        0x03
#define READER_SRAM   (12u << 10)   // the host, the list and this block: internal RAM (design §6)
#define BROWSER_SRAM  (3u << 10)    // the browser's list view
#define READ_CAPTURE  1024          // the render's words, if it fails: one line
#define SYNC_CAPTURE  4096          // a one-folder sync's report: about 2 KB at most (design §4)
#define MOVE_CAPTURE  1024          // a move's one line
#define TITLE_MAX     47            // what a list's status row holds of its title (list.h)
#define ASK_TRASH     1             // a delete in Trash is permanent
#define ASK_MOVE      2             // the folder a message moves to
#define ASK_TRASH_MANY 4            // ... and of the tagged ones
#define ASK_LIMIT     5             // `l`: which messages to show
#define ASK_SEND      3             // the send question: yes, edit, later
#define REPLY_CAPTURE 4096          // a reply's lines: the draft's name and what it left out
#define BUILD_CAPTURE 1024          // a send's build: one failure line
#define SEND_CAPTURE  2048          // a send's lines: the report and the copy for Sent
#define EMPTY_RETRY_US 2000000u     // an empty list is read again this often

// The summaries the list keeps are a row's 181 bytes each of HEAP_BULK (mailbox.h). Where that is
// PSRAM the reader takes the whole screen, with the rows around it kept for scrolling. On a board
// without PSRAM (the Pico 2 W) they are SRAM: the list keeps the fewest, and every screen of the
// reader (the list, a message, the editor on a draft) is held to the rows those cover and the
// status row, 65 in all, whatever the terminal's height (#1404).
#define READER_ROWS_SRAM (MAILBOX_KEEP_MIN + 1)

static bool bulk_is_psram(void) {
    return heap_pool_ready(HEAP_POOL_PSRAM);
}

static size_t reader_keep(void) {
    return bulk_is_psram() ? MAILBOX_KEEP_MAX : MAILBOX_KEEP_MIN;
}

// A host for the reader's screens, or NULL.
static fshost_t *reader_host(void) {
    fshost_t *h = fshost_new();
    if (h && !bulk_is_psram())
        fshost_max_rows(h, READER_ROWS_SRAM);
    return h;
}

// Said to a key while a message is built and waits for its question.
#define WAIT_ASK "a message is ready to send: answer its question first"

// The program's own keys in the list: the keys string (fslist_new()'s, in build()), and these.
#define LIST_KEYS "dNFus$rgmchtTl?"
static const int codes_first[] = {'\t', KEY_RIGHT, CTRL_C, 0};
static const int codes_over[] = {'\t', KEY_RIGHT, KEY_LEFT, CTRL_C, 0};   // Left is back, as q

// A folder the card has and the server hasn't (the saved list is whole and doesn't name it).
#define NOT_ON_SERVER "the server doesn't have this folder any more: it can only be read"
#define NOT_LISTED    "not in the server's folder list: sync INBOX first"

// change.c's refusals that mean the list is out of date (change.h).
#define WHY_GONE  "no such message here"
#define WHY_RESET "the folder was reset since"

// The work the list steps under the capture, one at a time.
typedef enum {
    JOB_NONE,
    JOB_READ,                       // the render of a message
    JOB_SYNC,                       // `$`
    JOB_MOVE,                       // `s`, after its folder was asked for
    JOB_REPLY,                      // `r`, `g`: the draft's making
    JOB_BUILD,                      // the send's build, up to its question
    JOB_SEND,                       // the send, after "yes"
    JOB_MANY,                       // a `;` key on the tagged messages: no capture, a step a pass
    JOB_LIMIT,                      // the messages a limit shows, looked for: likewise
} job_t;

_Static_assert(MAIL_LIMIT_MAX == PROMPT_TEXT_MAX, "what is typed at the prompt fits a limit");

typedef struct {
    shell_t *sh;
    fslist_t *view;
    mailbox_t *mb;
    char account[MAIL_SPEC_MAX];    // as typed: what the mail commands the reader runs are told
    mail_ref_t ref;                 // whose it is, and the owner's credential for every file call
    char shown[TITLE_MAX + 1];      // the folder as the user typed it (INBOX), cut for the title
    char folder[IMAP_TOKEN_MAX + 1];    // ... whole, for the sync and the move ("": INBOX)
    char mapped[MAIL_FOLDER_MAX + 1];   // its card name ("": INBOX, or not known yet)
    mail_standing_t standing;       // what the saved folder list says of it
    bool browsed;                   // it was picked in the browser: its name may be the card's only
    browse_t *browse;               // the folder browser's, while it is on top
    enum {PICK_NONE, PICK_ONE, PICK_TAGGED} pick;   // it is open to choose where ask_uid, or the
                                    // tagged messages, move to
    bool pick_tagged;               // chosen: what moves (else ask_uid), and the server's name for
    char pick_name[IMAP_TOKEN_MAX + 1]; // where to, "" for nothing chosen: moved once it has closed
    char pick_last[MAIL_FOLDER_MAX + 1];    // the card name of the folder last moved to
    char title[TITLE_MAX + 1];      // "<account> <folder>"
    char empty[2][96];              // what the list says with no rows: two, as it keeps the pointer
    unsigned empty_cur;
    uint64_t empty_at;              // when an empty list is read again (shell_now_us())
    files_card_t card;              // files_card_last() when the folder was opened
    const char *parting;            // why the reader is closing, said as the view closes
    bool window_failed;             // the card couldn't be read for a window: said once
    uint32_t syncs;                 // mail_sync_count() when the folder was last read for a sync
    uint32_t told_uid, told_uv;     // the newest message the user was told of (mark_told())
    uint32_t syncs_before;          // mail_sync_count() when the reader's own `$` started
    bool tell;                      // another shell's sync was read: tell_new() is owed
    bool card_out;                  // the card isn't mounted: rows drawn meanwhile may be empty
    bool stale;                     // a job ended with the card out: the list is read when it's back
    uint32_t ask_uid;               // the message a question in the bottom row is about
    uint32_t ask_uv;                // ... and the folder's UIDVALIDITY when it was chosen
    uint32_t *ask_uids;             // ASK_TRASH_MANY: the ask_n messages it counted, and no others
    uint32_t ask_n;
    mail_many_t *many;              // JOB_MANY's change, with the mail lock and a hold on the card
    files_hold_t many_hold;
    int many_key;                   // its key: d u N F s
    bool many_on;                   // N and F: the state it sets
    bool limit_again;               // JOB_LIMIT looks again after a sync: it says only what fails
    uint32_t limit_from;            // the message the cursor was on when a limit was last set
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
    // Writing: the draft, the editor over the list and the send question.
    uint32_t reply_uid;             // the message `r` or `g` answers
    bool reply_all;
    bool editing;                   // the editor is on top: the next result is how it ended
    char draft[OUTBOX_PATH_MAX];    // the draft being written or sent, "" for none
    uint32_t ask_seq;               // the send question the build left (mail_send_drop() gives up)
    bool asked;                     // ... and it is open in the bottom row
    bool left_draft;                // `q` answered it: the reader ends saying the draft is kept
    char ask_text[PROMPT_MSG_MAX];  // what it says, fitted to the width it was asked at
    int ask_cols;                   // ... that width
    char ask_to[DRAFT_ADDR_MAX + 1];    // whom it goes to: the first To (the envelope is gone by then)
    char ask_subject[DRAFT_SUBJECT_MAX + 1];
    unsigned ask_more;              // the other recipients
} reader_t;

static void free_reader(reader_t *r) {
    mailbox_close(r->mb);
    heap_release(HEAP_MAIL, r->ask_uids);
    heap_release(HEAP_MAIL, r);
}

// --- the card ------------------------------------------------------------------------------------

typedef enum {
    CARD_SAME,
    CARD_UNMOUNTED,             // none now: what is on the screen stays, nothing is read
    CARD_OTHER,                 // another one: the reader's folder is not on it
} card_state_t;

static void many_end(reader_t *r, bool stopped, char *said, size_t cap);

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
    case MAILBOX_OTHER:                     // a sync can't help: what does is in the page
        snprintf(next, sizeof(r->empty[0]),
                 "stored by another version of SOS and not read by this one: man mail");
        break;
    case MAILBOX_UNREADABLE:
        snprintf(next, sizeof(r->empty[0]), "the folder can't be read from the card");
        break;
    default:
        snprintf(next, sizeof(r->empty[0]), "%s",
                 mailbox_limit(r->mb)[0] ? "no message matches the limit: l changes it"
                                         : "no messages");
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
    if (mailbox_moved(r->mb, row))
        return "moved: u takes it back";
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
    char progress[48] = "", limited[48 + MAIL_LIMIT_MAX];
    size_t row = list_cursor(l);
    if (!sdcard_mounted())
        words = "the card isn't mounted";
    else if (r->job == JOB_READ)
        words = "reading: Ctrl-C stops it";
    else if (r->job == JOB_SYNC)
        words = sync_words(progress, sizeof(progress));
    else if (r->job == JOB_MOVE)
        words = "moving: Ctrl-C stops it";
    else if (r->job == JOB_REPLY)
        words = "making the draft: Ctrl-C stops it";
    else if (r->job == JOB_BUILD)
        words = "preparing the message: Ctrl-C stops it";
    else if (r->job == JOB_SEND)
        words = "sending: Ctrl-C stops it";
    else if (r->job == JOB_MANY) {
        uint32_t at, n;
        mail_many_progress(r->many, &at, &n);
        snprintf(progress, sizeof(progress), "%u/%u done, Ctrl-C stops", (unsigned)at, (unsigned)n);
        words = progress;
    } else if (r->job == JOB_LIMIT) {
        size_t at, none;
        mailbox_limit_progress(r->mb, &at, &none);
        // Not at every step: it would only flicker.
        snprintf(progress, sizeof(progress), "looking: %zu/%zu, Ctrl-C stops",
                 at - at % (4 * LIST_SCAN_ROWS), mailbox_all(r->mb));
        words = progress;
    } else if (row != LIST_NO_ROW && unavailable(r, row)) {
        words = unavailable(r, row);
    } else if (mailbox_tags(r->mb, NULL) || mailbox_unread(r->mb)) {
        size_t tags = mailbox_tags(r->mb, NULL), unread = mailbox_unread(r->mb);
        int k = tags ? snprintf(progress, sizeof(progress), "%zu tagged%s", tags,
                                unread ? ", " : "")
                     : 0;
        if (unread)
            snprintf(progress + k, sizeof(progress) - (size_t)k, "%zu unread", unread);
        words = progress;
    }
    if (!r->job && sdcard_mounted() && mailbox_limit(r->mb)[0]) {
        snprintf(limited, sizeof(limited), "%s%slimit: %s", words, words[0] ? ", " : "",
                 mailbox_limit(r->mb));
        words = limited;
    }
    list_set_status(l, words);
}

// --- changes: d u N F s --------------------------------------------------------------------------

static mail_change_t change_of(const reader_t *r) {
    mail_change_t c = {.who = r->ref.who,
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

static void look_up(reader_t *r);

// Why the open folder may not be changed: no sync could send a change to a folder the server hasn't,
// and this may be the only copy; nor is one made while that isn't known. NULL if it may.
static const char *no_change(const reader_t *r) {
    return r->standing == MAIL_FOLDER_GONE     ? NOT_ON_SERVER
           : r->standing == MAIL_FOLDER_UNREAD ? MAIL_LIST_UNREAD
                                               : NULL;
}

// The same by the list as it is on the card now: asked under the mail lock right before the change,
// as another shell's sync may have saved a new list since the key was pressed, or a view was opened
// over this one. (A sync holds the lock, so none does until the change is made.)
static const char *no_change_now(reader_t *r) {
    look_up(r);
    return no_change(r);
}

// For a key, before it asks anything. False after saying why.
static bool may_change(reader_t *r) {
    if (r->standing == MAIL_FOLDER_UNREAD)
        look_up(r);
    if (no_change(r))
        list_message(fslist_list(r->view), no_change(r));
    return !no_change(r);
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
    const char *why = key == 'u' ? NULL : no_change_now(r);
    if (why) {
        mail_lock_release();
        list_message(l, why);
        return;
    }
    mail_change_t c = change_of(r);
    unsigned fl = mailbox_flags(r->mb, row);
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

static void ask_move(reader_t *r);
static void set_names(reader_t *r, const char *folder, const char *shown);
static void cut_copy(char *out, size_t cap, const char *s);
static void start_reply(fshost_t *h, reader_t *r, uint32_t uid, bool all);
static void writing_done(fshost_t *h, reader_t *r, job_t was, const char *text, size_t len,
                         bool failed);
static void writing_stopped(fshost_t *h, reader_t *r, job_t was);
static void drop_question(reader_t *r);
static void show_keys(fshost_t *h);
static void open_browser(fshost_t *h, reader_t *r, int pick);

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
    bool away = mailbox_deleted(r->mb, row) || mailbox_moved(r->mb, row);
    const char *why = unavailable(r, row);
    if (why && !(away && key == 'u')) {
        list_message(l, why);
        return;
    }
    if (key == 'u' && !away) {
        list_message(l, "that message isn't deleted or moved");
        return;
    }
    if ((key == 'd' || key == 's' || key == 'N' || key == 'F') && !may_change(r))
        return;
    if (key == 's') {
        r->ask_uid = uid;
        r->ask_uv = mailbox_uidvalidity(r->mb);
        open_browser(h, r, PICK_ONE);
        return;
    }
    if (key == 'r' || key == 'g') {
        start_reply(h, r, uid, key == 'g');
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

// --- the tagged messages: t T and ; --------------------------------------------------------------

#define NO_TAGS "not enough free memory to tag more messages"

// `t`: tag message `uid`, or take its tag off.
static void toggle_tag(reader_t *r, uint32_t uid) {
    list_t *l = fslist_list(r->view);
    if (!mailbox_tag(r->mb, uid, !mailbox_tagged(r->mb, uid)))
        list_message(l, NO_TAGS);
    list_redraw(l);
}

// The first row without a tag; the number of rows if there is none.
static size_t first_untagged(const reader_t *r) {
    size_t n = mailbox_rows(r->mb), k = 0;
    while (k < n && mailbox_tagged(r->mb, mailbox_uid(r->mb, k)))
        k++;
    return k;
}

// `T`: every row; if all of them are tagged already, no message is, nor one whose row went. Under a
// limit it is the rows shown that are untagged, and what it hides stays as it is.
static void tag_all(reader_t *r) {
    size_t n = mailbox_rows(r->mb), k = first_untagged(r);
    bool ok = true;
    if (k == n && mailbox_limit(r->mb)[0])
        for (size_t i = 0; i < n; i++)
            mailbox_tag(r->mb, mailbox_uid(r->mb, i), false);
    else if (k == n)
        mailbox_tags_clear(r->mb);
    else if (mailbox_tags(r->mb, NULL) + (n - k) > MAIL_STATE_MAX)
        mailbox_tags_trim(r->mb);       // room for every row: not for those that went as well
    for (size_t i = k; i < n && ok; i++)
        ok = mailbox_tag(r->mb, mailbox_uid(r->mb, i), true);
    if (!ok)
        list_message(fslist_list(r->view), NO_TAGS);
    list_redraw(fslist_list(r->view));
}

// Whether every tagged message `;N` or `;F` applies to has the flag already.
static bool all_have(const reader_t *r, unsigned flag) {
    const uint32_t *uids;
    size_t n = mailbox_tags(r->mb, &uids);
    unsigned has;
    for (size_t i = 0; i < n; i++)
        if (mailbox_here(r->mb, uids[i], &has) && !(has & flag))
            return false;
    return true;
}

// The folder `name`, as the server's list has it, in the account's targets file, which the moved
// records name it by: its line there, or why not. Under the mail lock, held until they are saved.
static __attribute__((noinline)) const char *target_index(const reader_t *r, const char *name,
                                                          unsigned *index) {
    char path[MAIL_SYNC_PATH_MAX];
    int at = -1;
    if (!mail_path(MAIL_P_STATE, &r->ref, "folders", path, sizeof(path)))
        return "the path is too long";
    const char *why = mail_targets_add(r->ref.who, path, name, &at, NULL, NULL);
    *index = at < 0 ? 0 : (unsigned)at;
    return why;
}

// The tagged messages that are on the card: what `;d` and `;s` apply to.
static size_t tagged_here(const reader_t *r, uint32_t *out) {
    const uint32_t *uids;
    size_t tags = mailbox_tags(r->mb, &uids), n = 0;
    unsigned flags;
    for (size_t i = 0; i < tags; i++)
        if (mailbox_here(r->mb, uids[i], &flags)) {
            if (out)
                out[n] = uids[i];
            n++;
        }
    return n;
}

// `;` and one of d u N F s: the change of the tagged messages, a job of the list's step
// (many_step()). The mail lock is the job's until its end, and a hold on the card. `permanent`:
// confirmed in Trash, for the messages the question counted (ask_uids) in the folder as it was
// then: a sync meanwhile may have brought another tagged one back. `target`: for `s`, the server's
// folder.
static void start_many(reader_t *r, int key, bool permanent, const char *target) {
    list_t *l = fslist_list(r->view);
    mail_many_what_t what = {.op = MAIL_MANY_FLAG};
    const uint32_t *uids;
    const char *why;
    if (!mail_lock_take()) {
        list_message(l, "busy: a mail command is running in another shell");
        return;
    }
    why = key == 'u' ? NULL : no_change_now(r);
    if (why) {
        mail_lock_release();
        list_message(l, why);
        return;
    }
    refresh(r);                         // the flags it goes by are the card's now, not the screen's
    if (mailbox_status(r->mb) != MAILBOX_OK) {      // no rows: all_have() would be true of none
        mail_lock_release();
        list_message(l, r->empty[r->empty_cur]);
        return;
    }
    if (key == 'd') {
        what.op = permanent ? MAIL_MANY_DELETE_PERMANENT : MAIL_MANY_DELETE;
    } else if (key == 'u') {
        what.op = MAIL_MANY_UNDELETE;
    } else if (key == 's') {
        what.op = MAIL_MANY_MOVE;
        const char *no = target_index(r, target, &what.target);
        if (no) {
            mail_lock_release();
            list_message(l, no);
            return;
        }
    } else {
        what.flag = key == 'N' ? IMAP_FLAG_SEEN : IMAP_FLAG_FLAGGED;
        what.on = !all_have(r, what.flag);
    }
    mail_change_t c = change_of(r);
    c.uidvalidity = r->ask_uv;          // as when the key was pressed: a reset since refuses
    size_t n = mailbox_tags(r->mb, &uids);
    if (permanent) {
        uids = r->ask_uids;
        n = uids ? r->ask_n : 0;
    }
    r->many = n ? mail_many_start(&c, what, uids, (uint32_t)n, &why) : NULL;
    if (!r->many) {
        mail_lock_release();
        list_message(l, n ? refusal(why) : refusal(WHY_RESET));    // a reset dropped the tags
        return;
    }
    r->many_hold = files_hold();
    r->many_key = key;
    r->many_on = what.on;
    r->job = JOB_MANY;
}

// A `;` key: what it does to the tagged messages, asked about first in Trash.
static void act_many(fshost_t *h, reader_t *r, int key) {
    list_t *l = fslist_list(r->view);
    size_t n = mailbox_tags(r->mb, NULL);
    if (key != 'd' && key != 'u' && key != 'N' && key != 'F' && key != 's') {
        list_message(l, "; works with d u N F s");
        return;
    }
    if (!n) {
        list_message(l, "nothing is tagged: t tags");
        return;
    }
    if (!card_ready(h, r) || (key != 'u' && !may_change(r)))
        return;
    r->ask_uv = mailbox_uidvalidity(r->mb);
    if (key == 's') {
        if (tagged_here(r, NULL))
            open_browser(h, r, PICK_TAGGED);
        else
            list_message(l, "no tagged message is there to move");
        return;
    }
    if (key == 'd' && mailbox_is_trash(r->mb)) {
        char ask[64];
        heap_release(HEAP_MAIL, r->ask_uids);
        r->ask_uids = heap_alloc_or_reclaim_in(HEAP_MAIL, n > 64 ? HEAP_BULK : HEAP_FAST,
                                               n * sizeof(uint32_t));
        if (!r->ask_uids) {
            list_message(l, "not enough free memory for the change");
            return;
        }
        n = tagged_here(r, r->ask_uids);
        r->ask_n = (uint32_t)n;
        if (!n) {
            heap_release(HEAP_MAIL, r->ask_uids);
            r->ask_uids = NULL;
            list_message(l, "no tagged message is there to delete");
            return;
        }
        snprintf(ask, sizeof(ask), "delete %zu message%s permanently? (y/N)", n, n == 1 ? "" : "s");
        if (!list_choose(l, ASK_TRASH_MANY, ask, "yn"))
            list_message(l, "answer the question first");
        return;
    }
    start_many(r, key, false, NULL);
}

// One pass of the change: a file, or a save. With the card out, or another one in, it ends there and
// writes nothing.
static void many_step(reader_t *r) {
    if (card_of(r) != CARD_SAME || !mail_many_step(r->many))
        many_end(r, false, NULL, 0);
}

// What the change came to, in words.
static void many_words(const reader_t *r, const mail_many_result_t *res, const char *why,
                       bool stopped, char *out, size_t cap) {
    if (!res->saved && why) {
        snprintf(out, cap, "nothing changed: %s", refusal(why));
        return;
    }
    if (!res->saved && !res->done && stopped) {
        snprintf(out, cap, "stopped: nothing changed");
        return;
    }
    const char *did = r->many_key == 'd'   ? "deleted"
                      : r->many_key == 'u' ? "undeleted"
                      : r->many_key == 's' ? "moved"
                      : r->many_key == 'N' ? (r->many_on ? "marked read" : "marked unread")
                                           : (r->many_on ? "flagged" : "unflagged");
    size_t n = res->done ? (size_t)snprintf(out, cap, "%u %s", (unsigned)res->done, did)
                         : (size_t)snprintf(out, cap, "nothing changed");
    if (res->gone && n < cap)
        n += (size_t)snprintf(out + n, cap - n, ", %u %s gone", (unsigned)res->gone,
                              res->gone == 1 ? "was" : "were");
    if (res->passed && n < cap)
        n += (size_t)snprintf(out + n, cap - n, ", %u %s %s", (unsigned)res->passed,
                              res->passed == 1 ? "was" : "were",
                              r->many_key == 'u' ? "not deleted or moved"
                                                 : "deleted, moved or not on the card");
    if (r->many_key == 's' && res->done && !res->left && !why && n < cap)
        n += (size_t)snprintf(out + n, cap - n, "; the server follows at the next sync");
    if ((res->left || why) && n < cap)
        snprintf(out + n, cap - n, "; the next sync tidies the files");
}

// The change's end, however it came: its last file, Ctrl-C (`stopped`), the card gone, the reader
// closing. What was made stands; the lock and the hold go back. What it came to is the list's
// message, and in `said` if given.
static void many_end(reader_t *r, bool stopped, char *said, size_t cap) {
    list_t *l = fslist_list(r->view);
    mail_many_result_t res;
    char msg[PROMPT_MSG_MAX];
    bool here = card_of(r) == CARD_SAME;
    const char *why = mail_many_end(r->many, &res);
    r->many = NULL;
    r->job = JOB_NONE;
    files_release(r->many_hold);
    mail_lock_release();
    many_words(r, &res, why, stopped || !here, msg, sizeof(msg));
    if (here) {
        refresh(r);
        if (mailbox_status(r->mb) == MAILBOX_OK)    // else no row is there, and `;u` needs them
            mailbox_tags_trim(r->mb);
        list_redraw(l);
    } else {
        r->stale = true;                        // read when the card is back
    }
    list_message(l, msg);
    if (said)
        snprintf(said, cap, "%s", msg);
}

// --- the limit: l --------------------------------------------------------------------------------

// The rows are others now: the cursor stays on message `cur`, or goes to the nearest row.
static void rows_limited(reader_t *r, uint32_t cur) {
    list_t *l = fslist_list(r->view);
    r->job = JOB_NONE;
    set_empty(r);
    if (!cur)
        cur = r->limit_from;                    // the limit before showed nothing
    list_changed(l, cur ? mailbox_near(r->mb, cur) : mailbox_first_unread(r->mb));
}

// Every message is shown again, and why.
static void limit_off(reader_t *r, const char *why) {
    uint32_t cur = mailbox_uid(r->mb, list_cursor(fslist_list(r->view)));
    mailbox_limit_clear(r->mb);
    rows_limited(r, cur);
    list_message(fslist_list(r->view), why);
}

// Look for the messages `text` holds for: a job of the list's step. `again`: after a sync.
static void start_limit(reader_t *r, const char *text, bool again) {
    list_t *l = fslist_list(r->view);
    uint32_t cur = mailbox_uid(r->mb, list_cursor(l));
    const char *why = mailbox_limit_start(r->mb, text);
    if (why) {
        list_message(l, why);
        return;
    }
    if (cur)
        r->limit_from = cur;
    r->limit_again = again;
    r->job = JOB_LIMIT;
}

static void ask_limit(reader_t *r) {
    list_t *l = fslist_list(r->view);
    if (mailbox_status(r->mb) != MAILBOX_OK)
        list_message(l, r->empty[r->empty_cur]);
    else if (!list_ask(l, ASK_LIMIT, "Limit: ", mailbox_limit(r->mb), PROMPT_TEXT_MAX))
        list_message(l, "answer the question first");
}

// What was typed: nothing shows every message.
static void answered_limit(fshost_t *h, reader_t *r, const char *text) {
    if (text[strspn(text, " \t")]) {
        if (card_ready(h, r))
            start_limit(r, text, false);
    } else if (mailbox_limit(r->mb)[0]) {
        limit_off(r, "all messages are shown");
    }
}

// One pass. It waits while a search looks at the rows or a row's number is typed, which mean the
// rows as they are, and while a frame is part out, whose rows' summaries a step would lose.
static void limit_step(reader_t *r) {
    list_t *l = fslist_list(r->view);
    uint32_t cur = mailbox_uid(r->mb, list_cursor(l));
    size_t at, none;
    if (card_of(r) != CARD_SAME) {
        limit_off(r, "the card isn't mounted: all messages are shown");
        return;
    }
    if (list_busy(l) || list_typing(l) || l->scr.drawing)
        return;
    // After a sync the cursor's message stays though it doesn't match any more (it was read, say):
    // the next key is meant for it, and would act on another one.
    switch (mailbox_limit_step(r->mb, r->limit_again ? cur : 0)) {
    case MAILBOX_LIMIT_MORE:
        return;
    case MAILBOX_LIMIT_FAILED:
        limit_off(r, "the folder's index can't be read from the card: all messages are shown");
        return;
    case MAILBOX_LIMIT_DONE:
        break;
    }
    rows_limited(r, cur);
    if (r->limit_again)
        return;
    char msg[PROMPT_MSG_MAX];
    mailbox_limit_progress(r->mb, &at, &none);
    int n = snprintf(msg, sizeof(msg), "%zu of %zu", mailbox_rows(r->mb), at);
    if (none)
        snprintf(msg + n, sizeof(msg) - (size_t)n, "; %zu %s no summary: $ builds %s", none,
                 none == 1 ? "has" : "have", none == 1 ? "it" : "them");
    list_message(l, msg);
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
    case JOB_REPLY:
        return "making the draft: wait, or Ctrl-C stops it";
    case JOB_BUILD:
        return "preparing the message: wait, or Ctrl-C stops it";
    case JOB_SEND:
        return "sending: wait, or Ctrl-C stops it";
    case JOB_MANY:
        return "changing the tagged messages: wait, or Ctrl-C stops it";
    case JOB_LIMIT:
        return "looking for the messages to show: wait, or Ctrl-C stops it";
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
    if (mail_folder_resolve(r->ref.who, &r->ref, r->folder, mapped, sizeof(mapped), state,
                            sizeof(state)) == MAIL_FIND_OK &&
        mail_folder_maildir(&r->ref, mapped, maildir, sizeof(maildir))) {
        mailbox_retarget(r->mb, maildir, state);
        snprintf(r->mapped, sizeof(r->mapped), "%s", mapped);
    }
}

// What the saved folder list says of the folder, now that a sync may have written it. A folder it
// has goes by the server's name from here on: one opened before the list had it went by the card's
// name as shown, which the server may not know.
static __attribute__((noinline)) void look_up(reader_t *r) {
    char name[IMAP_TOKEN_MAX + 1], shown[2 * TITLE_MAX];
    if (r->folder[0] && !r->mapped[0]) {
        r->standing = MAIL_FOLDER_UNKNOWN;
        return;
    }
    r->standing = mail_folder_standing(r->ref.who, &r->ref, r->mapped, name, sizeof(name));
    if (r->standing != MAIL_FOLDER_LISTED || !r->mapped[0] || !strcmp(name, r->folder))
        return;
    if (r->browsed) {
        mail_folder_display(name, strlen(name), shown, sizeof(shown));
        set_names(r, name, shown);
        list_set_title(fslist_list(r->view), r->title);
    } else {
        snprintf(r->folder, sizeof(r->folder), "%s", name);     // shown as it was typed
    }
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
    if (sync) {
        r->syncs = mail_sync_count();
        retarget(r);
        look_up(r);
        mailbox_drop_summaries(r->mb);
    }
    refresh(r);
    if (!was && mailbox_rows(r->mb))
        list_goto(l, mailbox_first_unread(r->mb));      // the first mail of a folder: the unread
    bool there = !cur || (uv == mailbox_uidvalidity(r->mb) && mailbox_find(r->mb, cur, &row));
    if (sync && mailbox_limit(r->mb)[0] && mailbox_status(r->mb) == MAILBOX_OK)
        start_limit(r, mailbox_limit(r->mb), true);     // the new mail that matches comes in
    return there;
}

// The mail the list holds now is known to the user: tell_new() counts from here.
static void mark_told(reader_t *r) {
    r->told_uid = mailbox_newest(r->mb);
    r->told_uv = mailbox_uidvalidity(r->mb);
    r->tell = false;
}

// What a sync in another shell, or cron's, brought, said once the bottom line is free (a job's
// result or a refusal there is read first): in a list longer than the screen new mail is above
// the rows shown. Counted from the last mail told of, not from the list before the reload, as a
// change or a read may have read the state again in between. If the reader's own `$` ran before
// it could be said, its mail is in the number too, though its report named it.
static void tell_new(reader_t *r) {
    list_t *l = fslist_list(r->view);
    uint32_t newest = r->told_uv == mailbox_uidvalidity(r->mb) ? r->told_uid : 0;
    size_t n = mailbox_newer(r->mb, newest);            // a limit may hide some: they came all the same
    if (n) {
        char msg[32];
        snprintf(msg, sizeof(msg), "%u new message%s", (unsigned)n, n == 1 ? "" : "s");
        list_message(l, msg);
    }
    mark_told(r);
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
    // The report tells of this sync's mail; another shell's is still owed. Nor if this one was
    // refused, as the other may be running still, part of its mail on the card already.
    if (!r->stale && !r->tell && r->syncs_before != mail_sync_count())
        mark_told(r);
    const char *gone = here ? "" : "the message you were on is gone; ";
    // Without PSRAM the tags' 8 KB, and the limit's, are the sync's to have.
    bool short_of = failed && !bulk_is_psram() && strstr(said, "not enough free memory");
    if (short_of && mailbox_limit(r->mb)[0])
        gone = mailbox_tags(r->mb, NULL) ? "drop the limit (l) and the tags (T) and try again: "
                                         : "drop the limit (l) and try again: ";
    else if (short_of && mailbox_tags(r->mb, NULL))
        gone = first_untagged(r) == mailbox_rows(r->mb) ? "untag all (T) and try again: "
                                                         : "untag all (T, T) and try again: ";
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
    if (r->browsed && r->standing == MAIL_FOLDER_UNREAD)
        look_up(r);
    if (r->browsed && r->standing != MAIL_FOLDER_LISTED) {
        list_message(fslist_list(r->view),
                     r->standing == MAIL_FOLDER_UNREAD ? MAIL_LIST_UNREAD : NOT_LISTED);
        return;
    }
    if (r->syncs != mail_sync_count())      // another shell's, not read yet ($ from a message)
        r->tell = true;
    r->syncs_before = mail_sync_count();
    const char *refused = shell_capture_call(r->sh, sync_job, r, SYNC_CAPTURE);
    if (refused) {
        list_message(fslist_list(r->view), refused);
        return;
    }
    r->job = JOB_SYNC;                          // the step shows the progress: not now, when the
}                                                       // entry was refused and another shell syncs

// `s` with no folder list on the card to pick from: the folder to move message ask_uid to, asked in
// the bottom row, the last answer to start from. The move then logs in to check it.
static void ask_move(reader_t *r) {
    list_t *l = fslist_list(r->view);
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
    if (unavailable(r, row)) {                  // deleted or moved meanwhile
        list_message(l, unavailable(r, row));
        return;
    }
    if (no_change_now(r)) {
        list_message(l, no_change(r));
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
// line is what says it was done, even if the logout before it failed. A row marked moved proves
// nothing: another shell may have moved the message. Except after Ctrl-C, which throws the text
// away. The change is the job's last step, so a job stopped before it has moved nothing; should the
// stop come after it, the row was on the card when the job took the lock (start_move read the
// list), and nothing else changes the folder under the lock, so a mark made since is the move.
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
        moved = mailbox_find(r->mb, r->ask_uid, &row) && mailbox_moved(r->mb, row);
    if (moved && mailbox_find(r->mb, r->ask_uid, &row))
        list_goto(fslist_list(r->view), row + 1);       // on to the next, as `d` does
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
    else if (was == JOB_MOVE)
        move_done(h, r, "stopped", 7, true, true);
    else
        writing_stopped(h, r, was);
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

// `h`: the keys, a page of fixed lines over the list or a message. Whatever leaves it goes back.
static const char *const key_lines[] = {
    "In the list of messages",
    "  Enter, Right   read the message",
    "  d, u           delete it; undelete it",
    "  N, F           mark it unread or read; flag or unflag it",
    "  s              move it to another folder (u takes it back)",
    "  r, g, m        reply; reply to everyone; write a new message",
    "  $              sync this folder with the server (Ctrl-C stops it)",
    "  c              the other folders",
    "  t, T           tag the message; tag them all, or none",
    "  ; and d u N F s  the same to every tagged message",
    "  l              show only some: text, ~f sender, ~s subject,",
    "                 ~N new ~F flagged ~A answered ~D deleted ~T tagged",
    "  Tab            the next unread message",
    "  /, n           search the rows; search again",
    "  j, k, Space, b, Home, End, <number> Enter   move about",
    "  q              leave",
    "",
    "In a message",
    "  Space, b, j, k, /   page, scroll, find",
    "  J, K           the next and the previous message",
    "  d N F s r g m $ c t l  as in the list",
    "  Left, q        back to the list",
    "",
    "In the folders",
    "  Enter, Right   open the folder",
    "  $              open it and sync it",
    "  Left, q        back",
};

static size_t keys_count(void *ctx) {
    (void)ctx;
    return sizeof(key_lines) / sizeof(key_lines[0]);
}

static void keys_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx;
    (void)cols;
    snprintf(out, cap, "%s", key_lines[i]);
}

static void keys_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    (void)v;
    (void)arg;
    (void)i;
    fshost_close(h, 0);
}

static void keys_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    (void)key;
    (void)tagged;
    keys_open(h, v, arg, i);
}

static const fslist_client_t keys_client = {.open = keys_open, .key = keys_key};
static const int keys_codes[] = {KEY_LEFT, CTRL_C, 0};

static void show_keys(fshost_t *h) {
    list_source_t src = {.count = keys_count, .row = keys_row};
    fslist_t *v = fslist_new(&keys_client, NULL, "mail keys (q goes back)", src, "h?");
    if (!v) {
        fshost_message(h, "out of memory");
        return;
    }
    list_bind(fslist_list(v), keys_codes);
    if (!fslist_show(v, h))                     // a full stack: the host has said so
        fslist_discard(v);
}

// Left, and the keys the list acts on: the pager's client closes the view with the key as the
// result (design §5), and it says the reader's keys for `h`. `u` is the pager's own (a message
// that is open is not deleted).
static bool pager_key(fshost_t *h, void *arg, int key) {
    (void)arg;
    switch (key) {
    case 'd':
    case 'N':
    case 'F':
    case 's':
    case 'r':
    case 'g':
    case 'm':
    case '$':
    case 'c':
    case 't':
    case 'l':
    case 'J':
    case 'K':
        fshost_close(h, key);
        return true;
    case KEY_LEFT:
        fshost_close(h, 0);             // back
        return true;
    case 'h':
    case '?':                           // the pager's help says `d` pages: here it deletes
        show_keys(h);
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
        drop_question(r);
        list_message(l, why ? why : "it stopped");
        return;
    case SHELL_CAPTURE_DONE:
        break;
    }
    job_t was = r->job;
    r->job = JOB_NONE;
    if (was == JOB_REPLY || was == JOB_BUILD || was == JOB_SEND) {
        writing_done(h, r, was, text ? text : "", text ? len : 0, failed);
        heap_release(HEAP_EDIT, text);
        return;
    }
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
    if (r->standing == MAIL_FOLDER_UNREAD)
        look_up(r);                             // the seen mark depends on it
    bool header_only = mailbox_header_only(r->mb, row);
    r->note[0] = '\0';
    if (!(mailbox_flags(r->mb, row) & IMAP_FLAG_SEEN) && !header_only &&
        r->standing != MAIL_FOLDER_GONE && r->standing != MAIL_FOLDER_UNREAD) {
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

// --- writing: r g m and the send ----------------------------------------------------------------

static const char *draft_name(const reader_t *r) {
    const char *slash = strrchr(r->draft, '/');
    return slash ? slash + 1 : r->draft;
}

// The command's own lines that start with `lead`, without it, one after another in `out` ("; "
// between), leaving out those that hold `skip` (the progress lines). What a job said, for the
// message line.
static void joined_lines(const char *text, size_t len, const char *lead, const char *skip,
                         char *out, size_t cap) {
    size_t lead_n = strlen(lead), n = 0;
    out[0] = '\0';
    while (len && n + 1 < cap) {
        size_t eol = 0;
        while (eol < len && text[eol] != '\n')
            eol++;
        size_t end = eol;
        while (end && (text[end - 1] == '\r' || text[end - 1] == ' '))
            end--;
        if (end > lead_n && !memcmp(text, lead, lead_n)) {
            bool skipped = false;
            for (size_t i = lead_n; skip && i + strlen(skip) <= end && !skipped; i++)
                skipped = !memcmp(text + i, skip, strlen(skip));
            if (!skipped)
                n += (size_t)snprintf(out + n, cap - n, "%s%.*s", n ? "; " : "",
                                      (int)(end - lead_n), text + lead_n);
        }
        text += eol < len ? eol + 1 : eol;
        len -= eol < len ? eol + 1 : eol;
    }
    if (n >= cap)
        out[cap - 1] = '\0';
}

// Words for a draft left on the card.
static void say_kept(reader_t *r, const char *lead) {
    char msg[PROMPT_MSG_MAX];
    snprintf(msg, sizeof(msg), "%.36sdraft %.32s kept, not sent (mail drafts %.20s)", lead,
             draft_name(r), r->account);
    list_message(fslist_list(r->view), msg);
}

// A send or a capture that was refused (the lock, the memory, the clock, a header): why, and how to
// send the draft kept.
static void refused_kept(reader_t *r, const char *why) {
    char msg[PROMPT_MSG_MAX];
    size_t n = strnlen(why, 60);
    // An admission's words, longer than that: up to what it needs, which leaves an 80-column row
    // the room for the draft's name.
    static const char needed[] = " KB needed";
    const char *figure = strstr(why, needed), *close = "";
    if (why[n] && figure && (size_t)(figure - why) + sizeof(needed) - 1 <= n) {
        n = (size_t)(figure - why) + sizeof(needed) - 1;
        close = ")";
    }
    snprintf(msg, sizeof(msg), "%.*s%s; kept: mail send %.20s %.24s", (int)n, why, close,
             r->account, draft_name(r));
    list_message(fslist_list(r->view), msg);
}

// The send question left by the build, given up: its built message goes, the draft stays. Whatever
// ends the reader's hold on it (an answer, Ctrl-C, the session ending, the card pulled) comes here.
static void drop_question(reader_t *r) {
    if (r->ask_seq)
        mail_send_drop(r->ask_seq);
    r->ask_seq = 0;
    r->asked = false;
}

// The editor on the draft, over the list. Its refusal (too big, no memory, no card) is said on
// the message line; the draft is there all the same.
static void open_editor(fshost_t *h, reader_t *r) {
    char why[360];
    if (edit_file_show(h, r->draft, why, sizeof(why))) {
        r->editing = true;
        if (r->note[0])
            fshost_message(h, r->note);
    } else {
        char msg[PROMPT_MSG_MAX];
        snprintf(msg, sizeof(msg), "draft %.32s kept: %.80s", draft_name(r), why);
        list_message(fslist_list(r->view), msg);
    }
    r->note[0] = '\0';
}

static void reply_made(shell_t *sh, const char *draft_path, void *arg) {
    (void)sh;
    snprintf(((reader_t *)arg)->draft, OUTBOX_PATH_MAX, "%s", draft_path);
}

static void reply_job(shell_t *sh, void *arg) {
    reader_t *r = arg;
    r->draft[0] = '\0';
    mail_reply_make(sh, r->account, r->folder[0] ? r->folder : NULL, r->reply_uid, r->reply_all,
                    reply_made, r);
}

// `r` or `g` on message `uid`: the draft made as `mail reply` makes it (the lock for the render
// only), then the editor.
static void start_reply(fshost_t *h, reader_t *r, uint32_t uid, bool all) {
    list_t *l = fslist_list(r->view);
    if (!card_ready(h, r))
        return;
    // The list is as old as its last read: the folder may have been reset, or the message taken,
    // by another shell. The answer is made by UID, so a UID that is another message now is refused.
    size_t row;
    uint32_t uv = mailbox_uidvalidity(r->mb);
    refresh(r);
    if (uv != mailbox_uidvalidity(r->mb) || !mailbox_find(r->mb, uid, &row)) {
        list_message(l, refusal(uv != mailbox_uidvalidity(r->mb) ? WHY_RESET : WHY_GONE));
        return;
    }
    r->reply_uid = uid;
    r->reply_all = all;
    const char *refused = shell_capture_call(r->sh, reply_job, r, REPLY_CAPTURE);
    if (refused) {
        list_message(l, refused);
        return;
    }
    r->job = JOB_REPLY;
    show_status(r, l);
}

// `m`: a new draft, made at once (nothing to wait for), then the editor.
static void start_compose(fshost_t *h, reader_t *r) {
    list_t *l = fslist_list(r->view);
    if (!card_ready(h, r))
        return;
    const char *why = mail_compose_make(r->sh, r->account, NULL, r->draft);
    if (why) {
        char msg[PROMPT_MSG_MAX];
        r->draft[0] = '\0';
        snprintf(msg, sizeof(msg), "can't make a draft: %s", why);
        list_message(l, msg);
        return;
    }
    snprintf(r->note, sizeof(r->note), "new draft %.32s: Ctrl-S saves, Ctrl-Q leaves and asks",
             draft_name(r));
    open_editor(h, r);
}

// The send question's pieces, copied while the envelope is valid: the first To (else the first
// address, if only Cc or Bcc ones are there), how many others, and the subject.
static void send_ready(shell_t *sh, const mail_send_ready_t *s, void *arg) {
    (void)sh;
    reader_t *r = arg;
    const outbox_env_t *e = s->env;
    unsigned first = 0;
    for (unsigned i = 0; i < e->nrcpt; i++) {
        if (e->kind[i] == DRAFT_TO) {
            first = i;
            break;
        }
    }
    snprintf(r->ask_to, sizeof(r->ask_to), "%s", e->nrcpt ? e->rcpt[first] : "nobody");
    snprintf(r->ask_subject, sizeof(r->ask_subject), "%s", e->subject);
    r->ask_more = e->nrcpt > 1 ? e->nrcpt - 1 : 0;
    r->ask_seq = s->seq;
    r->asked = false;
}

// --- the send question, fitted to the terminal ---------------------------------------------------

// The width a character takes as the row draws it (a code the terminal could act on shows as '?')
// and its length in bytes, for the one at s[at].
static size_t char_at(const char *s, size_t len, size_t at, size_t *cols) {
    size_t n = utf8_seq_len(s[at]);
    uint32_t cp = (unsigned char)s[at];
    if (n > 1 && at + n <= len) {
        cp &= 0xffu >> (n + 1);
        for (size_t i = 1; i < n; i++) {
            if (!utf8_continuation(s[at + i])) {
                n = 1;                          // a stray lead byte: one column, '?'
                break;
            }
            cp = (cp << 6) | ((unsigned char)s[at + i] & 0x3f);
        }
    } else {
        n = 1;
    }
    int w = n == 1 || termtext_hidden(cp) ? 1 : charwidth(cp);   // hidden: drawn as one '?'
    *cols = w < 0 ? 1 : (size_t)w;
    return n;
}

static size_t text_cols(const char *s, size_t len) {
    size_t total = 0, at = 0, w;
    while (at < len) {
        at += char_at(s, len, at, &w);
        total += w;
    }
    return total;
}

// The bytes of the longest start of `s` that takes at most `max` columns.
static size_t start_bytes(const char *s, size_t len, size_t max) {
    size_t at = 0, used = 0, w;
    while (at < len) {
        size_t n = char_at(s, len, at, &w);
        if (used + w > max)
            break;
        used += w;
        at += n;
    }
    return at;
}

// The byte where the end of `s` that takes at most `max` columns begins.
static size_t end_from(const char *s, size_t len, size_t max) {
    size_t at = 0, left = text_cols(s, len), w;
    while (at < len && left > max) {
        at += char_at(s, len, at, &w);
        left -= w;
    }
    return at;
}

// The address as it is shown in `room` columns: whole when it fits, else its start cut off before
// the "@domain" (the part that says where it goes stays), else the end of it behind an ellipsis.
static void fit_address(const char *a, size_t room, char *out, size_t cap) {
    size_t len = strlen(a);
    if (text_cols(a, len) <= room) {
        snprintf(out, cap, "%s", a);
        return;
    }
    const char *at = strrchr(a, '@');
    size_t dom = at ? text_cols(at, strlen(at)) : room;
    if (at && dom + 2 <= room) {                // one character of the name at least, then "…"
        size_t keep = start_bytes(a, (size_t)(at - a), room - dom - 1);
        snprintf(out, cap, "%.*s…%s", (int)keep, a, at);
    } else {
        snprintf(out, cap, "…%s", a + end_from(a, len, room - 1));
    }
}

// The question for `cols` columns. The three answers always fit whole, the address next (never cut
// so that its domain is lost without a mark), the subject takes what is left and goes first.
static void fit_question(reader_t *r, size_t cols) {
    static const char tail[] = "(y)es, (e)dit, (l)ater";
    char more[16] = "", to[DRAFT_ADDR_MAX + 8], sub[DRAFT_SUBJECT_MAX + 8];
    char *out = r->ask_text;
    size_t cap = sizeof(r->ask_text), tail_cols = sizeof(tail) - 1;
    if (r->ask_more)
        snprintf(more, sizeof(more), " +%u", r->ask_more);
    size_t fixed = strlen("Send to ") + strlen(more) + strlen("? ") + tail_cols;
    if (cols < fixed + 8) {                     // no room for an address worth showing
        if (cols < strlen("Send? ") + tail_cols)
            snprintf(out, cap, "Send? y/e/l");
        else
            snprintf(out, cap, "Send? %s", tail);
        return;
    }
    fit_address(r->ask_to, cols - fixed, to, sizeof(to));
    // The prompt takes 127 bytes (PROMPT_MSG_MAX) and the answers must be in them: an address of
    // multi-byte characters is cut to 60 bytes, the subject to what the bytes leave.
    size_t to_bytes = strlen(to);
    if (to_bytes > 60) {
        size_t from = utf8_tail(to, to_bytes, 56);
        memmove(to + 3, to + from, to_bytes - from + 1);
        memcpy(to, "…", 3);
    }
    size_t room = cols - fixed - text_cols(to, strlen(to));
    size_t overhead = strlen("\"\" ");            // the quotes and a space
    const char *subject = r->ask_subject[0] ? r->ask_subject : "(no subject)";
    size_t sub_len = strlen(subject);
    size_t bytes = cap - 1 - (strlen("Send to ") + strlen(to) + strlen(more) + strlen("? ") +
                              sizeof(tail) - 1 + overhead + strlen("…"));
    sub[0] = '\0';
    if (room >= overhead + 4 && bytes >= 8) {
        room -= overhead;
        if (text_cols(subject, sub_len) <= room && sub_len <= bytes) {
            snprintf(sub, sizeof(sub), "\"%s\" ", subject);
        } else {
            size_t keep = start_bytes(subject, sub_len, room - 1);
            if (keep > sub_len)                  // it can't be: said for the analyser's sake
                keep = sub_len;
            keep = utf8_cut(subject, keep, bytes);
            snprintf(sub, sizeof(sub), "\"%.*s…\" ", (int)keep, subject);
        }
    }
    char whole[sizeof(sub) + sizeof(to) + 64];
    snprintf(whole, sizeof(whole), "Send %sto %s%s? %s", sub, to, more, tail);
    utf8_copy(out, cap, whole);
}

static void build_job(shell_t *sh, void *arg) {
    reader_t *r = arg;
    const char *name = draft_name(r);
    mail_send_make(sh, r->account, name, send_ready, r);
}

// The draft was saved: the message built under the capture, then the question (client_step).
static void start_send(fshost_t *h, reader_t *r) {
    list_t *l = fslist_list(r->view);
    if (!card_ready(h, r))
        return;
    const char *refused = shell_capture_call(r->sh, build_job, r, BUILD_CAPTURE);
    if (refused) {
        refused_kept(r, refused);
        return;
    }
    r->job = JOB_BUILD;
    show_status(r, l);
}

// The send question's keys: static, the prompt keeps the pointer. `q` is a hidden "later".
static const char send_keys[] = "yelq";

// The send question in the bottom row, once the list's row is free for it (a search the user is
// typing waits its turn) and no other job of the reader's runs: the editor opened by a key of
// the question must not land over a running capture.
static void ask_send(reader_t *r) {
    list_t *l = fslist_list(r->view);
    if (!r->ask_seq || r->job)
        return;
    if (!r->asked) {
        fit_question(r, (size_t)l->scr.cols);
        r->asked = list_choose(l, ASK_SEND, r->ask_text, send_keys);
        r->ask_cols = l->scr.cols;
    } else if (list_asking(l) && l->scr.cols != r->ask_cols) {
        fit_question(r, (size_t)l->scr.cols);
        r->ask_cols = l->scr.cols;
        prompt_choose(&l->prompt, r->ask_text, send_keys);
        list_redraw(l);
    }
}

static void send_job(shell_t *sh, void *arg) {
    mail_send_answer(sh, (uint32_t)(uintptr_t)arg);
}

// The answer to the send question. "later" and a cancel give it up and keep the draft; `q` does
// the same and leaves the reader; "edit" gives it up and reopens the editor; "yes" is the send.
static void answered_send(fshost_t *h, reader_t *r, const list_answer_t *a) {
    uint32_t seq = r->ask_seq;
    r->asked = false;
    if (!seq)
        return;
    if (a->cancelled || a->choice == 'l' || a->choice == 'q') {
        drop_question(r);
        if (a->choice == 'q') {
            r->left_draft = true;
            fshost_close(h, 0);
        } else {
            say_kept(r, "");
        }
    } else if (a->choice == 'e') {
        drop_question(r);
        r->note[0] = '\0';
        open_editor(h, r);
    } else if (a->choice != 'y') {              // nothing but a plain yes sends
        drop_question(r);
        say_kept(r, "");
    } else if (card_of(r) == CARD_UNMOUNTED) {
        drop_question(r);                       // its built message can't be removed with the card out
        say_kept(r, "the card isn't mounted (sd mount); ");
    } else if (!card_ready(h, r)) {
        drop_question(r);                       // said: the reader closes
    } else {
        r->ask_seq = 0;                         // the send's now
        const char *refused = shell_capture_call(r->sh, send_job, (void *)(uintptr_t)seq,
                                                 SEND_CAPTURE);
        if (refused) {
            mail_send_drop(seq);
            refused_kept(r, refused);
        } else {
            r->job = JOB_SEND;
            show_status(r, fslist_list(r->view));
        }
    }
}

// The editor closed over the list: saved, the message is built for the question; else the draft
// is left as it is.
static void edited(fshost_t *h, reader_t *r, int ended) {
    if (ended & FSEDIT_SAVED)
        start_send(h, r);
    else
        say_kept(r, (ended & FSEDIT_DISCARDED) ? "changes dropped; " : "");
}

// A draft's making, the build or the send ended: what to do next, or what it said.
static void writing_done(fshost_t *h, reader_t *r, job_t was, const char *text, size_t len,
                         bool failed) {
    char said[PROMPT_MSG_MAX];
    list_t *l = fslist_list(r->view);
    if (was == JOB_REPLY) {
        joined_lines(text, len, "mail reply: ", NULL, said, sizeof(said));
        if (r->draft[0] && !failed) {
            snprintf(r->note, sizeof(r->note), "%.*s", (int)sizeof(r->note) - 1,
                     said[0] ? said : "reply: Ctrl-S saves, Ctrl-Q leaves");
            open_editor(h, r);
        } else {
            list_message(l, said[0] ? said : "the reply failed");
        }
    } else if (was == JOB_BUILD) {
        joined_lines(text, len, "mail send: ", NULL, said, sizeof(said));
        if (!r->ask_seq)                        // refused: the draft stays as it is
            refused_kept(r, said[0] ? said : "the message couldn't be built");
    } else {
        reload_after(h, r, false);              // a sent reply's \Answered shows on its row
        joined_lines(text, len, "mail send: ", "connecting to", said, sizeof(said));
        list_message(l, said[0] ? said : failed ? "not sent" : "sent");
    }
}

// What became of a draft whose send was stopped, from the card (the capture's words are gone with
// the cancel): the draft removed is a message the server took (outbox_settle() removes it), the
// maybe-sent mark is one that may have gone, neither is one that didn't.
static void stopped_words(const reader_t *r, char *out, size_t cap) {
    fs_stat_t st;
    const fs_cred_t *who = r->ref.who;
    if (card_of(r) != CARD_SAME)
        snprintf(out, cap, "the card is out: check Sent and mail drafts %s", r->account);
    else if (fs_stat(who, r->draft, &st) == FS_NOENT)
        snprintf(out, cap, "the message was sent (check Sent for its copy)");
    else if (outbox_maybe_sent(who, r->draft))
        snprintf(out, cap, "it may have been sent, check Sent first; draft %.32s kept, marked",
                 draft_name(r));
    else
        snprintf(out, cap, "not sent; draft %.32s kept", draft_name(r));
}

// Ctrl-C while the draft is being made, the message built or sent: it is ended by its own cancel
// path (a reply gives its placeholder back, a send aborts before or after the dot).
static void writing_stopped(fshost_t *h, reader_t *r, job_t was) {
    char said[PROMPT_MSG_MAX], msg[PROMPT_MSG_MAX];
    list_t *l = fslist_list(r->view);
    if (was == JOB_REPLY) {
        list_message(l, "stopped; no draft made");
    } else if (was == JOB_BUILD) {
        drop_question(r);
        say_kept(r, "stopped; ");
    } else {
        reload_after(h, r, false);
        stopped_words(r, said, sizeof(said));
        snprintf(msg, sizeof(msg), "stopped: %.100s", said);
        list_message(l, msg);
    }
}

// --- the folder browser: c -----------------------------------------------------------------------

// The reader's names for a folder: `folder` for the commands ("": INBOX), `shown` for the user.
static void set_names(reader_t *r, const char *folder, const char *shown) {
    char both[MAIL_SPEC_MAX + 1 + 2 * TITLE_MAX];
    snprintf(r->folder, sizeof(r->folder), "%s", folder);
    cut_copy(r->shown, sizeof(r->shown), shown);
    snprintf(both, sizeof(both), "%s %s", r->account, r->shown);
    cut_copy(r->title, sizeof(r->title), both);
}

// The open list turned to another folder, in the same memory: its rows, its names, and the
// reader's own notes from the start. NULL, or why not, with nothing changed. `listed`: the server's
// list has it. On its own frame (noinline), with its paths.
static __attribute__((noinline)) const char *switch_to(reader_t *r, const char *folder,
                                                       const char *shown, const char *mapped,
                                                       bool listed) {
    char state[MAIL_SYNC_PATH_MAX], maildir[MAIL_SYNC_PATH_MAX], found[MAIL_FOLDER_MAX + 1];
    if (folder[0] && !mapped[0])
        return "that folder's name can't be kept on the card";
    if (strlen(folder) > IMAP_TOKEN_MAX ||
        !mail_folder_maildir(&r->ref, mapped, maildir, sizeof(maildir)) ||
        !mail_path_folder(&r->ref, mapped, NULL, 0, state, sizeof(state)))
        return "the folder's name is too long";
    // A folder the list hasn't goes by its name as shown, which must find it and no other: every
    // command the reader runs looks it up again. (The state file is then the same one.)
    if (!listed) {
        mail_find_t f = mail_folder_resolve(r->ref.who, &r->ref, folder, found, sizeof(found),
                                            state, sizeof(state));
        if (f == MAIL_FIND_LIST_UNREAD)
            return MAIL_LIST_UNREAD;
        if (f != MAIL_FIND_OK || strcmp(found, mapped) != 0)
            return "its name can't be told from another folder's";
    }
    if (mailbox_retarget(r->mb, maildir, state) == MAILBOX_BAD_PATH)
        return "the folder's name is too long";
    list_t *l = fslist_list(r->view);
    snprintf(r->mapped, sizeof(r->mapped), "%s", mapped);
    set_names(r, folder, shown);
    list_set_title(l, r->title);
    r->browsed = true;
    look_up(r);
    r->syncs = mail_sync_count();
    r->stale = r->window_failed = false;
    r->read_uid = r->ask_uid = r->ask_uv = r->reply_uid = r->limit_from = 0;
    mark_told(r);
    set_empty(r);
    r->empty_at = shell_now_us() + EMPTY_RETRY_US;
    list_changed(l, LIST_KEEP);
    list_goto(l, mailbox_first_unread(r->mb));
    return NULL;
}

static size_t browser_count(void *ctx) {
    return browse_rows(((reader_t *)ctx)->browse);
}

static void browser_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    browse_text(((reader_t *)ctx)->browse, i, out, cap, cols);
}

static unsigned browser_attr(void *ctx, size_t i) {
    return browse_unread(((reader_t *)ctx)->browse, i) ? LIST_BOLD : 0;
}

// The browser's folder i, opened in the list below; `sync`: and synced.
static void browser_pick(fshost_t *h, fslist_t *v, reader_t *r, size_t i, bool sync) {
    list_t *l = fslist_list(v);
    char folder[IMAP_TOKEN_MAX + 1], shown[2 * TITLE_MAX], mapped[MAIL_FOLDER_MAX + 1];
    if (card_of(r) == CARD_UNMOUNTED) {
        list_message(l, "the card isn't mounted (sd mount)");
        return;
    }
    if (card_of(r) == CARD_OTHER) {
        fshost_close(h, 0);                     // the reader under it says so and closes
        return;
    }
    if (sync && !browse_listed(r->browse, i)) {
        list_message(l, NOT_LISTED);
        return;
    }
    browse_folder(r->browse, i, folder, sizeof(folder), mapped, sizeof(mapped));
    browse_shown(r->browse, i, shown, sizeof(shown));
    // The folder already open keeps its place, unless it was opened by a name no sync knows.
    if (strcmp(mapped, r->mapped) != 0 || strcmp(folder, r->folder) != 0 ||
        (folder[0] && !mapped[0]) ||
        (browse_listed(r->browse, i) && r->standing != MAIL_FOLDER_LISTED)) {
        const char *why = switch_to(r, folder, shown, mapped, browse_listed(r->browse, i));
        if (why) {
            list_message(l, why);
            return;
        }
    }
    fshost_close(h, sync ? '$' : 0);
}

// Message ask_uid moved to the server's folder `name`, which the next sync checks: no login.
static __attribute__((noinline)) void move_one(reader_t *r, const char *name) {
    char shown[2 * TITLE_MAX];
    list_t *l = fslist_list(r->view);
    mail_change_t c = change_of(r);
    c.uidvalidity = r->ask_uv;          // as when `s` was pressed: a reset since refuses
    unsigned target;
    size_t row;
    if (!mail_lock_take()) {
        list_message(l, "busy: a mail command is running in another shell");
        return;
    }
    const char *why = no_change_now(r);
    if (!why)
        why = target_index(r, name, &target);
    if (!why)
        why = mail_change_move(&c, r->ask_uid, target);
    mail_lock_release();
    refresh(r);
    if (why) {
        list_message(l, refusal(why));
        return;
    }
    if (mailbox_find(r->mb, r->ask_uid, &row))
        list_goto(l, row + 1);          // on to the next, as `d` does; the last stays
    char msg[PROMPT_MSG_MAX];
    mail_folder_display(name, strlen(name), shown, sizeof(shown));
    snprintf(msg, sizeof(msg), "moved to %.60s; the server follows at the next sync", shown);
    list_message(l, msg);
}

// The browser's folder i, chosen for the move the browser was opened for.
static __attribute__((noinline)) void browser_target(fshost_t *h, fslist_t *v, reader_t *r,
                                                     size_t i) {
    list_t *l = fslist_list(v);
    char name[IMAP_TOKEN_MAX + 1], mapped[MAIL_FOLDER_MAX + 1];
    if (card_of(r) == CARD_UNMOUNTED) {
        list_message(l, "the card isn't mounted (sd mount)");
        return;
    }
    if (card_of(r) == CARD_OTHER) {
        fshost_close(h, 0);                     // the reader under it says so and closes
        return;
    }
    browse_folder(r->browse, i, name, sizeof(name), mapped, sizeof(mapped));
    // The open folder is told by its card name, which its state file has; "" is INBOX's, or that of
    // a name the card can't keep, which has no state file and so is never the open one.
    if (name[0] ? mapped[0] && !strcmp(mapped, r->mapped) : !r->mapped[0]) {
        list_message(l, "that's the folder the message is in");
        return;
    }
    if (!browse_server_name(r->browse, i, name, sizeof(name))) {
        list_message(l, NOT_LISTED);
        return;
    }
    snprintf(r->pick_last, sizeof(r->pick_last), "%s", mapped);
    snprintf(r->pick_name, sizeof(r->pick_name), "%s", name);
    r->pick_tagged = r->pick == PICK_TAGGED;
    fshost_close(h, 's');                       // then moved_to(), with the browser's memory free
}

// The browser closed with a folder chosen: the move.
static void moved_to(fshost_t *h, reader_t *r) {
    if (card_ready(h, r) && r->pick_tagged)
        start_many(r, 's', false, r->pick_name);
    else if (card_of(r) == CARD_SAME)
        move_one(r, r->pick_name);
    r->pick_name[0] = '\0';
}

static void browser_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    reader_t *r = arg;
    if (r->pick)
        browser_target(h, v, r, i);
    else
        browser_pick(h, v, r, i, false);
}

static void browser_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    list_t *l = fslist_list(v);
    reader_t *r = arg;
    if (key == KEY_LEFT || key == CTRL_C)
        fshost_close(h, 0);
    else if (r->pick && (key == 'h' || key == '?' || key == '$'))
        list_message(l, "Enter moves to the folder, / finds one, q goes back without moving");
    else if (key == 'h' || key == '?')
        list_message(l, "Enter opens the folder, $ opens and syncs it, / finds, q back");
    else if (!tagged && i != LIST_NO_ROW && r->pick)
        browser_target(h, v, r, i);             // Right, as Enter
    else if (!tagged && i != LIST_NO_ROW)
        browser_pick(h, v, r, i, key == '$');
}

// A folder counted a step, so the names show at once and their numbers follow.
static uint64_t browser_step(fshost_t *h, fslist_t *v, void *arg) {
    reader_t *r = arg;
    list_t *l = fslist_list(v);
    card_state_t card = card_of(r);
    if (card == CARD_OTHER) {
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    list_set_status(l, card == CARD_UNMOUNTED ? "the card isn't mounted" : "unread, total here");
    if (card != CARD_SAME || !browse_count(r->browse))
        return FSHOST_NONE;
    list_redraw(l);
    return FSHOST_NOW;
}

static void browser_closed(void *arg, bool cancelled) {
    reader_t *r = arg;
    (void)cancelled;
    browse_close(r->browse);
    r->browse = NULL;
    r->pick = PICK_NONE;
}

static const fslist_client_t browser_client = {
    .open = browser_open,
    .key = browser_key,
    .step = browser_step,
    .closed = browser_closed,
};

static const int browser_codes[] = {KEY_RIGHT, KEY_LEFT, CTRL_C, 0};

static __attribute__((noinline)) bool no_list_file(const reader_t *r) {
    char path[MAIL_SYNC_PATH_MAX];
    fs_stat_t st;
    if (!mail_path(MAIL_P_STATE, &r->ref, MAIL_FLIST_NAME, path, sizeof(path)))
        return false;
    fs_err_t err = fs_stat(r->ref.who, path, &st);
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// No sync has saved a list to pick from yet: one message goes where the user types.
static void no_list(reader_t *r, int pick) {
    if (pick == PICK_ONE)
        ask_move(r);
    else
        list_message(fslist_list(r->view), "no folder list on the card yet: sync INBOX first");
}

// `pick`: to look at the folders (PICK_NONE), or to choose where messages move to.
static void open_browser(fshost_t *h, reader_t *r, int pick) {
    list_t *l = fslist_list(r->view);
    char why[160];
    if (!card_ready(h, r))
        return;
    if (pick && no_list_file(r)) {              // told before the browser asks for its memory
        no_list(r, pick);
        return;
    }
    if (mail_admission(browse_open_need() + BROWSER_SRAM, 0, "to list the folders", why,
                       sizeof(why))) {
        list_message(l, why);
        return;
    }
    const char *no = "out of memory";
    r->browse = browse_open(&r->ref, &no);
    if (pick && r->browse && !browse_have_list(r->browse)) {    // no sync has saved one yet
        browser_closed(r, false);
        no_list(r, pick);
        return;
    }
    list_source_t src = {.count = browser_count, .row = browser_row, .attr = browser_attr,
                         .ctx = r};
    char title[TITLE_MAX + 1];
    if (pick == PICK_TAGGED)
        snprintf(title, sizeof(title), "%.20s: move %u to", r->account,
                 (unsigned)tagged_here(r, NULL));
    else
        snprintf(title, sizeof(title), pick ? "%.24s: move to" : "%.30s folders", r->account);
    fslist_t *v = r->browse ? fslist_new(&browser_client, r, title, src, "$h?") : NULL;
    if (!v) {
        list_message(l, r->browse ? "out of memory" : no);
        browser_closed(r, false);
        return;
    }
    list_bind(fslist_list(v), browser_codes);
    list_goto(fslist_list(v), browse_find(r->browse, pick ? r->pick_last : r->mapped));
    if (browse_cut(r->browse))
        list_message(fslist_list(v), "more folders are on the card than this list holds");
    if (!fslist_show(v, h)) {                   // a full stack: the host has said so
        fslist_discard(v);
        browser_closed(r, false);
        return;
    }
    r->pick = pick;
}

// --- the list's client ---------------------------------------------------------------------------

static void client_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    reader_t *r = arg;
    if (r->job)
        list_message(fslist_list(v), wait_words(r));
    else if (r->ask_seq)
        list_message(fslist_list(v), WAIT_ASK);
    else
        read_message(h, r, i);
}

static void client_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    reader_t *r = arg;
    list_t *l = fslist_list(v);
    if (key == CTRL_C) {
        if (r->job == JOB_READ)
            stop_read(r);
        else if (r->job == JOB_MANY)
            many_end(r, true, NULL, 0);
        else if (r->job == JOB_LIMIT)
            limit_off(r, "stopped: all messages are shown");
        else if (r->job)
            stop_job(h, r);
    } else if (r->job) {
        list_message(l, wait_words(r));
    } else if (r->ask_seq) {                    // built, its question not yet in the bottom row
        list_message(l, WAIT_ASK);
    } else if (tagged) {
        act_many(h, r, key);
    } else if (key == KEY_LEFT) {
        fshost_close(h, 0);
    } else if (key == '\t') {
        next_unread(r, l);
    } else if (key == 'T') {
        tag_all(r);
    } else if (key == 'l') {
        ask_limit(r);
    } else if (key == 't') {
        if (i != LIST_NO_ROW) {
            toggle_tag(r, mailbox_uid(r->mb, i));
            list_goto(l, i + 1);
        }
    } else if (key == 'h' || key == '?') {
        show_keys(h);
    } else if (key == 'c') {
        open_browser(h, r, PICK_NONE);
    } else if (key == '$') {
        start_sync(h, r);
    } else if (key == 'm') {
        start_compose(h, r);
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
    if (a->id == ASK_SEND)
        answered_send(h, r, a);
    else if (a->id == ASK_TRASH && !a->cancelled && a->choice == 'y' && card_ready(h, r))
        apply(r, 'd', r->ask_uid, true);
    else if (a->id == ASK_TRASH_MANY && !a->cancelled && a->choice == 'y' && card_ready(h, r))
        start_many(r, 'd', true, NULL);
    else if (a->id == ASK_MOVE && !a->cancelled && a->text)
        start_move(h, r, a->text);
    else if (a->id == ASK_LIMIT && !a->cancelled && a->text)
        answered_limit(h, r, a->text);
    if (a->id == ASK_TRASH_MANY) {              // answered: the change has what it needs of them
        heap_release(HEAP_MAIL, r->ask_uids);
        r->ask_uids = NULL;
    }
}

// Once a pass: the card, the render's capture, the words in the status row.
static uint64_t client_step(fshost_t *h, fslist_t *v, void *arg) {
    reader_t *r = arg;
    list_t *l = fslist_list(v);
    if (card_of(r) == CARD_OTHER) {
        part(h, r, FILES_CARD_CHANGED);
        return FSHOST_NOW;
    }
    bool out = card_of(r) == CARD_UNMOUNTED;
    if (out != r->card_out) {
        r->card_out = out;
        list_redraw(l);                         // the card is back: what couldn't be read shows
    }
    int depth = fshost_depth(h);
    if (r->job == JOB_MANY)
        many_step(r);
    else if (r->job == JOB_LIMIT)
        limit_step(r);
    else if (r->job)
        pump(h, r);
    if (r->window_failed) {
        r->window_failed = false;
        list_message(l, "the folder's index can't be read from the card");
    }
    show_status(r, l);
    ask_send(r);
    if (r->job || (r->ask_seq && !r->asked))    // a job runs, or the question waits for its row
        return FSHOST_NOW;
    if (r->stale) {                             // a job ended with the card out
        if (card_of(r) != CARD_SAME)
            return shell_now_us() + EMPTY_RETRY_US;     // looked at again while it is out
        r->tell |= r->syncs != mail_sync_count();
        reload_after(h, r, true);
        if (r->job)
            return FSHOST_NOW;                  // a limit is looked for again
    }
    // Another shell's sync (or cron's) ended since the folder was read: read again, as after `$`.
    // Not under an open question: the one in Trash keeps only the message's UID, and apply() takes
    // the UIDVALIDITY of the list as it is, so after a folder's reset "yes" would delete another
    // message. Nor while a row's number is typed (it would mean another row) or a search runs
    // (the new rows would stop it). The host steps the list at least every FSHOST_IDLE_US, so it
    // is seen without a wake. Nor when a job just put the pager or the editor on top: words said
    // under it could be gone before the list shows again.
    bool at_rest = fshost_depth(h) == depth && !list_asking(l) && !list_typing(l) &&
                   !list_busy(l);
    if (r->syncs != mail_sync_count() && card_of(r) == CARD_SAME && at_rest) {
        r->tell = true;
        reload_after(h, r, true);       // the cursor's message gone is said over other words: the
                                        // next key would act on another one
        if (r->job)
            return FSHOST_NOW;          // likewise
    }
    if (r->tell && at_rest && !list_has_message(l))
        tell_new(r);
    if (mailbox_rows(r->mb) || card_of(r) != CARD_SAME ||
        (mailbox_limit(r->mb)[0] && mailbox_status(r->mb) == MAILBOX_OK))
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
    if (r->editing) {                           // the editor was on top: how it ended
        r->editing = false;
        edited(h, r, result);
    } else if (result == 's' && r->pick_name[0]) {      // the folder browser's
        moved_to(h, r);
    } else if (result == 'J' || result == 'K') {
        neighbour(h, r, result == 'J');
    } else if (result == 'm') {
        start_compose(h, r);
    } else if (result == '$') {
        start_sync(h, r);
    } else if (result == 'c') {
        open_browser(h, r, PICK_NONE);
    } else if (result == 'l') {
        ask_limit(r);
    } else if (result == 't') {
        size_t row;
        if (mailbox_find(r->mb, r->read_uid, &row)) {
            toggle_tag(r, r->read_uid);
            list_goto(fslist_list(v), row + 1);     // on to the next, as in the list
        }
    } else if (result)
        act(h, r, result, r->read_uid);
}

// Closing: end a render under way (the session ended, or q), and say why the reader is leaving.
static void client_stop(fshost_t *h, fslist_t *v, void *arg, bool cancel) {
    reader_t *r = arg;
    char said[PROMPT_MSG_MAX];
    bool wrote = false, many = r->job == JOB_MANY;
    (void)v;
    drop_question(r);
    if (many) {                                 // told, as a send is: it may have changed nothing
        many_end(r, true, said, sizeof(said));
    } else if (r->job == JOB_LIMIT) {
        r->job = JOB_NONE;
    } else if (r->job) {
        char *text;
        size_t len;
        bool failed;
        const char *why;
        job_t was = r->job;
        shell_capture_feed(r->sh, true, &text, &len, &failed, &why);
        r->job = JOB_NONE;
        // A send ended by leaving is not silent: what became of the message is told as the screen
        // is given back, or logged when the session is gone.
        if (was == JOB_SEND || was == JOB_BUILD) {
            if (was == JOB_SEND)
                stopped_words(r, said, sizeof(said));
            else
                snprintf(said, sizeof(said), "nothing sent; draft %.32s kept",
                         draft_name(r));
            wrote = true;
        }
    }
    if (!cancel && r->parting)
        fshost_say(h, true, "mail: %s", r->parting);
    else if (!cancel && many)
        fshost_say(h, false, "mail: %s", said);
    else if (!cancel && wrote)
        fshost_say(h, false, "mail: stopped: %s", said);
    else if (!cancel && r->left_draft)
        fshost_say(h, false, "mail: draft %.32s kept, not sent (mail drafts %s)", draft_name(r),
                   r->account);
    else if (cancel && wrote)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "mail: %s: the session ended during a send: %s",
                r->account, said);
    else if (cancel && many)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                "mail: %s: the session ended during a change of the tagged messages: %s",
                r->account, said);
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
    snprintf(what, sizeof(what), inbox ? "to open INBOX" : "to open the folder");
    if (mail_admission(mailbox_open_need(reader_keep()) + READER_SRAM, 0, what, why, cap))
        return NULL;
    mail_ref_t ref;
    const char *bad = mail_ref_resolve(sh, account, &ref);
    if (bad) {
        // Mail of another version of SOS, opened from the list of accounts (`back`): its words
        // are longer than the list's message line, which is cut at the screen's width. A short
        // line that says where they are (73 characters with the longest name). On the shell's
        // line they are whole.
        if (back && mail_old_refusal(bad))
            snprintf(why, cap, "%s: its mail isn't read: mail sync %s says why", account, account);
        else
            snprintf(why, cap, "%s: %s", account, bad);
        return NULL;
    }
    const fs_cred_t *who = ref.who;
    char mapped[MAIL_FOLDER_MAX + 1], state[MAIL_SYNC_PATH_MAX], maildir[MAIL_SYNC_PATH_MAX];
    if (!inbox && strlen(folder) > IMAP_TOKEN_MAX) {
        snprintf(why, cap, "the folder's name is too long");
        return NULL;
    }
    mail_find_t found = mail_folder_resolve(who, &ref, folder, mapped, sizeof(mapped), state,
                                            sizeof(state));
    if (found == MAIL_FIND_LIST_UNREAD) {
        snprintf(why, cap, "%s: %s", account, MAIL_LIST_UNREAD);
        return NULL;
    }
    if (found != MAIL_FIND_OK && !inbox) {
        // Never synced: the list is empty, and `$` makes the folder, at the path the sync gives it
        // once it knows the server's delimiter (reload_after()). Until then the path the saved
        // folder list gives it, or this name's own, which has no state: never another folder's.
        bool ok = (mapped[0] ||
                   !mail_folder_map(folder, strlen(folder), '/', mapped, sizeof(mapped))) &&
                  mapped[0] && mail_path_folder(&ref, mapped, NULL, 0, state, sizeof(state));
        if (!ok) {
            snprintf(why, cap, "%s: that folder's name can't be kept on the card", account);
            return NULL;
        }
    }
    if (!mail_folder_maildir(&ref, mapped, maildir, sizeof(maildir))) {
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
    r->ref = ref;
    set_names(r, inbox ? "" : folder, folder ? folder : "INBOX");
    snprintf(r->mapped, sizeof(r->mapped), "%s", mapped);
    look_up(r);
    r->syncs = mail_sync_count();
    mailbox_result_t m = mailbox_open(&r->mb, who, maildir, state, reader_keep());
    if (m == MAILBOX_NO_MEMORY || m == MAILBOX_BAD_PATH) {
        snprintf(why, cap, m == MAILBOX_BAD_PATH ? "the folder's name is too long"
                                                 : "out of memory");
        heap_release(HEAP_MAIL, r);
        return NULL;
    }
    mark_told(r);
    list_source_t src = {.count = src_count, .row = src_row, .attr = src_attr,
                         .window = src_window, .ctx = r};
    r->view = fslist_new(&reader_client, r, r->title, src, LIST_KEYS);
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

// The list holds this many accounts: a user's own, at most (the list is a screen, not `mail accounts`).
#define READER_ACCOUNTS_MAX 16

typedef struct {
    unsigned n;                         // accounts that can be used
    unsigned total;                     // ... and every file in the accounts directory
    files_card_t card;                  // files_card_last() when the list was made
    const char *parting;                // why the list is closing: the card changed
    char name[READER_ACCOUNTS_MAX][MAIL_NAME_MAX + 1];
    char from[READER_ACCOUNTS_MAX][48];
} accounts_t;

static void collect(const mail_ref_t *ref, const mail_account_t *a, const char *err, void *arg) {
    accounts_t *s = arg;
    s->total++;
    if (err || s->n >= READER_ACCOUNTS_MAX)
        return;
    snprintf(s->name[s->n], sizeof(s->name[0]), "%s", ref->name);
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
    fshost_t *h = reader_host();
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
    fshost_t *h = reader_host();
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
        // `ref` is filled when the resolve has nothing against the name, and when what it has
        // is mail_old_store()'s refusal: never looked at after any other.
        mail_ref_t ref;
        const char *bad = mail_ref_resolve(sh, account, &ref);
        if (mail_old_refusal(bad) && mail_store_exists(&ref))
            failed_with(sh, account, bad);              // another version's mail, in full
        else if (bad || !mail_store_exists(&ref))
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
    const char *err = mail_store_each((int)mail_caller_uid(sh), READER_ACCOUNTS_MAX + 1, collect, s);
    if (err) {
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
