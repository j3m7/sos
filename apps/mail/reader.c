// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See reader.h.

#include "reader.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "account.h"
#include "box.h"
#include "compose.h"
#include "drafts.h"
#include "edit/list.h"
#include "edit/pager.h"
#include "folders.h"
#include "render.h"
#include "send.h"
#include "proto/imap.h"
#include "proto/limit.h"
#include "proto/mime_text.h"
#include "time/timeconv.h"
#include "time/tzrule.h"
#include "view.h"

#define LEAVE     (-100)                // a view's answer: the screen can't be used any more

static box_t *box;
static list_t list;
static folders_t folders;
static folder_place_t here;             // the open folder
static char target[STORE_NAME_MAX + 1]; // the last move's
static tzrule_t zone;
static const char *home, *account;
static uint32_t ask_uid;                // the message a question is about
enum { ASK_DELETE = 1, ASK_DELETE_TAGGED, ASK_LIMIT, ASK_SEND, ASK_DISCARD };
static const char *trouble;             // the screen failed for this

// --- the rows ------------------------------------------------------------------------------------------

// Messages by UID, which a reload doesn't change; the newest first, as the box has them.
typedef struct { unsigned n; uint32_t uid[STORE_FILES]; } uids_t;
static uids_t tags, matches;            // matches: those the limit shows
static char limit[MAIL_LIMIT_MAX + 1];  // "": none
static uint32_t of_uidvalidity;         // what both are of
static uint16_t shown[STORE_FILES];     // the list's rows, as rows of the box
static unsigned rows;

static bool in(const uids_t *u, uint32_t uid) {
    unsigned lo = 0, hi = u->n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (u->uid[mid] == uid)
            return true;
        if (u->uid[mid] > uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return false;
}

static const box_row_t *row_at(size_t i) { return &box->row[shown[i]]; }

// The row of uid, or else of the next older message shown, or else the last one. 0 with none.
static unsigned row_near(uint32_t uid) {
    unsigned i = 0;
    while (i < rows && row_at(i)->uid > uid)
        i++;
    return i < rows ? i : rows ? rows - 1 : 0;
}

static size_t row_count(void *ctx) { return (void)ctx, rows; }

static unsigned row_attr(void *ctx, size_t i) {
    (void)ctx;
    const box_row_t *r = row_at(i);
    return (r->flags & IMAP_FLAG_SEEN ? 0 : LIST_BOLD) | (r->flags & IMAP_FLAG_DELETED || r->is & BOX_MOVED ? LIST_DIM : 0);
}

// The summaries of the rows on the screen: with a limit each may be in another block of the index, and all are drawn at every key.
#define DRAWN 100                       // a longer screen asks the index again
static mail_index_rec_t drawn[DRAWN];   // uid 0: none
static unsigned drawn_next;

static const mail_index_rec_t *summary_of(uint32_t uid) {
    bool header_only;
    for (unsigned i = 0; i < DRAWN; i++)
        if (drawn[i].uid == uid)
            return &drawn[i];
    mail_index_rec_t found, *r = &drawn[drawn_next];
    if (!index_get(&box->index, uid, &found, &header_only))
        return NULL;
    *r = found;
    drawn_next = (drawn_next + 1) % DRAWN;
    return r;
}

static void date_text(int64_t t, char *out, size_t cap) {
    static const char month[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    timeconv_cal_t c;
    timeconv_to_cal(t + tzrule_at(&zone, t).offset, &c);
    snprintf(out, cap, "%.3s %2d %02d:%02d", month + 3 * ((c.month - 1) % 12), c.day, c.hour, c.min);
}

static size_t cell(char *out, size_t cap, size_t n, const char *text, size_t width) {
    n = list_cell(out, cap, n, text, width);
    if (n + 1 < cap) {
        out[n++] = ' ';
        out[n] = '\0';
    }
    return n;
}

// The flags, the date from 64 columns up, the sender in 6 to 20 columns, and the subject in what is left (23 at least, if there
// are 35 columns).
static void row_text(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx;
    const box_row_t *r = row_at(i);
    const mail_index_rec_t *rec = summary_of(r->uid);
    char flags[5] = { r->flags & IMAP_FLAG_SEEN ? ' ' : 'N', r->flags & IMAP_FLAG_FLAGGED ? 'F' : ' ',
                      r->flags & IMAP_FLAG_ANSWERED ? 'A' : ' ', r->flags & IMAP_FLAG_DELETED ? 'D' : r->is & BOX_MOVED ? 'M' : ' ' };
    size_t n = cell(out, cap, 0, flags, 4), used = 5, sender = 20;
    if (in(&tags, r->uid))
        out[n - 1] = '*';
    if (cols >= 64) {
        char date[16] = "-";
        if (rec && rec->s.has_date)
            date_text(rec->s.date, date, sizeof date);
        n = cell(out, cap, n, date, 12);
        used += 13;
    } else {
        sender = cols < 35 ? 6 : cols > 49 ? 20 : cols - 29;
    }
    n = cell(out, cap, n, rec ? rec->s.from : "", sender);
    used += sender + 1;
    list_cell(out, cap, n, rec ? rec->s.subject : "(no summary: $ makes it)", cols > used ? cols - used : 0);
}

static char unread_for[96];             // why the folder couldn't be read, as the list says it
static void read_box(void) {
    box_load(box, &here.at);
    memset(drawn, 0, sizeof drawn);
    int e = errno;
    unread_for[0] = '\0';
    if (box->status == BOX_ERROR)
        snprintf(unread_for, sizeof unread_for, "the folder can't be read: %s", strerror(e));
    list_set_empty(&list, box->status == BOX_NOT_SYNCED ? "not synced yet: $ syncs"
                        : box->status == BOX_OTHER      ? "synced by another version of SOS, which this one leaves alone"
                        : box->status == BOX_ERROR      ? unread_for
                                                        : "no messages");
}

// Which messages the limit shows now, and `keep`. How many of the others only lack a summary to look at.
static unsigned run_limit(uint32_t keep) {
    unsigned unknown = 0;
    bool summaries = true;
    (void)mail_limit_check(limit, &summaries);          // or no word asks for them
    matches.n = 0;
    if (summaries)
        index_hold(&box->index);                        // and it stays, until something needs the memory
    for (unsigned i = 0; i < box->n; i++) {
        const box_row_t *r = &box->row[i];
        mail_index_rec_t rec;
        bool header_only;
        mail_limit_msg_t m = { .flags = r->flags, .deleted = r->flags & IMAP_FLAG_DELETED, .tagged = in(&tags, r->uid),
                               .s = summaries && index_get(&box->index, r->uid, &rec, &header_only) ? &rec.s : NULL };
        mail_limit_match_t is = mail_limit_match(limit, &m);
        if (is == MAIL_LIMIT_YES || r->uid == keep)
            matches.uid[matches.n++] = r->uid;
        else
            unknown += is == MAIL_LIMIT_NO_SUMMARY;
    }
    return unknown;
}

// The rows are others now: the cursor stays with its message, and tags of messages that are gone go.
static void rows_changed(uint32_t uid) {
    static uids_t left;
    if (box->status != BOX_ERROR && box->uidvalidity != of_uidvalidity) {
        of_uidvalidity = box->uidvalidity;
        tags.n = 0;
        if (limit[0])
            run_limit(0);
    }
    rows = 0;
    if (box->status == BOX_ERROR) {                     // not read: nothing is known to be gone
        if (!unread_for[0])
            list_set_empty(&list, "the folder can't be read: $ tries again");
        list_changed(&list, 0);
        return;
    }
    left.n = 0;
    for (unsigned i = 0; i < box->n; i++) {
        if (tags.n && in(&tags, box->row[i].uid))
            left.uid[left.n++] = box->row[i].uid;
        if (!limit[0] || in(&matches, box->row[i].uid))
            shown[rows++] = (uint16_t)i;
    }
    memcpy(tags.uid, left.uid, left.n * sizeof *left.uid);
    tags.n = left.n;
    if (box->n && !rows)
        list_set_empty(&list, "no message matches the limit");
    list_changed(&list, uid ? row_near(uid) : 0);
}

static uint32_t uid_here(void) {
    size_t i = list_cursor(&list);
    return i == LIST_NO_ROW ? 0 : row_at(i)->uid;
}

// --- a message ------------------------------------------------------------------------------------------

static render_t text;
static void *for_pager;                 // held back while the text grows, which may take all there is

static void free_text(void) {
    render_free(&text);
    free(for_pager);
    for_pager = NULL;
}

static int show_keys(void);

// Row i in the pager. The key that ended it and isn't the pager's own, 0 to go back to the list, or LEAVE.
static int show_message(unsigned i) {
    static pager_t pager;
    char path[STORE_PATH + 64], name[48];
    const char *note = NULL;
    uint32_t uid = box->row[i].uid;
    mail_index_rec_t rec;
    bool header_only = false;
    (void)index_get(&box->index, uid, &rec, &header_only);          // not there: false, as it was
    if (!(box->row[i].flags & IMAP_FLAG_SEEN) && !header_only)
        note = box_flag(box, uid, IMAP_FLAG_SEEN, 0);
    i = box_find(box, uid);                             // read again if it wasn't where it was
    rows_changed(uid);
    if (i == box->n) {
        list_message(&list, "that message is gone");
        return 0;
    }
    int fd = box_path(box, i, path, sizeof path) ? open(path, O_RDONLY) : -1;
    if (fd < 0) {
        int e = errno;
        read_box();                                     // another program has renamed it: it is found at the next key
        rows_changed(uid);
        list_message(&list, e == ENOENT ? "it was changed by another program: try again" : strerror(e));
        return 0;
    }
    free_text();
    index_let_go(&box->index);
    for_pager = malloc(PAGER_WINDOW + 1024);
    const char *why = for_pager ? render_message(fd, header_only ? MIME_TEXT_HEADER_ONLY : 0, 0, &text) : "not enough memory";
    close(fd);
    snprintf(name, sizeof name, "message %u of %u", row_near(uid) + 1, rows);
    pager_source_t src = { .read = pager_read_mem, .ctx = text.b, .size = text.n };
    free(for_pager);
    for_pager = NULL;
    if (!why && !pager_init(&pager, name, src, 0))
        why = "not enough memory";
    if (why) {
        free_text();
        list_message(&list, why);
        return 0;
    }
    if (text.cut)
        pager_message(&pager, "only its start: there isn't enough memory for all of it");
    else if (note) {
        static char said[128];
        snprintf(said, sizeof said, "not marked as read: %s", note);
        pager_message(&pager, said);
    }
    int key;
    for (;;) {
        key = view_key(pager_screen(&pager), pager_busy(&pager) ? 0 : -1);
        if (key == KEY_RESIZED) {
            pager_resize(&pager, view_rows(), view_cols());
        } else if (key == VIEW_FAILED) {
            trouble = strerror(errno);
            key = LEAVE;
            break;
        } else if (key == KEYS_NONE) {
            pager_step(&pager, view_now_us());
        } else if (!pager_asking(&pager) && !pager_busy(&pager) && (key == 'h' || key == '?')) {
            if (show_keys() == LEAVE) {
                key = LEAVE;
                break;
            }
        } else if (!pager_asking(&pager) && !pager_busy(&pager) && (key == KEY_LEFT || (key > 0 && key < 0x80 && strchr("dsNFJKrgfm", key)))) {
            break;
        } else if (pager_key(&pager, key) == PAGER_QUIT) {
            key = 0;
            break;
        }
    }
    pager_free(&pager);
    free_text();
    return key == KEY_LEFT ? 0 : key;
}

// --- the keys ------------------------------------------------------------------------------------------

static const char *const key_lines[] = {
    "In the list of messages",
    "  Enter, Right   read the message",
    "  d, u           delete it; undelete it, or take a move back",
    "  s              move it to another folder",
    "  N, F           mark it unread or read; flag or unflag it",
    "  Tab            the next unread message",
    "  t, T           tag it, or not; all of them, or none",
    "  ; and d u s N F   that to all tagged messages",
    "  l              show only some: words of the sender or the",
    "                 subject, ~f or ~s and one for one of the two, and",
    "                 ~N ~F ~A ~D ~T unread flagged answered deleted tagged",
    "  m              write a message, or go on with a draft",
    "  r, g, f        reply; reply to everyone; forward its text",
    "  c              open another folder",
    "  $              sync the folder with the server (q stops it)",
    "  /, n           search the rows; search again",
    "  j, k, Space, b, Home, End, <number> Enter   move about",
    "  q              leave (Ctrl-C too, at any moment)",
    "",
    "In a message",
    "  Space, b, j, k, /   page, scroll, find",
    "  J, K           the next and the previous message",
    "  d s N F m r g f   as in the list",
    "  Left, q        back to the list",
    "",
    "Changes are made here at once, and on the server by the next sync.",
    "",
    "What you write is saved as a draft while you write it. Ctrl-S saves",
    "it at once, and Ctrl-Q leaves the editor and asks whether to send it.",
};

static const char *const *page_line;
static size_t page_lines;
static size_t keys_count(void *ctx) { return (void)ctx, page_lines; }
static void keys_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    snprintf(out, cap, "%s", page_line[i]);
}

static int show_page(const char *title, const char *const *line, size_t n) {
    static list_t page;
    static const int back[] = { KEY_LEFT, 0 };
    page_line = line;
    page_lines = n;
    list_init(&page, title, (list_source_t){ .count = keys_count, .row = keys_row }, "h?");
    list_bind(&page, back);
    for (;;) {
        int key = view_key(list_screen(&page), list_busy(&page) ? 0 : -1);
        if (key == VIEW_FAILED)
            return trouble = strerror(errno), LEAVE;
        if (key == KEY_RESIZED) {
            list_resize(&page, view_rows(), view_cols());
        } else if (key == KEYS_NONE) {
            list_step(&page, view_now_us());
        } else {
            list_action_t a = list_key(&page, key);
            if (a == LIST_QUIT || a == LIST_KEY || a == LIST_OPEN)
                return 0;
        }
    }
}

static int show_keys(void) { return show_page("keys (q goes back)", key_lines, sizeof key_lines / sizeof *key_lines); }

// --- a sync ---------------------------------------------------------------------------------------------

#define JOB_LINES 6                      // that a send may say
static struct { char last[128], line[JOB_LINES][256], words[48]; unsigned lines; uint64_t shown; bool quit; const char *doing; } job;
#define PROGRESS_US 1000000u             // a frame is work for core 0

static void sync_says(void *arg, const char *line) {
    (void)arg;
    snprintf(job.last, sizeof job.last, "%s", line);
    if (job.lines < JOB_LINES)
        snprintf(job.line[job.lines++], sizeof job.line[0], "%s", line);
}

// Between two things the server says. True: enough.
static bool sync_waits(void *arg, bool key_there) {
    (void)arg;
    char words[48];
    size_t n;
    if (job.doing)
        snprintf(words, sizeof words, "%s", job.doing);
    else
        account_progress(words, sizeof words);
    n = strlen(words);
    if (n + 13 < sizeof words)
        strcpy(words + n, ", q stops it");
    uint64_t now = view_now_us();
    if (!key_there && (now - job.shown < PROGRESS_US || !strcmp(words, job.words)))
        return job.quit || trouble;             // nothing to show or to ask core 0 for
    job.shown = now;
    strcpy(job.words, words);
    list_set_status(&list, words);
    for (;;) {
        int key = view_key(list_screen(&list), 0);
        if (key == VIEW_FAILED)
            trouble = strerror(errno);
        if (key == VIEW_FAILED || key == KEYS_NONE)
            return trouble || job.quit;
        if (key == KEY_RESIZED)
            list_resize(&list, view_rows(), view_cols());
        else if (key == 'q' || key == '$' || key == 7)
            job.quit = true;
        else if (key == 'j' || key == 'k' || key == KEY_UP || key == KEY_DOWN || key == KEY_PGUP || key == KEY_PGDN || key == ' ')
            (void)list_key(&list, key);         // moving about; other keys do nothing meanwhile
    }
}

static const account_ui_t *start_job(const char *doing) {
    static const account_ui_t ui = { .say = sync_says, .wait = sync_waits, .keys = true };
    memset(&job, 0, sizeof job);
    job.doing = doing;
    index_let_go(&box->index);          // it needs the memory
    return &ui;
}

// The folder as it is on the card now. The cursor stays with its message.
static void look_again(void) {
    uint32_t uid = uid_here();
    read_box();
    if (limit[0])
        run_limit(uid);
    rows_changed(uid);
}

// The folder with the server.
static int sync_now(void) {
    const account_ui_t *ui = start_job(NULL);
    bool ok = account_sync(home, account, here.folder, ui);
    if (trouble)
        return LEAVE;
    look_again();
    list_message(&list, ok ? job.last : account_error());
    return 0;
}

static bool away(const box_row_t *r) { return r->flags & IMAP_FLAG_DELETED || r->is & BOX_MOVED; }

static void act(int key, uint32_t uid, bool sure) {
    unsigned i = box_find(box, uid);
    const char *why = NULL;
    if (i == box->n) {
        why = "that message is gone";
    } else if (key == 'u') {
        why = away(&box->row[i]) ? box_undelete(box, uid) : "that message isn't deleted or moved";
    } else if (away(&box->row[i])) {
        why = box->row[i].flags & IMAP_FLAG_DELETED ? "deleted: u undeletes" : "moved: u takes it back";
    } else if (key == 'd' && box->at.trash && !sure) {
        ask_uid = uid;
        if (!list_choose(&list, ASK_DELETE, "delete it for good? (y/N)", "yn"))
            list_message(&list, "answer the question first");
        return;
    } else if (key == 'd') {
        why = box_delete(box, uid);
    } else {
        unsigned flag = key == 'N' ? IMAP_FLAG_SEEN : IMAP_FLAG_FLAGGED;
        why = box->row[i].flags & flag ? box_flag(box, uid, 0, flag) : box_flag(box, uid, flag, 0);
    }
    rows_changed(uid);
    if (why)
        list_message(&list, why);
    else if (key == 'd')
        list_goto(&list, row_near(uid) + 1);            // on to the next; the last stays
}

// --- the folders ----------------------------------------------------------------------------------------

static size_t folder_count(void *ctx) { return (void)ctx, folders.n; }
static void folder_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    folders_text(&folders, (unsigned)i, out, cap);
}
static unsigned folder_attr(void *ctx, size_t i) {
    (void)ctx;
    return folders.row[i].unread ? LIST_BOLD : 0;
}

// The row that is chosen, the cursor first on `at`'s. folders.n: none. LEAVE.
static int choose_folder(const char *title, const char *at) {
    static list_t page;
    static const int codes[] = { KEY_RIGHT, KEY_LEFT, 0 };
    bool loaded = folders_load(&folders, home, account), counting = true;
    int e = errno;
    list_init(&page, title, (list_source_t){ .count = folder_count, .row = folder_row, .attr = folder_attr }, "");
    list_bind(&page, codes);
    unsigned first = folders_find(&folders, at);
    list_goto(&page, first < folders.n ? first : 0);
    if (!loaded)
        list_message(&page, strerror(e));
    else if (!folders.have_list)
        list_message(&page, "a sync brings the list of the server's folders");
    else if (folders.more)
        list_message(&page, "not all of them: the server has more than fit");
    for (;;) {
        int key = view_key(list_screen(&page), list_busy(&page) || counting ? 0 : -1);
        if (key == VIEW_FAILED)
            return trouble = strerror(errno), LEAVE;
        if (key == KEY_RESIZED) {
            list_resize(&page, view_rows(), view_cols());
        } else if (key == KEYS_NONE) {
            if (list_busy(&page)) {
                list_step(&page, view_now_us());
            } else if (counting) {
                counting = folders_count(&folders);
                list_redraw(&page);
            }
        } else {
            list_action_t a = list_key(&page, key);
            if (a == LIST_OPEN || (a == LIST_KEY && list_last_key(&page) == KEY_RIGHT))
                return (int)list_cursor(&page);
            if (a == LIST_QUIT || a == LIST_KEY)
                return (int)folders.n;
        }
    }
}

static void open_row(unsigned i) {
    static char title[LIST_TITLE_MAX], name[3 * STORE_NAME_MAX + 1];
    static folder_place_t trial;
    const char *why = folders_place(&folders, i, &trial);       // `here` stays whole if it can't be
    if (why) {
        list_message(&list, why);
        return;
    }
    folders_place(&folders, i, &here);
    folders_shown(&folders, i, name, sizeof name);
    snprintf(title, sizeof title, "%s %s", account, name);
    list_set_title(&list, title);
    tags.n = 0;
    limit[0] = '\0';
    read_box();
    rows_changed(0);
    list_goto(&list, 0);
}

static int open_folder(void) {
    int i = choose_folder("open a folder", here.folder);
    if (i != LEAVE && i < (int)folders.n)
        open_row((unsigned)i);
    return i == LEAVE ? LEAVE : 0;
}

// Where to; `to` is it. 1: it was chosen, 0: not, LEAVE.
static int choose_target(folder_place_t *to) {
    int k = choose_folder("move to", target);
    if (k == LEAVE || k >= (int)folders.n)
        return k == LEAVE ? LEAVE : 0;
    const char *why = folders_place(&folders, (unsigned)k, to);
    if (!why && !strcmp(to->folder, here.folder))
        why = "that's the open folder";
    if (why)
        return list_message(&list, why), 0;
    strcpy(target, to->folder);
    return 1;
}

static int move_message(uint32_t uid) {
    static folder_place_t to;
    unsigned i = box_find(box, uid);
    if (i == box->n || away(&box->row[i]))
        return act('s', uid, false), 0;                 // which says why not
    int chosen = choose_target(&to);
    if (chosen != 1)
        return chosen;
    const char *why = box_move(box, uid, target);
    rows_changed(uid);
    if (why)
        list_message(&list, why);
    else
        list_goto(&list, row_near(uid) + 1);
    return 0;
}

// --- the tagged ones, and the limit --------------------------------------------------------------------

static void tag_one(void) {
    uint32_t uid = uid_here();
    unsigned i = 0;
    while (i < tags.n && tags.uid[i] > uid)
        i++;
    if (i < tags.n && tags.uid[i] == uid) {
        memmove(tags.uid + i, tags.uid + i + 1, (--tags.n - i) * sizeof *tags.uid);
    } else {
        memmove(tags.uid + i + 1, tags.uid + i, (tags.n++ - i) * sizeof *tags.uid);
        tags.uid[i] = uid;
    }
    list_redraw(&list);
    list_goto(&list, list_cursor(&list) + 1);
}

// All that are shown, or none of them if all are. What the limit hides stays as it is.
static void tag_all(void) {
    static uids_t now;
    bool all = true;
    for (unsigned i = 0; i < rows && all; i++)
        all = in(&tags, row_at(i)->uid);
    now.n = 0;
    for (unsigned i = 0; i < box->n; i++) {
        uint32_t uid = box->row[i].uid;
        if (!limit[0] || in(&matches, uid) ? !all : in(&tags, uid))
            now.uid[now.n++] = uid;
    }
    memcpy(tags.uid, now.uid, now.n * sizeof *now.uid);
    tags.n = now.n;
    list_redraw(&list);
}

// `key` for every tagged message it applies to. Each is done by itself, and one that is done stays so. LEAVE, or 0.
static int act_tagged(int key, bool sure) {
    static uids_t all;                  // the tags themselves may change on the way
    static char said[128];
    static folder_place_t to;
    unsigned done = 0, left = 0, gone = 0, twice = 0, flag = key == 'N' ? IMAP_FLAG_SEEN : IMAP_FLAG_FLAGGED;
    const char *why = NULL;
    uint32_t at = uid_here();
    bool clear = true, stop = false;
    if (!tags.n)
        return list_message(&list, "nothing is tagged: t tags"), 0;
    if (key <= 0 || key >= 0x80 || !strchr("dusNF", key))
        return list_message(&list, "; works with d u s N F"), 0;
    if (key == 'd' && box->at.trash && !sure) {
        snprintf(said, sizeof said, "delete %u messages for good? (y/N)", tags.n);
        if (!list_choose(&list, ASK_DELETE_TAGGED, said, "yn"))
            list_message(&list, "answer the question first");
        return 0;
    }
    if (key == 's') {
        int chosen = choose_target(&to);
        if (chosen != 1)
            return chosen;
    }
    memcpy(all.uid, tags.uid, tags.n * sizeof *all.uid);
    all.n = tags.n;
    // One state for all: set, unless each has it.
    for (unsigned i = 0; i < all.n && clear; i++) {
        unsigned k = box_find(box, all.uid[i]);
        clear = k == box->n || away(&box->row[k]) || box->row[k].is & BOX_TWICE || box->row[k].flags & flag;
    }
    uint64_t shown_at = view_now_us();
    for (unsigned i = 0; i < all.n && !why && !stop; i++) {
        uint32_t uid = all.uid[i];
        unsigned k = box_find(box, uid);
        if (k == box->n) {
            gone++;
            continue;
        }
        if (away(&box->row[k]) != (key == 'u')) {
            left++;
            continue;
        }
        if (box->row[k].is & BOX_TWICE && key != 's') {
            twice++;                                    // only a sync settles it; the others needn't wait
            continue;
        }
        why = key == 'd'   ? box_delete(box, uid)
              : key == 'u' ? box_undelete(box, uid)
              : key == 's' ? box_move(box, uid, target)
              : clear      ? box_flag(box, uid, 0, flag)
                           : box_flag(box, uid, flag, 0);
        if (!why) {
            done++;
        } else if (box->status == BOX_OK && box_find(box, uid) == box->n) {
            gone++;                                     // another program had it meanwhile
            why = NULL;
        }
        if (view_now_us() - shown_at < PROGRESS_US)
            continue;
        snprintf(said, 48, "%u of %u, q stops", i + 1, all.n);
        rows_changed(at);
        list_set_status(&list, said);
        for (int k2; (k2 = view_key(list_screen(&list), 0)) != KEYS_NONE && !stop;) {
            if (k2 == VIEW_FAILED)
                return trouble = strerror(errno), LEAVE;
            if (k2 == KEY_RESIZED)
                list_resize(&list, view_rows(), view_cols());
            stop = k2 == 'q' || k2 == 7;
        }
        shown_at = view_now_us();
    }
    rows_changed(at);
    static const char *const did[] = { "deleted", "undeleted", "to be moved", "marked", "unmarked" };
    size_t n = (size_t)snprintf(said, sizeof said, "%u %s", done,
                                did[key == 'd' ? 0 : key == 'u' ? 1 : key == 's' ? 2 : clear ? 4 : 3]);
    if (left)
        n += (size_t)snprintf(said + n, sizeof said - n, key == 'u' ? ", %u skipped: not deleted or moved" : ", %u skipped: deleted or moved", left);
    if (twice)
        n += (size_t)snprintf(said + n, sizeof said - n, ", %u skipped: two files, $ first", twice);
    if (gone)
        n += (size_t)snprintf(said + n, sizeof said - n, ", %u gone", gone);
    if (why || stop)
        snprintf(said + n, sizeof said - n, ", then %s", why ? why : "stopped");
    list_message(&list, said);
    return 0;
}

static void set_limit(const char *words) {
    static uids_t was;
    static char said[64];
    bool summaries;
    const char *why = mail_limit_check(words, &summaries);
    if (why) {
        list_message(&list, why);
        return;
    }
    char before[sizeof limit];
    uint32_t uid = uid_here();
    said[0] = '\0';
    strcpy(before, limit);
    memcpy(was.uid, matches.uid, matches.n * sizeof *was.uid);
    was.n = matches.n;
    snprintf(limit, sizeof limit, "%s", words + strspn(words, " "));
    if (limit[0]) {
        unsigned unknown = run_limit(0);
        if (matches.n) {
            snprintf(said, sizeof said, "%u of %u", matches.n, box->n);
        } else {                                        // what was shown stays
            strcpy(said, "no message matches");
            strcpy(limit, before);
            memcpy(matches.uid, was.uid, was.n * sizeof *was.uid);
            matches.n = was.n;
        }
        size_t n = strlen(said);
        if (unknown)
            snprintf(said + n, sizeof said - n, "; %u have no summary: $ makes them", unknown);
    }
    rows_changed(uid);
    if (said[0])
        list_message(&list, said);
}

static void next_unread(void) {
    size_t at = list_cursor(&list);
    for (size_t k = 1; k <= rows; k++) {
        size_t i = (at + k) % rows;
        if (row_attr(NULL, i) == LIST_BOLD) {
            list_goto(&list, i);
            return;
        }
    }
    list_message(&list, "no unread messages");
}

// --- writing -------------------------------------------------------------------------------------------

static char draft[DRAFTS_NAME];         // the one that is written, or asked about

static void draft_kept(const char *what) {
    static char said[PROMPT_MSG_MAX];
    snprintf(said, sizeof said, "%s kept, not sent (m shows it)%s%.60s", draft, what[0] ? ": " : "", what);
    list_message(&list, said);
}

// What becomes of the draft: the message is made, so that the answer is about what goes out.
static void ask_send(void) {
    static char question[PROMPT_MSG_MAX], to[DRAFT_ADDR_MAX + DRAFT_SUBJECT_MAX + 32];
    bool can = send_make(home, account, draft);
    if (can)
        send_to(to, sizeof to);
    if (!can)
        snprintf(question, sizeof question, "e edit, l later, d discard | not to be sent: %.70s", send_error());
    else                                                // first what a narrow screen mustn't cut
        snprintf(question, sizeof question, "%s y yes, e edit, l later, d discard | %.60s", send_maybe_sent() ? "MAYBE SENT ALREADY. Again?" : "Send?", to);
    if (!list_choose(&list, ASK_SEND, question, can ? "yeld" : "eld")) {
        send_drop();
        draft_kept("");
    }
}

// The editor on it, then the question. LEAVE, or 0.
static int write_draft(const char *note, bool fresh) {
    char path[STORE_PATH];
    const char *why;
    index_let_go(&box->index);
    drafts_path(home, account, draft, path, sizeof path);
    switch (compose_edit(path, draft, note[0] ? note : "Ctrl-Q leaves and asks whether to send", &why)) {
    case COMPOSE_FAILED:
        return trouble = strerror(errno), LEAVE;
    case COMPOSE_REFUSED:
        draft_kept(why);
        return 0;
    case COMPOSE_DROPPED:                               // what is on the card isn't what was written: no question to send that
        draft_kept("without the last changes");
        return 0;
    case COMPOSE_CHANGED:
        draft_kept("another program changed it");
        return 0;
    case COMPOSE_UNTOUCHED:
        if (fresh) {
            drafts_remove(path);
            list_message(&list, "nothing was written: there is no draft");
            return 0;
        }
        // fall through
    case COMPOSE_LEFT:
        ask_send();
    }
    return 0;
}

// `key`: m r g f, for the message uid. LEAVE, or 0.
static int start_writing(int key, uint32_t uid) {
    static settings_t s;
    static char note[PROMPT_MSG_MAX];
    char path[STORE_PATH + 64] = "";
    bool header_only = false;
    if (key == 'm') {
        int chosen = compose_choose(home, account, draft);
        if (chosen < 0)
            return trouble = strerror(errno), LEAVE;
        if (chosen < 2)
            return chosen ? write_draft("", false) : 0;
    } else {
        mail_index_rec_t rec;
        unsigned i = box_find(box, uid);
        if (i == box->n || away(&box->row[i]))
            return act(key, uid, false), 0;             // which says why not
        (void)index_get(&box->index, uid, &rec, &header_only);
        box_path(box, i, path, sizeof path);
    }
    if (!account_settings(home, account, &s)) {
        list_message(&list, account_error());
        return 0;
    }
    index_let_go(&box->index);
    const char *const self[2] = { s.from[0] ? s.from : NULL, s.user };
    const char *why = drafts_make(home, account, key == 'm' ? DRAFT_NEW : key == 'r' ? DRAFT_REPLY : key == 'g' ? DRAFT_REPLY_ALL : DRAFT_FORWARD,
                                  path, header_only, self, draft, note, sizeof note);
    if (why) {
        look_again();                                   // it may have another name now
        list_message(&list, why);
        return 0;
    }
    return write_draft(note, true);
}

static int send_now(void) {
    static char said[PROMPT_MSG_MAX];
    send_result_t r = send_go(start_job("sending"));
    if (trouble)
        return LEAVE;
    look_again();                                       // a message that was answered says so
    if (r == SEND_DONE)
        snprintf(said, sizeof said, "%s", job.line[0]);
    else
        snprintf(said, sizeof said, r == SEND_MAYBE ? "MAYBE SENT, look into Sent first; %s kept: %.60s" : "not sent, %s kept: %.80s", draft, send_error());
    list_message(&list, said);
    if (r != SEND_DONE || job.lines < 2)
        return 0;
    // It went, but not all is as it should be: none of that may be missed.
    static const char *line[JOB_LINES];
    for (unsigned i = 0; i < job.lines; i++)
        line[i] = job.line[i];
    return show_page("sent, but (q goes back)", line, job.lines);
}

static void discard(bool sure) {
    char path[STORE_PATH];
    drafts_path(home, account, draft, path, sizeof path);
    if (sure)
        list_message(&list, drafts_remove(path) ? "the draft is gone" : strerror(errno));
    else
        draft_kept("");
}

static int answer_send(const list_answer_t *said) {
    if (said->choice == 'y' && !said->cancelled)
        return send_now();
    send_drop();
    if (said->choice == 'e' && !said->cancelled)
        return write_draft("", false);
    if (said->choice != 'd' || said->cancelled) {
        draft_kept("");
        return 0;
    }
    if (!list_choose(&list, ASK_DISCARD, "throw the draft away for good? (y/N)", "yn"))
        draft_kept("");
    return 0;
}

// The message under the cursor, and on from it as long as the person says so. LEAVE, or 0.
static int read_messages(void) {
    for (;;) {
        uint32_t uid = uid_here();
        unsigned i = box_find(box, uid);
        if (i == box->n)
            return 0;
        if (away(&box->row[i]))
            return act('N', uid, false), 0;             // which says why not
        int key = show_message(i);
        if (key != 'J' && key != 'K')
            return key == 's' ? move_message(uid) : key > 0 && strchr("mrgf", key) ? start_writing(key, uid) : key && key != LEAVE ? (act(key, uid, false), 0) : key;
        // The next older or newer of those shown, past what can't be read.
        unsigned k = key == 'J' ? 0 : rows;
        if (key == 'J')
            while (k < rows && (row_at(k)->uid >= uid || away(row_at(k))))
                k++;
        else
            while (k > 0 && (row_at(k - 1)->uid <= uid || away(row_at(k - 1))))
                k--;
        if (k == (key == 'J' ? rows : 0)) {
            list_message(&list, key == 'J' ? "no more messages" : "no earlier messages");
            return 0;
        }
        k -= key == 'K';
        list_goto(&list, k);
    }
}

static void show_status(void) {
    char words[48] = "";
    size_t i = list_cursor(&list);
    unsigned unread = box_unread(box);
    if (i != LIST_NO_ROW && away(row_at(i)))
        strcpy(words, row_at(i)->flags & IMAP_FLAG_DELETED ? "deleted: u undeletes" : "moved: u takes it back");
    else if (tags.n && limit[0])
        snprintf(words, sizeof words, "%u tagged, limit: %s", tags.n, limit);
    else if (tags.n)
        snprintf(words, sizeof words, "%u tagged", tags.n);
    else if (limit[0])
        snprintf(words, sizeof words, "limit: %s", limit);
    else if (unread)
        snprintf(words, sizeof words, "%u unread", unread);
    list_set_status(&list, words);
}

const char *reader_run(const char *mail, const char *name) {
    static const int codes[] = { '\t', KEY_RIGHT, 0 };
    const char *why;
    home = mail;
    account = name;
    const char *tz = getenv("TZ");
    if (!tz || !tzrule_parse(tz, &zone, &why))
        tzrule_parse("UTC0", &zone, &why);
    box = calloc(1, sizeof *box);
    if (!box)
        return "not enough memory";
    box->hold = true;
    list_init(&list, "", (list_source_t){ .count = row_count, .row = row_text, .attr = row_attr }, "dusNFtTlch?$mrgf");
    list_bind(&list, codes);
    folders_none(&folders, home, account);
    why = folders_place(&folders, 0, &here);
    if (why)
        return free(box), why;
    open_row(0);
    if (view_open() < 0)
        return errno == ENOTTY ? "it needs a terminal" : strerror(errno);
    view_ctrl_c_ends();
    for (int go_on = 0; go_on != LEAVE;) {
        show_status();
        int key = view_key(list_screen(&list), list_busy(&list) ? 0 : -1);
        if (key == VIEW_FAILED) {
            trouble = strerror(errno);
            break;
        }
        if (key == KEY_RESIZED) {
            list_resize(&list, view_rows(), view_cols());
            continue;
        }
        if (key == KEYS_NONE) {
            list_step(&list, view_now_us());
            continue;
        }
        list_action_t a = list_key(&list, key);
        if (a == LIST_QUIT)
            break;
        if (a == LIST_ANSWER && list_answer(&list)->id == ASK_SEND) {
            go_on = answer_send(list_answer(&list));
        } else if (a == LIST_ANSWER && list_answer(&list)->id == ASK_DISCARD) {
            discard(!list_answer(&list)->cancelled && list_answer(&list)->choice == 'y');
        } else if (a == LIST_ANSWER && !list_answer(&list)->cancelled) {
            const list_answer_t *said = list_answer(&list);
            if (said->id == ASK_LIMIT)
                set_limit(said->text);
            else if (said->choice == 'y' && said->id == ASK_DELETE)
                act('d', ask_uid, true);
            else if (said->choice == 'y')
                go_on = act_tagged('d', true);
        }
        key = a == LIST_OPEN ? KEY_RIGHT : a == LIST_KEY ? list_last_key(&list) : 0;
        if (a == LIST_KEY && list_for_tagged(&list)) {
            go_on = act_tagged(key, false);
        } else if (key == 'l') {
            if (!list_ask(&list, ASK_LIMIT, "Limit: ", limit, MAIL_LIMIT_MAX))
                list_message(&list, "answer the question first");
        } else if (key == 'T') {
            tag_all();
        } else if (key == 't' && uid_here()) {
            tag_one();
        } else if (key == '$') {
            go_on = sync_now();
        } else if (key == 'h' || key == '?') {
            go_on = show_keys();
        } else if (key == '\t') {
            next_unread();
        } else if (key == KEY_RIGHT) {
            go_on = read_messages();
        } else if (key == 'c') {
            go_on = open_folder();
        } else if (key == 'm' || (key > 0 && key < 0x80 && strchr("rgf", key) && uid_here())) {
            go_on = start_writing(key, uid_here());
        } else if (key == 's' && uid_here()) {
            go_on = move_message(uid_here());
        } else if (key && uid_here()) {
            act(key, uid_here(), false);
        }
    }
    view_close();
    index_let_go(&box->index);
    free(box);
    return trouble;
}
