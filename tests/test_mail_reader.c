// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/reader.c: the mail reader's list, a message read in the pager, the keys that change a
// message, `$` (a sync), `s` (a move), and `r`, `g`, `m` and the send (docs/design/mail-reader.md
// §3 to §7), through the file layer over its card in memory (src/fs/fs_mem.c; over ext4 as its
// twin). What is real: the full-screen host, the list, the pager and the file editor (src/edit),
// the mailbox, change.c, the render (mime_view.c), the capture they run under (shell_core.c: a
// real shell, started on a fake channel and stepped with shell_poll(), with the keys typed into it
// as a terminal sends them), and the commands' own code the reader runs: mail_cmd.c's sync and
// move, mail_send.c's reply, compose and send, the sync engine and the IMAP and SMTP sessions,
// which reach the fake IMAP and SMTP servers (mail_fake_server.c, smtp_fake_server.c) through a
// stand-in for TLS (mail_reader_net.c). What is the test's own: the terminal side of the host
// (fsterm.c is the tiny terminal of termemu.h, so a test sees what is on the screen), the
// accounts' store (the names the test gives; mail_store_load() answers for the fake servers), the
// card's presence (so a card pulled out is a flag, and the card layer's calls can be counted while
// it is "out"), the clock,
// and the memory (heap_free(): `low_memory` leaves the admission a few KB).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_MAIL_PSRAM
#include "core/psheap.h"
#endif
#include "core/loopwake.h"
#include "edit/edit.h"
#include "edit/fshost.h"
#include "edit/fsterm.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/change.h"
#include "mail/imap.h"
#include "mail/index.h"
#include "mail/mail_cmd.h"
#include "mail/mailkey.h"
#include "mail/mailbox.h"
#include "mail/maildir.h"
#include "mail/state.h"
#include "cron/cron.h"
#include "mail/store.h"
#include "shell/complete.h"
#include "shell/keys.h"
#include "shell/shell.h"
#include "time/tzshow.h"
#include "mail_reader_net.h"
#include "stub_glob_fs.h"
#include "termemu.h"
#include "test.h"

#define ACCOUNT "work"
#define MAILDIR "/var/mail/1000/work"
#define STATE   "/var/mail/1000/_state/work/INBOX.state"
#define IDX     "/var/mail/1000/_state/work/INBOX.idx"
#define UV      77u

// --- the board's side ----------------------------------------------------------------------------

static uint64_t fake_now_us;
uint64_t shell_now_us(void) {
    return fake_now_us;
}

static bool low_memory;
// No memory for the walk through the saved folder list (mail_read.c's walk_t: the one HEAP_FAST
// block of HEAP_MAIL the reader's own calls take).
static bool no_lookup;
void *__real_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (no_lookup && tag == HEAP_MAIL && cls == HEAP_FAST)
        return NULL;
    return __real_heap_alloc_in(tag, cls, n);
}
static unsigned free_kb;                    // when set: this much is free (what low_memory is not)
size_t heap_free(void) {
    return free_kb ? (size_t)free_kb * 1024 : low_memory ? (size_t)3 * 1024 : (size_t)512 * 1024;
}
static unsigned largest_kb;                             // 0: all of heap_free() is one piece
size_t heap_largest_free(void) {
    return largest_kb ? (size_t)largest_kb * 1024 : heap_free();
}

// The card: present or pulled out, and which one (files_card_last() is the one mounted last).
static bool mounted = true;
static uint32_t card_id = 1;
static unsigned mounts_asked;
bool sdcard_mounted(void) {
    return mounted;
}
uint32_t sdcard_generation(void) {
    return card_id;
}
bool sdcard_mount(shell_t *sh) {
    (void)sh;
    mounts_asked++;
    return mounted;
}
files_card_t files_card(void) {
    return mounted ? card_id : 0;
}
files_card_t files_card_last(void) {
    return card_id;
}
bool files_card_changed(files_card_t card) {
    return !mounted || card != card_id;
}
static const fs_cred_t owner_cred;
const fs_cred_t *files_cred_of(uint16_t uid) {
    (void)uid;
    return &owner_cred;
}
const fs_cred_t *files_cred(const shell_t *sh) {
    (void)sh;
    return &owner_cred;
}
// The first view file, in the user's staging directory (mime_view.c).
#define VIEW0 "/var/tmp/1000/mail-view-0.txt"
void files_note_change(shell_t *sh, const char *path) { (void)sh; (void)path; }
void files_cat(shell_t *sh, const char *who, const char *arg) {
    (void)sh; (void)who; (void)arg;
}
void shell_page(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh; (void)name; (void)len;
    heap_release(HEAP_EDIT, text);
}
bool shell_page_growing(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh; (void)name; (void)text; (void)len;
    return false;
}
bool login_gate(shell_t *sh, const char *cmd);
bool login_gate(shell_t *sh, const char *cmd) {
    (void)sh; (void)cmd;
    return false;
}
complete_dir_t shell_list_dir(shell_t *sh, const char *dir, complete_entry_fn fn, void *arg) {
    (void)sh; (void)dir; (void)fn; (void)arg;
    return COMPLETE_DIR_NONE;
}

// The mail lock is mail_cmd.c's own (the reader's jobs take it there). Whether it is taken now:
// asking takes it, so the answer is checked and given back.
static bool lock_held(void) {
    if (!mail_lock_take())
        return true;
    mail_lock_release();
    return false;
}

// The memory admission is mail_cmd.c's own, over heap_free(): `low_memory` leaves a few KB.

// The accounts' store (store.c): the names the test gives, all valid.
static const char *accounts[4];
static unsigned n_accounts;
static unsigned n_broken;                   // files that don't parse, besides
static bool account_append;                 // the account keeps a copy of what it sends in Sent
// The shell here is an ordinary user, uid 1000 (nobody has no mail accounts): the accounts
// are its, /var/mail/1000/<name>.
#define OWNER 1000
static const fs_cred_t owner_cred = {.uid = OWNER, .gid = OWNER, .flags = 0};
// How often the store was asked about an account, and whether ever about one that isn't a name
// (a ref that was never filled in: its name isn't one mail_ref_make() lets through).
static unsigned store_asked, store_asked_garbage;
bool mail_store_exists(const mail_ref_t *ref) {
    store_asked++;
    if (!memchr(ref->name, '\0', sizeof(ref->name)) || !mail_name_ok(ref->name) || !ref->who)
        store_asked_garbage++;
    for (unsigned i = 0; ref->uid == OWNER && i < n_accounts; i++)
        if (!strcmp(ref->name, accounts[i]))
            return true;
    return false;
}
const char *mail_store_each(int only, unsigned max, mail_store_fn fn, void *arg) {
    (void)only;
    unsigned seen = 0;
    for (unsigned i = 0; i < n_accounts && seen < max; i++, seen++) {
        mail_account_t a;
        mail_ref_t ref;
        memset(&a, 0, sizeof(a));
        snprintf(a.from, sizeof(a.from), "%s@example.com", accounts[i]);
        CHECK(mail_ref_make(OWNER, accounts[i], &ref) == NULL);
        fn(&ref, &a, NULL, arg);
    }
    for (unsigned i = 0; i < n_broken && seen < max; i++, seen++) {
        mail_ref_t ref;
        CHECK(mail_ref_make(OWNER, "broken", &ref) == NULL);
        fn(&ref, NULL, "not a valid account file", arg);
    }
    return NULL;
}

// What mail_cmd.c's jobs ask of the store besides the names: the account itself, for the fake
// IMAP server behind TLS (mail_reader_net.c). Adding, changing and removing are `mail add`'s and
// the other commands': nothing here runs them.
const char mail_store_oom[] = "out of memory";
const char *mail_store_load(const mail_ref_t *ref, mail_account_t *a) {
    if (!mail_store_exists(ref))
        return "no such account";
    memset(a, 0, sizeof(*a));
    a->owner = ref->uid;
    snprintf(a->name, sizeof(a->name), "%s", ref->name);
    snprintf(a->host, sizeof(a->host), "imap.example.com");
    a->port = READER_IMAP_PORT;
    snprintf(a->smtp, sizeof(a->smtp), "smtp.example.com");
    a->smtp_port = 465;
    snprintf(a->user, sizeof(a->user), "me@example.com");
    snprintf(a->from, sizeof(a->from), "me@example.com");
    a->cap = 500;
    a->sent_append = account_append;
    return mailkey_seal(a, "secret pw", 9);
}
const char *mail_store_add(const mail_account_t *a) {
    (void)a;
    return "not in this test";
}
const char *mail_store_set_sent(const mail_ref_t *ref, bool append, bool *changed) {
    (void)ref; (void)append; (void)changed;
    return "not in this test";
}
const char *mail_store_remove(const mail_ref_t *ref) {
    (void)ref;
    return "not in this test";
}
const char *mail_store_mark(const fs_cred_t *who, const mail_ref_t *to, uint16_t from_uid) {
    (void)who; (void)to; (void)from_uid;
    return "not in this test";
}
bool mail_store_marked(const mail_ref_t *to, uint16_t *from_uid) {
    (void)to; (void)from_uid;
    return false;
}
const char *mail_store_unmark(const fs_cred_t *who, const mail_ref_t *to) {
    (void)who; (void)to;
    return "not in this test";
}
const char *mail_store_old_shape(void) {
    return NULL;
}
void mail_store_walk_begin(mail_store_walk_t *w, int only) {
    (void)w; (void)only;
}
mail_walk_t mail_store_walk(mail_store_walk_t *w, mail_ref_t *ref, mail_account_t *a,
                            const char **err) {
    (void)w; (void)ref; (void)a;
    *err = NULL;
    return MAIL_WALK_END;
}
const fs_cred_t *files_cred_own(uint16_t uid) {
    return uid == 0 ? &FS_ROOT : uid == OWNER ? &owner_cred : NULL;
}
const char *files_user_name(uint16_t uid) {
    return uid == 0 ? "root" : NULL;
}
int files_user_uid(const char *name) {
    return !strcmp(name, "root") ? 0 : -1;
}
bool cron_is_runner(const shell_t *sh) {
    (void)sh;
    return false;
}
uint64_t time_us_64(void);
uint64_t time_us_64(void) {
    return fake_now_us;
}

// --- the terminal side of the host --------------------------------------------------------------

static int size_rows = 24, size_cols = 80;      // what the terminal answers to a size query
static unsigned frames;
static size_t send_room;                        // when set: what a pass can send, less than a frame
static bool detached;                           // the SSH channel was replaced and is not drawn to
void fsterm_enter(shell_t *sh, fsterm_t *t) { (void)sh; (void)t; }
void fsterm_ask_size(fsterm_t *t) { (void)t; }
bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key) {
    (void)sh; (void)t;
    if (key != KEY_ATTACHED)
        return false;
    screen_invalidate(scr);
    return true;
}
bool fsterm_resized(fsterm_t *t, int key) { (void)t; (void)key; return false; }
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t;
    if (key != KEY_CURSOR_POS)
        return false;
    *rows = size_rows;
    *cols = size_cols;
    return true;
}
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    (void)sh; (void)t;
    *log_waiting = 0;
    return !detached;
}
void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr) {
    (void)sh; (void)t;
    static char out[65536];
    frames++;
    while (!screen_drawn(scr)) {
        size_t n = screen_draw(scr, out, send_room ? send_room : sizeof(out));
        CHECK(n > 0 || send_room);
        t_feed(out, n);
        if (send_room)
            break;                                  // the rest of the frame another pass
    }
}
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) { (void)sh; (void)scr; (void)cancel; }
void fsterm_finish_row(shell_t *sh, screen_t *scr) { (void)sh; (void)scr; }
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) { (void)sh; (void)t; return UINT64_MAX; }

// --- a real shell on a fake channel --------------------------------------------------------------

typedef struct {
    const char *in;
    size_t in_len, in_pos;
    char out[8192];
    size_t out_len;
} fake_t;

static fake_t fake;
static shell_t sh;

static int fake_read(void *ctx, char *buf, int len) {
    fake_t *f = ctx;
    size_t n = f->in_len - f->in_pos;
    if (n > (size_t)len)
        n = (size_t)len;
    if (!n)
        return 0;
    memcpy(buf, f->in + f->in_pos, n);
    f->in_pos += n;
    return (int)n;
}

static void fake_write(void *ctx, const char *buf, int len) {
    fake_t *f = ctx;
    if (f->out_len + (size_t)len + 1 >= sizeof(f->out))
        f->out_len = 0;                         // a long run's prompts: only the end matters
    memcpy(f->out + f->out_len, buf, (size_t)len);
    f->out_len += (size_t)len;
    f->out[f->out_len] = '\0';
}

static int term_columns;                        // the channel's: 0 a terminal, -1 none (ssh -T)
static int fake_columns(void *ctx) {
    (void)ctx;
    return term_columns;
}

static const shell_io_t io_ssh = {
    .name = "ssh", .read = fake_read, .write = fake_write, .crlf = true, .columns = fake_columns,
};

// The `mail` command, as run_mail() hands over to the reader (mail_cmd.c; test_mail_cmd.c tests
// that dispatch): `mail`, `mail open <account> [<folder>]` and `mail send <account> <draft>`.
#include "mail/mail_send.h"
#include "mail/reader.h"
static bool mail_cmd_called;
bool shell_execute(shell_t *s, int argc, char **argv) {
    if (strcmp(argv[0], "mail"))
        return false;
    mail_cmd_called = true;
    if (argc == 1)
        mail_reader_run(s, NULL, NULL);
    else if (argc >= 3 && !strcmp(argv[1], "open"))
        mail_reader_run(s, argv[2], argc == 4 ? argv[3] : NULL);
    else if (argc == 4 && !strcmp(argv[1], "send"))
        mail_send_cmd(s, argv[2], argv[3]);
    else if (argc == 4 && !strcmp(argv[1], "sync"))
        mail_sync_run(s, argv[2], argv[3]);
    return true;
}
static const shell_cmd_t t_mail[] = {{"mail", NULL, NULL, NULL, 0}, {0}};
static const shell_cmd_t *const t_tables[] = {t_mail, NULL};
const shell_cmd_t *const *shell_command_tables(const shell_t *s) {
    (void)s;
    return t_tables;
}
const shell_cmd_t *const *shell_all_tables(void) {
    return t_tables;
}

// One pass of the main loop, with `in` typed first (NULL: nothing).
static void poll(const char *in) {
    fake.in = in;
    fake.in_len = in ? strlen(in) : 0;
    fake.in_pos = 0;
    fake_now_us += 5000;
    reader_net_step();
    shell_poll(&sh);
}

// Passes until whatever the reader runs without a key has finished.
static void settle(void) {
    for (int i = 0; i < 60; i++)
        poll(NULL);
}

// Keys as a terminal sends them, then the passes they set going.
static void keys(const char *s) {
    poll(s);
    settle();
}

#define ERASE "\x7f\x7f\x7f\x7f\x7f\x7f\x7f\x7f\x7f\x7f"        // what a text prompt starts with
#define LEFT  "\x1b[D"
#define RIGHT "\x1b[C"
#define CTRLC "\x03"
#define CTRLL "\x0c"                              // redraw: clears the pager's help line

// The terminal answers the host's size query (a cursor position report, which the stub of
// fsterm_size_key() reads as `rows` x `cols`): the host is already running.
static void resize(int rows, int cols) {
    size_rows = rows;
    size_cols = cols;
    t_reset(rows, cols);
    keys("\x1b[1;1R");
}

// --- the folder on the card ------------------------------------------------------------------------

static mail_rec_t recs[MAIL_STATE_MAX];
static unsigned nrecs;
static mail_index_rec_t irecs[MAIL_STATE_MAX];
static unsigned nidx;
static bool state_trash;
static uint32_t state_uv = UV;              // the UIDVALIDITY the state file says

// The user's own (uid 1000): everything under /var/mail/1000 and /var/tmp/1000, as the firmware
// leaves them; /var, /var/mail and /var/tmp stay root's.
static void own_mine(const char *path) {
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    for (char *e = p + strlen(p); e > p; e--) {
        if (*e == '/' || *e == '\0') {
            *e = '\0';
            if (strlen(p) >= strlen("/var/mail/1000") &&
                (!strncmp(p, "/var/mail/1000", 14) || !strncmp(p, "/var/tmp/1000", 13)))
                (void)fs_set_owner(&FS_SYSTEM, p, OWNER, OWNER);
        }
    }
}

static fs_err_t put_mine(const char *path, const void *data, size_t n) {
    fs_err_t e = fs_mem_put(path, data, n);
    own_mine(path);
    return e;
}

static void mkdirs(const char *path) {
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            (void)fs_mkdir(&FS_SYSTEM, p);
            *s = '/';
        }
    }
    (void)fs_mkdir(&FS_SYSTEM, p);
    own_mine(path);
}

#ifdef SOS_MAIL_PSRAM
// The Plus 2 W's build (test_mail_reader_psram): the reader's blocks, the mailbox's and the file
// layer's buffers that are HEAP_BULK on that board are taken from a pool, as there.
#define POOL (512 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];
#endif

static void fresh(void) {
#ifdef SOS_MAIL_PSRAM
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
#endif
    memset(&sh, 0, sizeof(sh));
    memset(&fake, 0, sizeof(fake));
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_init(&fs_mem_backend);
    mkdirs("/var/tmp");
    mkdirs(MAILDIR "/cur");
    mkdirs("/var/mail/1000/_state/work");
    mounted = true;
    card_id = 1;
    while (lock_held())
        mail_lock_release();
    low_memory = no_lookup = false;
    send_room = 0;
    free_kb = 0;
    frames = 0;
    detached = false;
    mail_cmd_called = false;
    n_accounts = n_broken = 0;
    account_append = false;
    accounts[n_accounts++] = ACCOUNT;
    nrecs = nidx = 0;
    state_trash = false;
    state_uv = UV;
    size_rows = 24;
    size_cols = 80;
    term_columns = 0;
    fake_now_us = 1000000;
    tzshow_source(NULL);
    t_reset(24, 80);
    stub_glob_fs_set(NULL);
    fake_imap_free(&reader_imap);
    fake_imap_init(&reader_imap);
    reader_imap.uidvalidity = UV;
    reader_imap_opens = 0;
    reader_reads_per_step = 0;
    reader_net_down = false;
    reader_smtp_reset();
    reader_net_open_fails = false;
    reader_net_write_max = 0;
    shell_init(&sh, &io_ssh, &fake);
    sh.login_uid = OWNER;
    fake.out_len = 0;
    fake.out[0] = '\0';
}

static const char *msg_path(uint32_t uid, unsigned flags, char *out, size_t cap) {
    CHECK(mail_maildir_path(MAILDIR, uid, UV, flags & 0x1f, out, cap));
    return out;
}

static void rec(uint32_t uid, unsigned state, unsigned flags) {
    recs[nrecs++] = (mail_rec_t){.uid = uid, .size = 100, .flags = (uint16_t)flags,
                                 .state = (uint8_t)state};
}

static void idx_add(uint32_t uid) {
    mail_index_rec_t *x = &irecs[nidx++];
    memset(x, 0, sizeof(*x));
    x->uid = uid;
    x->s.has_date = true;
    x->s.date = 1764547200 + 3600 * (int64_t)uid;       // 2025-12-01 00:00 UTC, an hour apart
    snprintf(x->s.from, sizeof(x->s.from), "Ana%u", (unsigned)uid);
    snprintf(x->s.subject, sizeof(x->s.subject), "Subject %u", (unsigned)uid);
}

// The last index record's sender and subject, as another party wrote them.
static void idx_text(const char *from, const char *subject) {
    snprintf(irecs[nidx - 1].s.from, sizeof(irecs[0].s.from), "%s", from);
    snprintf(irecs[nidx - 1].s.subject, sizeof(irecs[0].s.subject), "%s", subject);
}

static void put_message(uint32_t uid, unsigned flags) {
    char path[160], text[512];
    snprintf(text, sizeof(text),
             "From: Ana%u <ana@example.com>\r\nTo: me@example.com\r\nSubject: Subject %u\r\n"
             "Date: Mon, 01 Dec 2025 00:00:00 +0000\r\nMessage-ID: <m%u@example.com>\r\n"
             "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=utf-8\r\n\r\n"
             "Body of message %u\r\nsecond line of %u\r\n",
             (unsigned)uid, (unsigned)uid, (unsigned)uid, (unsigned)uid, (unsigned)uid);
    CHECK_EQ(put_mine(msg_path(uid, flags, path, sizeof(path)), text, strlen(text)), FS_OK);
}

static void write_state(void) {
    static mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    st.n = nrecs;
    st.uidvalidity = state_uv;
    st.trash = state_trash;
    size_t n = mail_fstate_write(&st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK_EQ(put_mine(STATE, buf, n), FS_OK);
}

static void write_index(void) {
    static uint8_t buf[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * MAIL_STATE_MAX];
    mail_index_header_write(buf, UV, nidx);
    for (unsigned i = 0; i < nidx; i++)
        mail_index_rec_write(&irecs[i], buf + MAIL_INDEX_HEADER + (size_t)i * MAIL_INDEX_RECORD);
    CHECK_EQ(put_mine(IDX, buf, MAIL_INDEX_HEADER + (size_t)nidx * MAIL_INDEX_RECORD), FS_OK);
}

// `n` messages, UIDs 1 to n, none read, each with its file and its index record.
static void folder(unsigned n) {
    for (uint32_t u = 1; u <= n; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
        put_message(u, 0);
    }
    write_state();
    write_index();
}

// The state as the card has it now: the record of `uid`, or NULL.
static mail_rec_t *state_rec(uint32_t uid) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    static mail_rec_t r[MAIL_STATE_MAX];
    static mail_fstate_t st;
    size_t n = 0;
    CHECK_EQ(fs_mem_get(STATE, buf, sizeof(buf), &n), FS_OK);
    st = (mail_fstate_t){.cap = MAIL_STATE_MAX, .r = r};
    CHECK(mail_fstate_parse(buf, n, &st) == NULL);
    return mail_fstate_find(&st, uid);
}

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static bool file_of(uint32_t uid) {
    mail_rec_t *r = state_rec(uid);
    char path[160];
    return r && exists(msg_path(uid, mail_rec_name_flags(r), path, sizeof(path)));
}

// --- what is on the screen -------------------------------------------------------------------------

static bool shows(int row, const char *what) {
    return strstr(t_line(row), what) != NULL;
}

// The screen row that holds `what`, or -1.
static int row_with(const char *what) {
    for (int r = 0; r < t_rows; r++)
        if (shows(r, what))
            return r;
    return -1;
}

// The row the cursor (reverse video) is on, or -1.
static int cursor_row(void) {
    for (int r = 0; r < t_rows - 1; r++)
        if (t_rev[r][0] || t_rev[r][1])
            return r;
    return -1;
}

static bool bold(int row) {
    return (t_attr[row][5] & T_BOLD) != 0;
}

static bool dim(int row) {
    return (t_attr[row][5] & T_DIM) != 0;
}

// The card holds (stub_sdcard_gen.c): held now, and given back twice.
extern int stub_holders, stub_bad_releases;

// The screen, for a failing test to show.
__attribute__((unused)) static void dump(void) {
    for (int r = 0; r < t_rows; r++)
        fprintf(stderr, "|%s\n", t_line(r));
}

// The reader's blocks are all back, and nothing holds the card or the mail lock.
static void nothing_left(void) {
    CHECK(!lock_held());
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
}

// `mail` typed at the prompt (or `mail open ...`), the reader's first frame drawn.
static void run_mail(const char *line) {
    char typed[160];
    snprintf(typed, sizeof(typed), "%s\r", line);
    keys(typed);
}

static void quit(void) {
    keys("q");
    CHECK(!shell_raw_mode(&sh));
}

// --- tests ---------------------------------------------------------------------------------------

TEST(mail_opens_the_only_account_with_the_newest_first_and_the_cursor_on_the_first_unread) {
    fresh();
    rec(1, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(2, MAIL_REC_STORED, 0);
    rec(3, MAIL_REC_STORED, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);
    rec(4, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    for (uint32_t u = 1; u <= 4; u++) {
        idx_add(u);
        put_message(u, recs[u - 1].flags);
    }
    write_state();
    write_index();
    run_mail("mail");
    CHECK(shell_raw_mode(&sh));
    CHECK(mail_cmd_called);
    CHECK(shows(0, "Subject 4"));
    CHECK(shows(1, "Subject 3"));
    CHECK(shows(2, "Subject 2"));
    CHECK(shows(3, "Subject 1"));
    CHECK_EQ(row_with("Subject 5"), -1);
    CHECK(shows(0, "Dec  1 04:00"));                    // the date column, in the saved zone
    CHECK(shows(0, "Ana4"));
    CHECK(strncmp(t_line(1), " F  ", 4) == 0);          // flagged, seen
    CHECK(strncmp(t_line(2), "N   ", 4) == 0);          // not seen
    CHECK(!bold(0) && !bold(1) && bold(2) && !bold(3)); // unread is bold
    CHECK_EQ(cursor_row(), 2);                          // the first one not read
    CHECK(shows(t_rows - 1, "work INBOX"));             // the title heads the status row
    CHECK(shows(t_rows - 1, "3/4"));
#ifdef SOS_MAIL_PSRAM
    CHECK(psheap_used_bytes() > 0);                     // the mailbox's block is in the pool
#endif
    quit();
#ifdef SOS_MAIL_PSRAM
    CHECK_EQ(psheap_used_bytes(), 0);                   // and out of it again
#endif
    nothing_left();
}


// The flags a record shows now, with its pending change applied (what `mail list` shows).
static unsigned eff(uint32_t uid) {
    mail_rec_t *r = state_rec(uid);
    CHECK(r != NULL);
    return r ? mail_change_seen_flags(r->flags, r->pending) : 0;
}

// --- reading -------------------------------------------------------------------------------------

TEST(enter_reads_the_message_in_the_pager_and_marks_it_seen_in_the_file_it_renames) {
    fresh();
    folder(3);
    char old_path[160], new_path[160];
    msg_path(3, 0, old_path, sizeof(old_path));
    msg_path(3, IMAP_FLAG_SEEN, new_path, sizeof(new_path));
    CHECK(exists(old_path) && !exists(new_path));
    run_mail("mail");
    keys("\r");
    CHECK(shell_raw_mode(&sh));
    CHECK(shows(1, "From: Ana3"));                      // the render's header block
    CHECK(row_with("Body of message 3") >= 0);
    keys(CTRLL);                                        // (the pager's first status is its help)
    CHECK(shows(t_rows - 1, "work INBOX 1/3"));         // the status row names the message
    CHECK(eff(3) & IMAP_FLAG_SEEN);                     // read: seen, as `mail read` does it
    CHECK(!exists(old_path) && exists(new_path));       // ... and the file under its new name
    CHECK(!lock_held());                                     // the render gave the mail lock back
    char text[4096];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(VIEW0, text, sizeof(text) - 1, &n), FS_OK);
    text[n < sizeof(text) ? n : sizeof(text) - 1] = '\0';
    CHECK(strstr(text, "Body of message 3") != NULL);
    keys("q");                                          // back to the list
    CHECK(shell_raw_mode(&sh));
    CHECK(shows(0, "Subject 3") && !bold(0));           // no longer bold
    CHECK(bold(1) && bold(2));
    keys("q");
    nothing_left();
}

TEST(left_in_the_message_view_goes_back_and_right_in_the_list_reads) {
    fresh();
    folder(3);
    run_mail("mail");
    keys(RIGHT);                                        // the right arrow reads, as Enter
    CHECK(row_with("Body of message 3") >= 0);
    keys(LEFT);                                         // the left arrow is back, not a scroll
    CHECK_EQ(row_with("Body of message 3"), -1);
    CHECK(shows(0, "Subject 3"));
    CHECK(shell_raw_mode(&sh));
    keys("\r");
    keys(RIGHT);                                        // a column to the right, not a way out
    CHECK(shows(t_rows - 1, "work INBOX 1/3"));         // still the message, scrolled sideways
    keys("q");
    keys(LEFT);                                         // in the list, with nothing under it: no-op
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

TEST(the_keys_of_the_message_view_act_in_the_list) {
    fresh();
    folder(4);
    run_mail("mail");
    keys("\r");                                         // 4
    keys("d");                                          // deleted: back to the list, row dim
    CHECK(shell_raw_mode(&sh));
    CHECK_EQ(row_with("Body of message 4"), -1);
    CHECK((state_rec(4)->state & MAIL_REC_DELETE) != 0 && !file_of(4));
    CHECK(dim(0));
    CHECK_EQ(cursor_row(), 1);                          // on to the next, as mutt's d
    keys("\r");                                         // 3
    keys("F");
    CHECK(eff(3) & IMAP_FLAG_FLAGGED);
    CHECK(strncmp(t_line(1), " F", 2) == 0);
    keys("\r");
    keys("N");                                          // 3 again, unread now
    CHECK(!(eff(3) & IMAP_FLAG_SEEN));
    CHECK(bold(1));
    CHECK_EQ(cursor_row(), 1);                          // N and F leave the cursor where it is
    keys("q");
    nothing_left();
}

TEST(j_and_k_read_the_next_and_the_previous_message) {
    fresh();
    folder(4);
    rec(5, MAIL_REC_DELETE, IMAP_FLAG_SEEN);            // a marked row between: skipped
    idx_add(5);
    write_state();
    write_index();
    run_mail("mail");
    CHECK(shows(0, "Subject 5") && dim(0));             // newest first: the marked one on top
    CHECK_EQ(cursor_row(), 1);                          // the first unread, not the marked one
    keys("\r");                                         // 4
    CHECK(row_with("Body of message 4") >= 0);
    keys(CTRLL);
    CHECK(shows(t_rows - 1, "2/5"));
    keys("J");                                          // 3
    CHECK(row_with("Body of message 3") >= 0);
    keys(CTRLL);
    CHECK(shows(t_rows - 1, "3/5"));
    CHECK(eff(3) & IMAP_FLAG_SEEN);                     // read on the way
    keys("K");                                          // 4 again
    CHECK(row_with("Body of message 4") >= 0);
    keys("K");                                          // nothing above but the marked one
    CHECK_EQ(row_with("Body of message"), -1);
    CHECK(shows(t_rows - 1, "no earlier messages"));
    CHECK_EQ(cursor_row(), 1);                          // the cursor is on the message left
    keys("\r");
    keys("J");                                          // 3, 2, 1, then the end
    keys("J");
    keys("J");
    CHECK(row_with("Body of message 1") >= 0);
    keys("J");
    CHECK_EQ(row_with("Body of message"), -1);
    CHECK(shows(t_rows - 1, "no more messages"));
    CHECK_EQ(cursor_row(), 4);                          // on message 1
    keys("q");
    nothing_left();
}

TEST(a_message_that_fails_to_render_says_so_and_leaves_the_lock_free) {
    fresh();
    folder(2);
    char path[160];
    run_mail("mail");
    CHECK_EQ(fs_remove(&FS_SYSTEM, msg_path(2, 0, path, sizeof(path))), FS_OK);
    keys("\r");
    CHECK(shell_raw_mode(&sh));
    CHECK(shows(t_rows - 1, "mail read:"));             // what the render said, on the line
    CHECK_EQ(row_with("Body of message"), -1);
    CHECK(!lock_held());
    keys("j");                                          // and the list goes on
    keys("\r");
    CHECK(row_with("Body of message 1") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}

TEST(ctrl_c_stops_a_render_under_way) {
    fresh();
    folder(2);
    // A body of 400 KB: 100 steps of the render, a pass each.
    char path[160];
    static char big[400 * 1024];
    memset(big, 'x', sizeof(big));
    for (size_t i = 70; i < sizeof(big); i += 71)
        big[i] = '\n';
    static const char head[] = "From: Ana <ana@example.com>\r\nSubject: big\r\n"
                               "Content-Type: text/plain\r\n\r\n";
    static char all[sizeof(big) + sizeof(head)];
    memcpy(all, head, sizeof(head) - 1);
    memcpy(all + sizeof(head) - 1, big, sizeof(big));
    CHECK_EQ(put_mine(msg_path(2, 0, path, sizeof(path)), all, sizeof(all) - 1), FS_OK);
    run_mail("mail");
    poll("\r");
    poll(NULL);
    poll(NULL);
    CHECK(lock_held());                                      // the render holds it while it reads
    CHECK(shows(t_rows - 1, "reading: Ctrl-C stops it"));
    poll("d");                                          // a key of the program's waits
    poll(NULL);
    CHECK(shows(t_rows - 1, "reading: wait, or Ctrl-C stops it"));
    poll(CTRLC);
    settle();
    CHECK(!lock_held());
    CHECK(shell_raw_mode(&sh));
    CHECK(shows(t_rows - 1, "stopped"));
    CHECK_EQ(row_with("xxxxx"), -1);                    // no pager
    keys("\r");                                         // read again, to the end this time
    for (int i = 0; i < 2000 && lock_held(); i++)             // a render of 400 KB takes its passes
        poll(NULL);
    settle();
    CHECK(row_with("xxxxx") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}

TEST(the_session_ending_ends_a_render_and_an_open_message) {
    fresh();
    folder(2);
    static char big[200 * 1024];
    memset(big, 'y', sizeof(big));
    char path[160];
    static const char head[] = "From: Ana <ana@example.com>\r\nSubject: big\r\n"
                               "Content-Type: text/plain\r\n\r\n";
    static char all[sizeof(big) + sizeof(head)];
    memcpy(all, head, sizeof(head) - 1);
    memcpy(all + sizeof(head) - 1, big, sizeof(big));
    CHECK_EQ(put_mine(msg_path(2, 0, path, sizeof(path)), all, sizeof(all) - 1), FS_OK);
    run_mail("mail");
    poll("\r");                                         // the render under way
    poll(NULL);
    CHECK(lock_held());
    shell_end(&sh);
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
    fresh();                                            // and with the message open
    folder(2);
    run_mail("mail");
    keys("\r");
    CHECK(row_with("Body of message 2") >= 0);
    shell_end(&sh);
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
}

TEST(a_message_with_only_its_header_stored_reads_as_mail_read_does_and_stays_unseen) {
    fresh();
    rec(1, MAIL_REC_STORED | MAIL_REC_HEADER_ONLY, 0);
    idx_add(1);
    put_message(1, 0);
    write_state();
    write_index();
    run_mail("mail");
    keys("\r");
    CHECK(row_with("(stored as its header only") >= 0);
    CHECK(row_with("Subject: Subject 1") >= 0 || row_with("Subject 1") >= 0);
    CHECK(!(eff(1) & IMAP_FLAG_SEEN));                  // not marked: the body wasn't read
    keys("q");
    keys("q");
    nothing_left();
}

TEST(a_busy_mail_lock_or_low_memory_says_so_and_changes_nothing) {
    fresh();
    folder(2);
    run_mail("mail");
    CHECK(mail_lock_take());                            // another shell's mail command
    keys("\r");
    CHECK(shows(t_rows - 1, "busy: a mail command is running in another shell"));
    CHECK_EQ(row_with("Body of message"), -1);
    keys("d");
    CHECK(shows(t_rows - 1, "busy: a mail command is running in another shell"));
    CHECK(!(state_rec(2)->state & MAIL_REC_DELETE));
    CHECK(lock_held());                                 // not the reader's to release
    mail_lock_release();
    low_memory = true;
    keys("\r");
    CHECK(shows(t_rows - 1, "not enough free memory to read this message"));
    CHECK(!(eff(2) & IMAP_FLAG_SEEN));                  // refused before anything was changed
    low_memory = false;
    keys("\r");
    CHECK(row_with("Body of message 2") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}


// --- the keys of the list --------------------------------------------------------------------------

TEST(d_marks_the_message_and_moves_on_u_brings_it_back_and_nothing_is_printed) {
    fresh();
    folder(3);
    run_mail("mail");
    size_t out0 = fake.out_len;
    CHECK_EQ(cursor_row(), 0);
    keys("d");                                          // 3 is marked; the cursor goes to 2
    CHECK((state_rec(3)->state & MAIL_REC_DELETE) != 0);
    CHECK(dim(0));
    CHECK_EQ(cursor_row(), 1);
    CHECK(shows(0, "D "));                              // the marked row's flag column
    keys("k");                                          // back up to it
    CHECK(shows(t_rows - 1, "deleted: u undeletes"));   // what the status row says of it
    keys("u");
    CHECK(!(state_rec(3)->state & MAIL_REC_DELETE));
    CHECK(!file_of(3));                                 // the file went with the mark: the next
    CHECK(shows(t_rows - 1, "not on the card: $ fetches it"));    // sync brings it back
    CHECK(!dim(0));
    CHECK_EQ(cursor_row(), 0);                          // u stays
    keys("ju");                                         // nothing to bring back on 2
    CHECK(shows(t_rows - 1, "that message isn't deleted or moved"));
    keys("k");
    keys("G");                                          // the last row: d leaves the cursor on it
    keys("d");
    CHECK((state_rec(1)->state & MAIL_REC_DELETE) != 0);
    CHECK_EQ(cursor_row(), 2);
    CHECK_EQ(fake.out_len, out0);                       // nothing went to the shell's output
    keys("q");
    nothing_left();
}

TEST(n_and_f_toggle_the_flags_and_the_row_shows_them) {
    fresh();
    folder(2);
    run_mail("mail");
    CHECK(bold(0));
    keys("N");                                          // an unread message: read
    CHECK(eff(2) & IMAP_FLAG_SEEN);
    CHECK(!bold(0));
    keys("N");
    CHECK(!(eff(2) & IMAP_FLAG_SEEN));
    CHECK(bold(0));
    keys("F");
    CHECK(eff(2) & IMAP_FLAG_FLAGGED);
    CHECK(strncmp(t_line(0), "NF", 2) == 0);
    keys("F");
    CHECK(!(eff(2) & IMAP_FLAG_FLAGGED));
    CHECK_EQ(cursor_row(), 0);                          // neither moves the cursor
    keys("q");
    nothing_left();
}

TEST(a_marked_row_refuses_the_keys_but_u_in_the_words_the_design_gives) {
    fresh();
    folder(2);
    run_mail("mail");
    keys("dk");                                         // 2 marked, back on it
    keys("N");
    CHECK(shows(t_rows - 1, "deleted: u undeletes"));
    CHECK(!(eff(2) & IMAP_FLAG_SEEN));
    keys("F");
    CHECK(shows(t_rows - 1, "deleted: u undeletes"));
    keys("d");
    CHECK(shows(t_rows - 1, "deleted: u undeletes"));
    keys("\r");                                         // and no reading it
    CHECK(shows(t_rows - 1, "deleted: u undeletes"));
    CHECK_EQ(row_with("Body of message"), -1);
    CHECK(!lock_held() && shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

TEST(a_message_not_on_the_card_says_where_to_fetch_it_and_is_not_read) {
    fresh();
    rec(1, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(2, 0, 0);                                       // known to the index, not fetched
    idx_add(1);
    idx_add(2);
    put_message(1, IMAP_FLAG_SEEN);
    write_state();
    write_index();
    run_mail("mail");
    CHECK_EQ(cursor_row(), 0);
    CHECK(shows(t_rows - 1, "not on the card: $ fetches it"));
    keys("\r");
    CHECK_EQ(row_with("Body of message"), -1);
    CHECK(shows(t_rows - 1, "not on the card: $ fetches it"));
    keys("d");
    CHECK(shows(t_rows - 1, "not on the card: $ fetches it"));
    CHECK(!(state_rec(2)->state & MAIL_REC_DELETE));
    keys("j\r");
    CHECK(row_with("Body of message 1") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}

TEST(a_change_made_elsewhere_refreshes_the_list_and_the_cursor_stays_on_its_message) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("j");                                          // on 2
    CHECK(shows(cursor_row(), "Subject 2"));
    // Two messages arrive (a sync in another shell): the rows move down, the cursor with 2.
    for (uint32_t u = 4; u <= 5; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
        put_message(u, 0);
    }
    write_state();
    write_index();
    keys("F");                                          // a change reloads the list
    CHECK_EQ(row_with("Subject 5"), 0);
    CHECK(shows(cursor_row(), "Subject 2"));
    CHECK(eff(2) & IMAP_FLAG_FLAGGED);
    // The message under the cursor goes (expunged by a sync): the cursor stays by index.
    nrecs = 0;
    nidx = 0;
    folder(1);
    keys("F");
    CHECK(shows(t_rows - 1, "that message is gone"));
    CHECK(shows(0, "Subject 1"));
    CHECK_EQ(row_with("Subject 2"), -1);
    keys("q");
    nothing_left();
}

TEST(a_folder_reset_since_the_list_was_made_refuses_the_change_in_words) {
    fresh();
    folder(2);
    run_mail("mail");
    nrecs = nidx = 0;
    folder(2);
    // The folder's UIDVALIDITY changes under the reader: the state says another one.
    static mail_rec_t one[1];
    (void)one;
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    static mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    st.n = nrecs;
    st.uidvalidity = UV + 1;
    size_t n = mail_fstate_write(&st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK_EQ(put_mine(STATE, buf, n), FS_OK);
    keys("F");
    CHECK(shows(t_rows - 1, "the folder was reset since; the list is refreshed"));
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

TEST(d_in_trash_asks_before_deleting_for_good) {
    fresh();
    state_trash = true;
    folder(2);
    run_mail("mail");
    keys("d");
    CHECK(shows(t_rows - 1, "delete permanently? (y/N)"));
    keys("n");
    CHECK(file_of(2));
    CHECK(!(state_rec(2)->state & MAIL_REC_DELETE));
    keys("d");
    keys("y");
    CHECK((state_rec(2)->state & MAIL_REC_DELETE) != 0);
    CHECK((state_rec(2)->state & MAIL_REC_PERMANENT) != 0);
    keys("q");
    nothing_left();
}

TEST(tab_goes_to_the_next_unread_message_and_says_when_there_is_none) {
    fresh();
    rec(1, MAIL_REC_STORED, 0);
    rec(2, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(3, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(4, MAIL_REC_STORED, 0);
    for (uint32_t u = 1; u <= 4; u++) {
        idx_add(u);
        put_message(u, recs[u - 1].flags);
    }
    write_state();
    write_index();
    run_mail("mail");
    CHECK(shows(cursor_row(), "Subject 4"));
    keys("\t");
    CHECK(shows(cursor_row(), "Subject 1"));
    keys("\t");                                         // wraps to the first one again
    CHECK(shows(cursor_row(), "Subject 4") || shows(cursor_row(), "Subject 1"));
    keys("N");                                          // whichever row it is on is read now
    keys("\t");
    keys("N");
    keys("\t");
    CHECK(shows(t_rows - 1, "no unread messages"));
    keys("q");
    nothing_left();
}

TEST(a_folder_without_messages_says_why_and_still_opens) {
    fresh();
    write_state();                                      // a synced INBOX of no messages
    write_index();
    run_mail("mail");
    CHECK(shell_raw_mode(&sh));
    CHECK(row_with("no messages") >= 0);
    keys("\r");
    keys("d");
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
    fresh();                                            // never synced: INBOX opens empty
    (void)fs_remove(&FS_SYSTEM, STATE);
    run_mail("mail");
    CHECK(shell_raw_mode(&sh));
    CHECK(row_with("not synced yet: $ syncs INBOX") >= 0);
    keys("q");
    nothing_left();
    fresh();                                            // a state that doesn't parse
    CHECK_EQ(put_mine(STATE, "garbage", 7), FS_OK);
    run_mail("mail");
    CHECK(row_with("the folder's state isn't valid; sync it again") >= 0);
    keys("q");
    nothing_left();
}

// --- the command and its refusals ----------------------------------------------------------------

static const char *shell_error(void) {
    return fake.out;
}

TEST(mail_open_names_the_account_and_the_folder_and_refuses_what_it_cannot_open) {
    fresh();
    accounts[n_accounts++] = "home";
    folder(2);
    run_mail("mail open work");
    CHECK(shell_raw_mode(&sh));
    CHECK(shows(0, "Subject 2"));
    CHECK(shows(t_rows - 1, "work INBOX"));
    keys("q");
    nothing_left();
    run_mail("mail open nobody");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: nobody: no such account (mail accounts lists them)"));
    run_mail("mail open Work");                         // names are lower case
    CHECK(!shell_raw_mode(&sh));
    run_mail("mail open work Archive");                 // never synced: opens empty, $ makes it
    CHECK(shell_raw_mode(&sh));
    CHECK(row_with("not synced yet: $ syncs Archive") >= 0);
    keys("q");
    nothing_left();
    run_mail("mail open work INBOX");
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

// The mail of an SOS from before #1230 (the state's form of then): the reader opens nothing of
// it, named or as the only account, and says what to remove, whole. The state stays as it is.
TEST(the_mail_of_an_older_sos_is_not_opened) {
    fresh();
    folder(2);
    static uint8_t was[MAIL_STATE_FILE_MAX], is[MAIL_STATE_FILE_MAX];
    size_t n_was = 0, n_is = 0;
    CHECK_EQ(fs_mem_get(STATE, was, sizeof(was), &n_was), FS_OK);
    was[6] = '1';                                       // "SOSMST1\n"
    CHECK_EQ(put_mine(STATE, was, n_was), FS_OK);
    static const char *const typed[] = {"mail open work", "mail", "mail open work INBOX"};
    for (size_t i = 0; i < sizeof(typed) / sizeof(typed[0]); i++) {
        fake.out_len = 0;
        fake.out[0] = '\0';
        run_mail(typed[i]);
        CHECK(!shell_raw_mode(&sh));
        CHECK(strstr(shell_error(), "work: its mail was stored by an older SOS and is not read: "
                                    "rm -r /var/mail/1000/work /var/mail/1000/_state/work, then "
                                    "mail sync"));
        nothing_left();
    }
    CHECK_EQ(fs_mem_get(STATE, is, sizeof(is), &n_is), FS_OK);
    CHECK(n_is == n_was && !memcmp(is, was, n_was));
    char path[160];
    CHECK(exists(msg_path(1, 0, path, sizeof(path))) && exists(msg_path(2, 0, path, sizeof(path))));
}

// From the list of accounts the refusal is one short line, which fits 80 columns with the
// longest name and says where the full words are: the list cuts its message line at the
// screen's width, and the full words name two paths.
static void other_folder(const char *mapped, unsigned n, unsigned seen);

TEST(the_account_list_says_an_older_soss_mail_in_a_line_that_fits) {
    fresh();
    folder(1);
    accounts[0] = "a234567890123456";                   // the longest name
    accounts[n_accounts++] = "home";
    static uint8_t raw[MAIL_STATE_FILE_MAX];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(STATE, raw, sizeof(raw), &n), FS_OK);   // an empty folder's state will do
    raw[6] = '1';                                       // "SOSMST1\n"
    mkdirs("/var/mail/1000/_state/a234567890123456");
    CHECK_EQ(put_mine("/var/mail/1000/_state/a234567890123456/INBOX.state", raw, n), FS_OK);
    run_mail("mail");
    CHECK(shell_raw_mode(&sh));
    CHECK(row_with("a234567890123456") >= 0 && row_with("home") >= 0);
    keys("\r");                                         // the first
    static const char line[] = "a234567890123456: its mail isn't read: mail sync a234567890123456 "
                               "says why";
    CHECK(sizeof(line) - 1 < 80 && size_cols == 80);
    CHECK(shows(t_rows - 1, line));
    CHECK(shows(0, "a234567890123456"));                // still the list of accounts
    keys("q");
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
    run_mail("mail open a234567890123456");             // on the shell's line: the words, whole
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "a234567890123456: its mail was stored by an older SOS and is not "
                                "read: rm -r /var/mail/1000/a234567890123456 "
                                "/var/mail/1000/_state/a234567890123456, then mail sync"));
    nothing_left();
    accounts[0] = "work";
}

// An account that can't be named this way (another user's, by a user who isn't root; a user who
// doesn't exist; no name) is "no such account", and the store is never asked about an account
// nothing filled in.
TEST(mail_open_of_a_name_that_is_refused_asks_the_store_nothing) {
    fresh();
    folder(2);
    static const char *const typed[] = {"mail open alice/work", "mail open /work",
                                        "mail open nosuchuser/work", "mail open work/"};
    for (size_t i = 0; i < sizeof(typed) / sizeof(typed[0]); i++) {
        store_asked = store_asked_garbage = 0;
        run_mail(typed[i]);
        CHECK(!shell_raw_mode(&sh));
        CHECK(strstr(shell_error(), "no such account (mail accounts lists them)"));
        CHECK_EQ(store_asked, 0u);
        CHECK_EQ(store_asked_garbage, 0u);
        nothing_left();
    }
    run_mail("mail open nobody");                       // a name of the right kind: asked, once
    CHECK(strstr(shell_error(), "mail: nobody: no such account (mail accounts lists them)"));
    CHECK(store_asked >= 1 && store_asked_garbage == 0);
    nothing_left();
}

// A folder whose state is another version of SOS's, in a store that is otherwise this form's:
// its list is empty and says so, in a line that fits; not "sync it again", which can't help.
TEST(a_folder_of_another_version_says_so_in_its_empty_list) {
    fresh();
    folder(2);
    other_folder(".Lists", 2, 0);
    static uint8_t raw[MAIL_STATE_FILE_MAX];
    size_t n = 0;
    CHECK_EQ(fs_mem_get("/var/mail/1000/_state/work/.Lists.state", raw, sizeof(raw), &n), FS_OK);
    for (int form = 0; form < 2; form++) {
        raw[6] = form ? '3' : '1';
        CHECK_EQ(put_mine("/var/mail/1000/_state/work/.Lists.state", raw, n), FS_OK);
        run_mail("mail open work Lists");
        CHECK(shell_raw_mode(&sh));
        CHECK(row_with("stored by another version of SOS and not read by this one: man mail") >= 0);
        CHECK(row_with("sync it again") < 0);
        keys("q");
        nothing_left();
    }
}

TEST(mail_with_no_account_or_a_broken_one_says_so) {
    fresh();
    n_accounts = 0;
    run_mail("mail");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: no mail account (mail add <name>)"));
    fresh();
    n_accounts = 0;
    n_broken = 1;
    run_mail("mail");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "no mail account that works (mail accounts says why)"));
    nothing_left();
}

TEST(mail_refuses_without_a_card_and_when_the_memory_is_short) {
    fresh();
    folder(1);
    mounted = false;
    run_mail("mail");
    CHECK(!shell_raw_mode(&sh));
    CHECK(mounts_asked > 0);
    mounted = true;
    low_memory = true;
    run_mail("mail");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "not enough free memory to open INBOX"));
    low_memory = false;
    nothing_left();
}

TEST(several_accounts_show_their_list_first_and_enter_opens_one) {
    fresh();
    accounts[n_accounts++] = "home";
    folder(2);
    run_mail("mail");
    CHECK(shell_raw_mode(&sh));
    CHECK(row_with("work") >= 0 && row_with("home") >= 0);
    CHECK(shows(t_rows - 1, "mail accounts"));
    keys("\r");                                         // the first: work
    CHECK(shows(0, "Subject 2"));
    CHECK(shows(t_rows - 1, "work INBOX"));
    keys(LEFT);                                         // back to the accounts
    CHECK(row_with("home") >= 0);
    keys("q");                                          // q leaves the reader whole
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
}

// --- the card -----------------------------------------------------------------------------------

TEST(a_card_pulled_out_keeps_the_rows_it_showed_and_touches_nothing) {
    fresh();
    folder(3);
    run_mail("mail");
    mounted = false;
    unsigned calls[FS_MEM_OPS];
    for (int i = 0; i < FS_MEM_OPS; i++)
        calls[i] = fs_mem_calls((fs_mem_op_t)i);
    keys("j");                                          // moves over rows it has
    CHECK(shows(t_rows - 1, "the card isn't mounted"));
    CHECK(shows(0, "Subject 3"));                       // still on the screen
    keys("\r");
    CHECK(shows(t_rows - 1, "the card isn't mounted (sd mount)"));
    keys("d");
    CHECK(shows(t_rows - 1, "the card isn't mounted (sd mount)"));
    keys("N");
    CHECK(shows(t_rows - 1, "the card isn't mounted (sd mount)"));
    for (int i = 0; i < FS_MEM_OPS; i++)
        CHECK_EQ(fs_mem_calls((fs_mem_op_t)i), calls[i]);
    mounted = true;                                     // put back: it works again
    keys("N");
    CHECK(shows(t_rows - 1, "") && (eff(2) & IMAP_FLAG_SEEN));
    keys("q");
    nothing_left();
}

TEST(a_card_replaced_closes_the_reader_with_the_card_layers_words) {
    fresh();
    folder(3);
    run_mail("mail");
    card_id = 2;                                        // another card, mounted
    fake.out_len = 0;
    fake.out[0] = '\0';
    keys("j");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: the card changed"));
    nothing_left();
    fresh();                                            // and during a message
    folder(3);
    run_mail("mail");
    keys("\r");
    card_id = 2;
    fake.out_len = 0;
    fake.out[0] = '\0';
    keys("d");                                          // a key of the list, from the pager
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: the card changed"));
    CHECK(!(state_rec(3)->state & MAIL_REC_DELETE));    // the change was not made on the new card
    nothing_left();
}

// --- narrow and tall screens -------------------------------------------------------------------

TEST(the_rows_follow_the_width_the_date_goes_first_then_the_sender_shortens) {
    fresh();
    folder(3);
    run_mail("mail");
    resize(24, 100);
    CHECK(shows(0, "Dec  1 03:00") && shows(0, "Ana3") && shows(0, "Subject 3"));
    resize(24, 40);                                     // the date goes first
    CHECK(!shows(0, "Dec") && shows(0, "Ana3") && shows(0, "Subject 3"));
    CHECK(strncmp(t_line(2), "N ", 2) == 0);            // the flags stay
    resize(24, 20);                                     // the subject is what is left, cut
    CHECK(shows(0, "Subject") && !shows(0, "Dec"));
    CHECK(shell_raw_mode(&sh));
    CHECK_EQ(cursor_row(), 0);
    keys("\r");                                         // the pager at 20 columns
    CHECK(row_with("Body of") >= 0);
    keys("q");
    resize(24, 100);                                    // and wide again
    CHECK(shows(0, "Dec  1 03:00"));
    keys("q");
    nothing_left();
}

// A terminal at its tallest (#1404: the rows below the 64th showed no summary). With PSRAM the
// list takes every row and each has its summary, at the top of the folder and at its end.
// Without it (the Pico 2 W) the reader's screens stop at 65 rows, the ones its 64 summaries
// cover and the status row, and the terminal below them stays blank: the list, a message on top
// of it, and the list again.
TEST(a_tall_terminal_is_all_used_with_psram_and_65_rows_of_it_without) {
    fresh();
    folder(300);
    run_mail("mail");
    resize(SCREEN_ROWS_MAX, 80);
#ifdef SOS_MAIL_PSRAM
    const int rows = SCREEN_ROWS_MAX - 1;               // the last one is the status row
#else
    const int rows = 64;
#endif
    char top[24], last[24];
    for (int r = 0; r < rows; r++)
        CHECK(shows(r, "Subject") && !shows(r, "summary"));
    snprintf(last, sizeof(last), "Subject %d", 301 - rows);
    CHECK(shows(0, "Subject 300") && shows(rows - 1, last));
    CHECK(shows(rows, "work INBOX") && shows(rows, "1/300"));   // the status row, under the list
    for (int r = rows + 1; r < SCREEN_ROWS_MAX; r++)
        CHECK(t_line(r)[strspn(t_line(r), " ")] == '\0');       // nothing below it
    keys("G");                                          // the oldest message on the last row
    for (int r = 0; r < rows; r++)
        CHECK(shows(r, "Subject") && !shows(r, "summary"));
    snprintf(top, sizeof(top), "Subject %d", rows);
    CHECK(shows(0, top) && shows(rows - 1, "Ana1 "));
    keys("k");                                          // a row up: the same screen, no row lost
    CHECK(shows(0, top) && shows(rows - 1, "Ana1 ") && cursor_row() == rows - 2);
    keys("\r");                                         // a message: the same rows of the terminal
    CHECK(row_with("Body of message 2") >= 0);
    for (int r = rows + 1; r < SCREEN_ROWS_MAX; r++)
        CHECK(t_line(r)[strspn(t_line(r), " ")] == '\0');
    keys("q");
    CHECK(shows(0, top) && shows(rows, "work INBOX"));
    resize(24, 80);
    CHECK(shows(23, "work INBOX"));                     // a terminal under the limit: all of it
    keys("q");
    nothing_left();
}

TEST(a_detached_session_goes_on_reading_without_drawing_and_draws_again_when_back) {
    fresh();
    folder(2);
    run_mail("mail");
    detached = true;                                    // the SSH channel is gone, the job stays
    unsigned seen = frames;
    keys("\r");
    CHECK(!lock_held());                                     // the render finished and let go
    CHECK(eff(2) & IMAP_FLAG_SEEN);
    CHECK_EQ(frames, seen);                             // nothing was drawn meanwhile
    detached = false;
    keys(CTRLL);                                        // the terminal is back
    CHECK(frames > seen);
    CHECK(row_with("Body of message 2") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}

// --- `$` and `s`: the sync and the move, against the fake IMAP server ---------------------------

static void server_add(uint32_t uid);

// Messages in the folder's Maildir on the card.
static unsigned count_cur(void) {
    fs_dir_t d;
    static fs_stat_t fi;
    unsigned n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur"), FS_OK);
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// The server holds messages 1..n as the card's folder(n) does, "Subject <uid>", every one unseen,
// and a folder to move to.
static void server(unsigned n) {
    fake_imap_free(&reader_imap);
    fake_imap_init(&reader_imap);
    reader_imap.uidvalidity = UV;
    reader_imap.caps = FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS | FAKE_CAP_SPECIALUSE;
    CHECK(fake_imap_add_box(&reader_imap, "Archive", false) != NULL);
    for (uint32_t u = 1; u <= n; u++)
        server_add(u);
}

static void server_add(uint32_t uid) {
    char subject[32], id[40];
    snprintf(subject, sizeof(subject), "Subject %u", (unsigned)uid);
    snprintf(id, sizeof(id), "<m%u@example.com>", (unsigned)uid);
    fake_imap_add_id(&reader_imap, uid, 0, subject, id);
}

// Passes until the reader's job has ended (the lock is the job's, so it tells), then the ones the
// end sets going.
static void job_ends(void) {
    for (int i = 0; i < 20000 && lock_held(); i++)
        poll(NULL);
    CHECK(!lock_held());
    settle();
}

// The bottom row says `what` (a message or the status).
static bool says(const char *what) {
    bool ok = shows(t_rows - 1, what);
    if (!ok) {
        printf("expected on the bottom row: %s\n", what);
        dump();
    }
    return ok;
}

// The sync of a folder the card has (messages 1..3) while the server has two more.
TEST(a_sync_brings_new_mail_above_and_the_cursor_stays_on_its_message) {
    fresh();
    folder(3);
    server(5);
    reader_reads_per_step = 1;                          // many passes: the list is used meanwhile
    run_mail("mail");
    size_t out0 = fake.out_len;
    keys("j");                                          // on Subject 2
    CHECK_EQ(cursor_row(), 1);
    CHECK(shows(1, "Subject 2"));
    poll("$");
    poll(NULL);
    CHECK(lock_held());                                 // the job's
    CHECK(says("syncing"));                             // the progress is the status row
    poll("j");                                          // the list moves while it runs...
    poll(NULL);
    CHECK(shows(cursor_row(), "Subject 1"));
    poll("\r");                                         // ...but opens nothing on top
    poll(NULL);
    CHECK(says("syncing: wait, or Ctrl-C stops it"));
    CHECK_EQ(row_with("Body of message"), -1);
    poll("k");
    CHECK(lock_held());
    job_ends();
    CHECK(says("INBOX: 2 new"));
    CHECK(shows(0, "Subject 5") && shows(1, "Subject 4") && shows(2, "Subject 3"));
    CHECK(shows(3, "Subject 2") && shows(4, "Subject 1"));
    CHECK(shows(cursor_row(), "Subject 2"));            // by UID, on the same screen row it was
    CHECK_EQ(cursor_row(), 3);
    CHECK_EQ(count_cur(), 5u);
    CHECK_EQ(fake.out_len, out0);                       // nothing reached the terminal
    keys("d");                                          // the reader is usable at once
    CHECK(shows(3, "D"));
    keys("q");
    nothing_left();
}

TEST(a_message_gone_from_the_server_goes_and_the_list_says_so) {
    fresh();
    folder(3);
    server(3);
    fake_imap_drop(&reader_imap, 3);
    run_mail("mail");
    CHECK(shows(0, "Subject 3"));                       // the cursor is on it
    keys("$");
    job_ends();
    CHECK(says("the message you were on is gone; INBOX: 0 new, 1 removed"));
    CHECK(row_with("Subject 3") < 0);
    CHECK(shows(0, "Subject 2") && shows(1, "Subject 1"));
    CHECK_EQ(cursor_row(), 0);                          // the same index
    keys("q");
    nothing_left();
}

TEST(a_folder_never_synced_is_filled_by_the_sync_inbox_and_another) {
    fresh();
    server(3);
    run_mail("mail");
    CHECK(row_with("not synced yet: $ syncs INBOX") >= 0);
    keys("$");
    job_ends();
    CHECK(says("INBOX: 3 new"));
    CHECK(shows(0, "Subject 3") && shows(2, "Subject 1"));
    CHECK_EQ(cursor_row(), 0);                          // on the first unread
    keys("q");
    nothing_left();
    fresh();                                            // a folder that isn't INBOX
    server(2);
    run_mail("mail open work Archive");
    CHECK(shell_raw_mode(&sh));
    CHECK(row_with("not synced yet: $ syncs Archive") >= 0);
    keys("$");
    job_ends();
    CHECK(says("Archive: 2 new"));
    CHECK(shows(0, "Subject 2") && shows(1, "Subject 1"));
    keys("j" "d");                                      // changes go to that folder's state
    CHECK(shows(1, "D"));
    keys("q");
    run_mail("mail open work INBOX");
    CHECK(row_with("not synced yet: $ syncs INBOX") >= 0);    // and not to INBOX's
    keys("q");
    nothing_left();
}

TEST(ctrl_c_stops_a_sync_wherever_it_is_and_the_lock_and_the_list_are_free) {
    static const int passes[] = {0, 1, 3, 8, 20, 26, 30, 34, 38, 42, 120};
    for (unsigned k = 0; k < sizeof(passes) / sizeof(passes[0]); k++) {
        fresh();
        folder(2);
        server(8);
        reader_reads_per_step = 1;                      // a sync of many passes
        run_mail("mail");
        poll("$");
        for (int i = 0; i < passes[k]; i++)
            poll(NULL);
        bool running = lock_held();
        keys(CTRLC);
        CHECK(!lock_held());
        if (running)
            CHECK(says("sync stopped; what it downloaded is kept"));
        CHECK(shell_raw_mode(&sh));
        if (count_cur() > 2) {                          // what it had downloaded is on the list,
            char top[16];                               // from the index a stopped sync leaves
            snprintf(top, sizeof(top), "Subject %u", count_cur());
            CHECK(shows(0, top));
        }
        keys("j");                                      // the reader is usable
        keys("k");
        CHECK(!lock_held());
        reader_reads_per_step = 0;
        keys("$");                                      // and the next sync finishes the folder
        job_ends();
        CHECK(says("INBOX:"));
        CHECK(shows(0, "Subject 8") && shows(7, "Subject 1"));
        keys("q");
        nothing_left();
    }
}

TEST(a_sync_with_the_lock_taken_or_no_network_or_no_memory_says_why_and_changes_nothing) {
    fresh();
    folder(2);
    server(4);
    run_mail("mail");
    CHECK(mail_lock_take());                            // another shell's mail command
    keys("$");
    CHECK(says("busy: a mail command is running in another shell"));
    CHECK(lock_held());                                 // still theirs
    mail_lock_release();
    CHECK_EQ(reader_imap_opens, 0u);
    reader_net_down = true;                             // no network
    keys("$");
    job_ends();
    CHECK(says("connection refused"));
    CHECK(!lock_held());
    CHECK(row_with("Subject 3") < 0);
    reader_net_down = false;
    low_memory = true;                                  // no memory: the sync's own sentence
    keys("$");
    job_ends();
    CHECK(says("not enough free memory"));
    CHECK(!lock_held());
    CHECK_EQ(reader_imap_opens, 1u);                    // the network attempt, and nothing since
    low_memory = false;
    keys("$");                                          // all of it is fine afterwards
    job_ends();
    CHECK(says("INBOX: 2 new"));
    keys("q");
    nothing_left();
}

TEST(s_moves_the_message_by_uid_though_the_list_has_been_renumbered_under_the_reader) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    size_t out0 = fake.out_len;
    keys("j");                                          // on Subject 2 (the message, UID 2)
    CHECK(shows(cursor_row(), "Subject 2"));
    // Another shell's sync brings two newer messages: every number `mail list` shows has changed
    // by two, and this reader hasn't looked yet.
    for (uint32_t u = 4; u <= 5; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
        put_message(u, 0);
    }
    write_state();
    write_index();
    keys("s");
    CHECK(says("Move to folder:"));
    keys("Archive\r");
    job_ends();
    CHECK(says("moved to Archive"));
    CHECK(state_rec(2)->state & MAIL_REC_MOVE);         // message 2, by its UID
    CHECK(!(state_rec(3)->state & MAIL_REC_MOVE) && !(state_rec(1)->state & MAIL_REC_MOVE));
    CHECK(shows(3, "Subject 2") && shows(3, "N  M") && dim(3));     // it waits for the sync
    CHECK(shows(0, "Subject 5") && shows(4, "Subject 1"));   // and the other shell's mail is here
    CHECK_EQ(cursor_row(), 4);
    CHECK(!lock_held());
    CHECK_EQ(fake.out_len, out0);
    keys("$");                                          // the next sync does it on the server
    job_ends();
    CHECK(says("INBOX:") && strstr(t_line(t_rows - 1), "1 moved"));
    CHECK_EQ(reader_imap.nops, 1u);
    CHECK_EQ(reader_imap.ops[0].uid, 2u);
    CHECK(!strcmp(reader_imap.ops[0].to, "Archive"));
    CHECK(row_with("Subject 2") < 0);                   // sent: the row is gone
    keys("q");
    nothing_left();
}

TEST(s_from_the_message_view_asks_in_the_list_and_remembers_the_folder) {
    fresh();
    folder(3);
    server(3);
    run_mail("mail");
    keys("\r");                                         // read Subject 3
    CHECK(row_with("Body of message 3") >= 0);
    keys("s");                                          // the pager closes, the list asks
    CHECK(says("Move to folder:"));
    keys("Archive\r");
    job_ends();
    CHECK(says("moved to Archive"));
    CHECK(state_rec(3)->state & MAIL_REC_MOVE);
    CHECK(shows(0, "Subject 3") && shows(1, "Subject 2"));
    CHECK_EQ(cursor_row(), 1);
    keys("s");                                          // the last answer is there to accept
    CHECK(says("Move to folder: Archive"));
    keys("\x03");                                       // Ctrl-C: nothing is moved
    CHECK(!(state_rec(2)->state & MAIL_REC_MOVE));
    CHECK(!lock_held());
    keys("q");
    nothing_left();
}

TEST(a_move_that_is_refused_says_so_and_the_row_stays) {
    fresh();
    folder(3);
    server(3);
    run_mail("mail");
    keys("d" "k" "s");                                  // a marked row isn't moved either
    CHECK(says("deleted: u undeletes"));
    keys("j");
    keys("sNowhere\r");                                 // a folder the server doesn't list
    job_ends();
    CHECK(says("no such folder on the server"));
    CHECK(shows(0, "Subject 3"));
    CHECK(!(state_rec(2)->state & MAIL_REC_MOVE));
    keys("s" ERASE "INBOX\r");                          // the folder it is in (the last answer is
                                                        // there to mend a mistake in)
    job_ends();
    CHECK(says("that's the folder the message is in"));
    keys("s" ERASE "\r");                               // no name
    CHECK(says("no folder given"));
    CHECK(!lock_held());
    // The folder was reset (another shell's sync) between `s` and the answer.
    keys("s");
    CHECK(says("Move to folder:"));
    state_uv = UV + 1;
    write_state();
    keys(ERASE "Archive\r");
    job_ends();
    CHECK(says("the folder was reset since"));
    CHECK(!lock_held());
    keys("q");
    nothing_left();
}

TEST(the_session_ending_or_q_ends_a_running_sync_and_a_move_and_leaves_the_lock_free) {
    for (int how = 0; how < 3; how++) {                 // the session ends, q, Ctrl-C in a move
        fresh();
        folder(2);
        server(8);
        reader_reads_per_step = 1;
        run_mail("mail");
        if (how == 2) {
            poll("sArchive\r");
            poll(NULL);
        } else {
            poll("$");
            for (int i = 0; i < 28; i++)                // some of it downloaded
                poll(NULL);
        }
        CHECK(lock_held());
        if (how == 0) {
            shell_end(&sh);
            CHECK(!shell_raw_mode(&sh));
        } else if (how == 1) {
            keys("q");                                  // the list closes, the sync is ended
            CHECK(!shell_raw_mode(&sh));
        } else {
            keys(CTRLC);
            CHECK(shell_raw_mode(&sh));
            CHECK(says("stopped"));
            CHECK(shows(0, "Subject 2"));               // nothing moved
            CHECK(!(state_rec(2)->state & MAIL_REC_MOVE));
            keys("q");
        }
        nothing_left();
        if (how < 2)
            CHECK(count_cur() > 2);                     // what it downloaded stays on the card
    }
}

TEST(a_sync_goes_on_while_the_session_is_detached_and_its_result_is_there_on_attach) {
    fresh();
    folder(2);
    server(4);
    run_mail("mail");
    poll("$");
    detached = true;
    unsigned seen = frames;
    job_ends();
    CHECK_EQ(frames, seen);                             // nothing drawn while away
    detached = false;
    keys(CTRLL);
    CHECK(frames > seen);
    CHECK(shows(0, "Subject 4"));                       // the list is as the sync left it
    keys("q");
    nothing_left();
}

TEST(a_card_pulled_out_or_replaced_during_a_sync_ends_it_and_the_reader_says_so) {
    fresh();
    folder(2);
    server(8);
    reader_reads_per_step = 1;
    run_mail("mail");
    poll("$");
    for (int i = 0; i < 10; i++)
        poll(NULL);
    mounted = false;                                    // out: the sync fails on its own
    job_ends();
    CHECK(says("INBOX: 6 new"));                        // the job's own end, said
    CHECK(shows(0, "Subject 2") && row_with("Subject 8") < 0);    // the rows stay: nothing is read
    CHECK(!lock_held());
    mounted = true;
    fake_now_us += 3000000;
    settle();                                           // the card is back: the list is read again
    CHECK(shows(0, "Subject 8"));
    keys("$");                                          // back: the same card, a sync works
    job_ends();
    CHECK(says("INBOX:"));
    reader_reads_per_step = 1;
    poll("$");
    for (int i = 0; i < 10; i++)
        poll(NULL);
    card_id = 2;                                        // another card
    job_ends();
    CHECK(!shell_raw_mode(&sh) || says("the card changed"));
    card_id = 1;
    if (shell_raw_mode(&sh))
        keys("q");
    stub_bad_releases = 0;                              // the sync's holds ended on a card that
    nothing_left();                                     // wasn't there: the stub counts those
}

TEST(a_delete_marked_in_the_reader_is_pushed_by_the_sync_and_an_undelete_downloads_again) {
    fresh();
    folder(3);
    server(3);
    CHECK(fake_imap_add_box(&reader_imap, "Trash", true) != NULL);
    run_mail("mail");
    keys("d");                                          // Subject 3: its file goes, the row is dim
    CHECK(dim(0) && !file_of(3));
    keys("$");
    job_ends();
    CHECK(says("INBOX: 0 new") && strstr(t_line(t_rows - 1), "1 moved to Trash"));
    CHECK_EQ(reader_imap.nops, 1u);
    CHECK_EQ(reader_imap.ops[0].uid, 3u);
    CHECK(!strcmp(reader_imap.ops[0].to, "Trash"));
    CHECK(row_with("Subject 3") < 0);                   // nothing of it is left to undelete
    keys("dk");                                         // Subject 2 now: marked, then undeleted
    CHECK(dim(0) || dim(1));
    keys("u");
    CHECK(row_with("not on the card: $ fetches it") >= 0);
    CHECK_EQ(count_cur(), 1u);
    keys("$");                                          // the next sync downloads it again
    job_ends();
    CHECK(says("INBOX: 1 new"));
    CHECK_EQ(count_cur(), 2u);
    CHECK(row_with("not on the card") < 0);
    keys("q");
    nothing_left();
}

// --- what the review asked for ---------------------------------------------------------------------

TEST(h_in_the_message_view_opens_the_page_of_keys_and_goes_back_to_the_message) {
    fresh();
    folder(2);
    run_mail("mail");
    keys("\r");
    keys("h");
    CHECK(shows(0, "In the list of messages") && row_with("In a message") > 0);
    CHECK(shows(t_rows - 1, "mail keys"));
    keys("d");                                          // no key of the page's: nothing is deleted
    CHECK(!(state_rec(2)->state & MAIL_REC_DELETE));
    keys("q");
    CHECK(row_with("Body of message 2") >= 0);          // still the message
    keys("?");
    CHECK(shows(t_rows - 1, "mail keys"));
    keys(LEFT);
    CHECK(row_with("Body of message 2") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}

TEST(h_and_the_question_mark_in_the_list_open_the_page_of_keys_in_an_empty_one_too) {
    fresh();
    folder(2);
    run_mail("mail");
    keys("h");
    CHECK(shows(0, "In the list of messages"));
    keys("G");                                          // it scrolls, being a list
    CHECK(row_with("In the folders") >= 0);
    keys("\r");                                         // and any way out goes back
    CHECK(shows(0, "Subject 2"));
    CHECK_EQ(cursor_row(), 0);
    keys("?");
    CHECK(shows(0, "In the list of messages"));
    keys("h");
    CHECK(shows(0, "Subject 2"));
    keys("q");
    nothing_left();
    fresh();
    (void)fs_remove(&FS_SYSTEM, STATE);
    run_mail("mail");
    keys("h");
    CHECK(shows(0, "In the list of messages"));
    keys("q");
    CHECK(row_with("not synced yet") >= 0);
    keys("q");
    nothing_left();
}

TEST(dollar_in_the_message_view_closes_it_and_syncs_the_folder) {
    fresh();
    folder(3);
    server(5);
    reader_reads_per_step = 1;
    run_mail("mail");
    keys("\r");
    CHECK(row_with("Body of message 3") >= 0);
    poll("$");
    poll(NULL);
    CHECK(lock_held());                                 // the sync's
    CHECK_EQ(row_with("Body of message 3"), -1);
    CHECK(says("syncing"));
    job_ends();
    CHECK(says("INBOX: 2 new"));
    CHECK(shows(0, "Subject 5"));
    CHECK(shows(cursor_row(), "Subject 3"));            // still on the message that was open
    keys("q");
    nothing_left();
    // Another shell has the lock: said in the list, nothing else done.
    fresh();
    folder(2);
    run_mail("mail");
    keys("\r");
    CHECK(mail_lock_take());
    keys("$");
    CHECK(says("busy"));
    CHECK_EQ(row_with("Body of message"), -1);
    mail_lock_release();
    keys("q");
    nothing_left();
}

// `mail sync work INBOX` typed in another shell, run to its end; the reader's gets no pass.
static void another_shell_syncs_for(const char *report) {
    static shell_t other;
    static fake_t term;
    static const char line[] = "mail sync work INBOX\r";
    memset(&other, 0, sizeof(other));
    memset(&term, 0, sizeof(term));
    shell_init(&other, &io_ssh, &term);
    other.login_uid = OWNER;
    uint32_t before = mail_sync_count();
    term.in = line;
    term.in_len = sizeof(line) - 1;
    for (int i = 0; i < 20000 && mail_sync_count() == before; i++) {
        fake_now_us += 5000;
        reader_net_step();
        shell_poll(&other);
    }
    CHECK_EQ(mail_sync_count(), before + 1);
    for (int i = 0; i < 10; i++)
        shell_poll(&other);
    CHECK(strstr(term.out, report) != NULL);
    CHECK(!lock_held());
    shell_end(&other);
}

static void another_shell_syncs(void) {
    another_shell_syncs_for("2 new");
}

// The longest an idle view waits for its next step (fshost.h), then the passes that sets going.
static void idle(void) {
    fake_now_us += FSHOST_IDLE_US;
    settle();
}

// --- the folder browser: c ---------------------------------------------------------------------------

#define STATES "/var/mail/1000/_state/work"
#define FLIST  STATES "/server-folders"

// A folder on the card besides INBOX: `mapped`'s state file, `n` messages of which the oldest
// `seen` are read, with their files.
static void other_folder(const char *mapped, unsigned n, unsigned seen) {
    static mail_rec_t r[64];
    static uint8_t buf[MAIL_STATE_HEADER + 64 * MAIL_STATE_RECORD];
    mail_fstate_t st = {.uidvalidity = UV, .uidnext = n + 1, .cap = 64, .r = r, .n = n};
    char path[320], dir[200];
    snprintf(dir, sizeof(dir), MAILDIR "/%s/cur", mapped);
    mkdirs(dir);
    for (uint32_t i = 0; i < n; i++) {
        unsigned fl = i < seen ? IMAP_FLAG_SEEN : 0;
        r[i] = (mail_rec_t){.uid = i + 1, .size = 10, .state = MAIL_REC_STORED,
                            .flags = (uint16_t)fl};
        char text[160];
        snprintf(text, sizeof(text), "From: Bob <bob@example.com>\r\nSubject: Other %u\r\n\r\n"
                 "Body of other %u\r\n", (unsigned)i + 1, (unsigned)i + 1);
        snprintf(dir, sizeof(dir), MAILDIR "/%s", mapped);
        CHECK(mail_maildir_path(dir, i + 1, UV, fl, path, sizeof(path)));
        CHECK_EQ(put_mine(path, text, strlen(text)), FS_OK);
    }
    size_t len = mail_fstate_write(&st, buf, sizeof(buf));
    CHECK(len > 0);
    snprintf(path, sizeof(path), STATES "/%s.state", mapped);
    CHECK_EQ(put_mine(path, buf, len), FS_OK);
}

static void folder_list(const char *lines) {
    char text[2048];
    snprintf(text, sizeof(text), "SOSFLD1\n%s", lines);
    CHECK_EQ(put_mine(FLIST, text, strlen(text)), FS_OK);
}

TEST(c_lists_the_folders_with_their_counts_and_enter_opens_one_in_place) {
    fresh();
    folder(3);
    other_folder(".Archive", 5, 3);
    other_folder(".Zeta", 2, 2);
    folder_list("0008 2f Later\n0001 2f Holder\n0008 2f Zeta\n0808 2f bin\n0008 2f INBOX\n"
                "0008 2f Archive\n0008 2f Entw&APw-rfe\n");
    run_mail("mail");
    CHECK(says("3 unread"));
    size_t used = heap_tag_used(HEAP_MAIL);
    keys("c");
    CHECK(shows(t_rows - 1, "work folders"));
    CHECK(shows(0, "     3     3  INBOX"));
    CHECK(shows(1, "     2     5  Archive"));
    CHECK(shows(2, "           2  Zeta"));              // on the card first, then the others
    CHECK(shows(3, "  not synced  bin  (trash)"));
    CHECK(shows(4, "  not synced  Entw\xc3\xbcrfe"));
    CHECK(shows(5, "  not synced  Later"));
    CHECK_EQ(row_with("Holder"), -1);                   // holds only folders
    CHECK(bold(1) && !bold(2) && !bold(3));
    CHECK_EQ(cursor_row(), 0);                          // the open folder
    keys("j\r");
    CHECK(shows(t_rows - 1, "work Archive"));
    CHECK(says("2 unread"));
    CHECK(shows(cursor_row(), "N"));                    // the first unread
    CHECK_EQ(cursor_row(), 0);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), used);           // the same memory
    keys("\r");
    CHECK(row_with("Body of other 5") >= 0);
    keys("c");                                          // from a message: it closes first
    CHECK(shows(cursor_row(), "Archive"));
    CHECK(shows(1, "     1     5  Archive"));
    keys(LEFT);
    CHECK(shows(t_rows - 1, "work Archive"));
    keys("c/later\r");                                  // the list's own search
    CHECK(shows(cursor_row(), "Later"));
    keys("\r");
    CHECK(row_with("not synced yet: $ syncs Later") >= 0);
    CHECK(shows(t_rows - 1, "work Later"));
    keys("cg" RIGHT);
    CHECK(shows(t_rows - 1, "work INBOX"));
    CHECK(shows(0, "Subject 3"));
    keys("cq");
    CHECK(shows(0, "Subject 3"));
    keys("ch");
    CHECK(says("Enter opens the folder"));
    keys("q");
    keys("q");
    nothing_left();
}

TEST(a_folder_of_another_delimiter_is_synced_from_the_browser_and_answered) {
    fresh();
    folder(2);
    server(2);
    reader_imap.delim = ':';
    CHECK(fake_imap_add_box(&reader_imap, "Work:2024", false) != NULL);
    run_mail("mail");
    keys("c");                                          // no list yet: INBOX alone
    CHECK(shows(0, "INBOX") && !shows(1, "Work"));
    keys("$");                                          // the browser's: goes there and syncs
    job_ends();
    CHECK(says("INBOX: 0 new"));
    keys("c");
    CHECK(shows(1, "  not synced  Archive") && shows(2, "  not synced  Work:2024"));
    keys("jj$");
    job_ends();
    CHECK(says("Work:2024: 2 new"));
    CHECK(exists(STATES "/.Work.2024.state"));
    CHECK(row_with("Subject 2") >= 0);
    keys("r");                                          // the reply finds the folder too
    settle();
    CHECK(!shows(t_rows - 1, "hasn't been synced"));
    CHECK(row_with("> Body of message 2") >= 0 || row_with("Re: Subject 2") >= 0);
    keys("\x11");
    keys("q");
    nothing_left();
}

TEST(a_folder_not_in_the_list_opens_and_says_what_it_cannot_do) {
    fresh();                                            // no list on the card at all
    folder(1);
    other_folder(".Old.Stuff", 2, 0);
    run_mail("mail");
    keys("c");
    CHECK(shows(1, "     2     2  Old/Stuff"));
    keys("j$");                                         // its server's name isn't known
    CHECK(says("not in the server's folder list: sync INBOX first"));
    CHECK(shows(1, "Old/Stuff"));
    keys("\r");
    CHECK(shows(t_rows - 1, "work Old/Stuff"));
    keys("$");
    CHECK(says("not in the server's folder list: sync INBOX first"));
    CHECK_EQ(reader_imap_opens, 0u);
    keys("N");                                          // it may be there: changes are kept
    CHECK(!shows(t_rows - 1, "the server doesn't have"));
    keys("q");
    nothing_left();

    // A list that isn't whole says no more than none; a whole one says that the folder is gone.
    for (int whole = 0; whole < 2; whole++) {
        fresh();
        folder(1);
        other_folder(".Old.Stuff", 2, 0);
        folder_list(whole ? "0008 2f INBOX\n" : "0008 2f INBOX\n+\n");
        run_mail(whole ? "mail open work Old/Stuff" : "mail");
        if (!whole)
            keys("cj\r");
        CHECK(shows(t_rows - 1, "work Old/Stuff"));
        CHECK(says("2 unread"));
        static const char *const change[] = {"d", "N", "F", "s"};
        for (unsigned k = 0; whole && k < 4; k++) {
            keys(change[k]);
            CHECK(says("the server doesn't have this folder any more"));
        }
        keys("\r");
        CHECK(row_with("Body of other 2") >= 0);
        keys("q");
        CHECK(says(whole ? "2 unread" : "1 unread"));   // reading leaves no change either
        keys("q");
        nothing_left();
    }
}

// The saved list is there and can't be read: never taken for "no list". Nothing is guessed, and
// nothing changed in a folder the server may not have (it could be a message's only copy).
TEST(a_folder_list_that_cannot_be_read_refuses_and_is_asked_again) {
    fresh();
    folder(1);
    other_folder(".Old.Stuff", 2, 0);
    server(1);
    folder_list("0008 2f INBOX\n");
    run_mail("mail");
    keys("c");
    no_lookup = true;
    keys("j\r");
    CHECK(says("the saved folder list can't be read now"));
    CHECK(shows(1, "Old/Stuff"));                       // still in the browser
    no_lookup = false;
    keys("\r");
    CHECK(shows(t_rows - 1, "work Old/Stuff"));
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);                 // the browser's own read of it
    keys("c");
    CHECK(says("the saved folder list can't be read now"));
    CHECK(shows(t_rows - 1, "the saved") && shows(0, "N"));
    keys("c");
    CHECK(shows(t_rows - 1, "work folders"));
    keys("q");
    no_lookup = true;                                   // and `$` where the browser went
    another_shell_syncs_for("INBOX");
    idle();
    unsigned opens = reader_imap_opens;
    keys("$");
    CHECK(says("the saved folder list can't be read now"));
    CHECK_EQ(reader_imap_opens, opens);
    keys("q");
    nothing_left();

    fresh();                                            // a directory in its place is no list
    folder(1);
    other_folder(".Old.Stuff", 2, 0);
    mkdirs(FLIST);
    run_mail("mail open work Old/Stuff");
    CHECK(shows(t_rows - 1, "work Old/Stuff"));
    keys("c");
    CHECK(shows(1, "Old/Stuff"));
    keys("q");
    keys("q");
    nothing_left();

    fresh();
    folder(1);
    other_folder(".Old.Stuff", 2, 0);
    server(1);
    folder_list("0008 2f INBOX\n");
    run_mail("mail open work Old/Stuff");
    no_lookup = true;
    another_shell_syncs_for("INBOX");                   // its LIST has no such folder
    idle();
    static const char *const change[] = {"d", "N", "F", "s"};
    for (unsigned k = 0; k < 4; k++) {
        keys(change[k]);
        CHECK(says("the saved folder list can't be read now"));
    }
    keys("\r");
    CHECK(row_with("Body of other 2") >= 0);
    keys("q");
    CHECK(says("2 unread"));                            // reading left no mark
    no_lookup = false;
    keys("d");                                          // asked again
    CHECK(says("the server doesn't have this folder any more"));
    keys("q");
    nothing_left();

    fresh();                                            // and `mail open` guesses nothing
    folder(1);
    other_folder(".a.b", 1, 0);
    folder_list("0008 2f a.b\n0008 2f a/b\n");
    no_lookup = true;
    run_mail("mail open work a.b");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(fake.out, "the saved folder list can't be read now") != NULL);
    nothing_left();
}

// A folder opened by its card's name goes by the server's as soon as a sync has saved the list.
TEST(a_folder_opened_before_the_list_had_it_takes_the_servers_name) {
    fresh();
    folder(2);
    server(2);
    reader_imap.delim = '.';
    CHECK(fake_imap_add_box(&reader_imap, "a.b", false) != NULL);
    other_folder(".a.b", 2, 0);
    run_mail("mail");
    keys("cj\r");
    CHECK(shows(t_rows - 1, "work a/b"));
    another_shell_syncs_for("INBOX");
    idle();
    CHECK(shows(t_rows - 1, "work a.b"));
    keys("$");
    job_ends();
    CHECK(says("a.b: "));
    CHECK(!shows(t_rows - 1, "no such folder"));
    keys("q");
    nothing_left();
}

// --- tags and `;` ----------------------------------------------------------------------------------

static unsigned pending_of(uint32_t uid) {
    mail_rec_t *r = state_rec(uid);
    return r ? r->pending : 0xffffu;
}

// Passes until the tagged change ends.
static void many_ends(void) {
    for (int i = 0; i < 2000 && lock_held(); i++)
        poll(NULL);
    CHECK(!lock_held());
    CHECK_EQ(stub_holders, 0);
    settle();
}

TEST(t_tags_and_semicolon_changes_all_the_tagged) {
    fresh();
    folder(6);
    run_mail("mail");
    keys(";d");
    CHECK(says("nothing is tagged: t tags"));
    size_t held = heap_tag_used(HEAP_MAIL);
#ifndef SOS_MAIL_PSRAM                                  // (there the tags are in the pool)
    low_memory = true;
    keys("t");
    CHECK(says("not enough free memory to tag"));
    CHECK(!shows(0, "*"));
    low_memory = false;
    keys("kt");
    free_kb = 90;                                       // room for the capture, not for the sync
    keys("$");
    job_ends();
    CHECK(says("untag all (T, T) and try again: "));
    keys("TT");
    CHECK(!shows(t_rows - 1, "tagged"));
    keys("T$");                                         // all are: one T is what untags them
    job_ends();
    CHECK(says("untag all (T) and try again: "));
    keys("lsubject\r");                                 // a limit holds as much
    keys("$");
    job_ends();
    CHECK(says("drop the limit (l) and the tags (T) and try again: "));
    keys("l" ERASE "\r");
    keys("T");
    CHECK(!shows(t_rows - 1, "tagged"));
    keys("kkkkkkt");
    free_kb = 0;
    keys("kt");
    keys("k");
#endif
    keys("tt");                                         // 6 and 5
    CHECK(heap_tag_used(HEAP_MAIL) > held);
    CHECK(shows(0, "N   *Dec") && shows(1, "N   *Dec") && shows(2, "N    Dec"));
    CHECK_EQ(cursor_row(), 2);
    CHECK(says("2 tagged, 6 unread"));
    keys("kt");                                         // 5's off again
    CHECK(shows(1, "N    Dec") && says("1 tagged"));
    keys("kt");
    keys(";r");
    CHECK(says("; works with d u N F s"));
    CHECK(shell_raw_mode(&sh));
    keys(";N");
    many_ends();
    CHECK(says("2 marked read"));
    CHECK(!bold(0) && !bold(1) && bold(2));
    CHECK(shows(0, "    *Dec"));                        // the tags stay
    keys(";N");                                         // all are: now none
    many_ends();
    CHECK(says("2 marked unread"));
    CHECK(bold(0) && bold(1));
    keys("GN");                                         // (1 is read)
    keys("T;N");                                        // not all are: all are marked
    many_ends();
    CHECK(says("6 marked read"));
    keys(";F");
    many_ends();
    CHECK(says("6 flagged"));
    CHECK(shows(5, " F  *Dec"));
    keys(";d");
    many_ends();
    CHECK(says("6 deleted"));
    CHECK_EQ(count_cur(), 0u);
    CHECK(dim(0) && dim(5));
    keys(";F");
    many_ends();
    CHECK(says("nothing changed, 6 were deleted, moved or not on the card"));
    keys(";u");                                         // the tags are there to take it back
    many_ends();
    CHECK(says("6 undeleted"));
    keys("T");                                          // all are tagged: none
    CHECK_EQ(row_with("*Dec"), -1);
    CHECK(!shows(t_rows - 1, "tagged"));
    CHECK_EQ(heap_tag_used(HEAP_MAIL), held);           // their memory went with the last
    keys("q");
    nothing_left();
}

TEST(a_tagged_change_counts_what_went_and_follows_a_sync) {
    fresh();
    folder(4);
    server(5);
    fake_imap_drop(&reader_imap, 4);
    run_mail("mail");
    keys("T");
    another_shell_syncs_for("INBOX");                   // 4 goes, 5 comes: the tags stay by UID
    idle();
    CHECK(shows(0, "Subject 5") && !shows(0, "*"));
    CHECK(shows(1, "Subject 3") && shows(1, "*"));
    keys("\x0c");
    keys(";d");
    many_ends();
    CHECK(says("3 deleted, 1 was gone"));
    CHECK(says("3 deleted") && !(state_rec(5)->state & MAIL_REC_DELETE));
    keys("k");                                          // to 5
    CHECK(says("3 tagged"));                            // the one that went is forgotten
    keys("q");
    nothing_left();
}

TEST(a_tagged_change_stopped_at_any_pass_by_ctrl_c_q_the_card_or_the_session) {
    for (unsigned how = 0; how < 5; how++)
        for (unsigned passes = 0; passes < 14; passes++) {
            fresh();
            folder(8);
            run_mail("mail");
            keys("T");
            poll(";F");
            for (unsigned i = 0; i < passes; i++)
                poll(NULL);
            bool running = lock_held();
            CHECK_EQ(stub_holders, running ? 1 : 0);
            if (how == 0) {
                poll(CTRLC);
                CHECK(!lock_held());
                CHECK_EQ(stub_holders, 0);
                CHECK(shell_raw_mode(&sh));
                settle();
                keys("q");
            } else if (how == 1) {
                poll("q");
                settle();
                if (running)                            // leaving is not silent
                    CHECK(strstr(shell_error(), pending_of(1) ? "mail: 8 flagged"
                                                              : "mail: stopped: nothing changed"));
            } else if (how == 2) {
                shell_end(&sh);
            } else if (how == 3) {                      // pulled, then the same card again
                mounted = false;
                unsigned writes = fs_mem_calls(FS_MEM_WRITE), moves = fs_mem_calls(FS_MEM_RENAME);
                settle();
                CHECK_EQ(fs_mem_calls(FS_MEM_WRITE), writes);
                CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), moves);
                CHECK(!lock_held());
                mounted = true;
                idle();
                keys("q");
            } else {                                    // another card: not a byte on it
                card_id = 2;
                unsigned writes = fs_mem_calls(FS_MEM_WRITE), moves = fs_mem_calls(FS_MEM_RENAME);
                settle();
                CHECK_EQ(fs_mem_calls(FS_MEM_WRITE), writes);
                CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), moves);
                idle();                                 // (it may have been done, and at rest)
                CHECK(!shell_raw_mode(&sh));
            }
            nothing_left();
            unsigned changed = 0;                       // all of them, or none
            for (uint32_t u = 1; u <= 8; u++)
                changed += pending_of(u) != 0;
            CHECK(changed == 0 || changed == 8);
        }
}

// A read finds the file of a message whose change was cut after its rename.
TEST(a_message_whose_record_names_its_old_file_is_read) {
    fresh();
    folder(2);
    char from[160], to[160];
    CHECK_EQ(fs_rename(&FS_SYSTEM, msg_path(2, 0, from, sizeof(from)),
                       msg_path(2, IMAP_FLAG_FLAGGED, to, sizeof(to)), 0), FS_OK);
    recs[1].pending = IMAP_FLAG_FLAGGED | IMAP_FLAG_FLAGGED << 8;
    write_state();
    run_mail("mail");
    keys("\r");
    CHECK(row_with("Body of message 2") >= 0);
    keys("t");                                          // back, tagged, and on to the next
    CHECK(shows(0, "*Dec"));
    CHECK_EQ(cursor_row(), 1);
    keys("q");
    nothing_left();
}

TEST(tagged_deletes_in_trash_ask_once_and_a_reset_refuses_them) {
    fresh();
    state_trash = true;
    folder(5);
    run_mail("mail");
    keys("tt;d");
    CHECK(says("delete 2 messages permanently? (y/N)"));
    keys("n");
    CHECK_EQ(count_cur(), 5u);
    keys(";d");
    keys("y");
    many_ends();
    CHECK(says("2 deleted"));
    CHECK_EQ(count_cur(), 3u);
    CHECK(state_rec(5)->state & MAIL_REC_PERMANENT);
    keys("tt;d");
    state_uv = UV + 1;                                  // reset while it asks
    for (unsigned i = 0; i < 5; i++)
        recs[i].state = MAIL_REC_STORED;
    write_state();
    keys("y");
    many_ends();
    CHECK(says("the folder was reset since"));
    CHECK_EQ(count_cur(), 3u);
    keys(";d");
    CHECK(says("nothing is tagged"));                   // other messages have those UIDs now
    keys("q");
    nothing_left();
    state_uv = UV;
}

// What isn't on the card isn't counted, and isn't deleted though a sync brings it meanwhile.
TEST(tagged_deletes_in_trash_are_the_ones_the_question_counted) {
    fresh();
    state_trash = true;
    folder(5);
    recs[4].state = 0;
    write_state();
    run_mail("mail");
    keys("T;d");
    CHECK(says("delete 4 messages permanently? (y/N)"));
    recs[4].state = MAIL_REC_STORED;
    write_state();
    keys("y");
    many_ends();
    CHECK(says("4 deleted"));
    CHECK_EQ(state_rec(5)->state, MAIL_REC_STORED);
    CHECK(state_rec(4)->state & MAIL_REC_PERMANENT);
    keys("kkkkkt");                                     // 5's off: the others are deleted
    size_t held = heap_tag_used(HEAP_MAIL);
    keys(";d");
    CHECK(says("no tagged message is there to delete"));
    CHECK_EQ(heap_tag_used(HEAP_MAIL), held);
    keys("kt");
    keys(";d");                                         // left open: its list is given back
    CHECK(says("delete 1 message permanently? (y/N)"));
    shell_end(&sh);
    nothing_left();
}

TEST(a_tagged_change_with_the_lock_taken_or_the_folder_changed) {
    fresh();
    folder(3);
    other_folder(".Archive", 3, 0);
    run_mail("mail");
    keys("T");
    CHECK(mail_lock_take());
    keys(";d");
    CHECK(says("busy"));
    CHECK_EQ(count_cur(), 3u);
    mail_lock_release();
    poll(";N");
    CHECK(lock_held());
    poll("d");                                          // no key acts while it runs
    CHECK(lock_held() && says("wait, or Ctrl-C stops it"));
    many_ends();
    CHECK_EQ(count_cur(), 3u);
    keys("cj\r");                                       // the tags are the folder's
    CHECK(shows(t_rows - 1, "work Archive"));
    keys(";d");
    CHECK(says("nothing is tagged"));
    keys("q");
    nothing_left();
}

// T leaves no tag behind, nor the memory, also of a message whose row went; and a failed read of the
// state is not "all of them are marked", which would unmark them.
TEST(t_clears_the_tags_of_what_went_and_a_failed_read_refuses) {
    fresh();
    folder(4);
    server(4);
    fake_imap_drop(&reader_imap, 4);
    run_mail("mail");
    size_t held = heap_tag_used(HEAP_MAIL);
    keys("t");
    another_shell_syncs_for("INBOX");                   // the tagged one goes
    idle();
    keys("\x0c");
    CHECK(shows(0, "Subject 3") && says("1 tagged"));
    keys("T");                                          // the rows are not all tagged
    CHECK(shows(0, "*") && shows(2, "*") && says("4 tagged"));
    keys("T");
    CHECK(!shows(t_rows - 1, "tagged"));
    CHECK_EQ(heap_tag_used(HEAP_MAIL), held);
    keys("T");
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);                 // the list's read of the state, not the job's
    keys(";N");
    many_ends();
    CHECK(says("the folder can't be read from the card"));
    for (uint32_t u = 1; u <= 3; u++)
        CHECK_EQ(pending_of(u), 0u);
    keys("q");
    nothing_left();
}

TEST(tagged_changes_in_a_folder_the_server_no_longer_has) {
    fresh();
    folder(2);
    other_folder(".Old", 3, 0);
    folder_list("0008 2f INBOX\n");
    run_mail("mail");
    keys("cj\r");
    CHECK(shows(t_rows - 1, "work Old"));
    keys("T");
    const char *const press[] = {";d", ";N", ";F"};
    for (unsigned i = 0; i < 3; i++) {
        keys(press[i]);
        CHECK(!lock_held());
        CHECK(says("it can only be read"));
        CHECK_EQ(stub_holders, 0);
    }
    keys("q");
    nothing_left();
}

// --- `s` and `;s` from the folder list ---------------------------------------------------------------

#define THREE_FOLDERS "0008 2f INBOX\n0008 2f Archive\n0008 2f Later\n"

static bool targets_are(const char *want) {
    char buf[512];
    size_t got = 0;
    if (fs_mem_get(STATES "/folders", buf, sizeof(buf) - 1, &got) != FS_OK)
        return !want[0];
    buf[got < sizeof(buf) ? got : sizeof(buf) - 1] = '\0';
    return !strcmp(buf, want);
}

TEST(s_picks_the_folder_from_the_saved_list_without_the_network_and_u_takes_it_back) {
    fresh();
    folder(4);
    other_folder(".Archive", 2, 0);
    folder_list(THREE_FOLDERS);
    server(4);
    reader_net_down = true;
    run_mail("mail");
    keys("s");
    CHECK(shows(t_rows - 1, "work: move to"));
    CHECK(shows(0, "INBOX") && shows(1, "Archive") && shows(2, "Later"));
    CHECK_EQ(cursor_row(), 0);
    keys("\r");                                         // its own folder
    CHECK(says("that's the folder the message is in"));
    keys("$");
    CHECK(says("Enter moves to the folder"));
    keys("q");                                          // given up: nothing moved
    CHECK(state_rec(4)->state == MAIL_REC_STORED && targets_are(""));
    keys("sj\r");
    CHECK(says("moved to Archive; the server follows at the next sync"));
    CHECK(!lock_held());
    CHECK(shows(0, "N  M") && dim(0) && shows(0, "Subject 4"));
    CHECK_EQ(cursor_row(), 1);
    CHECK_EQ(count_cur(), 3u);
    CHECK(targets_are("Archive\n"));
    keys("s");                                          // the last one used is under the cursor
    CHECK_EQ(cursor_row(), 1);
    keys("\x1b[C");                                     // Right, as Enter
    CHECK(says("moved to Archive"));
    CHECK(targets_are("Archive\n"));
    keys("kk");
    CHECK(says("moved: u takes it back"));
    keys("d");
    CHECK(says("moved: u takes it back") && !(state_rec(4)->state & MAIL_REC_DELETE));
    keys("u");
    CHECK_EQ(state_rec(4)->state, 0);
    CHECK(!shows(0, "N  M") && says("not on the card: $ fetches it"));
    reader_net_down = false;
    keys("$");                                          // 3 goes, 4 comes back
    job_ends();
    CHECK_EQ(reader_imap.nops, 1u);
    CHECK(reader_imap.ops[0].uid == 3 && !strcmp(reader_imap.ops[0].to, "Archive"));
    CHECK(shows(0, "Subject 4") && shows(1, "Subject 2"));
    CHECK_EQ(count_cur(), 3u);
    keys("q");
    nothing_left();
}

TEST(semicolon_s_moves_the_tagged_and_semicolon_u_takes_them_back) {
    fresh();
    folder(5);
    folder_list(THREE_FOLDERS);
    server(5);
    run_mail("mail");
    keys("tttd");                                       // 5, 4, 3 tagged; 2 deleted
    keys("kt");                                         // and 2 tagged as well
    keys(";s");
    CHECK(shows(t_rows - 1, "work: move 3 to"));
    keys("q");
    CHECK(!lock_held() && stub_holders == 0);
    keys(";sj\r");
    many_ends();
    CHECK(says("3 moved, 1 was deleted, moved or not on the card; the server follows"));
    CHECK(shows(0, "N  M*") && shows(2, "N  M*") && shows(3, "N  D*") && !shows(4, "*"));
    CHECK_EQ(count_cur(), 1u);
    keys(";s");
    CHECK(says("no tagged message is there to move"));
    keys(";u");
    many_ends();
    CHECK(says("4 undeleted"));
    keys("$");
    job_ends();
    CHECK_EQ(reader_imap.nops, 0u);                     // the server heard of none of it
    CHECK_EQ(count_cur(), 5u);
    keys(";sj\r");
    many_ends();
    CHECK(says("4 moved; the server follows at the next sync"));
    keys("$");
    job_ends();
    CHECK(strstr(t_line(t_rows - 1), "4 moved") != NULL);
    CHECK_EQ(reader_imap.n, 1u);
    keys("q");
    nothing_left();
}

// The saved list is older than the server: the folder went. The move waits, its row with its words,
// and u brings the message back.
TEST(a_move_to_a_folder_the_server_lost_waits_in_the_list_and_can_be_taken_back) {
    fresh();
    folder(3);
    folder_list(THREE_FOLDERS);                         // the fake server has no Later
    server(3);
    run_mail("mail");
    keys("sjj\r");
    CHECK(says("moved to Later"));
    for (int i = 0; i < 2; i++) {
        keys("$");
        job_ends();
        CHECK(shows(0, "N  M") && shows(0, "Ana3") && shows(0, "Subject 3"));
    }
    CHECK_EQ(reader_imap.nops, 0u);
    CHECK_EQ(reader_imap.n, 3u);
    keys("ku");
    CHECK_EQ(state_rec(3)->state, 0);
    keys("$");
    job_ends();
    CHECK(shows(0, "Subject 3") && state_rec(3)->state == MAIL_REC_STORED);
    CHECK_EQ(count_cur(), 3u);
    keys("q");
    nothing_left();
}

TEST(picking_a_folder_refuses_in_words_and_changes_nothing) {
    fresh();
    folder(3);
    other_folder(".Old", 1, 0);
    run_mail("mail");
    keys("t;s");                                        // no list saved yet
    CHECK(says("no folder list on the card yet: sync INBOX first"));
    folder_list(THREE_FOLDERS);
    keys("s");
    CHECK(shows(1, "Old"));                             // on the card, not on the server
    keys("j\r");
    CHECK(says("not in the server's folder list: sync INBOX first"));
    CHECK(shows(t_rows - 1, "sync INBOX first"));
    keys("j");
    CHECK(mail_lock_take());
    keys("\r");
    CHECK(says("busy: a mail command is running in another shell"));
    CHECK(targets_are(""));
    mail_lock_release();
    keys("sj");                                         // the folder reset while it is chosen
    state_uv = UV + 1;
    write_state();
    keys("\r");
    CHECK(says("the folder was reset since"));
    CHECK(state_rec(2)->state == MAIL_REC_STORED && state_rec(3)->state == MAIL_REC_STORED);
    keys("kkksj");                                      // on 3, deleted while the folder is chosen
    recs[2].state = MAIL_REC_DELETE;
    write_state();
    keys("\r");
    CHECK(says("that message is gone"));
    CHECK_EQ(state_rec(3)->state, MAIL_REC_DELETE);
    recs[2].state = MAIL_REC_STORED;
    write_state();
    keys("j");
    keys("s");
    mounted = false;
    keys("\r");
    CHECK(says("the card isn't mounted"));
    mounted = true;
    keys("q");
    for (uint32_t u = 1; u <= 3; u++)
        CHECK_EQ(state_rec(u)->state, MAIL_REC_STORED);
    keys("s");
    card_id = 2;                                        // another card
    unsigned writes = fs_mem_calls(FS_MEM_WRITE);
    keys("j\r");
    settle();
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE), writes);
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
    state_uv = UV;
}

static unsigned dir_count(const char *dir, char name[64]);

// Another shell's sync saves a list without the open folder while a key's change is being decided on:
// refused, as no sync could send it and the card has the only copy.
TEST(a_folder_lost_by_the_server_meanwhile_is_not_changed) {
    static const char *const how[] = {"s\r", "t;s\r", "\rd", "\rN", "\rF"};
    for (unsigned i = 0; i < 5; i++) {
        fresh();
        folder(2);
        other_folder(".Old", 3, 3);
        folder_list("0008 2f INBOX\n0008 2f Old\n");
        run_mail("mail");
        keys("cj\r");
        CHECK(shows(t_rows - 1, "work Old"));
        const char *last = how[i] + strlen(how[i]) - 1;
        for (const char *k = how[i]; k < last; k++) {
            char one[2] = {*k, 0};
            keys(one);
        }
        folder_list("0008 2f INBOX\n");
        char one[2] = {*last, 0};
        keys(one);
        many_ends();
        CHECK(says("it can only be read"));
        CHECK(!lock_held());
        CHECK_EQ(dir_count(MAILDIR "/.Old/cur", NULL), 3u);
        CHECK(targets_are(""));
        CHECK(!shows(0, "M") && row_with("N  D") < 0);
        keys("q");
        nothing_left();
    }
}

// The same for a folder typed, with no list on the card when `s` was pressed.
TEST(a_typed_move_asks_for_the_folders_standing_again) {
    fresh();
    folder(2);
    other_folder(".Old", 3, 3);
    run_mail("mail");
    keys("cj\r");
    keys("s");
    CHECK(says("Move to folder:"));
    folder_list("0008 2f INBOX\n");
    keys("INBOX\r");
    CHECK(says("it can only be read") && !lock_held());
    CHECK_EQ(dir_count(MAILDIR "/.Old/cur", NULL), 3u);
    keys("q");
    nothing_left();
}

TEST(s_from_an_open_message_picks_and_a_bad_targets_file_refuses) {
    fresh();
    folder(3);
    folder_list(THREE_FOLDERS);
    run_mail("mail");
    keys("j\r");
    CHECK(row_with("Body of message 2") >= 0);
    keys("s");
    CHECK(shows(t_rows - 1, "work: move to"));
    keys("j\r");
    CHECK(says("moved to Archive") && shows(1, " M") && state_rec(2)->state == MAIL_REC_MOVE);
    CHECK_EQ(put_mine(STATES "/folders", "a\nb", 3), FS_OK);     // its last line is cut
    keys("kks\r");
    CHECK(says("the move targets file isn't valid"));
    keys("t;s\r");
    many_ends();
    CHECK(says("the move targets file isn't valid"));
    CHECK(!lock_held() && stub_holders == 0);
    CHECK_EQ(state_rec(3)->state, MAIL_REC_STORED);
    keys("q");
    nothing_left();
}

// `;s` ended at any pass, by Ctrl-C or the card: nothing moved, or all of it.
TEST(a_tagged_move_stopped_at_any_pass_is_none_or_all) {
    for (unsigned how = 0; how < 2; how++) {
        unsigned none = 0, all = 0;
        for (unsigned passes = 0; passes < 9; passes++) {
            fresh();
            folder(5);
            folder_list(THREE_FOLDERS);
            run_mail("mail");
            keys("T;sj");
            poll("\r");
            for (unsigned i = 0; i < passes; i++)
                poll(NULL);
            if (how == 0) {
                poll(CTRLC);
                CHECK(!lock_held());
            } else {
                mounted = false;
                unsigned writes = fs_mem_calls(FS_MEM_WRITE);
                settle();
                CHECK_EQ(fs_mem_calls(FS_MEM_WRITE), writes);
                mounted = true;
            }
            idle();
            CHECK(!lock_held() && stub_holders == 0);
            unsigned moved = 0;
            for (uint32_t u = 1; u <= 5; u++)
                moved += (state_rec(u)->state & MAIL_REC_MOVE) != 0;
            CHECK(moved == 0 || moved == 5);
            CHECK(moved || count_cur() == 5);
            none += moved == 0;
            all += moved == 5;
            keys("q");
            nothing_left();
        }
        CHECK(none && all);                             // the passes covered both sides of the save
    }
}

// --- the limit: l --------------------------------------------------------------------------------

static unsigned rows_with(const char *what) {
    unsigned n = 0;
    for (int i = 0; i < t_rows - 1; i++)
        n += shows(i, what);
    return n;
}

TEST(l_shows_the_messages_that_match_and_enter_on_nothing_shows_all) {
    fresh();
    for (uint32_t u = 1; u <= 6; u++) {
        rec(u, MAIL_REC_STORED, u == 2 ? IMAP_FLAG_SEEN : 0);
        if (u != 1)
            idx_add(u);
        if (u == 4)
            idx_text("Zoe", "Subject of Ana");
        put_message(u, u == 2 ? IMAP_FLAG_SEEN : 0);
    }
    write_state();
    write_index();
    size_t held = heap_tag_used(HEAP_MAIL);
    run_mail("mail");
    keys("jj");                                         // on 4
    keys("l");
    CHECK(says("Limit:"));
    keys("~f ana\r");
    CHECK(says("4 of 6; 1 has no summary: $ builds it"));
    CHECK(shows(0, "Subject 6") && shows(1, "Subject 5") && shows(2, "Subject 3"));
    CHECK(shows(3, "Subject 2") && !shows(4, "Subject") && row_with("Zoe") < 0);
    CHECK_EQ(cursor_row(), 2);                          // 4 is hidden: the next older one
    keys("k");
    CHECK(says("5 unread, limit: ~f ana"));
    keys("\r");                                         // the rows are the ones shown, J K too
    CHECK(row_with("Body of message 5") >= 0);
    keys("J");
    CHECK(row_with("Body of message 3") >= 0);
    keys("k");
    CHECK(says("3/4"));
    keys("q");
    CHECK(shows(2, "Subject 3") && cursor_row() == 2);
    keys("l");
    CHECK(says("Limit: ~f ana"));                       // the one there is, to start from
    keys(" ~N\r");
    CHECK(says("1 of 6") && shows(0, "Subject 6"));
    keys("\r");                                         // read, and still a row
    keys("q");
    CHECK(shows(0, "Subject 6") && (eff(6) & IMAP_FLAG_SEEN) && says("limit: ~f ana ~N"));
    keys("l\r");                                        // looked for again
    CHECK(says("0 of 6") && row_with("no message matches the limit") >= 0);
    idle();
    CHECK(row_with("no message matches the limit") >= 0);
    keys("d");                                          // no row, no message
    CHECK_EQ(count_cur(), 6u);
    keys("l" ERASE "\r");
    CHECK(says("all messages are shown") && rows_with("Subject") >= 5);
    CHECK(shows(cursor_row(), "Subject 6"));            // where it was
    keys("l\r");                                        // nothing to clear
    CHECK(says("2 unread") && rows_with("Subject") >= 5);
    keys("l~x\r");
    CHECK(says("a limit is text, ~f text"));
    keys("lana" CTRLC);
    CHECK(!strstr(t_line(t_rows - 1), "limit"));
    keys("lana\r");
    keys("q");
    nothing_left();
    CHECK_EQ(heap_tag_used(HEAP_MAIL), held);
}

TEST(tags_a_limit_hides_are_changed_too_and_t_tags_the_rows_shown) {
    fresh();
    folder(5);
    run_mail("mail");
    keys("t");                                          // 5
    keys("l3\r");
    CHECK(says("1 of 5"));
    keys("T");
    CHECK(says("2 tagged"));
    keys("T");                                          // the row shown untagged; 5 stays
    CHECK(says("1 tagged"));
    keys("T;N");
    many_ends();
    CHECK(says("2 marked read"));
    CHECK((eff(5) & IMAP_FLAG_SEEN) && (eff(3) & IMAP_FLAG_SEEN) && !(eff(4) & IMAP_FLAG_SEEN));
    keys(";N");                                         // all are read, the hidden one looked at
    many_ends();
    CHECK(says("2 marked unread"));
    keys(";d");
    many_ends();
    CHECK(says("2 deleted") && state_rec(5)->state == MAIL_REC_DELETE);
    CHECK(shows(0, "Subject 3") && says("2 deleted"));
    keys(";u");
    many_ends();
    CHECK(says("2 undeleted"));
    keys("l" ERASE "~T\r");
    CHECK(says("2 of 5") && shows(0, "*") && shows(1, "*"));
    keys("q");
    nothing_left();
}

TEST(a_sync_under_a_limit_brings_in_the_new_mail_that_matches) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    keys("l~N\r");
    CHECK(says("3 of 3"));
    keys("$");
    job_ends();
    idle();
    CHECK(says("INBOX: 2 new"));                        // the report isn't written over
    CHECK(shows(0, "Subject 5") && shows(1, "Subject 4") && shows(cursor_row(), "Subject 3"));
    keys("l" ERASE "subject 1\r");
    CHECK(says("1 of 5"));
    keys("k");                                          // the bottom line is free
    server_add(6);
    server_add(7);
    another_shell_syncs();
    idle();
    CHECK(says("2 new messages"));                      // told of, though the limit hides them
    CHECK(shows(0, "Subject 1") && !shows(1, "Subject"));
    keys("l" ERASE "\r");
    keys("k");
    server_add(8);
    server_add(9);
    another_shell_syncs();
    idle();
    CHECK(says("2 new messages"));                      // and not again
    keys("lsubject\r");
    CHECK(says("9 of 9"));
    keys("q");
    nothing_left();
}

// A message read under `~N` doesn't match any more: another shell's sync looks again, and what the
// cursor is on stays, so the next key acts on it and not on the one below.
TEST(a_sync_under_a_limit_leaves_the_cursors_message_under_it) {
    for (unsigned own = 0; own < 2; own++) {
        fresh();
        folder(4);
        server(4);
        run_mail("mail");
        keys("l~N\r");
        keys("j\r");
        keys("q");
        CHECK(shows(cursor_row(), "Subject 3") && (eff(3) & IMAP_FLAG_SEEN));
        server_add(5);
        server_add(6);
        if (own) {
            keys("$");
            job_ends();
        } else {
            another_shell_syncs();
        }
        idle();
        CHECK(shows(0, "Subject 6") && shows(cursor_row(), "Subject 3"));
        keys("d");
        CHECK_EQ(state_rec(3)->state, MAIL_REC_DELETE);
        CHECK_EQ(state_rec(2)->state, MAIL_REC_STORED);
        keys("l\r");                                    // asked for: only what matches
        CHECK(says("5 of 6"));
        keys("q");
        nothing_left();
    }
}

TEST(l_in_an_open_message_goes_back_and_asks) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("\r");
    CHECK(row_with("Body of message 3") >= 0);
    keys("l");
    CHECK(says("Limit:") && row_with("Body of message") < 0);
    keys("subject 2\r");
    CHECK(says("1 of 3") && shows(0, "Subject 2"));
    keys("q");
    nothing_left();
}

// The rows don't change under a search or a number being typed; a limit that nothing matches doesn't read the folder again and again.
TEST(a_look_waits_for_a_search_and_a_row_number) {
    fresh();
    folder(300);
    run_mail("mail");
    keys("lsubject 29");
    poll("\r");
    poll("5");                                          // a row's number
    settle();
    CHECK(shows(1, "Subject 299") && shows(12, "Subject 288"));
    keys("\r");
    CHECK(says("13 of 300"));                           // two words: 129 and 229 too
    CHECK(shows(cursor_row(), "Subject 296"));          // row 5 of the list it was typed in
    keys("l" ERASE "\r");
    keys("lsubject 28");
    poll("\r");
    poll("/zzz\r");
    bool whole = false;
    for (int i = 0; i < 60; i++) {
        poll(NULL);
        whole |= strstr(t_line(t_rows - 1), "not found") != NULL;
    }
    CHECK(whole);
    CHECK(shows(0, "Subject 289"));
    keys("lzzz" ERASE ERASE "nobody\r");
    CHECK(row_with("no message matches the limit") >= 0);
    unsigned reads = fs_mem_calls(FS_MEM_READ);
    for (int i = 0; i < 5; i++)
        idle();
    CHECK_EQ(fs_mem_calls(FS_MEM_READ), reads);
    keys("q");
    nothing_left();
}

TEST(a_look_through_a_full_folder_leaves_no_row_of_a_part_frame_without_its_summary) {
    fresh();
    for (uint32_t u = 1; u <= MAIL_STATE_MAX; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state();
    write_index();
    run_mail("mail");
    keys("lsubject 77");
    send_room = 300;                                    // a frame takes several passes
    poll("\r");
    bool cleared = false;
    for (int i = 0; i < 400; i++) {
        poll(i == 1 ? CTRLL : NULL);                    // every row to be drawn again
        cleared |= !shows(10, "Subject");
        CHECK(row_with("(summary not read)") < 0);
    }
    CHECK(cleared);
    CHECK(says("38 of 2000"));
    send_room = 0;
    keys("q");
    nothing_left();
}

// Ctrl-C, q, the card and the session, at every pass of the look.
TEST(a_limit_stopped_at_any_pass_shows_every_message) {
    unsigned looks = 0;
    for (unsigned how = 0; how < 5; how++)
        for (unsigned passes = 0; passes < 12; passes++) {
            fresh();
            folder(300);
            run_mail("mail");
            keys("lsubject 29");
            poll("\r");
            for (unsigned i = 0; i < passes; i++)
                poll(NULL);
            bool looking = strstr(t_line(t_rows - 1), "looking: ") != NULL;
            if (how == 0) {
                poll(CTRLC);
                settle();
                if (looking)
                    CHECK(says("stopped: all messages are shown") && shows(5, "Subject 295"));
            } else if (how == 1) {
                mounted = false;
                settle();
                mounted = true;
                idle();
                if (looking)
                    CHECK(shows(20, "Subject 280"));
            } else if (how == 2) {
                card_id = 2;
                idle();
                CHECK(!shell_raw_mode(&sh));
            } else if (how == 3) {
                keys("q");
            } else {
                shell_end(&sh);
            }
            looks += looking;
            CHECK(!lock_held() && stub_holders == 0);
            if (how < 2)
                keys("q");
            nothing_left();
        }
    CHECK(looks >= 5 * 3 && looks < 5 * 12);            // stopped under way, and once done
}

// The server's name goes in the targets file, whatever the delimiter or the encoding; a name no sync
// can keep on the card is a target all the same; and the session may end while it is chosen.
TEST(a_picked_folder_goes_by_its_server_name) {
    fresh();
    folder(4);
    folder_list("0008 3a INBOX\n0008 3a Work:2024\n0008 3a Entw&APw-rfe\n");
    run_mail("mail");
    keys("s");
    int row = row_with("Work:2024");
    if (row < 0)
        row = row_with("2024");
    CHECK(row > 0);
    for (int i = 0; i < row; i++)
        keys("j");
    keys("\r");
    CHECK(targets_are("Work:2024\n"));
    keys("s");
    row = row_with("Entw\xc3\xbcrfe");
    CHECK(row > 0);
    for (int i = cursor_row(); i < row; i++)
        keys("j");
    for (int i = cursor_row(); i > row; i--)
        keys("k");
    keys("\r");
    CHECK(targets_are("Work:2024\nEntw&APw-rfe\n"));
    CHECK(state_rec(4)->move_to == 0 && state_rec(3)->move_to == 1);
    keys("s");
    shell_end(&sh);
    nothing_left();
}

// Two card names that show alike: the one its name doesn't lead to isn't opened as the other.
TEST(a_folder_whose_shown_name_finds_another_is_refused) {
    fresh();
    folder(1);
    other_folder(".a.b", 1, 0);
    other_folder(".a%2Fb", 3, 0);
    run_mail("mail");
    keys("c");
    CHECK(shows(1, "a/b") && shows(2, "a/b"));
    int three = shows(1, "     3     3") ? 1 : 2;
    keys(three == 1 ? "j\r" : "jj\r");
    CHECK(says("its name can't be told from another folder's"));
    CHECK(shows(0, "INBOX"));
    keys(three == 1 ? "j\r" : "k\r");
    CHECK(shows(t_rows - 1, "work a/b") && says("1 unread"));
    keys("q");
    nothing_left();
}

TEST(the_browser_with_the_card_out_changed_or_short_of_memory) {
    fresh();
    folder(2);
    other_folder(".Archive", 1, 0);
    run_mail("mail");
    low_memory = true;
    keys("c");
    CHECK(says("not enough free memory to list the folders"));
    low_memory = false;
    mounted = false;
    keys("c");
    CHECK(says("the card isn't mounted"));
    mounted = true;
    keys("c");
    CHECK(shows(1, "Archive"));
    mounted = false;
    keys("j\r");
    CHECK(says("the card isn't mounted"));
    CHECK(shows(1, "Archive"));
    mounted = true;
    keys("\r");
    CHECK(shows(t_rows - 1, "work Archive"));
    keys("c");
    card_id = 2;                                        // another card: everything closes
    idle();
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(fake.out, "the card changed") != NULL);
    nothing_left();
    // The session goes away under the browser.
    fresh();
    folder(2);
    run_mail("mail");
    keys("c");
    shell_end(&sh);
    nothing_left();
}

TEST(the_browser_and_the_keys_fit_over_the_account_list) {
    fresh();
    accounts[n_accounts++] = "home";
    folder(2);
    run_mail("mail");
    keys("\r");
    keys("\r");
    CHECK(row_with("Body of message 2") >= 0);
    keys("h");                                          // accounts, list, message, keys
    CHECK(shows(0, "In the list of messages"));
    keys("q");
    keys("c");
    CHECK(shows(0, "INBOX"));
    keys("q");
    keys(LEFT);
    CHECK(shows(0, "work"));
    keys("q");
    nothing_left();
}

// Another folder's messages are not new ones: what was told of the last folder is not counted from.
TEST(new_mail_is_told_afresh_in_the_folder_changed_to) {
    fresh();
    folder(3);
    other_folder(".Archive", 5, 5);
    server(5);
    run_mail("mail open work Archive");
    keys("cg\r");
    idle();
    CHECK(!shows(t_rows - 1, "new message"));
    another_shell_syncs();
    idle();
    CHECK(says("2 new messages"));
    keys("q");
    nothing_left();
}

TEST(more_folders_than_the_browser_holds_are_said_and_a_bad_state_is_unreadable) {
    fresh();
    folder(1);
    other_folder(".Bad", 1, 0);
    CHECK_EQ(put_mine(STATES "/.Bad.state", "junk", 4), FS_OK);
    CHECK_EQ(put_mine(STATES "/notes.state", "junk", 4), FS_OK);    // no folder's name
    char path[160];
    for (unsigned i = 0; i < 450; i++) {
        snprintf(path, sizeof(path), STATES "/.f%03u.state", i);
        CHECK_EQ(put_mine(path, "x", 1), FS_OK);
    }
    run_mail("mail");
    keys("c");
    CHECK(says("more folders are on the card than this list holds"));
    CHECK_EQ(row_with("notes"), -1);
    keys("G");
    CHECK(shows(t_rows - 1, "400/400"));
    for (int i = 0; i < 10; i++)
        settle();
    CHECK(shows(5, "  unreadable"));
    keys("q");
    keys("q");
    nothing_left();
}

TEST(a_sync_in_another_shell_shows_in_the_list_with_no_key) {
    fresh();
    folder(3);
    (void)fs_remove(&FS_SYSTEM, IDX);                 // rows cached as having no summary
    server(5);
    run_mail("mail");
    keys("j");                                          // on 2
    CHECK_EQ(cursor_row(), 1);
    CHECK(shows(1, "(no summary: $ builds it)"));
    another_shell_syncs();
    idle();
    CHECK(shows(0, "Subject 5") && shows(1, "Subject 4") && shows(2, "Subject 3"));
    CHECK_EQ(row_with("no summary"), -1);
    CHECK(shows(cursor_row(), "Subject 2"));
    CHECK(says("2 new messages"));
    unsigned reads = fs_mem_calls(FS_MEM_OPEN);         // once, not at every pass after
    idle();
    idle();
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN), reads);
    keys("q");
    nothing_left();
}

TEST(a_sync_in_another_shell_says_a_message_gone_and_nothing_when_nothing_changed) {
    fresh();
    folder(3);
    server(5);
    fake_imap_drop(&reader_imap, 3);
    run_mail("mail");                                   // on 3
    another_shell_syncs();
    idle();
    CHECK_EQ(row_with("Subject 3"), -1);
    CHECK(says("the message you were on is gone"));
    keys("j");
    idle();
    CHECK(says("2 new messages"));
    keys("j");
    CHECK(!shows(t_rows - 1, "new message"));
    another_shell_syncs_for("0 new");
    idle();
    CHECK(!shows(t_rows - 1, "new message"));
    keys("q");
    nothing_left();
}

TEST(new_mail_from_another_shell_is_told_though_a_key_read_the_folder_first) {
    static const char *const key[] = {"d", "J", "$"};
    for (size_t i = 0; i < 3; i++) {
        fresh();
        folder(3);
        server(5);
        run_mail("mail");
        keys("\r");                                     // 3, in the pager
        another_shell_syncs();
        keys(key[i]);
        job_ends();
        idle();
        if (i == 1)
            keys("q");                                  // J opened another message
        if (i == 2) {
            CHECK(says("INBOX: 0 new"));                // the reader's own report first
            keys("j");
        }
        idle();
        CHECK(says("2 new messages"));
        CHECK(shows(0, "Subject 5"));
        keys("j");
        idle();
        CHECK(!shows(t_rows - 1, "new message"));       // once
        keys("q");
        nothing_left();
    }
}

TEST(new_mail_of_a_sync_still_running_elsewhere_is_told_at_its_end) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    CHECK(mail_lock_take());                            // another shell's sync, half way: its
    for (uint32_t u = 4; u <= 5; u++) {                 // first mail saved
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
        put_message(u, 0);
    }
    write_state();
    write_index();
    keys("$");
    CHECK(says("busy"));
    CHECK(shows(0, "Subject 5"));                       // read again by the refused `$`
    mail_lock_release();
    another_shell_syncs_for("0 new");                   // its end
    idle();
    keys("j");
    idle();
    CHECK(says("2 new messages"));
    keys("q");
    nothing_left();
}

TEST(new_mail_from_another_shell_is_not_told_under_a_message_just_opened) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    another_shell_syncs();
    keys("\r");                                         // before the list's next step
    CHECK(row_with("Body of message 3") >= 0);
    keys("$");
    job_ends();
    CHECK(says("INBOX: 0 new"));
    keys("j");
    idle();
    CHECK(says("2 new messages"));
    keys("q");
    nothing_left();
}

TEST(new_mail_from_another_shell_does_not_cover_words_not_read_yet) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    CHECK(mail_lock_take());
    keys("d");
    CHECK(says("busy"));
    mail_lock_release();
    another_shell_syncs();
    idle();
    CHECK(says("busy"));
    CHECK(shows(0, "Subject 5"));                       // the rows are there
    keys("j");
    idle();
    CHECK(says("2 new messages"));
    keys("q");
    nothing_left();
}

TEST(a_sync_in_another_shell_waits_for_the_open_message_or_question) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    keys("\r");                                         // 3, in the pager
    another_shell_syncs();
    idle();
    CHECK(row_with("Body of message 3") >= 0);
    keys("q");
    CHECK(shows(0, "Subject 5"));
    CHECK(shows(cursor_row(), "Subject 3"));
    keys("q");
    nothing_left();
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    keys("sArch");                                      // the folder being typed
    another_shell_syncs();
    idle();
    CHECK(says("Move to folder: Arch"));
    CHECK(shows(0, "Subject 3"));
    keys(CTRLC);
    CHECK(shows(0, "Subject 5"));
    CHECK(shows(cursor_row(), "Subject 3"));
    keys("q");
    nothing_left();
}

TEST(a_sync_in_another_shell_waits_for_a_typed_row_number_and_a_running_search) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    keys("3");                                          // the row counted on the screen: Subject 1
    CHECK(says("Row: 3"));
    another_shell_syncs();
    idle();
    CHECK(shows(0, "Subject 3"));
    keys("\r");
    idle();
    CHECK(shows(cursor_row(), "Subject 1"));
    CHECK_EQ(row_with("Subject 5"), 0);
    keys("q");
    nothing_left();
    fresh();
    folder(120);                                        // several steps of a search
    server(122);
    run_mail("mail");
    keys("j");
    keys("/Subject 120");                               // the row above: all the way round
    poll("\r");
    CHECK(shows(cursor_row(), "Subject 119"));          // still at it
    another_shell_syncs();
    idle();
    idle();
    CHECK(shows(cursor_row(), "Subject 120"));          // it ran to its end, not stopped
    CHECK(says("search wrapped around"));
    keys("k");                                          // these words read
    idle();
    CHECK(says("2 new messages"));                      // above the screen, so said
    keys("\x1b[H");
    CHECK(shows(0, "Subject 122"));
    keys("q");
    nothing_left();
}

TEST(a_sync_in_another_shell_with_the_card_out_is_read_when_it_is_back) {
    fresh();
    folder(3);
    server(5);
    run_mail("mail");
    another_shell_syncs();
    mounted = false;
    idle();
    CHECK(shows(0, "Subject 3"));
    CHECK(says("the card isn't mounted"));
    mounted = true;
    idle();
    CHECK(shows(0, "Subject 5"));
    keys("q");
    nothing_left();
}

TEST(an_empty_list_is_read_again_and_a_sync_elsewhere_fills_it) {
    fresh();
    (void)fs_remove(&FS_SYSTEM, STATE);
    run_mail("mail");
    CHECK(row_with("not synced yet: $ syncs INBOX") >= 0);
    unsigned reads = fs_mem_calls(FS_MEM_OPEN);
    poll(NULL);
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN), reads);         // not before its time
    folder(3);                                          // another shell's sync
    fake_now_us += 2500000;
    poll(NULL);
    settle();
    CHECK(shows(0, "Subject 3"));
    CHECK_EQ(row_with("not synced yet"), -1);
    CHECK_EQ(cursor_row(), 0);                          // on the first unread
    CHECK(!lock_held());
    // With rows it is not read again; with the card out it isn't either.
    reads = fs_mem_calls(FS_MEM_OPEN);
    fake_now_us += 5000000;
    settle();
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN), reads);
    keys("q");
    nothing_left();
    fresh();
    (void)fs_remove(&FS_SYSTEM, STATE);
    run_mail("mail");
    mounted = false;
    unsigned calls = 0;
    for (int i = 0; i < FS_MEM_OPS; i++)
        calls += fs_mem_calls((fs_mem_op_t)i);
    fake_now_us += 5000000;
    settle();
    for (int i = 0; i < FS_MEM_OPS; i++)
        calls -= fs_mem_calls((fs_mem_op_t)i);
    CHECK_EQ(calls, 0);
    mounted = true;
    keys("q");
    nothing_left();
}

TEST(the_account_list_tells_a_card_out_or_replaced_in_the_card_words) {
    fresh();
    accounts[n_accounts++] = "home";
    folder(2);
    run_mail("mail");
    mounted = false;
    keys("\r");
    CHECK(shows(t_rows - 1, "the card isn't mounted (sd mount)"));
    CHECK(row_with("home") >= 0);                       // still the list of accounts
    mounted = true;
    card_id = 2;
    fake.out_len = 0;
    fake.out[0] = '\0';
    keys("j");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: the card changed"));
    nothing_left();
    fresh();                                            // the folder over it: said once
    accounts[n_accounts++] = "home";
    folder(2);
    run_mail("mail");
    keys("\r");
    CHECK(shows(0, "Subject 2"));
    card_id = 2;
    fake.out_len = 0;
    fake.out[0] = '\0';
    keys("j");
    keys("j");
    CHECK(!shell_raw_mode(&sh));
    const char *at = strstr(shell_error(), "mail: the card changed");
    CHECK(at != NULL);
    CHECK(at && strstr(at + 1, "mail: the card changed") == NULL);
    nothing_left();
}

TEST(without_a_terminal_the_reader_is_refused) {
    fresh();
    folder(1);
    term_columns = -1;                                  // ssh -T host mail
    run_mail("mail");
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: the reader needs a terminal"));
    CHECK_EQ(frames, 0);
    run_mail("mail open work");
    CHECK(!shell_raw_mode(&sh));
    term_columns = 0;
    nothing_left();
}

TEST(the_session_ending_with_the_accounts_the_list_and_the_pager_open_frees_all) {
    fresh();
    accounts[n_accounts++] = "home";
    folder(2);
    run_mail("mail");
    keys("\r");
    keys("\r");
    CHECK(row_with("Body of message 2") >= 0);
    shell_end(&sh);
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
}

TEST(a_message_that_vanishes_under_the_open_pager_is_said_gone_for_every_key) {
    static const char keys_of[] = {'d', 'N', 'J', 'K'};
    for (unsigned k = 0; k < sizeof(keys_of); k++) {
        fresh();
        folder(3);
        run_mail("mail");
        keys("\r");                                     // 3
        nrecs = nidx = 0;                               // a sync took 3 away (and 2 for J)
        for (uint32_t u = 1; u <= (keys_of[k] == 'J' ? 1u : 2u); u++) {
            rec(u, MAIL_REC_STORED, 0);
            idx_add(u);
            put_message(u, 0);
        }
        write_state();
        write_index();
        char key[2] = {keys_of[k], 0};
        keys(key);
        CHECK(shell_raw_mode(&sh));
        CHECK_EQ(row_with("Body of message"), -1);      // back in the list
        if (keys_of[k] == 'K')                          // the list is as it was drawn: nothing above
            CHECK(shows(t_rows - 1, "no earlier messages"));
        else                                            // the change or the read found it gone
            CHECK(shows(t_rows - 1, "that message is gone"));
        CHECK(!(state_rec(1)->state & MAIL_REC_DELETE));
        CHECK(!lock_held());
        keys("q");
        nothing_left();
    }
    fresh();                                            // J reads the next one that is still there
    folder(3);
    run_mail("mail");
    keys("\r");
    nrecs = nidx = 0;
    for (uint32_t u = 1; u <= 2; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
        put_message(u, 0);
    }
    write_state();
    write_index();
    keys("J");
    CHECK(row_with("Body of message 2") >= 0);
    keys("q");
    keys("q");
    nothing_left();
}

TEST(a_hostile_sender_and_subject_reach_the_row_as_plain_cells) {
    fresh();
    rec(1, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    idx_add(1);
    idx_text("\x1b[31mred\x1b[0m \xc2\x9b" "31m", "\x1b]0;title\x07 bad \xff\xfe\xc3 end");
    put_message(1, IMAP_FLAG_SEEN);
    rec(2, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    idx_add(2);
    char long_from[300], long_subject[300];
    memset(long_from, 'W', sizeof(long_from) - 1);
    long_from[sizeof(long_from) - 1] = '\0';
    memset(long_subject, 'S', sizeof(long_subject) - 1);
    long_subject[sizeof(long_subject) - 1] = '\0';
    idx_text(long_from, long_subject);
    put_message(2, IMAP_FLAG_SEEN);
    write_state();
    write_index();
    for (int cols = 20; cols <= 100; cols += 40) {
        run_mail("mail");
        resize(24, cols);
        for (int r = 0; r < 3; r++) {
            for (const char *c = t_line(r); *c; c++)
                CHECK((unsigned char)*c >= 0x20 && (unsigned char)*c != 0x7f);
        }
        CHECK_EQ(cursor_row(), 0);
        CHECK(!bold(1));                                // no stray attribute from the escapes
        keys("q");
        nothing_left();
    }
}

TEST(a_failed_render_does_not_fail_the_readers_job) {
    fresh();
    folder(2);
    char path[160];
    run_mail("mail");
    CHECK_EQ(fs_remove(&FS_SYSTEM, msg_path(2, 0, path, sizeof(path))), FS_OK);
    keys("\r");
    CHECK(shows(t_rows - 1, "mail read:"));
    CHECK(!sh.job.failed);
    keys("q");
    CHECK(!sh.job.failed);
    nothing_left();
}

TEST(a_card_replaced_or_pulled_while_a_render_runs_lets_go_of_the_lock) {
    fresh();
    folder(2);
    char path[160];
    static char big[400 * 1024];
    memset(big, 'x', sizeof(big));
    for (size_t i = 70; i < sizeof(big); i += 71)
        big[i] = '\n';
    static const char head[] = "From: Ana <ana@example.com>\r\nSubject: big\r\n"
                               "Content-Type: text/plain\r\n\r\n";
    static char all[sizeof(big) + sizeof(head)];
    memcpy(all, head, sizeof(head) - 1);
    memcpy(all + sizeof(head) - 1, big, sizeof(big));
    CHECK_EQ(put_mine(msg_path(2, 0, path, sizeof(path)), all, sizeof(all) - 1), FS_OK);
    run_mail("mail");
    poll("\r");
    poll(NULL);
    CHECK(lock_held());
    card_id = 2;                                        // replaced under the render
    fake.out_len = 0;
    fake.out[0] = '\0';
    poll(NULL);
    settle();
    CHECK(!shell_raw_mode(&sh));
    CHECK(strstr(shell_error(), "mail: the card changed"));
    nothing_left();
    fresh();                                            // pulled: the render's reads end
    folder(2);
    CHECK_EQ(put_mine(msg_path(2, 0, path, sizeof(path)), all, sizeof(all) - 1), FS_OK);
    run_mail("mail");
    poll("\r");
    poll(NULL);
    CHECK(lock_held());
    mounted = false;
    for (int i = 0; i < 4000 && lock_held(); i++)
        poll(NULL);
    CHECK(!lock_held());                                     // whichever way the render ended
    mounted = true;
    for (int i = 0; i < 3 && shell_raw_mode(&sh); i++)
        keys("q");
    CHECK(!shell_raw_mode(&sh));
    // stub_sdcard_gen.c drops the holds when the card goes out, so the render's own release after
    // it counts there as a second one: not a fault of the reader's.
    stub_bad_releases = 0;
    nothing_left();
}

// --- review: a reset folder, moves ended in every way, keys during a job, a failing transport ----

// The server's answer to one command, whatever the test says (fake_imap_t.choose).
static const char *lie_cmd;
static unsigned lie_bits;
static unsigned lie_for(void *arg, const char *cmd) {
    (void)arg;
    return lie_cmd && !strcmp(cmd, lie_cmd) ? lie_bits : 0;
}
static void server_lies(const char *cmd, unsigned bits) {
    lie_cmd = cmd;
    lie_bits = bits;
    reader_imap.choose = lie_for;
}

TEST(after_a_reset_the_cursors_uid_is_another_message_and_the_list_says_the_old_one_is_gone) {
    fresh();
    folder(3);
    server(5);
    reader_imap.uidvalidity = UV + 1;                   // the server started the folder again
    run_mail("mail");
    keys("j");                                          // UID 2, which exists in the new folder too
    CHECK(shows(cursor_row(), "Subject 2"));
    keys("$");
    job_ends();
    CHECK(says("the message you were on is gone; "));
    CHECK(shows(0, "Subject 5") && shows(4, "Subject 1"));
    keys("q");
    nothing_left();
}

// What a move leaves, wherever it was stopped: the row is an M if and only if the record is
// marked, and the message line says which (a stop in the logout has moved nothing: the change comes
// after it).
static void move_settled(bool moved, bool running) {
    CHECK(!lock_held());
    CHECK(shell_raw_mode(&sh));
    CHECK_EQ((state_rec(2)->state & MAIL_REC_MOVE) != 0, moved);
    if (moved) {
        CHECK(!running || says("moved to Archive"));
        CHECK(shows(1, "Subject 2") && shows(1, "N  M"));
    } else {
        CHECK(!running || says("stopped"));
        CHECK(shows(1, "Subject 2") && !shows(1, "N  M"));
    }
}

TEST(a_move_stopped_or_ended_at_any_pass_says_what_was_done_and_leaves_the_lock_free) {
    static const int passes[] = {0, 1, 2, 3, 4, 8, 40};
    for (unsigned k = 0; k < sizeof(passes) / sizeof(passes[0]); k++) {
        for (int how = 0; how < 3; how++) {             // Ctrl-C, q, the session ending
            fresh();
            folder(3);
            server(3);
            reader_reads_per_step = 1;
            run_mail("mail");
            keys("j");                                  // UID 2
            poll("sArchive\r");
            for (int i = 0; i < passes[k]; i++)
                poll(NULL);
            if (how == 0) {
                bool running = lock_held();
                keys(CTRLC);
                move_settled((state_rec(2)->state & MAIL_REC_MOVE) != 0, running);
                keys("q");
            } else if (how == 1) {
                keys("q");
                CHECK(!shell_raw_mode(&sh));
            } else {
                shell_end(&sh);
                CHECK(!shell_raw_mode(&sh));
            }
            nothing_left();
        }
    }
}

TEST(a_move_whose_logout_fails_is_said_moved_because_it_was) {
    fresh();
    folder(3);
    server(3);
    server_lies("LOGOUT", FAKE_DROP);
    run_mail("mail");
    keys("j");
    keys("sArchive\r");
    job_ends();
    CHECK(says("moved to Archive"));
    CHECK(state_rec(2)->state & MAIL_REC_MOVE);
    keys("q");
    nothing_left();
}

TEST(a_move_with_the_lock_taken_no_network_no_memory_or_the_card_out_says_why) {
    fresh();
    folder(3);
    server(3);
    run_mail("mail");
    keys("j");
    CHECK(mail_lock_take());
    keys("sArchive\r");
    CHECK(says("busy: a mail command is running in another shell"));
    CHECK(lock_held());                                 // still theirs
    mail_lock_release();
    reader_net_down = true;
    keys("s" ERASE "Archive\r");
    job_ends();
    CHECK(says("connection refused"));
    reader_net_down = false;
    reader_net_open_fails = true;
    keys("s" ERASE "Archive\r");
    job_ends();
    CHECK(says("mail move") || says("connect") || says("memory"));
    reader_net_open_fails = false;
    low_memory = true;
    keys("s" ERASE "Archive\r");
    job_ends();
    CHECK(says("not enough free memory"));
    low_memory = false;
    CHECK(row_with("Subject 2") >= 0 && !(state_rec(2)->state & MAIL_REC_MOVE));
    mounted = false;                                    // the card out: nothing is asked of it
    keys("s");
    CHECK(says("the card isn't mounted"));
    mounted = true;
    keys("s" ERASE "Archive\r");                        // and it works at last
    job_ends();
    CHECK(says("moved to Archive"));
    keys("q");
    nothing_left();
}

TEST(a_card_pulled_or_replaced_while_a_move_runs_ends_it_without_touching_the_list) {
    fresh();
    folder(3);
    server(3);
    reader_reads_per_step = 1;
    run_mail("mail");
    keys("j");
    poll("sArchive\r");
    poll(NULL);
    CHECK(lock_held());
    mounted = false;
    job_ends();
    CHECK(row_with("Subject 2") >= 0);                  // the rows stay
    CHECK(!lock_held());
    mounted = true;
    keys("q");
    stub_bad_releases = 0;
    nothing_left();
    fresh();
    folder(3);
    server(3);
    reader_reads_per_step = 1;
    run_mail("mail");
    poll("sArchive\r");
    poll(NULL);
    CHECK(lock_held());
    card_id = 2;
    job_ends();
    CHECK(!shell_raw_mode(&sh));
    card_id = 1;
    stub_bad_releases = 0;
    nothing_left();
}

TEST(s_after_j_and_k_in_the_message_view_moves_the_message_that_is_open) {
    fresh();
    folder(3);
    server(3);
    run_mail("mail");
    keys("\r");                                         // Subject 3
    keys("J");                                          // the next one down: Subject 2
    CHECK(row_with("Body of message 2") >= 0);
    keys("s");
    keys("Archive\r");
    job_ends();
    CHECK(says("moved to Archive"));
    CHECK(state_rec(2)->state & MAIL_REC_MOVE);
    CHECK(!(state_rec(3)->state & MAIL_REC_MOVE) && !(state_rec(1)->state & MAIL_REC_MOVE));
    keys("\r");                                         // the cursor's message (Subject 1)
    CHECK(row_with("Body of message 1") >= 0);
    keys("K");                                          // the one above it: Subject 3
    CHECK(row_with("Body of message 3") >= 0);
    keys("s");
    keys(ERASE "Archive\r");
    job_ends();
    CHECK(state_rec(3)->state & MAIL_REC_MOVE);
    keys("q");
    nothing_left();
}

TEST(a_typed_folder_name_with_a_quote_a_star_utf8_or_64_bytes_is_only_a_name_to_look_up) {
    static const char *const names[] = {
        "a\"b", "*", "%", "Arch\xc3\xa9", "\\", "x y",
        "0123456789012345678901234567890123456789012345678901234567890123",     // 64 bytes
    };
    fresh();
    folder(3);
    server(3);
    run_mail("mail");
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char typed[256];
        snprintf(typed, sizeof(typed), "s" ERASE ERASE ERASE ERASE ERASE ERASE ERASE "%s\r",
                 names[i]);
        keys(typed);
        job_ends();
        CHECK(says("mail move: "));                     // the command's refusal, cut at the width
        CHECK(strlen(names[i]) > 40 || says("no such folder on the server"));
        CHECK(shows(0, "Subject 3") && shell_raw_mode(&sh));
        CHECK(!lock_held());
    }
    CHECK(!(state_rec(3)->state & MAIL_REC_MOVE));
    CHECK(!strstr(reader_imap.log, "UID MOVE"));        // nothing typed reached the server
    keys("q");
    nothing_left();
}

TEST(while_a_job_runs_every_key_of_the_program_waits_and_the_list_alone_moves) {
    fresh();
    folder(3);
    server(5);
    reader_reads_per_step = 1;
    run_mail("mail");
    poll("$");
    poll(NULL);
    CHECK(lock_held());
    static const char keys_waiting[] = "duNF$s\r";
    for (const char *k = keys_waiting; *k; k++) {
        char one[2] = {*k, 0};
        poll(one);
        poll(NULL);
        CHECK(says("syncing: wait, or Ctrl-C stops it"));
        CHECK(lock_held());
    }
    CHECK(!(state_rec(3)->state & MAIL_REC_DELETE) && (eff(3) & IMAP_FLAG_SEEN) == 0);
    job_ends();
    CHECK(says("INBOX: 2 new"));
    CHECK_EQ(fs_remove(&FS_SYSTEM, FLIST), FS_OK);      // (without the list it saved)
    keys("sArchive");                                   // a move waits the same
    poll("\r");
    CHECK(lock_held());
    poll("d");
    CHECK(says("moving: wait, or Ctrl-C stops it"));
    job_ends();
    keys("q");
    nothing_left();
}

TEST(an_empty_list_is_not_read_again_while_a_job_runs) {
    fresh();
    server(2);
    reader_reads_per_step = 1;
    run_mail("mail");
    CHECK(row_with("not synced yet: $ syncs INBOX") >= 0);
    poll("$");
    for (int i = 0; i < 3; i++)
        poll(NULL);
    CHECK(lock_held());
    folder(2);                                          // another shell wrote the folder's state
    fake_now_us += 3000000;                             // and more than 2 s went by
    poll(NULL);
    poll(NULL);
    CHECK(lock_held());
    CHECK(row_with("Subject 2") < 0);                   // the job's end, not the timer, reads it
    CHECK(row_with("not synced yet: $ syncs INBOX") >= 0);
    job_ends();
    CHECK(row_with("Subject 2") >= 0);
    keys("q");
    nothing_left();
}

TEST(a_sync_that_the_transport_ends_badly_says_so_and_leaves_the_lock_and_the_list) {
    enum { OPEN_FAILS, SHORT_WRITES, DROP_IN_LISTING, DROP_IN_FETCH, LOGIN_REFUSED, TLS_FAILS,
           LOGOUT_DROPS, CASES };
    for (int c = 0; c < CASES; c++) {
        fresh();
        folder(2);
        server(6);
        run_mail("mail");
        switch (c) {
        case OPEN_FAILS: reader_net_open_fails = true; break;
        case SHORT_WRITES: reader_net_write_max = 3; break;
        case DROP_IN_LISTING: server_lies("FETCH", FAKE_DROP); break;
        case DROP_IN_FETCH: server_lies("UID FETCH", FAKE_DROP); break;
        case LOGIN_REFUSED: server_lies("AUTHENTICATE", FAKE_REFUSE); break;
        case TLS_FAILS: reader_net_down = true; break;
        case LOGOUT_DROPS: server_lies("LOGOUT", FAKE_DROP); break;
        }
        keys("$");
        job_ends();
        CHECK(!lock_held());
        CHECK(shell_raw_mode(&sh));
        if (c == SHORT_WRITES)
            CHECK(says("INBOX: 4 new"));
        else if (c == LOGOUT_DROPS)
            CHECK(says("INBOX: 4 new"));
        else
            CHECK(!shows(t_rows - 1, "INBOX: 4 new") && !shows(t_rows - 1, "synced") &&
                  t_line(t_rows - 1)[0]);
        keys("j");                                      // the list is as usable as before
        keys("k");
        reader_net_open_fails = reader_net_down = false;
        reader_net_write_max = 0;
        reader_imap.choose = NULL;
        keys("$");                                      // and a sync after it works
        job_ends();
        CHECK(shows(0, "Subject 6"));
        keys("q");
        nothing_left();
    }
}

TEST(a_card_that_comes_back_after_a_job_ended_with_it_out_is_read_again) {
    fresh();
    folder(2);
    server(6);
    reader_reads_per_step = 1;
    run_mail("mail");
    poll("$");
    for (int i = 0; i < 30; i++)
        poll(NULL);
    mounted = false;
    job_ends();
    CHECK(row_with("Subject 6") < 0);                   // nothing read with the card out
    mounted = true;
    fake_now_us += 3000000;
    settle();
    CHECK(count_cur() <= 2 || row_with("Subject 3") >= 0);    // what it downloaded is here now
    stub_bad_releases = 0;
    keys("q");
    nothing_left();
}

// Another shell took message `uid` out of the folder (a sync of a message the server dropped, say).
static void another_shell_removes(uint32_t uid) {
    unsigned k = 0;
    for (unsigned i = 0; i < nrecs; i++)
        if (recs[i].uid != uid)
            recs[k++] = recs[i];
    nrecs = k;
    write_state();
}

TEST(a_message_taken_by_another_shell_before_the_move_is_never_said_moved) {
    for (int when = 0; when < 2; when++) {              // before the answer, after it
        fresh();
        folder(3);
        server(3);
        run_mail("mail");                               // the cursor is on Subject 3
        poll("s");
        if (when == 0)
            another_shell_removes(3);
        poll("Archive\r");
        if (when == 1) {
            CHECK(lock_held());
            another_shell_removes(3);                   // the job has not run its first step
        }
        job_ends();
        CHECK(!shows(t_rows - 1, "moved to"));
        CHECK(says(when ? "mail move" : "that message is gone"));
        CHECK(row_with("Subject 3") < 0 && row_with("Subject 2") >= 0);
        CHECK(!lock_held());
        keys("q");
        nothing_left();
    }
}

// --- `r`, `g`, `m` and the send: the editor over the list and the question ---------------------------

#define CTRLS    "\x13"
#define CTRLQ    "\x11"
#define CTRLEND  "\x1b[1;5F"
#define DRAFTS   "/var/mail/1000/_drafts/work"
#define OUTDIR   "/var/mail/1000/_out/work"

// Names in a directory of the card (the drafts, the built messages), `n` of them at most.
static unsigned dir_count(const char *path, char first[64]) {
    fs_dir_t d;
    static fs_stat_t fi;
    unsigned n = 0;
    if (first)
        first[0] = '\0';
    if (fs_opendir(&d, &FS_SYSTEM, path) != FS_OK)
        return 0;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        if (!n && first)
            snprintf(first, 64, "%.63s", fi.name);
        n++;
    }
    fs_closedir(&d);
    return n;
}

// A draft's text on the card, "" if it isn't there.
static const char *draft_text(const char *name) {
    static char buf[16384];
    char path[160];
    size_t n = 0;
    snprintf(path, sizeof(path), DRAFTS "/%s", name);
    buf[0] = '\0';
    if (fs_mem_get(path, buf, sizeof(buf) - 1, &n) == FS_OK)
        buf[n] = '\0';
    return buf;
}

// The answer is typed at the end of the draft, saved, and the editor left.
static void write_and_leave(const char *text) {
    keys(CTRLEND);
    keys(text);
    keys(CTRLS);
    keys(CTRLQ);
}

TEST(r_makes_the_draft_opens_the_editor_and_yes_sends_it_and_marks_the_row_answered) {
    fresh();
    folder(3);
    run_mail("mail");
    CHECK(shows(0, "Subject 3"));
    keys("r");
    CHECK(shell_raw_mode(&sh));
    CHECK(strstr(draft_text("draft-1"), "In-Reply-To: <m3@example.com>"));
    CHECK(row_with("Re: Subject 3") >= 0);
    CHECK(row_with("> Body of message 3") >= 0);
    CHECK(!lock_held());                                // the lock was the render's only
    write_and_leave("Thanks, Ana.");
    CHECK(says("Send \"Re: Subject 3\" to ana@example.com? (y)es, (e)dit, (l)ater"));
    CHECK(!lock_held());                                // a question holds nothing
    CHECK_EQ(dir_count(OUTDIR, NULL), 1u);              // the message as it goes out
    CHECK_EQ(reader_smtp_opens, 0u);
    keys("y");
    job_ends();
    CHECK(says("sent to 1 recipient"));
    CHECK_EQ(reader_smtp_opens, 1u);
    CHECK_EQ(reader_smtp_messages(), 1u);
    CHECK(strstr(reader_smtp.data, "Thanks, Ana."));
    CHECK(strstr(reader_smtp.data, "In-Reply-To: <m3@example.com>"));
    CHECK(strstr(reader_smtp.data, "To: Ana3 <ana@example.com>"));
    CHECK(draft_text("draft-1")[0] == '\0');            // settled as `mail send` does
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    CHECK(eff(3) & IMAP_FLAG_ANSWERED);                 // the answered mark, on the row
    CHECK(strncmp(t_line(0), "N A ", 4) == 0 || strncmp(t_line(0), "  A ", 4) == 0);
    keys("q");
    nothing_left();
}

// Message `uid` as the reader's folder() made it, with a Cc line besides.
static void put_message_cc(uint32_t uid, const char *to, const char *cc) {
    char path[160], text[640];
    snprintf(text, sizeof(text),
             "From: Ana%u <ana@example.com>\r\nTo: %s\r\nCc: %s\r\nSubject: Subject %u\r\n"
             "Date: Mon, 01 Dec 2025 00:00:00 +0000\r\nMessage-ID: <m%u@example.com>\r\n"
             "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=utf-8\r\n\r\n"
             "Body of message %u\r\n",
             (unsigned)uid, to, cc, (unsigned)uid, (unsigned)uid, (unsigned)uid);
    CHECK_EQ(put_mine(msg_path(uid, 0, path, sizeof(path)), text, strlen(text)), FS_OK);
}

TEST(g_answers_everyone_and_r_only_the_sender) {
    fresh();
    folder(3);
    put_message_cc(3, "me@example.com, Cy <cy@example.com>", "Bob <bob@example.com>");
    run_mail("mail");
    keys("r");
    CHECK(strstr(draft_text("draft-1"), "To: Ana3 <ana@example.com>"));
    CHECK(!strstr(draft_text("draft-1"), "bob@example.com"));
    CHECK(!strstr(draft_text("draft-1"), "cy@example.com"));
    keys(CTRLQ);                                        // not changed: nothing to send
    CHECK(says("draft draft-1 kept, not sent (mail drafts work)"));
    keys("g");
    const char *all = draft_text("draft-2");
    CHECK(strstr(all, "ana@example.com"));
    CHECK(strstr(all, "cy@example.com"));
    CHECK(strstr(all, "bob@example.com"));
    CHECK(!strstr(all, "me@example.com"));              // never to oneself
    write_and_leave("All of you.");
    CHECK(says("(y)es, (e)dit, (l)ater") && shows(t_rows - 1, "+2"));
    keys("y");
    job_ends();
    CHECK(says("sent to 3 recipients"));
    CHECK_EQ(reader_smtp_messages(), 1u);
    CHECK(strstr(reader_smtp.log, "RCPT TO:<bob@example.com>"));
    keys("q");
    nothing_left();
}

TEST(m_writes_a_new_message_in_an_empty_folder_and_sends_it) {
    fresh();
    folder(0);
    run_mail("mail");
    CHECK(row_with("no messages") >= 0);
    keys("m");
    CHECK(shell_raw_mode(&sh));
    CHECK_EQ(dir_count(DRAFTS, NULL), 1u);
    CHECK(row_with("Subject:") >= 0);
    CHECK(!lock_held());
    keys("\x1b[F" "bob@example.com");                   // To: at the end of the first line
    keys("\x1b[B\x1b[B\x1b[B\x1b[F" "Hello there");     // Subject: on the fourth
    keys(CTRLEND "Body text");
    keys(CTRLS);
    keys(CTRLQ);
    CHECK(says("Send \"Hello there\" to bob@example.com? (y)es, (e)dit, (l)ater"));
    keys("y");
    job_ends();
    CHECK(says("sent to 1 recipient"));
    CHECK(strstr(reader_smtp.data, "Subject: Hello there"));
    CHECK(strstr(reader_smtp.data, "Body text"));
    CHECK(!strstr(reader_smtp.data, "In-Reply-To"));
    keys("q");
    nothing_left();
}

TEST(later_keeps_the_draft_and_edit_opens_the_editor_again) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("r");
    write_and_leave("first");
    CHECK_EQ(dir_count(OUTDIR, NULL), 1u);
    keys("l");                                          // later
    CHECK(says("draft draft-1 kept, not sent (mail drafts work)"));
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);              // the built message goes, the draft stays
    CHECK(strstr(draft_text("draft-1"), "first"));
    CHECK_EQ(reader_smtp_opens, 0u);
    CHECK(!lock_held());
    keys("j");                                          // the list is the reader's again
    CHECK(shows(cursor_row(), "Subject 2"));
    keys("k" "r");
    keys(CTRLEND "second");
    keys(CTRLS CTRLQ);
    keys("e");                                          // edit: the draft in the editor again
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    CHECK(row_with("second") >= 0);
    keys(CTRLEND " and more");
    keys(CTRLS CTRLQ);
    CHECK(says("(y)es, (e)dit, (l)ater"));
    keys("y");
    job_ends();
    CHECK(says("sent to 1 recipient"));
    CHECK(strstr(reader_smtp.data, "second and more"));
    CHECK_EQ(reader_smtp_messages(), 1u);
    CHECK(strstr(draft_text("draft-1"), "first"));      // the other draft is still there
    keys("q");
    nothing_left();
}

TEST(an_editor_closed_without_saving_keeps_the_draft_and_sends_nothing) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("r");
    keys(CTRLQ);                                        // not changed
    CHECK(says("draft draft-1 kept, not sent (mail drafts work)"));
    keys("r");
    keys(CTRLEND "zzz");
    keys(CTRLQ);                                        // the editor asks before it drops them
    CHECK(row_with("zzz") >= 0);
    keys(CTRLQ);
    CHECK(says("changes dropped; draft draft-2 kept, not sent (mail drafts work)"));
    CHECK(!strstr(draft_text("draft-2"), "zzz"));
    CHECK(strstr(draft_text("draft-2"), "In-Reply-To"));
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    CHECK_EQ(reader_smtp_opens, 0u);
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

// The draft is answered, saved, and the question is open.
static void question_open(void) {
    keys("r");
    write_and_leave("An answer.");
    CHECK(says("(y)es, (e)dit, (l)ater"));
}

// The room the pager is said to take (edit_view_file_need(), what `mail read` is admitted with) is
// what it takes, of a text larger than its window.
TEST(the_pager_takes_what_its_need_says) {
    fresh();
    static char text[20000];
    memset(text, 'x', sizeof(text));
    for (size_t i = 79; i < sizeof(text); i += 80)
        text[i] = '\n';
    CHECK_EQ(fs_mem_put("/long.txt", text, sizeof(text)), FS_OK);
    size_t state, window;
    edit_view_file_need(&state, &window);
#ifdef SOS_MAIL_PSRAM
    CHECK_EQ(window, 0);
#else
    CHECK_EQ(window, 16 * 1024);
#endif
    sh.login_uid = 0;
    edit_view_file(&sh, "/long.txt", "more");
    CHECK(shell_raw_mode(&sh));
    size_t took = heap_tag_used_in(HEAP_EDIT, HEAP_POOL_SRAM);     // (the allocator rounds up)
    CHECK(took >= state + window && took < state + window + 64);
    keys("q");
    CHECK(!shell_raw_mode(&sh));
    nothing_left();
}

// A refusal too long for the row beside the draft's name is cut after what it needs (#1369).
TEST(a_build_refused_for_one_piece_is_said_in_whole_words) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("r");
    keys(CTRLEND "text" CTRLS);
    largest_kb = 2;
    keys(CTRLQ);
    job_ends();
    CHECK(says(" KB needed); kept: mail send work draft-1"));
    largest_kb = 0;
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    keys("q");
    nothing_left();
}

// `mail send` at the prompt whose question is never answered (#1374): the message waiting for it
// (8 KB) and its .eml go when the session ends or its line is given up, once, and another shell's
// message waits on.
TEST(a_send_question_goes_with_its_session) {
    static const char body[] = "To: ana@example.com\nSubject: Hi\n\nhi\n";
    fresh();
    folder(1);
    mkdirs(DRAFTS);
    CHECK_EQ(fs_mem_put(DRAFTS "/hello", body, strlen(body)), FS_OK);
    own_mine(DRAFTS);
    for (int by_key = 0; by_key < 2; by_key++) {
        run_mail("mail send work hello");
        job_ends();
        CHECK(sh.ask.fn != NULL);
        CHECK(heap_tag_used(HEAP_MAIL) >= 8 * 1024);
        CHECK_EQ(dir_count(OUTDIR, NULL), 1u);
        CHECK(!lock_held());                            // the question holds no lock
        if (by_key)
            keys("\x03");
        else
            shell_end(&sh);
        CHECK(sh.ask.fn == NULL);
        CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
        CHECK_EQ(dir_count(DRAFTS, NULL), 1u);
        nothing_left();
    }
    run_mail("mail send work hello");
    job_ends();
    static shell_t other;                               // another session ends: this one's waits
    shell_init(&other, &io_ssh, &fake);
    shell_end(&other);
    CHECK(sh.ask.fn != NULL);
    CHECK_EQ(dir_count(OUTDIR, NULL), 1u);
    shell_end(&sh);
    shell_end(&sh);                                     // a second end finds nothing to give back
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    nothing_left();
}

TEST(a_send_the_server_or_the_network_refuses_says_why_and_keeps_the_draft) {
    fresh();                                            // no network
    folder(3);
    run_mail("mail");
    reader_smtp_down = true;
    question_open();
    keys("y");
    job_ends();
    CHECK(says("not sent: connection refused (test)"));
    CHECK(strstr(draft_text("draft-1"), "An answer."));
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    CHECK(!(eff(3) & IMAP_FLAG_ANSWERED));
    keys("q");
    nothing_left();
    fresh();                                            // the server refuses the recipient
    folder(3);
    run_mail("mail");
    reader_smtp.refuse_rcpt = 0;
    question_open();
    keys("y");
    job_ends();
    CHECK(says("not sent: the server refused ana@example.com (550"));
    CHECK_EQ(reader_smtp_messages(), 0u);
    CHECK(strstr(draft_text("draft-1"), "An answer."));
    CHECK(!(eff(3) & IMAP_FLAG_ANSWERED));
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

TEST(a_reply_or_a_send_without_memory_or_with_the_lock_taken_says_so_and_keeps_the_draft) {
    fresh();
    folder(3);
    run_mail("mail");
    low_memory = true;                                  // not even room for the capture's block
    keys("r");                                          // (in the pool, the reply's own words)
    CHECK(shows(t_rows - 1, "not enough free memory for its output") ||
          shows(t_rows - 1, "not enough free memory to reply ("));
    CHECK_EQ(dir_count(DRAFTS, NULL), 0u);
    low_memory = false;
#ifdef SOS_MAIL_PSRAM
    free_kb = 60;                                       // the reply's blocks are the pool's: SRAM's
#else                                                   // part is the account and the reserve
    free_kb = 100;                                      // the block fits; the reply's room doesn't
#endif
    keys("r");
    CHECK(says("not enough free memory to reply ("));
    CHECK(shows(t_rows - 1, free_kb == 60 ? "KB needed, 60 KB free" : "KB needed, 100 KB free"));
    CHECK_EQ(dir_count(DRAFTS, NULL), 0u);
    CHECK(!lock_held());
    free_kb = 0;
    CHECK(mail_lock_take());                            // another shell's mail command
    keys("r");
    CHECK(says("busy: a mail command is running in another shell"));
    CHECK_EQ(dir_count(DRAFTS, NULL), 0u);
    mail_lock_release();
    keys("r");                                          // the build's turn
    keys(CTRLEND "text" CTRLS);
    CHECK(mail_lock_take());
    keys(CTRLQ);
    CHECK(says("busy: a mail command is running in another shell; kept: mail send work draft-1"));
    mail_lock_release();
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    keys("r");                                          // the question is open, memory runs short
    keys(CTRLEND "text" CTRLS CTRLQ);
    CHECK(says("(y)es, (e)dit, (l)ater"));
    free_kb = 100;
    keys("y");
    job_ends();
    CHECK(says("not enough free memory to send"));
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);              // the question is given up
    free_kb = 0;
    keys("r");                                          // and the lock, after the question
    keys(CTRLEND "text" CTRLS CTRLQ);
    CHECK(mail_lock_take());
    keys("y");
    mail_lock_release();
    CHECK(says("busy: a mail command is running in another shell (not sent)"));
    CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
    CHECK_EQ(reader_smtp_opens, 0u);
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

TEST(a_marked_row_is_not_answered_and_the_card_out_stops_a_send) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("d" "k");                                      // 3 marked deleted, the cursor back on it
    CHECK(shows(cursor_row(), "Subject 3"));
    keys("r");
    CHECK(says("deleted: u undeletes"));
    keys("g");
    CHECK(says("deleted: u undeletes"));
    CHECK_EQ(dir_count(DRAFTS, NULL), 0u);
    keys("j");
    question_open();                                    // on 2
    mounted = false;
    keys("y");
    CHECK(says("the card isn't mounted (sd mount); draft draft-1 kept"));
    CHECK(row_with("Send ") < 0);                         // the question is gone
    mounted = true;
    CHECK_EQ(reader_smtp_opens, 0u);
    keys("q");
    nothing_left();
}

TEST(ctrl_c_stops_the_draft_the_build_and_the_send_wherever_they_are) {
    unsigned stopped_draft = 0, stopped_build = 0, stopped_send = 0;
    for (unsigned k = 0; k < 5; k++) {                  // the draft's making
        fresh();
        folder(3);
        run_mail("mail");
        poll("r");
        for (unsigned i = 0; i < k; i++)
            poll(NULL);
        bool running = row_with("making the draft") >= 0;
        keys(CTRLC);
        CHECK(!lock_held());
        CHECK(shell_raw_mode(&sh));
        if (running) {
            stopped_draft++;
            CHECK(says("stopped; no draft made"));
            CHECK_EQ(dir_count(DRAFTS, NULL), 0u);      // not even its placeholder
        } else {
            CHECK(row_with("Re: Subject 3") >= 0);      // the editor is up: Ctrl-C is its own
            keys(CTRLQ);
        }
        keys("q");
        nothing_left();
    }
    CHECK(stopped_draft >= 2);
    for (unsigned k = 0; k < 6; k++) {                  // the build
        fresh();
        folder(3);
        run_mail("mail");
        keys("r");
        keys(CTRLEND "text" CTRLS);
        poll(CTRLQ);
        for (unsigned i = 0; i < k; i++)
            poll(NULL);
        bool building = row_with("preparing the message") >= 0;
        keys(CTRLC);                                    // or, if it was done, the question's
        CHECK(!lock_held());
        CHECK(shell_raw_mode(&sh));
        CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
        CHECK(strstr(draft_text("draft-1"), "text"));
        CHECK(row_with("(y)es") < 0);
        if (building) {
            stopped_build++;
            CHECK(says("stopped; draft draft-1 kept, not sent (mail drafts work)"));
        }
        else
            CHECK(says("draft draft-1 kept, not sent (mail drafts work)"));
        CHECK_EQ(reader_smtp_opens, 0u);
        keys("q");
        nothing_left();
    }
    CHECK(stopped_build >= 1);
    static const unsigned passes[] = {0, 1, 3, 6, 10, 20, 35, 60, 120};
    for (unsigned k = 0; k < sizeof(passes) / sizeof(passes[0]); k++) {     // the send
        fresh();
        folder(3);
        run_mail("mail");
        question_open();
        reader_reads_per_step = 1;                      // many passes, as on a network
        poll("y");
        for (unsigned i = 0; i < passes[k]; i++)
            poll(NULL);
        bool sending = lock_held();
        keys(CTRLC);
        CHECK(!lock_held());
        CHECK(shell_raw_mode(&sh));
        if (sending && reader_smtp.messages == 0) {
            stopped_send++;
            CHECK(says("stopped: not sent; draft draft-1 kept"));
        }
        if (reader_smtp.messages == 0 && !strstr(fake.out, "sent"))
            CHECK(strstr(draft_text("draft-1"), "An answer."));
        CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
        keys("q");
        nothing_left();
    }
    CHECK(stopped_send >= 3);
}

TEST(a_send_question_open_is_given_up_when_the_reader_ends_by_any_way) {
    for (int how = 0; how < 5; how++) {         // the session ends, q, Ctrl-C, the card pulled, later
        fresh();
        folder(3);
        run_mail("mail");
        question_open();
        CHECK_EQ(dir_count(OUTDIR, NULL), 1u);
        fake.out_len = 0;
        fake.out[0] = '\0';
        if (how == 0) {
            shell_end(&sh);
            CHECK(!shell_raw_mode(&sh));
        } else if (how == 1) {
            keys("q");
            CHECK(!shell_raw_mode(&sh));
            CHECK(strstr(shell_error(), "mail: draft draft-1 kept, not sent (mail drafts work)"));
        } else if (how == 2) {
            keys(CTRLC);
            CHECK(shell_raw_mode(&sh));
            CHECK(says("draft draft-1 kept, not sent (mail drafts work)"));
            CHECK(row_with("(y)es") < 0);
            keys("q");
        } else if (how == 3) {
            card_id = 2;                        // another card
            fs_mem_card_change(true);
            keys("j");
            CHECK(!shell_raw_mode(&sh));
            CHECK(strstr(shell_error(), "mail: the card changed"));
        } else {
            keys("x");                          // any other key is ignored: the question stays
            CHECK(says("(y)es, (e)dit, (l)ater"));
            keys("l");
            keys("q");
        }
        CHECK_EQ(reader_smtp_opens, 0u);
        CHECK(!lock_held());
        if (how != 3) {
            CHECK_EQ(dir_count(OUTDIR, NULL), 0u);      // the built message is removed
            CHECK(strstr(draft_text("draft-1"), "An answer."));
        }
        nothing_left();
    }
}

TEST(r_g_and_m_from_the_message_view_close_the_pager_first_and_open_the_editor) {
    fresh();
    accounts[n_accounts++] = "home";                    // the account list is the stack's bottom
    folder(3);
    run_mail("mail");
    keys("\r");                                         // the account list: work
    keys("\r");                                         // the message: accounts, list, pager
    CHECK(row_with("Body of message 3") >= 0);
    keys("r");
    CHECK_EQ(row_with("Body of message 3 "), -1);       // the pager is gone
    CHECK(row_with("Re: Subject 3") >= 0);              // the editor, over the list
    keys(CTRLQ);
    CHECK(says("draft draft-1 kept, not sent (mail drafts work)"));
    CHECK(shows(cursor_row(), "Subject 3"));            // the list, the message read
    CHECK(!(state_rec(3)->flags & 0) && (eff(3) & IMAP_FLAG_SEEN));
    keys("\r");
    keys("g");
    CHECK(row_with("Re: Subject 3") >= 0);
    keys(CTRLQ);
    CHECK(says("draft draft-2 kept, not sent (mail drafts work)"));
    keys("\r");
    keys("m");
    CHECK(row_with("Subject:") >= 0);
    keys(CTRLQ);
    CHECK(says("draft draft-3 kept, not sent (mail drafts work)"));
    keys("\r");
    keys("r");                                          // the whole way: save, ask, send
    write_and_leave("From the pager.");
    CHECK(says("(y)es, (e)dit, (l)ater"));
    keys("y");
    job_ends();
    CHECK(says("sent to 1 recipient"));
    CHECK(eff(3) & IMAP_FLAG_ANSWERED);
    CHECK(shell_raw_mode(&sh));
    keys("q");                                          // back to the account list
    CHECK(shell_raw_mode(&sh));
    keys("q");
    nothing_left();
}

// A Sent folder on the server, for an account that keeps a copy of what it sends.
static void with_sent_copy(void) {
    account_append = true;
    fake_box_t *b = fake_imap_add_box(&reader_imap, "Sent", false);
    CHECK(b != NULL);
    if (b)
        b->sent = true;
}

// What the card says became of draft-1: it is gone (the server took the message), carries the
// maybe-sent mark, or is as it was.
static int draft_fate(void) {
    if (!draft_text("draft-1")[0])
        return 1;                                       // gone: sent
    return exists(DRAFTS "/draft-1.maybe") ? 2 : 0;     // maybe-sent mark, or not sent
}

TEST(ctrl_c_after_the_server_took_the_message_says_it_was_sent_and_the_draft_is_gone) {
    unsigned seen[3] = {0, 0, 0};
    for (unsigned k = 0; k < 260; k += 2) {             // every few passes of the whole send
        fresh();
        folder(3);
        with_sent_copy();
        run_mail("mail");
        question_open();
        reader_reads_per_step = 1;                      // many passes, as on a network
        poll("y");
        for (unsigned i = 0; i < k; i++)
            poll(NULL);
        if (!lock_held()) {                             // it was over: nothing to stop
            keys("q");
            nothing_left();
            continue;
        }
        keys(CTRLC);
        CHECK(!lock_held());
        CHECK(shell_raw_mode(&sh));
        int fate = draft_fate();
        seen[fate]++;
        if (fate == 1)
            CHECK(says("stopped: the message was sent (check Sent for its copy)"));
        else if (fate == 2)
            CHECK(says("stopped: it may have been sent, check Sent first; draft draft-1 kept"));
        else
            CHECK(says("stopped: not sent; draft draft-1 kept"));
        CHECK_EQ(dir_count(OUTDIR, NULL) == 0 || fate == 1, true);
        if (fate == 0)
            CHECK_EQ(reader_smtp_messages(), 0u);
        keys("q");
        nothing_left();
    }
    CHECK(seen[0] >= 1 && seen[1] >= 1);                // before the server took it, after it
}

TEST(q_during_the_build_or_the_send_leaves_the_reader_saying_what_became_of_the_message) {
    unsigned told[3] = {0, 0, 0};
    for (unsigned k = 0; k < 7; k++) {                  // the build
        fresh();
        folder(3);
        run_mail("mail");
        keys("r");
        keys(CTRLEND "text" CTRLS);
        poll(CTRLQ);
        for (unsigned i = 0; i < k; i++)
            poll(NULL);
        bool building = row_with("preparing the message") >= 0;
        fake.out_len = 0;
        fake.out[0] = '\0';
        keys("q");
        CHECK(!shell_raw_mode(&sh));
        if (building)
            CHECK(strstr(shell_error(), "mail: stopped: nothing sent; draft draft-1 kept"));
        CHECK_EQ(dir_count(OUTDIR, NULL), 0u);
        nothing_left();
    }
    for (unsigned k = 0; k < 200; k += 3) {             // the send
        fresh();
        folder(3);
        with_sent_copy();
        run_mail("mail");
        question_open();
        reader_reads_per_step = 1;
        poll("y");
        for (unsigned i = 0; i < k; i++)
            poll(NULL);
        bool sending = lock_held();
        fake.out_len = 0;
        fake.out[0] = '\0';
        keys("q");
        CHECK(!shell_raw_mode(&sh));
        CHECK(!lock_held());
        if (sending) {                                  // never silent
            int fate = draft_fate();
            told[fate]++;
            if (fate == 1)
                CHECK(strstr(shell_error(), "mail: stopped: the message was sent"));
            else if (fate == 2)
                CHECK(strstr(shell_error(), "mail: stopped: it may have been sent"));
            else
                CHECK(strstr(shell_error(), "mail: stopped: not sent; draft draft-1 kept"));
        }
        nothing_left();
    }
    CHECK(told[0] >= 1 && told[1] >= 1);
    fresh();                                            // the session ending: no line to say, no leftovers
    folder(3);
    with_sent_copy();
    run_mail("mail");
    question_open();
    reader_reads_per_step = 1;
    poll("y");
    for (int i = 0; i < 8; i++)
        poll(NULL);
    CHECK(lock_held());
    shell_end(&sh);
    CHECK(!shell_raw_mode(&sh));
    CHECK(dir_count(OUTDIR, NULL) == 0 || draft_fate() == 1);   // a copy for Sent may be all left
    nothing_left();
}

TEST(a_send_the_server_answers_too_late_for_says_it_may_have_been_sent_and_keeps_the_draft) {
    fresh();
    folder(3);
    run_mail("mail");
    reader_smtp.close_after_dot = true;                 // the message went; the answer never came
    question_open();
    keys("y");
    job_ends();
    CHECK(says("may have been sent"));
    CHECK_EQ(reader_smtp_messages(), 1u);
    CHECK_EQ(draft_fate(), 2);
    CHECK(!(eff(3) & IMAP_FLAG_ANSWERED));
    keys("q");
    nothing_left();
}

// A reply to message 3, which has this From and Subject (UTF-8 as sent), and the question's row at
// each width: the three answers whole, the address whole or marked as cut, the subject cut first.
static void fitted(const char *from, const char *subject, int cols, const char *to_shown,
                   const char *subject_shown) {
    fresh();
    folder(3);
    char path[160], text[1024];
    snprintf(text, sizeof(text),
             "From: <%s>\r\nTo: me@example.com\r\nSubject: %s\r\n"
             "Date: Mon, 01 Dec 2025 00:00:00 +0000\r\nMessage-ID: <m3@example.com>\r\n"
             "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=utf-8\r\n\r\nBody\r\n",
             from, subject);
    CHECK_EQ(put_mine(msg_path(3, 0, path, sizeof(path)), text, strlen(text)), FS_OK);
    run_mail("mail");
    resize(24, cols);
    keys("r");
    write_and_leave("x");
    const char *row = t_line(t_rows - 1);
    if (!strstr(row, cols >= 28 ? "(y)es, (e)dit, (l)ater" : "y/e/l"))
        printf("width %d: bottom row '%s'\n", cols, row);
    if (cols >= 28)
        CHECK(strstr(row, "(y)es, (e)dit, (l)ater") != NULL);
    else
        CHECK(strstr(row, "y/e/l") != NULL);
    if (to_shown && !strstr(row, to_shown))
        printf("width %d: expected '%s' in '%s'\n", cols, to_shown, row);
    if (subject_shown && !strstr(row, subject_shown))
        printf("width %d: expected '%s' in '%s'\n", cols, subject_shown, row);
    if (to_shown)
        CHECK(strstr(row, to_shown) != NULL);
    if (subject_shown)
        CHECK(strstr(row, subject_shown) != NULL);
    if (!to_shown && cols >= 28 && cols < 36)
        CHECK(strstr(row, "Send? ") != NULL);
    keys("l");
    keys("q");
    nothing_left();
}

TEST(the_send_question_fits_the_width_the_answers_whole_the_address_marked_when_cut) {
    const char *addr = "longlocalpartname@subdomain.example.com";
    const char *subject = "A fairly long subject that is not going to fit next to anything";
    fitted("ana@example.com", "Hi", 80, "to ana@example.com?", "\"Re: Hi\"");
    fitted("ana@example.com", subject, 80, "to ana@example.com?", "Re: A fairly long subject");
    fitted("ana@example.com", subject, 60, "to ana@example.com?", "…\"");   // cut, marked
    fitted("ana@example.com", subject, 40, "to …ple.com?", NULL);   // no room: the end, marked
    fitted(addr, "Hi", 80, addr, NULL);                 // whole when it fits
    fitted(addr, "Hi", 60, "longl…@subdomain.example.com?", NULL);  // the name cut, the domain kept
    fitted(addr, "Hi", 48, "to …ain.example.com?", NULL);   // the end of it behind a mark
    fitted(addr, "Hi", 30, NULL, NULL);                 // no room for an address: just the answers
    fitted(addr, "Hi", 28, NULL, NULL);
    fitted(addr, subject, 24, NULL, NULL);              // the narrowest: "Send? y/e/l"
    fitted("ana@example.com", "日本語のとても長い件名がここにあります日本語のとても長い件名",
           60, "to ana@example.com?", "…\"");
    fitted("ana@example.com", "日本語", 80, "to ana@example.com?", "\"Re: 日本語\"");
}

// A Subject of invisible and bidi-control code points, which the screen draws as one '?' each
// though the width table gives some none (U+E0100..): the answers must stay whole at every width.
// (The draft parser refuses them in a typed Subject, so they come in with the message replied to.)
TEST(a_subject_of_invisible_code_points_cannot_clip_the_answers) {
    char subject[512] = "";
    for (int i = 0; i < 25; i++)       // 100 code points: U+E0100 (no width), U+202E, U+200B, U+2060
        strcat(subject, "\xf3\xa0\x84\x80\xe2\x80\xae\xe2\x80\x8b\xe2\x81\xa0");
    fitted("ana@example.com", subject, 80, NULL, NULL);
    fitted("ana@example.com", subject, 60, NULL, NULL);
    fitted("ana@example.com", subject, 40, NULL, NULL);
    fitted("ana@example.com", subject, 28, NULL, NULL);
    fitted("ana@example.com", subject, 24, NULL, NULL);
}

TEST(a_question_asked_wide_is_fitted_again_when_the_terminal_narrows) {
    fresh();
    folder(3);
    run_mail("mail");
    question_open();
    CHECK(says("Send \"Re: Subject 3\" to ana@example.com? (y)es, (e)dit, (l)ater"));
    resize(24, 36);
    keys("");
    CHECK(shows(t_rows - 1, "(y)es, (e)dit, (l)ater"));
    CHECK(shows(t_rows - 1, "Send? "));                 // no room for an address at 36
    keys("l");
    keys("q");
    nothing_left();
}

TEST(the_address_shown_is_the_first_to_not_a_bcc_listed_before_it) {
    fresh();
    folder(0);
    run_mail("mail");
    keys("m");
    keys("\x1b[B\x1b[B\x1b[F" "sec@example.com");       // Bcc: sec@example.com, on the third line
    keys("\x0b");                                       // cut that line...
    keys("\x1b[1;5H" "\x15");                           // ...and put it above To:
    keys("\x1b[F" "pub@example.com");                   // To: pub@example.com, now the second
    keys("\x1b[B\x1b[B\x1b[F" "S");                     // Subject: S
    keys(CTRLEND "body");
    keys(CTRLS CTRLQ);
    CHECK(says("Send \"S\" to pub@example.com +1? (y)es, (e)dit, (l)ater"));
    keys("l");
    keys("q");
    nothing_left();
}

TEST(no_key_acts_while_a_built_message_waits_for_its_question) {
    fresh();
    folder(3);
    server(3);
    run_mail("mail");
    keys("r");
    keys(CTRLEND "text" CTRLS);
    poll(CTRLQ);
    poll("/Subj");                                      // a search typed while the message is built
    settle();                                           // built; the row is the search's
    CHECK(row_with("(y)es") < 0);
    poll("ect 1\r" "m" "$" "r" "\r");                   // typed ahead: the search ends, then keys
    CHECK(says("answer its question first") || row_with("(y)es") >= 0);
    settle();
    CHECK(strstr(draft_text("draft-1"), "text"));
    CHECK(draft_text("draft-2")[0] == '\0');            // no `m`, no `r` made a draft
    CHECK_EQ(reader_imap_opens, 0u);                    // no `$` synced
    CHECK(says("Send \"Re: Subject 3\" to ana@example.com? (y)es, (e)dit, (l)ater"));
    keys("e");                                          // edit opens this draft, not another
    CHECK(row_with("text") >= 0);
    keys(CTRLQ);
    keys("q");
    nothing_left();
}

TEST(a_save_dropped_afterwards_sends_the_saved_text_and_a_failed_save_asks_nothing) {
    fresh();
    folder(3);
    run_mail("mail");
    keys("r");
    keys(CTRLEND "saved text");
    keys(CTRLS);
    keys(" and more typed after");
    keys(CTRLQ CTRLQ);                                  // dropped: the editor asks, twice
    CHECK(says("(y)es, (e)dit, (l)ater"));              // it was saved once: the question comes
    keys("y");
    job_ends();
    CHECK(says("sent to 1 recipient"));
    CHECK(strstr(reader_smtp.data, "saved text"));
    CHECK(!strstr(reader_smtp.data, "more typed after"));
    keys("k" "r");                                      // a save that fails never asks
    keys(CTRLEND "lost text");
    mounted = false;
    keys(CTRLS);
    mounted = true;
    keys(CTRLQ CTRLQ);
    CHECK(says("changes dropped; draft draft-1 kept, not sent (mail drafts work)"));
    CHECK(row_with("(y)es") < 0);
    CHECK_EQ(reader_smtp_messages(), 1u);
    keys("q");
    nothing_left();
}

TEST(r_and_g_refuse_a_folder_another_shell_reset_or_a_message_it_took) {
    fresh();
    folder(3);
    run_mail("mail");
    state_uv = UV + 1;                                  // another shell: the folder started again
    write_state();
    keys("r");
    CHECK(says("the folder was reset since"));
    CHECK_EQ(dir_count(DRAFTS, NULL), 0u);
    keys("q");
    nothing_left();
    fresh();
    folder(3);
    run_mail("mail");
    nrecs = nidx = 0;                                   // another shell: 3 is gone
    for (uint32_t u = 1; u <= 2; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state();
    write_index();
    keys("g");
    CHECK(says("that message is gone"));
    CHECK_EQ(dir_count(DRAFTS, NULL), 0u);
    keys("q");
    nothing_left();
}

TEST_MAIN(
    RUN(mail_opens_the_only_account_with_the_newest_first_and_the_cursor_on_the_first_unread);
    RUN(enter_reads_the_message_in_the_pager_and_marks_it_seen_in_the_file_it_renames);
    RUN(left_in_the_message_view_goes_back_and_right_in_the_list_reads);
    RUN(the_keys_of_the_message_view_act_in_the_list);
    RUN(j_and_k_read_the_next_and_the_previous_message);
    RUN(a_message_that_fails_to_render_says_so_and_leaves_the_lock_free);
    RUN(ctrl_c_stops_a_render_under_way);
    RUN(the_session_ending_ends_a_render_and_an_open_message);
    RUN(a_message_with_only_its_header_stored_reads_as_mail_read_does_and_stays_unseen);
    RUN(a_busy_mail_lock_or_low_memory_says_so_and_changes_nothing);
    RUN(d_marks_the_message_and_moves_on_u_brings_it_back_and_nothing_is_printed);
    RUN(n_and_f_toggle_the_flags_and_the_row_shows_them);
    RUN(a_marked_row_refuses_the_keys_but_u_in_the_words_the_design_gives);
    RUN(a_message_not_on_the_card_says_where_to_fetch_it_and_is_not_read);
    RUN(a_change_made_elsewhere_refreshes_the_list_and_the_cursor_stays_on_its_message);
    RUN(a_folder_reset_since_the_list_was_made_refuses_the_change_in_words);
    RUN(d_in_trash_asks_before_deleting_for_good);
    RUN(tab_goes_to_the_next_unread_message_and_says_when_there_is_none);
    RUN(a_folder_without_messages_says_why_and_still_opens);
    RUN(mail_open_names_the_account_and_the_folder_and_refuses_what_it_cannot_open);
    RUN(the_mail_of_an_older_sos_is_not_opened);
    RUN(the_account_list_says_an_older_soss_mail_in_a_line_that_fits);
    RUN(mail_open_of_a_name_that_is_refused_asks_the_store_nothing);
    RUN(a_folder_of_another_version_says_so_in_its_empty_list);
    RUN(mail_with_no_account_or_a_broken_one_says_so);
    RUN(mail_refuses_without_a_card_and_when_the_memory_is_short);
    RUN(several_accounts_show_their_list_first_and_enter_opens_one);
    RUN(a_card_pulled_out_keeps_the_rows_it_showed_and_touches_nothing);
    RUN(a_card_replaced_closes_the_reader_with_the_card_layers_words);
    RUN(the_rows_follow_the_width_the_date_goes_first_then_the_sender_shortens);
    RUN(a_sync_brings_new_mail_above_and_the_cursor_stays_on_its_message);
    RUN(a_message_gone_from_the_server_goes_and_the_list_says_so);
    RUN(a_folder_never_synced_is_filled_by_the_sync_inbox_and_another);
    RUN(ctrl_c_stops_a_sync_wherever_it_is_and_the_lock_and_the_list_are_free);
    RUN(a_sync_with_the_lock_taken_or_no_network_or_no_memory_says_why_and_changes_nothing);
    RUN(s_moves_the_message_by_uid_though_the_list_has_been_renumbered_under_the_reader);
    RUN(s_from_the_message_view_asks_in_the_list_and_remembers_the_folder);
    RUN(a_move_that_is_refused_says_so_and_the_row_stays);
    RUN(the_session_ending_or_q_ends_a_running_sync_and_a_move_and_leaves_the_lock_free);
    RUN(a_sync_goes_on_while_the_session_is_detached_and_its_result_is_there_on_attach);
    RUN(a_card_pulled_out_or_replaced_during_a_sync_ends_it_and_the_reader_says_so);
    RUN(a_delete_marked_in_the_reader_is_pushed_by_the_sync_and_an_undelete_downloads_again);
    RUN(a_tall_terminal_is_all_used_with_psram_and_65_rows_of_it_without);
    RUN(a_detached_session_goes_on_reading_without_drawing_and_draws_again_when_back);
    RUN(h_in_the_message_view_opens_the_page_of_keys_and_goes_back_to_the_message);
    RUN(h_and_the_question_mark_in_the_list_open_the_page_of_keys_in_an_empty_one_too);
    RUN(dollar_in_the_message_view_closes_it_and_syncs_the_folder);
    RUN(a_sync_in_another_shell_shows_in_the_list_with_no_key);
    RUN(a_sync_in_another_shell_says_a_message_gone_and_nothing_when_nothing_changed);
    RUN(new_mail_from_another_shell_is_told_though_a_key_read_the_folder_first);
    RUN(new_mail_of_a_sync_still_running_elsewhere_is_told_at_its_end);
    RUN(new_mail_from_another_shell_is_not_told_under_a_message_just_opened);
    RUN(new_mail_from_another_shell_does_not_cover_words_not_read_yet);
    RUN(a_sync_in_another_shell_waits_for_the_open_message_or_question);
    RUN(a_sync_in_another_shell_waits_for_a_typed_row_number_and_a_running_search);
    RUN(a_sync_in_another_shell_with_the_card_out_is_read_when_it_is_back);
    RUN(an_empty_list_is_read_again_and_a_sync_elsewhere_fills_it);
    RUN(the_account_list_tells_a_card_out_or_replaced_in_the_card_words);
    RUN(without_a_terminal_the_reader_is_refused);
    RUN(the_session_ending_with_the_accounts_the_list_and_the_pager_open_frees_all);
    RUN(a_message_that_vanishes_under_the_open_pager_is_said_gone_for_every_key);
    RUN(a_hostile_sender_and_subject_reach_the_row_as_plain_cells);
    RUN(a_failed_render_does_not_fail_the_readers_job);
    RUN(a_card_replaced_or_pulled_while_a_render_runs_lets_go_of_the_lock);
    RUN(r_makes_the_draft_opens_the_editor_and_yes_sends_it_and_marks_the_row_answered);
    RUN(g_answers_everyone_and_r_only_the_sender);
    RUN(m_writes_a_new_message_in_an_empty_folder_and_sends_it);
    RUN(later_keeps_the_draft_and_edit_opens_the_editor_again);
    RUN(an_editor_closed_without_saving_keeps_the_draft_and_sends_nothing);
    RUN(the_pager_takes_what_its_need_says);
    RUN(a_build_refused_for_one_piece_is_said_in_whole_words);
    RUN(a_send_question_goes_with_its_session);
    RUN(a_send_the_server_or_the_network_refuses_says_why_and_keeps_the_draft);
    RUN(a_reply_or_a_send_without_memory_or_with_the_lock_taken_says_so_and_keeps_the_draft);
    RUN(a_marked_row_is_not_answered_and_the_card_out_stops_a_send);
    RUN(ctrl_c_stops_the_draft_the_build_and_the_send_wherever_they_are);
    RUN(a_send_question_open_is_given_up_when_the_reader_ends_by_any_way);
    RUN(r_g_and_m_from_the_message_view_close_the_pager_first_and_open_the_editor);
    RUN(after_a_reset_the_cursors_uid_is_another_message_and_the_list_says_the_old_one_is_gone);
    RUN(a_move_stopped_or_ended_at_any_pass_says_what_was_done_and_leaves_the_lock_free);
    RUN(a_move_whose_logout_fails_is_said_moved_because_it_was);
    RUN(a_move_with_the_lock_taken_no_network_no_memory_or_the_card_out_says_why);
    RUN(a_card_pulled_or_replaced_while_a_move_runs_ends_it_without_touching_the_list);
    RUN(s_after_j_and_k_in_the_message_view_moves_the_message_that_is_open);
    RUN(a_typed_folder_name_with_a_quote_a_star_utf8_or_64_bytes_is_only_a_name_to_look_up);
    RUN(while_a_job_runs_every_key_of_the_program_waits_and_the_list_alone_moves);
    RUN(an_empty_list_is_not_read_again_while_a_job_runs);
    RUN(a_sync_that_the_transport_ends_badly_says_so_and_leaves_the_lock_and_the_list);
    RUN(a_card_that_comes_back_after_a_job_ended_with_it_out_is_read_again);
    RUN(a_message_taken_by_another_shell_before_the_move_is_never_said_moved);
    RUN(ctrl_c_after_the_server_took_the_message_says_it_was_sent_and_the_draft_is_gone);
    RUN(q_during_the_build_or_the_send_leaves_the_reader_saying_what_became_of_the_message);
    RUN(a_send_the_server_answers_too_late_for_says_it_may_have_been_sent_and_keeps_the_draft);
    RUN(the_send_question_fits_the_width_the_answers_whole_the_address_marked_when_cut);
    RUN(a_subject_of_invisible_code_points_cannot_clip_the_answers);
    RUN(a_question_asked_wide_is_fitted_again_when_the_terminal_narrows);
    RUN(the_address_shown_is_the_first_to_not_a_bcc_listed_before_it);
    RUN(no_key_acts_while_a_built_message_waits_for_its_question);
    RUN(a_save_dropped_afterwards_sends_the_saved_text_and_a_failed_save_asks_nothing);
    RUN(r_and_g_refuse_a_folder_another_shell_reset_or_a_message_it_took);
    RUN(c_lists_the_folders_with_their_counts_and_enter_opens_one_in_place);
    RUN(a_folder_of_another_delimiter_is_synced_from_the_browser_and_answered);
    RUN(a_folder_not_in_the_list_opens_and_says_what_it_cannot_do);
    RUN(a_folder_list_that_cannot_be_read_refuses_and_is_asked_again);
    RUN(a_folder_opened_before_the_list_had_it_takes_the_servers_name);
    RUN(a_folder_whose_shown_name_finds_another_is_refused);
    RUN(t_tags_and_semicolon_changes_all_the_tagged);
    RUN(a_tagged_change_counts_what_went_and_follows_a_sync);
    RUN(a_tagged_change_stopped_at_any_pass_by_ctrl_c_q_the_card_or_the_session);
    RUN(a_message_whose_record_names_its_old_file_is_read);
    RUN(tagged_deletes_in_trash_ask_once_and_a_reset_refuses_them);
    RUN(a_tagged_change_with_the_lock_taken_or_the_folder_changed);
    RUN(tagged_deletes_in_trash_are_the_ones_the_question_counted);
    RUN(t_clears_the_tags_of_what_went_and_a_failed_read_refuses);
    RUN(tagged_changes_in_a_folder_the_server_no_longer_has);
    RUN(s_picks_the_folder_from_the_saved_list_without_the_network_and_u_takes_it_back);
    RUN(semicolon_s_moves_the_tagged_and_semicolon_u_takes_them_back);
    RUN(a_move_to_a_folder_the_server_lost_waits_in_the_list_and_can_be_taken_back);
    RUN(picking_a_folder_refuses_in_words_and_changes_nothing);
    RUN(a_picked_folder_goes_by_its_server_name);
    RUN(l_shows_the_messages_that_match_and_enter_on_nothing_shows_all);
    RUN(tags_a_limit_hides_are_changed_too_and_t_tags_the_rows_shown);
    RUN(a_sync_under_a_limit_brings_in_the_new_mail_that_matches);
    RUN(a_sync_under_a_limit_leaves_the_cursors_message_under_it);
    RUN(l_in_an_open_message_goes_back_and_asks);
    RUN(a_look_waits_for_a_search_and_a_row_number);
    RUN(a_look_through_a_full_folder_leaves_no_row_of_a_part_frame_without_its_summary);
    RUN(a_limit_stopped_at_any_pass_shows_every_message);
    RUN(a_folder_lost_by_the_server_meanwhile_is_not_changed);
    RUN(a_typed_move_asks_for_the_folders_standing_again);
    RUN(s_from_an_open_message_picks_and_a_bad_targets_file_refuses);
    RUN(a_tagged_move_stopped_at_any_pass_is_none_or_all);
    RUN(the_browser_with_the_card_out_changed_or_short_of_memory);
    RUN(the_browser_and_the_keys_fit_over_the_account_list);
    RUN(new_mail_is_told_afresh_in_the_folder_changed_to);
    RUN(more_folders_than_the_browser_holds_are_said_and_a_bad_state_is_unreadable);
)
