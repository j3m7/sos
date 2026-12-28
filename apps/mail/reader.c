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
#include "edit/list.h"
#include "edit/pager.h"
#include "folders.h"
#include "mail/imap.h"
#include "mail/mime_text.h"
#include "time/timeconv.h"
#include "time/tzrule.h"
#include "view.h"

#define LEAVE     (-100)                // a view's answer: the screen can't be used any more
#define TEXT_STEP (32u << 10)

static box_t *box;
static list_t list;
static folders_t folders;
static folder_place_t here;             // the open folder
static char target[STORE_NAME_MAX + 1]; // the last move's
static tzrule_t zone;
static const char *home, *account;
static uint32_t ask_uid;                // the message a question is about
static const char *trouble;             // the screen failed for this

// --- the rows ------------------------------------------------------------------------------------------

static size_t row_count(void *ctx) { return (void)ctx, box->n; }

static unsigned row_attr(void *ctx, size_t i) {
    (void)ctx;
    const box_row_t *r = &box->row[i];
    return (r->flags & IMAP_FLAG_SEEN ? 0 : LIST_BOLD) | (r->flags & IMAP_FLAG_DELETED || r->is & BOX_MOVED ? LIST_DIM : 0);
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
    const box_row_t *r = &box->row[i];
    mail_index_rec_t rec;
    bool header_only, known = index_get(&box->index, r->uid, &rec, &header_only);
    char flags[5] = { r->flags & IMAP_FLAG_SEEN ? ' ' : 'N', r->flags & IMAP_FLAG_FLAGGED ? 'F' : ' ',
                      r->flags & IMAP_FLAG_ANSWERED ? 'A' : ' ', r->flags & IMAP_FLAG_DELETED ? 'D' : r->is & BOX_MOVED ? 'M' : ' ' };
    size_t n = cell(out, cap, 0, flags, 4), used = 5, sender = 20;
    if (cols >= 64) {
        char date[16] = "-";
        if (known && rec.s.has_date)
            date_text(rec.s.date, date, sizeof date);
        n = cell(out, cap, n, date, 12);
        used += 13;
    } else {
        sender = cols < 35 ? 6 : cols > 49 ? 20 : cols - 29;
    }
    n = cell(out, cap, n, known ? rec.s.from : "", sender);
    used += sender + 1;
    list_cell(out, cap, n, known ? rec.s.subject : "(no summary: $ makes it)", cols > used ? cols - used : 0);
}

static void read_box(void) {
    box_load(box, &here.at);
    int e = errno;
    static char why[96];
    if (box->status == BOX_ERROR)
        snprintf(why, sizeof why, "the folder can't be read: %s", strerror(e));
    list_set_empty(&list, box->status == BOX_NOT_SYNCED ? "not synced yet: $ syncs"
                        : box->status == BOX_OTHER      ? "synced by another version of SOS, which this one leaves alone"
                        : box->status == BOX_ERROR      ? why
                                                        : "no messages");
}

// The rows are others now: the cursor stays with its message.
static void rows_changed(uint32_t uid) { list_changed(&list, uid ? box_near(box, uid) : 0); }

static uint32_t uid_here(void) {
    size_t i = list_cursor(&list);
    return i == LIST_NO_ROW ? 0 : box->row[i].uid;
}

// --- a message ------------------------------------------------------------------------------------------

static struct { char *b; size_t n, room; bool cut; } text;
static void *for_pager;                 // held back while the text grows, which may take all there is

static void add_text(void *arg, const uint8_t *b, size_t n) {
    (void)arg;
    while (n && !text.cut) {
        if (text.n == text.room) {
            char *more = realloc(text.b, text.room + TEXT_STEP);
            if (!more) {
                text.cut = true;
                break;
            }
            text.b = more;
            text.room += TEXT_STEP;
        }
        size_t k = text.room - text.n < n ? text.room - text.n : n;
        memcpy(text.b + text.n, b, k);
        text.n += k;
        b += k;
        n -= k;
    }
}

static void free_text(void) {
    free(text.b);
    free(for_pager);
    for_pager = NULL;
    memset(&text, 0, sizeof text);
}

// The file as text. NULL, or why not.
static const char *render(int fd, bool header_only) {
    static uint8_t piece[4096];
    ssize_t n;
    uint64_t pos, end;
    mime_text_t *t = malloc(mime_text_size());
    for_pager = malloc(PAGER_WINDOW + 1024);
    if (!t || !for_pager)
        return free(t), "not enough memory";
    mime_text_init(t, header_only ? MIME_TEXT_HEADER_ONLY : 0, add_text, NULL);
    while ((n = read(fd, piece, sizeof piece)) > 0)
        mime_text_scan(t, piece, (size_t)n);
    if (n == 0 && mime_text_start(t, &pos, &end)) {
        if (lseek(fd, (off_t)pos, SEEK_SET) < 0)
            n = -1;
        while (n >= 0 && pos < end) {
            n = read(fd, piece, end - pos < sizeof piece ? (size_t)(end - pos) : sizeof piece);
            if (n <= 0)
                break;
            mime_text_body(t, piece, (size_t)n);
            pos += (uint64_t)n;
        }
        if (n >= 0)
            mime_text_body_end(t);
    }
    const char *why = n < 0 ? strerror(errno) : NULL;
    if (!why)
        mime_text_list(t);
    free(t);
    return why;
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
    const char *why = render(fd, header_only);
    close(fd);
    snprintf(name, sizeof name, "message %u of %u", i + 1, box->n);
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
        key = view_key(&pager.scr, pager_busy(&pager) ? 0 : -1);
        if (key == KEY_RESIZED) {
            pager_resize(&pager, view_rows(), view_cols());
        } else if (key == VIEW_FAILED) {
            trouble = strerror(errno);
            key = LEAVE;
            break;
        } else if (key == KEYS_NONE) {
            pager_step(&pager, view_now_us());
        } else if (!pager.finding && !pager_busy(&pager) && (key == 'h' || key == '?')) {
            if (show_keys() == LEAVE) {
                key = LEAVE;
                break;
            }
        } else if (!pager.finding && !pager_busy(&pager) && (key == KEY_LEFT || (key > 0 && key < 0x80 && strchr("dsNFJK", key)))) {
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
    "  c              open another folder",
    "  $              sync the folder with the server (q stops it)",
    "  /, n           search the rows; search again",
    "  j, k, Space, b, Home, End, <number> Enter   move about",
    "  q              leave (Ctrl-C too, at any moment)",
    "",
    "In a message",
    "  Space, b, j, k, /   page, scroll, find",
    "  J, K           the next and the previous message",
    "  d s N F        as in the list",
    "  Left, q        back to the list",
    "",
    "Changes are made here at once, and on the server by the next sync.",
};

static size_t keys_count(void *ctx) { return (void)ctx, sizeof key_lines / sizeof *key_lines; }
static void keys_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    snprintf(out, cap, "%s", key_lines[i]);
}

static int show_keys(void) {
    static list_t page;
    static const int back[] = { KEY_LEFT, 0 };
    list_init(&page, "keys (q goes back)", (list_source_t){ .count = keys_count, .row = keys_row }, "h?");
    list_bind(&page, back);
    for (;;) {
        int key = view_key(&page.scr, list_busy(&page) ? 0 : -1);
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

// --- a sync ---------------------------------------------------------------------------------------------

static struct { char last[128], words[48]; bool quit; } job;

static void sync_says(void *arg, const char *line) {
    (void)arg;
    snprintf(job.last, sizeof job.last, "%s", line);
}

// Between two things the server says. True: enough.
static bool sync_waits(void *arg, bool key_there) {
    (void)arg;
    char words[48];
    size_t n;
    account_progress(words, sizeof words);
    n = strlen(words);
    if (n + 13 < sizeof words)
        strcpy(words + n, ", q stops it");
    if (!key_there && !strcmp(words, job.words))
        return job.quit;                        // nothing to show or to ask core 0 for
    strcpy(job.words, words);
    list_set_status(&list, words);
    for (;;) {
        int key = view_key(&list.scr, 0);
        if (key == VIEW_FAILED)
            trouble = strerror(errno);
        if (key == VIEW_FAILED || key == KEYS_NONE)
            return trouble || job.quit;
        if (key == KEY_RESIZED)
            list_resize(&list, view_rows(), view_cols());
        else if (key == 'q' || key == '$' || key == 7)
            job.quit = true;
        else if (key == 'j' || key == 'k' || key == KEY_UP || key == KEY_DOWN || key == KEY_PGUP || key == KEY_PGDN || key == ' ')
            (void)list_key(&list, key);         // moving about; the rest is for afterwards
    }
}

// The folder with the server, then as it is now. The cursor stays with its message.
static int sync_now(void) {
    static const account_ui_t ui = { .say = sync_says, .wait = sync_waits, .keys = true };
    job.last[0] = job.words[0] = '\0';
    job.quit = false;
    bool ok = account_sync(home, account, here.folder, &ui);
    if (trouble)
        return LEAVE;
    uint32_t uid = uid_here(), newest = box->n ? box->row[0].uid : 0;
    size_t top = list_cursor(&list);
    read_box();
    rows_changed(uid);
    if (top == 0 && box->n && box->row[0].uid != newest)
        list_goto(&list, 0);                    // it was on the newest, and is again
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
        if (!list_choose(&list, 1, "delete it for good? (y/N)", "yn"))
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
        list_goto(&list, box_find(box, uid) + 1);       // on to the next; the last stays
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
        int key = view_key(&page.scr, list_busy(&page) || counting ? 0 : -1);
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
    static char title[sizeof list.title], name[3 * STORE_NAME_MAX + 1];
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
    read_box();
    list_changed(&list, 0);
    list_goto(&list, 0);
}

static int open_folder(void) {
    int i = choose_folder("open a folder", here.folder);
    if (i != LEAVE && i < (int)folders.n)
        open_row((unsigned)i);
    return i == LEAVE ? LEAVE : 0;
}

static int move_message(uint32_t uid) {
    static folder_place_t to;
    unsigned i = box_find(box, uid);
    if (i == box->n || away(&box->row[i]))
        return act('s', uid, false), 0;                 // which says why not
    int k = choose_folder("move it to", target);
    if (k == LEAVE || k >= (int)folders.n)
        return k == LEAVE ? LEAVE : 0;
    const char *why = folders_place(&folders, (unsigned)k, &to);
    if (!why && !strcmp(to.folder, here.folder))
        why = "it is in that folder";
    if (!why) {
        strcpy(target, to.folder);
        why = box_move(box, uid, target);
    }
    rows_changed(uid);
    if (why)
        list_message(&list, why);
    else
        list_goto(&list, box_find(box, uid) + 1);
    return 0;
}

static void next_unread(void) {
    size_t at = list_cursor(&list);
    for (size_t k = 1; k <= box->n; k++) {
        size_t i = (at + k) % box->n;
        if (row_attr(NULL, i) == LIST_BOLD) {
            list_goto(&list, i);
            return;
        }
    }
    list_message(&list, "no unread messages");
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
            return key == 's' ? move_message(uid) : key && key != LEAVE ? (act(key, uid, false), 0) : key;
        // Below or above, past what can't be read.
        i = box_near(box, uid);
        unsigned k = i;
        if (key == 'K' || (i < box->n && box->row[i].uid >= uid))       // it has gone: J is the one in its place
            k = key == 'J' ? k + 1 : k - 1;
        while (k < box->n && away(&box->row[k]))
            k = key == 'J' ? k + 1 : k - 1;
        if (k >= box->n) {
            list_message(&list, key == 'J' ? "no more messages" : "no earlier messages");
            return 0;
        }
        list_goto(&list, k);
    }
}

static void show_status(void) {
    char words[48] = "";
    size_t i = list_cursor(&list);
    unsigned unread = box_unread(box);
    if (i != LIST_NO_ROW && away(&box->row[i]))
        strcpy(words, box->row[i].flags & IMAP_FLAG_DELETED ? "deleted: u undeletes" : "moved: u takes it back");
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
    list_init(&list, "", (list_source_t){ .count = row_count, .row = row_text, .attr = row_attr }, "dusNFch?$");
    list_bind(&list, codes);
    folders_none(&folders, home, account);
    why = folders_place(&folders, 0, &here);
    if (why)
        return free(box), why;
    open_row(0);
    if (view_open() < 0)
        return errno == ENOTTY ? "it needs a terminal" : strerror(errno);
    for (int go_on = 0; go_on != LEAVE;) {
        show_status();
        int key = view_key(&list.scr, list_busy(&list) ? 0 : -1);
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
        if (a == LIST_ANSWER && !list_answer(&list)->cancelled && list_answer(&list)->choice == 'y')
            act('d', ask_uid, true);
        key = a == LIST_OPEN ? KEY_RIGHT : a == LIST_KEY ? list_last_key(&list) : 0;
        if (a == LIST_KEY && list_for_tagged(&list)) {
            list_message(&list, "no messages are tagged");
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
        } else if (key == 's' && uid_here()) {
            go_on = move_message(uid_here());
        } else if (key && uid_here()) {
            act(key, uid_here(), false);
        }
    }
    view_close();
    free(box);
    return trouble;
}
