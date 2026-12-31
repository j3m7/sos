// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/store.c and sync.c, against the fake server (mail_fake_server.c) and a directory of the PC's. Every call that
// changes a file goes through the wrappers below, so a sync can be cut before each of them, or another program can
// change something there. Whatever happens, the next syncs must bring both sides together: no message lost, no flag set that
// nobody set, nothing deleted that nobody deleted.

#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "proto/maildir.h"
#include "mail_fake_server.h"
#include "index.h"
#include "store.h"
#include "sync.h"
#include "test.h"

#define S IMAP_FLAG_SEEN
#define F IMAP_FLAG_FLAGGED
#define R IMAP_FLAG_ANSWERED
#define T IMAP_FLAG_DELETED

// --- the card ------------------------------------------------------------------------------------------

static unsigned steps, at_step;         // at_step: 1 is before the first; 0: never
static enum { GO_ON, CUT, OTHER, FULL, STAYS_FULL, DROP, MEANWHILE, REFUSE } then;     // the last three: before a command, not a file
static jmp_buf cut;
static void (*other)(void);
static bool inside;
static int fds[8];
static unsigned nfds;

static bool step(void) {                // false: the card refuses
    if (inside || then >= DROP)
        return true;
    if (++steps != at_step && !(then == STAYS_FULL && at_step && steps > at_step))
        return true;
    if (then == CUT)
        longjmp(cut, 1);
    if (then == OTHER) {
        inside = true;
        other();
        inside = false;
    }
    if (then == FULL || then == STAYS_FULL) {
        errno = ENOSPC;
        return false;
    }
    return true;
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...);
int __wrap_close(int fd);
int __wrap_rename(const char *a, const char *b);
int __wrap_unlink(const char *path);
int __wrap_mkdir(const char *path, mode_t mode);
ssize_t __wrap_write(int fd, const void *b, size_t n);
void *__real_malloc(size_t n);
void *__wrap_malloc(size_t n);
static bool no_memory;
void *__wrap_malloc(size_t n) { return no_memory ? NULL : __real_malloc(n); }
ssize_t __real_read(int fd, void *b, size_t n);
ssize_t __wrap_read(int fd, void *b, size_t n);
DIR *__wrap_opendir(const char *path);
int __real_close(int fd);
int __real_rename(const char *a, const char *b);
int __real_unlink(const char *path);
int __real_mkdir(const char *path, mode_t mode);
ssize_t __real_write(int fd, const void *b, size_t n);
DIR *__real_opendir(const char *path);

static unsigned opened;                 // files opened to be read
static off_t bad_from;                  // reads fail from there on in a file; 0: none
static unsigned bad_read;               // so many reads and opens for reading later one fails, and all after it; 0: none
static unsigned bad_reads;              // then only so many; 0: all
static bool reads(bool opening) {
    if (!bad_read || (opening && bad_reads) || --bad_read)
        return true;
    bad_read = bad_reads == 1 ? 0 : 1;
    bad_reads -= bad_reads > 0;
    errno = EIO;
    return false;
}
ssize_t __wrap_read(int fd, void *b, size_t n) {
    if (bad_from && lseek(fd, 0, SEEK_CUR) >= bad_from) {
        errno = EIO;
        return -1;
    }
    return reads(false) ? __real_read(fd, b, n) : -1;
}

int __wrap_open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = flags & O_CREAT ? va_arg(ap, int) : 0;
    va_end(ap);
    if (flags & O_CREAT ? !step() : !reads(true))
        return -1;
    opened += !(flags & O_CREAT);
    int fd = __real_open(path, flags, mode);
    if (fd >= 0 && !inside)
        fds[nfds++] = fd;
    return fd;
}
int __wrap_close(int fd) {
    for (unsigned i = 0; i < nfds; i++)
        if (fds[i] == fd) {
            fds[i] = fds[--nfds];
            break;
        }
    return __real_close(fd);
}
int __wrap_rename(const char *a, const char *b) { return step() ? __real_rename(a, b) : -1; }
int __wrap_unlink(const char *path) { return step() ? __real_unlink(path) : -1; }
int __wrap_mkdir(const char *path, mode_t mode) { return step() ? __real_mkdir(path, mode) : -1; }
ssize_t __wrap_write(int fd, const void *b, size_t n) {
    if (fd < 3 || inside)
        return __real_write(fd, b, n);
    return step() ? __real_write(fd, b, n > 1 ? n - n / 3 : n) : -1;    // in pieces
}

static unsigned dirs, at_dir;           // the directory about to be opened, and before which `other` runs; 0: none
DIR *__wrap_opendir(const char *path) {
    if (!inside && ++dirs == at_dir) {
        inside = true;
        other();
        inside = false;
    }
    return __real_opendir(path);
}

static char root[64], maildir[96], state[128], requests[128];

static int rm(const char *path, const struct stat *s, int kind, struct FTW *at) {
    (void)s, (void)kind, (void)at;
    return remove(path);
}

// --- a sync --------------------------------------------------------------------------------------------

static fake_imap_t srv;
static sync_opts_t opts;
static sync_stats_t st;
static char why[256];
static uint32_t ms;
static unsigned idles;
static const char *folders[] = { "INBOX", "Trash", "Work" };

static unsigned stop_after;             // asked so often, it says stop; 0: never
static bool stopping(void *arg) { (void)arg; return stop_after && !--stop_after; }
static uint32_t now(void *arg) { (void)arg; return ms; }
static void idle(void *arg) {
    (void)arg;
    ms += 10;
    idles++;
}

static void begin(void) {
    snprintf(root, sizeof root, "/tmp/mailappXXXXXX");
    CHECK(mkdtemp(root) != NULL);
    snprintf(maildir, sizeof maildir, "%s/work", root);
    snprintf(state, sizeof state, "%s/_state/work/INBOX.state", root);
    snprintf(requests, sizeof requests, "%s/_state/work/requests", root);
    opts = (sync_opts_t){ .folder = "INBOX", .maildir = maildir, .state = state, .requests = requests, .cap = 50,
                          .size_cap = 3000, .trash = "Trash", .folders = folders, .nfolders = 3 };
    fake_imap_init(&srv);
    fake_imap_add_box(&srv, "Trash", true);
    fake_imap_add_box(&srv, "Work", false);
    at_step = 0;
}
static void end(void) {
    fake_imap_free(&srv);
    inside = true;
    CHECK(nftw(root, rm, 8, FTW_DEPTH | FTW_PHYS) == 0);
    inside = false;
}

// 1: done, 0: failed (why), -1: cut.
static int go(void) {
    static mail_session_t s;            // static: the values a longjmp leaves
    static sync_t *y;
    static int r;
    mail_io_t io = fake_imap_io(&srv);
    sync_env_t env = { .now_ms = now, .idle = idle, .stop = stopping };
    fake_imap_connect(&srv);
    CHECK(mail_session_start(&s, &io, "u", "p", 1, ms));
    while (mail_session_step(&s, ms) != MAIL_S_READY)
        ms += 10;
    y = sync_new(&s, &env);
    why[0] = '\0';
    steps = dirs = 0;
    if (setjmp(cut)) {
        r = -1;
        while (nfds)
            __real_close(fds[--nfds]);
    } else {
        r = sync_folder(y, &opts, &st);
        snprintf(why, sizeof why, "%s", sync_error(y));
        CHECK_EQ(nfds, 0u);
        CHECK(r == (why[0] == '\0'));
    }
    sync_free(y);
    mail_session_wipe(&s);
    return r;
}

static bool clean(void) {               // a sync that nothing disturbs
    at_step = 0;
    int r = go();
    if (r != 1)
        printf("sync: %s\n", why);
    return r == 1;
}

// --- the files, as the user has them --------------------------------------------------------------------

static store_files_t here;
static void look(void) {
    inside = true;
    CHECK(store_list(maildir, srv.uidvalidity, &here));
    inside = false;
}
static const store_file_t *file_of(uint32_t uid) {
    unsigned n;
    look();
    const store_file_t *f = store_files_of(&here, uid, &n);
    CHECK(n <= 1);
    return f;
}
static bool mark(uint32_t uid, unsigned set, unsigned clear) {     // as the reader does
    const store_file_t *f = file_of(uid);
    char a[200], b[200];
    if (!f)
        return false;
    CHECK(mail_maildir_path(maildir, uid, srv.uidvalidity, f->flags, a, sizeof a));
    CHECK(mail_maildir_path(maildir, uid, srv.uidvalidity, (f->flags | set) & ~clear, b, sizeof b));
    return __real_rename(a, b) == 0;
}
static fake_msg_t *msg(uint32_t uid) {
    for (unsigned i = 0; i < srv.n; i++)
        if (srv.msgs[i].uid == uid)
            return &srv.msgs[i];
    return NULL;
}
// The message's flags on each side; all bits: it isn't there.
static unsigned there(uint32_t uid) {
    const fake_msg_t *m = msg(uid);
    return m ? m->flags : ~0u;
}
static unsigned flags_here(uint32_t uid) {
    const store_file_t *f = file_of(uid);
    return f ? f->flags : ~0u;
}
static bool sent(const char *what) { return strstr(srv.log, what) != NULL; }
static void forget_log(void) { srv.log_len = 0; srv.log[0] = '\0'; }

// The file holds what the server has: the whole message, or its header.
static bool same_text(uint32_t uid) {
    static char want[40000], got[40000];
    char path[200];
    size_t n = 0, k = 0;
    const store_file_t *f = file_of(uid);
    if (!f || !mail_maildir_path(maildir, uid, srv.uidvalidity, f->flags, path, sizeof path))
        return false;
    for (unsigned i = 0; i < srv.n; i++)
        if (srv.msgs[i].uid == uid) {
            const char *b = fake_imap_body(&srv, i, want, &n);
            memmove(want, b, n);
        }
    FILE *in = fopen(path, "rb");
    if (in) {
        k = fread(got, 1, sizeof got, in);
        fclose(in);
    }
    return k && !memcmp(got, want, k < n ? k : n) && (k == n || (k < n && k >= 4 && !memcmp(got + k - 4, "\r\n\r\n", 4)));
}

// Both sides the same, and a further sync sends nothing and changes nothing.
// The index has a summary of each file, the one that the file gives, and no other.
static index_t ix;
static bool index_right(void) {
    char path[STORE_PATH];
    look();
    index_load(mail_index_path(state, false, path, sizeof path) ? path : "", srv.uidvalidity, &ix);
    bool ok = !ix.changed && ix.n == here.n;
    for (unsigned i = 0; ok && i < here.n; i++) {
        static uint8_t text[MAIL_HDR_WINDOW];
        static index_t one;
        static store_state_t s;
        static uint8_t buf[STATE_FILE_MAX];
        mail_index_rec_t a, b;
        bool ah, bh;
        const store_rec_t *r;
        ok = mail_maildir_path(maildir, here.f[i].uid, srv.uidvalidity, here.f[i].flags, path, sizeof path);
        FILE *f = ok ? fopen(path, "rb") : NULL;
        size_t n = f ? fread(text, 1, sizeof text, f) : 0;
        if (f)
            fclose(f);
        ok = ok && f && store_state_load(state, &s, buf) == STATE_OK && (r = store_find(&s, here.f[i].uid));
        if (!ok)
            break;
        index_none(&one);
        index_put(&one, here.f[i].uid, r->state & STORE_HEADER, text, n);
        index_sort(&one);
        ok = index_get(&one, here.f[i].uid, &a, &ah) && index_get(&ix, here.f[i].uid, &b, &bh) && ah == bh &&
             a.s.has_date == b.s.has_date && a.s.date == b.s.date && !strcmp(a.s.from, b.s.from) &&
             !strcmp(a.s.subject, b.s.subject);
    }
    if (!ok)
        printf("  the index: %u of %u\n", ix.n, here.n);
    return ok;
}

static bool agree(void) {
    look();
    unsigned from = srv.n > opts.cap ? srv.n - opts.cap : 0;
    bool ok = true;
    unsigned k = 0;
    for (unsigned i = from; ok && i < srv.n; i++)
        if (!(srv.msgs[i].flags & T)) { // marked as deleted: as good as gone
            ok = k < here.n && here.f[k].uid == srv.msgs[i].uid && here.f[k].flags == (srv.msgs[i].flags & 0x1f);
            k++;
        }
    ok = ok && k == here.n;
    for (unsigned i = from; ok && i < srv.n; i++)
        ok = (srv.msgs[i].flags & T) || same_text(srv.msgs[i].uid);
    forget_log();
    ok = clean() && ok && !sent("STORE") && !sent("MOVE") && !sent("COPY") && !sent("EXPUNGE") && !sent("BODY") && !st.renamed && !st.summarized;
    ok = index_right() && ok;
    if (!ok) {
        for (unsigned i = 0; i < here.n; i++)
            printf("  here %u:%x", here.f[i].uid, here.f[i].flags);
        for (unsigned i = 0; i < srv.n; i++)
            printf("  there %u:%x", srv.msgs[i].uid, srv.msgs[i].flags);
        printf("\n%s", srv.log);
    }
    return ok;
}

static unsigned refuse(void *arg, const char *cmd) {
    (void)arg;
    return !strcmp(cmd, "UID STORE") || !strcmp(cmd, "UID MOVE") ? FAKE_REFUSE : 0;
}
static bool undeleted;
static unsigned undelete(void *arg, const char *cmd) {     // once the files are listed, before the MOVE
    (void)arg;
    if (!strcmp(cmd, "UID STORE"))
        undeleted = mark(20, 0, T) && store_unask(requests, "INBOX", srv.uidvalidity, 30, false);
    return 0;
}
static char hidden[200], shown[200];
static void show(void) { CHECK(__real_rename(hidden, shown) == 0); }
static unsigned lie;
static unsigned tell(void *arg, const char *cmd) {
    (void)arg;
    return strcmp(cmd, "AUTHENTICATE") ? lie : 0;
}

// --- plain syncs ---------------------------------------------------------------------------------------

static void five(void) {
    begin();
    for (uint32_t i = 1; i <= 5; i++) {
        char subject[16];
        snprintf(subject, sizeof subject, "number %u", i);
        fake_imap_add(&srv, i * 10, i % 2 ? S : 0, subject);
    }
    CHECK(clean());
}

TEST(first_sync) {
    five();
    CHECK_EQ(st.downloaded, 5u);
    CHECK(agree());
    char path[200], text[300] = "", want[300];
    size_t n;
    CHECK(mail_maildir_path(maildir, 30, srv.uidvalidity, S, path, sizeof path));
    FILE *f = fopen(path, "rb");
    size_t got = f ? fread(text, 1, sizeof text, f) : 0;
    if (f)
        fclose(f);
    const char *body = fake_imap_body(&srv, 2, want, &n);
    CHECK_EQ(got, n);
    CHECK(!memcmp(text, body, n));
    end();
}

TEST(flags_both_ways) {
    five();
    CHECK(mark(10, F, S));              // here: starred, unread
    CHECK(fake_imap_set_flags(&srv, 20, S | R));
    CHECK(mark(30, F, 0));              // the same message on both sides, two flags
    CHECK(fake_imap_set_flags(&srv, 30, 0));
    CHECK(mark(40, S, 0));              // the same flag on both sides
    CHECK(fake_imap_set_flags(&srv, 40, S));
    forget_log();
    CHECK(clean());
    CHECK_EQ(there(10), (unsigned)F);
    CHECK_EQ(flags_here(20), S | R);
    CHECK_EQ(there(30), (unsigned)F);
    CHECK_EQ(flags_here(30), F);
    CHECK_EQ(st.flags_sent, 3u);        // 10: two, 30: one
    CHECK_EQ(st.renamed, 2u);
    CHECK(agree());
    end();
}

TEST(delete_goes_to_trash) {
    five();
    CHECK(mark(20, T, 0));
    CHECK(clean());
    CHECK_EQ(st.deleted, 1u);
    CHECK(!msg(20) && !file_of(20));
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 1u);
    CHECK(agree());
    // Taken back before the sync: nothing happened.
    CHECK(mark(30, T, 0) && mark(30, 0, T));
    CHECK(agree());
    end();
}

TEST(taken_back_at_the_last_moment) {
    five();
    CHECK(mark(10, F, 0) && mark(20, T, 0) && store_ask(requests, "INBOX", srv.uidvalidity, 30, "Work"));
    srv.choose = undelete;
    undeleted = false;
    forget_log();
    CHECK(clean());
    srv.choose = NULL;
    CHECK(undeleted);
    CHECK(!sent("MOVE"));
    CHECK(agree());
    end();
}

TEST(marked_deleted_by_another_client) {
    five();
    CHECK(fake_imap_set_flags(&srv, 20, T));
    fake_imap_add(&srv, 60, T, "new, and marked");
    srv.lie = FAKE_LIST_SHORT;          // an uncertain list: nothing goes, and this one doesn't come
    fake_imap_drop(&srv, 30);
    CHECK(clean());
    CHECK(file_of(20) && file_of(30) && !file_of(60));
    srv.lie = 0;
    CHECK(clean());
    CHECK(!file_of(20) && !file_of(30) && !file_of(60));
    CHECK_EQ(st.removed, 2u);
    CHECK_EQ(srv.n, 5u);
    CHECK_EQ(st.flags_sent, 0u);
    end();
}

TEST(a_file_one_listing_missed) {
    five();                             // being renamed as the directory was read
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, 0, shown, sizeof shown));
    snprintf(hidden, sizeof hidden, "%s/hidden", root);
    CHECK(__real_rename(shown, hidden) == 0);
    other = show;
    at_dir = 2;
    CHECK(clean());
    at_dir = 0;
    CHECK_EQ(st.refetched, 0u);
    CHECK_EQ(st.downloaded, 0u);
    CHECK(agree());
    end();
}

TEST(a_missing_file_is_no_delete) {
    five();
    char path[200];
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, 0, path, sizeof path));
    CHECK(__real_unlink(path) == 0);
    CHECK(clean());
    CHECK_EQ(st.refetched, 1u);
    CHECK_EQ(st.downloaded, 1u);
    CHECK_EQ(srv.n, 5u);
    CHECK(agree());
    end();
}

TEST(without_move_or_uidplus) {
    for (int caps = 0; caps < 2; caps++) {
        five();
        srv.caps = caps ? FAKE_CAP_UIDPLUS : FAKE_CAP_NONE;
        CHECK(mark(20, T, 0));
        CHECK(clean());
        CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 1u);
        CHECK(!file_of(20));
        CHECK(caps ? !msg(20) : msg(20) && there(20) == T);
        CHECK(clean());                 // marked at the server only: it doesn't come back, nor go twice
        CHECK(!file_of(20));
        CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 1u);
        CHECK(!sent("a5 EXPUNGE"));
        end();
    }
}

TEST(for_good_only_with_a_yes) {
    five();
    opts.in_trash = true;               // as if INBOX were it
    CHECK(mark(20, T, 0) && mark(30, T, 0));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 30, NULL));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 40, NULL));     // a yes without T: an old one
    CHECK(clean());
    CHECK_EQ(st.purged, 1u);
    CHECK_EQ(st.unconfirmed, 1u);
    CHECK_EQ(st.old_requests, 1u);
    CHECK(!msg(30) && msg(20) && msg(40));
    CHECK_EQ(flags_here(20) & ~(unsigned)S, (unsigned)T);
    CHECK(mark(40, T, 0));              // so the old yes doesn't count now
    CHECK(clean());
    CHECK_EQ(st.purged, 0u);
    CHECK(msg(40) != NULL);
    end();
}

// A request counts only under the name it is written with: each of these has a request's text in it.
TEST(a_requests_name_has_one_spelling) {
    five();
    CHECK(store_ask(requests, "INBOX", 7, 4294967295u, "Work"));
    char made[64] = "", path[STORE_PATH + 80], text[200], hash[9];
    DIR *d = opendir(requests);
    for (struct dirent *e; (e = readdir(d));)
        if (e->d_name[0] != '.')
            snprintf(made, sizeof made, "%.63s", e->d_name);
    closedir(d);
    CHECK(!strncmp(made, "7-4294967295-", 13) && !strcmp(made + 21, ".move"));
    snprintf(hash, sizeof hash, "%.8s", made + 13);
    snprintf(path, sizeof path, "%s/%s", requests, made);
    FILE *f = fopen(path, "r");
    size_t n = fread(text, 1, sizeof text, f);
    fclose(f);
    static const char *const odd[] = {      // # is the folder's hash
        "7-5", "7-5-", "7-5-#", "7-5-#.", "7-5-#.mov", "7-5-#.moved", "7-5-#.move ", "7-5-#.MOVE", "-5-#.move", "7--#.move", "7-5-.move",
        "-7-5-#.move", "7--5-#.move", "7-5--#.move", "+7-5-#.move", "7-+5-#.move", " 7-5-#.move", "7- 5-#.move", "7-5- #.move",
        "07-5-#.move", "7-05-#.move", "7-5-0#.move", "7-5-0x#.move", "0-5-#.move", "7-0-#.move", "7-0x5-#.move", "7-5x-#.move",
        "7-4294967296-#.move", "7-4294967301-#.move", "4294967303-5-#.move", "7-18446744073709551621-#.move",
        "7-99999999999999999999-#.move", "7-5-1#.move", "7-5-f00000000#.move", "7_5_#.move", "seven-5-#.move", "7-5-ghijklmn.move",
        "7-5-#.move7-5-#.move7-5-#.move7-5-#.move7-5-#.move",
        "00000000000000000000000000000000000000000000000000000000000000000007-5-#.move",
    };
    for (size_t i = 0; i < sizeof odd / sizeof *odd; i++) {
        size_t at = (size_t)snprintf(path, sizeof path, "%s/", requests);
        for (const char *p = odd[i]; *p; p++)
            at += (size_t)snprintf(path + at, sizeof path - at, *p == '#' ? "%s" : "%.1s", *p == '#' ? hash : p);
        f = fopen(path, "w");
        fwrite(text, 1, n, f);
        fclose(f);
    }
    store_req_t *all;
    unsigned count, old, bad;
    CHECK(store_requests(requests, "INBOX", 7, &all, &count, &old, &bad));
    CHECK_EQ(count, 1u);
    CHECK_EQ(old, 0u);
    CHECK_EQ(bad, 0u);
    CHECK_EQ(all[0].uid, 4294967295u);
    CHECK(!strcmp(all[0].target, "Work"));
    free(all);
    end();
}

// For good goes by each message's number, and only what was marked and said yes to here: not what another client marked,
// what came or went meanwhile, or what the yes for another folder says.
TEST(for_good_only_what_was_confirmed) {
    for (int caps = 0; caps < 3; caps++) {
        five();
        opts.in_trash = true;
        srv.caps = caps == 2 ? 0 : caps ? FAKE_CAP_UIDPLUS : FAKE_CAP_MOVE;
        CHECK(mark(20, T, 0) && mark(30, T, 0) && mark(40, T, 0));
        CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, NULL));
        CHECK(store_ask(requests, "Work", srv.uidvalidity, 30, NULL));
        CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 40, NULL));
        CHECK(fake_imap_set_flags(&srv, 10, T));        // another client's
        fake_imap_drop(&srv, 40);                       // gone, so the places of the later ones are others
        fake_imap_add(&srv, 60, 0, "new");
        forget_log();
        CHECK(clean());
        CHECK_EQ(st.purged, 1u);
        CHECK_EQ(st.unconfirmed, 1u);
        if (caps)
            CHECK(!msg(20));
        else
            CHECK_EQ(there(20), (unsigned)T);           // without UIDPLUS: marked, for the server to remove
        CHECK_EQ(there(10), (unsigned)T);
        CHECK(there(30) != ~0u && !(there(30) & T));
        CHECK(there(50) != ~0u && !(there(50) & T));
        CHECK_EQ(there(60), 0u);
        CHECK(!file_of(20) && file_of(30) && file_of(50) && file_of(60));
        CHECK(sent(" UID STORE 20 +FLAGS") && !sent(",") && !sent("MOVE") && !sent("COPY"));
        CHECK(caps ? sent(" UID EXPUNGE 20\n") : !sent("EXPUNGE"));
        forget_log();
        CHECK(clean());                                 // and it isn't done again
        CHECK_EQ(st.purged, 0u);
        CHECK(!sent("STORE") && !sent("EXPUNGE"));
        end();
    }
}

// The server numbered the folder anew: a yes from before says nothing about the message that has the number now.
TEST(a_yes_is_for_one_numbering) {
    five();
    opts.in_trash = true;
    CHECK(mark(20, T, 0));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, NULL));
    srv.uidvalidity++;
    forget_log();
    CHECK(clean());
    CHECK(clean());
    CHECK_EQ(st.purged, 0u);
    CHECK_EQ(srv.n, 5u);
    CHECK(there(20) != ~0u && !(there(20) & T));
    CHECK(!sent("STORE") && !sent("EXPUNGE"));
    end();
}

TEST(moves) {
    five();
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 30, "Nowhere"));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 40, "Work"));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 50, "INBOX"));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 999, "Work"));  // no such message
    CHECK(store_ask(requests, "INBOX", 77, 20, "Work"));                // of another numbering
    CHECK(store_ask(requests, "Other", srv.uidvalidity, 10, "Work"));   // another folder's
    CHECK(mark(40, T | F, 0));          // a move and T: moved, with its flag
    CHECK(clean());
    CHECK_EQ(st.moved, 2u);
    CHECK_EQ(st.no_target, 1u);
    CHECK_EQ(st.old_requests, 3u);
    fake_box_t *w = fake_imap_box(&srv, "Work");
    CHECK_EQ(w->n, 2u);
    CHECK_EQ(w->msgs[1].flags, (unsigned)F);
    CHECK(msg(30) && msg(50) && msg(10));
    CHECK(clean());
    CHECK_EQ(st.no_target, 1u);         // it says so each time
    CHECK_EQ(st.old_requests, 0u);
    CHECK(store_asked(requests, "Other", srv.uidvalidity, 10, "Work"));
    end();
}

TEST(a_refused_change_is_kept) {
    five();
    CHECK(mark(10, F, 0) && mark(20, T, 0) && mark(30, T, 0));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 40, "Work"));
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 50, "Work"));
    srv.choose = refuse;
    forget_log();
    CHECK(clean());
    CHECK_EQ(st.left, 5u);
    CHECK_EQ(srv.n, 5u);
    CHECK_EQ(flags_here(20) & ~(unsigned)S, (unsigned)T);
    unsigned moves = 0;
    for (const char *p = srv.log; (p = strstr(p, "UID MOVE")); p++)
        moves++;
    CHECK_EQ(moves, 2u);                // one for the deletes, one for the moves
    srv.choose = NULL;
    CHECK(clean());
    CHECK_EQ(srv.n, 1u);
    CHECK(agree());
    end();
}

TEST(only_the_newest_are_kept) {
    begin();
    opts.cap = 5;
    for (uint32_t i = 1; i <= 5; i++)
        fake_imap_add(&srv, i, 0, "x");
    CHECK(clean());
    CHECK(mark(1, F, 0) && mark(2, T, 0));
    CHECK(fake_imap_set_flags(&srv, 1, R));
    for (uint32_t i = 6; i <= 9; i++)
        fake_imap_add(&srv, i, 0, "x");
    CHECK(clean());                     // 1 to 4 fall out, but what was changed is sent first
    CHECK_EQ(there(1), (unsigned)(F | R));
    CHECK(!msg(2));
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 1u);
    look();
    CHECK_EQ(here.n, 5u);
    CHECK_EQ(here.f[0].uid, 5u);
    // One that can't be sent stays.
    CHECK(mark(5, F, 0));
    fake_imap_add(&srv, 10, 0, "x");
    srv.choose = refuse;
    CHECK(clean());
    CHECK(file_of(5) != NULL);
    srv.choose = NULL;
    CHECK(clean());
    CHECK_EQ(there(5), (unsigned)F);
    CHECK(!file_of(5));
    end();
}

static unsigned another_number(void *arg, const char *cmd) {
    (void)arg;
    if (!strcmp(cmd, "UID STORE") || !strcmp(cmd, "UID FETCH"))
        fake_imap_say(&srv, "* OK [UIDVALIDITY 7] [UIDNEXT 9] ha\r\n* OK [UIDVALIDITY 7] ha\r\n");
    return 0;
}

TEST(a_number_only_select_may_give) {
    five();
    CHECK(mark(10, F, S));
    fake_imap_add(&srv, 60, 0, "new");
    srv.choose = another_number;
    CHECK(clean());
    srv.choose = NULL;
    CHECK_EQ(st.downloaded, 1u);
    CHECK(clean());
    CHECK(!st.reset);
    CHECK_EQ(there(10), (unsigned)F);
    CHECK(agree());
    end();
}

TEST(a_lost_state_and_more_new_ones) {
    begin();                            // files without a record that are no longer among the newest
    opts.cap = 5;
    for (uint32_t i = 1; i <= 5; i++)
        fake_imap_add(&srv, i, 0, "x");
    CHECK(clean());
    CHECK(mark(1, F, 0) && mark(2, T, 0) && store_ask(requests, "INBOX", srv.uidvalidity, 3, "Work"));
    CHECK(__real_unlink(state) == 0);
    for (uint32_t i = 6; i <= 10; i++)
        fake_imap_add(&srv, i, 0, "x");
    CHECK(clean());
    CHECK_EQ(there(1), (unsigned)F);
    CHECK(!msg(2) && !msg(3) && msg(4) && msg(5));
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 1u);
    CHECK_EQ(fake_imap_box(&srv, "Work")->n, 1u);
    CHECK(agree());
    end();
}

static unsigned refuse_mark(void *arg, const char *cmd) {
    (void)arg;
    return !strcmp(cmd, "UID STORE") ? FAKE_REFUSE : 0;
}

TEST(copied_once_only) {
    five();
    srv.caps = FAKE_CAP_UIDPLUS;        // no MOVE
    CHECK(mark(20, T, 0) && mark(30, T, 0) && store_ask(requests, "INBOX", srv.uidvalidity, 40, "Work"));
    srv.choose = refuse_mark;
    for (int i = 0; i < 3; i++)
        CHECK(clean());
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 2u);
    CHECK_EQ(fake_imap_box(&srv, "Work")->n, 1u);
    CHECK_EQ(srv.n, 5u);
    CHECK(mark(30, 0, T));              // taken back, and deleted again later: that is another copy
    srv.choose = NULL;
    CHECK(clean());
    CHECK_EQ(srv.n, 3u);
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 2u);
    CHECK(agree());
    CHECK(mark(30, T, 0));
    CHECK(clean());
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 3u);
    CHECK_EQ(srv.n, 2u);
    end();
}

TEST(summaries) {
    static uint8_t b[INDEX_FILE_MAX], c[INDEX_FILE_MAX];
    char path[STORE_PATH];
    mail_index_rec_t r;
    bool header;
    begin();
    fake_imap_add(&srv, 10, 0, "a small one");
    fake_imap_add_sized(&srv, 20, S, 5000);         // its header only
    fake_imap_add(&srv, 30, 0, "another");
    CHECK(mail_index_path(state, false, path, sizeof path));
    CHECK(clean());
    CHECK_EQ(st.summarized, 0u);                    // from what came, no file was read
    CHECK(index_right());
    CHECK(index_get(&ix, 10, &r, &header) && !header && strstr(r.s.subject, "a small one"));
    CHECK(index_get(&ix, 20, &r, &header) && header);
    CHECK(!index_get(&ix, 11, &r, &header));
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    size_t n = f ? fread(b, 1, sizeof b, f) : 0;
    if (f)
        fclose(f);
    CHECK_EQ(n, (size_t)MAIL_INDEX_HEADER + 3 * MAIL_INDEX_RECORD);
    CHECK(__real_unlink(path) == 0);                // lost: made from the files
    CHECK(clean());
    CHECK_EQ(st.summarized, 3u);
    CHECK(index_right());
    for (unsigned i = 0; i < n + 3; i++) {          // each byte damaged; shorter, longer, none
        size_t k = i < n ? n : i == n ? n - 1 : i == n + 1 ? n + 1 : 0;
        memcpy(c, b, n);
        c[n] = 0;
        if (i < n)
            c[i] ^= 0xff;
        inside = true;
        CHECK(store_write(path, c, k));
        inside = false;
        index_load(path, srv.uidvalidity, &ix);
        CHECK(ix.n <= 3 && ix.sorted == ix.n);
        if (i < MAIL_INDEX_HEADER || i >= n)
            CHECK(ix.n == 0 && ix.changed);
        if (i % 40 == 0 || i >= n) {                // a text that was changed can't be told from another; the rest heals
            bool text = i >= MAIL_INDEX_HEADER && i < n && !ix.changed;
            CHECK(clean());
            CHECK(text || index_right());
        }
    }
    __real_unlink(path);
    stop_after = 1;                                 // asked for the first time in the messages' part
    CHECK(clean());
    CHECK(st.stopped && st.summarized == 3);        // that part was stopped; the summaries are made all the same
    __real_unlink(path);
    for (stop_after = 1; stop_after < 100; stop_after++) {      // and stopped among the summaries it isn't `stopped`
        unsigned k = stop_after;
        CHECK(clean());
        stop_after = k;
        if (!st.stopped)
            break;
        __real_unlink(path);
    }
    stop_after = 0;
    CHECK(st.summarized < 3);
    CHECK(clean());
    CHECK(index_right());
    struct stat was, is;                            // nothing new: not written
    for (int i = 0; i < 2; i++) {
        const char *file = i ? state : path;
        CHECK(stat(file, &was) == 0);
        CHECK(clean());
        CHECK(stat(file, &is) == 0 && is.st_ino == was.st_ino && is.st_mtim.tv_nsec == was.st_mtim.tv_nsec);
    }
    CHECK(__real_unlink(path) == 0 && __real_mkdir(path, 0700) == 0);
    fake_imap_add(&srv, 40, 0, "it can't be written");
    CHECK(clean());                                 // the sync is done all the same
    CHECK(st.index_failed && st.downloaded == 1 && file_of(40));
    CHECK(rmdir(path) == 0);
    CHECK(clean());
    CHECK(!st.index_failed && index_right());
    CHECK(mark(10, T, 0));                          // gone from the folder, gone from the index
    CHECK(clean());
    CHECK(index_right());
    CHECK_EQ(ix.n, 3u);
    end();
}

static void put(uint32_t uid, const char *subject) {
    char text[64];
    int n = snprintf(text, sizeof text, "Subject: %s\r\n\r\nx", subject);
    index_put(&ix, uid, false, (const uint8_t *)text, (size_t)n);
}

static size_t whole(const char *path, uint8_t *to, size_t cap) {
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(to, 1, cap, f) : 0;
    if (f)
        fclose(f);
    return n;
}
static bool is_there(const char *path, const char *tail) {
    char p[STORE_PATH + 8];
    struct stat s;
    snprintf(p, sizeof p, "%s%s", path, tail);
    return stat(p, &s) == 0;
}
// Each of 1 to n that has a record has its own, and all do; a text for those below `from` and another for the rest.
static bool all_right(unsigned n, unsigned from, const char *before, const char *after) {
    mail_index_rec_t r;
    bool header, ok = ix.n == n;
    for (uint32_t uid = 1; ok && uid <= n; uid++) {
        char want[40];
        snprintf(want, sizeof want, "%s %u", uid < from ? before : after, (unsigned)uid);
        ok = index_get(&ix, uid, &r, &header) && r.uid == uid && !strcmp(r.s.subject, want);
    }
    return ok;
}
static void put_some(unsigned from, unsigned to, const char *what) {     // the newest first, as a sync does
    for (uint32_t uid = to; uid >= from; uid--) {
        char subject[40];
        snprintf(subject, sizeof subject, "%s %u", what, (unsigned)uid);
        put(uid, subject);
    }
}

// More than memory holds: around a block's records, and every step of a longer one cut, or refused by the card.
TEST(the_index_in_blocks) {
    char path[STORE_PATH];
    static const unsigned size[] = { 1, 22, 23, 24, 46, 47, 200 };
    static unsigned k;                  // static: a longjmp comes back here
    static int how;
    static uint8_t was[INDEX_FILE_MAX], is[INDEX_FILE_MAX];
    begin();
    snprintf(path, sizeof path, "%s/x.idx", root);
    for (unsigned i = 0; i < sizeof size / sizeof *size; i++) {
        unlink(path);
        index_load(path, 5, &ix);
        put_some(1, size[i], "a");
        CHECK_EQ(is_there(path, ".new"), size[i] >= INDEX_BLOCK);
        index_sort(&ix);
        CHECK(all_right(size[i], 0, "", "a"));      // before it is saved, after, and read again
        CHECK(index_save(path, 5, &ix));
        CHECK(!is_there(path, ".new") && !is_there(path, ".part"));
        CHECK(all_right(size[i], 0, "", "a"));
        index_load(path, 5, &ix);
        CHECK(!ix.changed && all_right(size[i], 0, "", "a"));
    }
    size_t n = whole(path, was, sizeof was);
    for (how = 0; how < 3; how++) {
        for (k = 1; k < 400; k++) {
            inside = true;
            CHECK(store_write(path, was, n));
            inside = false;
            then = how == 0 ? CUT : how == 1 ? FULL : STAYS_FULL;
            static bool saved, over;
            saved = over = false;
            steps = 0;
            at_step = k;
            if (setjmp(cut)) {
                while (nfds)
                    __real_close(fds[--nfds]);
            } else {
                index_tidy(path);
                index_load(path, 5, &ix);
                put_some(150, 260, "b");        // some anew, some more
                saved = index_save(path, 5, &ix);
                over = steps < k;
                CHECK_EQ(nfds, 0u);
            }
            at_step = 0;
            if (saved)
                CHECK(all_right(260, 150, "a", "b"));
            index_load(path, 5, &ix);           // the old one or the new one, never a part of one
            CHECK(!ix.changed);
            bool old = whole(path, is, sizeof is) == n && !memcmp(was, is, n);
            CHECK(saved || (how == 0 && !old) ? all_right(260, 150, "a", "b") : old);   // cut behind the rename: the new one
            index_tidy(path);
            CHECK(!is_there(path, ".new"));
            if (over)
                break;
            CHECK(k < 399);
        }
        CHECK(k > 5);
    }
    end();
}

static void forget_blocks(index_t *x) {
    for (int i = 0; i < INDEX_BLOCKS; i++)
        x->block[i].at = -1;
}

// The reader has it while a sync puts another in its place: each message keeps its own text, or has none.
TEST(another_index_meanwhile) {
    static index_t reader;
    char path[STORE_PATH];
    mail_index_rec_t r;
    bool header;
    begin();
    snprintf(path, sizeof path, "%s/x.idx", root);
    index_load(path, 5, &ix);
    put_some(1, 200, "a");
    CHECK(index_save(path, 5, &ix));
    index_load(path, 5, &reader);
    static store_state_t s;
    s.n = 0;
    for (uint32_t uid = 51; uid <= 200; uid++)      // the first 50 go, so all others move
        store_add(&s, uid)->state = STORE_HERE;
    index_keep(&ix, &s);
    CHECK(index_save(path, 5, &ix));
    for (uint32_t uid = 200; uid > 0; uid--) {
        char want[16];
        snprintf(want, sizeof want, "a %u", (unsigned)uid);
        bool got = index_get(&reader, uid, &r, &header);
        CHECK(got ? !strcmp(r.s.subject, want) : uid <= 50);
    }
    CHECK(unlink(path) == 0);
    index_load(path, 5, &ix);
    put_some(1, 3, "a");
    CHECK(index_save(path, 5, &ix));
    forget_blocks(&reader);                         // what it still had in memory was right too
    CHECK(!index_get(&reader, 60, &r, &header) && index_get(&reader, 2, &r, &header));
    CHECK(unlink(path) == 0);
    forget_blocks(&reader);
    CHECK(!index_get(&reader, 2, &r, &header));
    // The server numbered the folder anew: the same numbers are other messages.
    index_load(path, 5, &ix);
    put_some(1, 100, "a");
    CHECK(index_save(path, 5, &ix));
    index_load(path, 5, &reader);
    index_load(path, 6, &ix);
    CHECK_EQ(ix.n, 0u);
    put_some(1, 100, "b");
    CHECK(index_save(path, 6, &ix));
    for (uint32_t uid = 100; uid > 0; uid--)        // what it has in memory is still the old one's
        CHECK(!index_get(&reader, uid, &r, &header) || r.s.subject[0] == 'a');
    CHECK(!index_get(&reader, 1, &r, &header) && !reader.n);
    end();
}

// An error of the card's isn't an index that has gone, and a save that can't read leaves the old one.
TEST(an_index_that_cant_be_read) {
    static uint8_t was[INDEX_FILE_MAX], is[INDEX_FILE_MAX];
    char path[STORE_PATH];
    mail_index_rec_t r;
    bool header;
    begin();
    snprintf(path, sizeof path, "%s/x.idx", root);
    index_load(path, 5, &ix);
    put_some(1, 200, "a");
    CHECK(index_save(path, 5, &ix));
    size_t n = whole(path, was, sizeof was);
    for (unsigned k = 1; k <= 3; k++) {             // its opening, its header, the block
        forget_blocks(&ix);
        bad_read = k;
        CHECK(!index_get(&ix, 7, &r, &header));
        bad_read = 0;
        CHECK_EQ(ix.n, 200u);
        CHECK(index_get(&ix, 7, &r, &header) && !strcmp(r.s.subject, "a 7"));
    }
    // Reads fail and files can be opened: a summary may be missing then, for as long as that lasts.
    for (unsigned k = 1; k <= 3; k++)
        for (unsigned many = 1; many <= 4; many++)
            for (int moved = 0; moved < 2; moved++) {
                if (moved) {                        // and another index has to be read
                    index_load(path, 5, &ix);
                    ix.e[6].at = 100;
                }
                forget_blocks(&ix);
                bad_read = k, bad_reads = many;
                bool got = index_get(&ix, 7, &r, &header);
                CHECK(!got || !strcmp(r.s.subject, "a 7"));
                bad_read = bad_reads = 0;
                CHECK(index_get(&ix, 7, &r, &header) && !strcmp(r.s.subject, "a 7"));
                CHECK_EQ(ix.n, 200u);
            }
    bad_read = 1;                                   // the first time already
    index_load(path, 5, &ix);
    bad_read = 0;
    CHECK(index_get(&ix, 7, &r, &header) && ix.n == 200);
    bad_from = 30000;                               // a part that is bad for good: not read again for every row
    index_load(path, 5, &ix);
    opened = 0;
    for (uint32_t uid = 200; uid; uid--)
        CHECK(!index_get(&ix, uid, &r, &header));
    CHECK_EQ(opened, (unsigned)INDEX_TRIES);
    bad_from = 0;
    index_load(path, 5, &ix);
    CHECK(index_get(&ix, 7, &r, &header) && ix.n == 200);
    bool saved = false;
    for (unsigned k = 1; k < 200 && !saved; k++) {
        index_load(path, 5, &ix);
        put_some(150, 260, "b");
        forget_blocks(&ix);
        bad_read = k;
        saved = index_save(path, 5, &ix);
        bad_read = 0;
        CHECK(!is_there(path, ".new") && !is_there(path, ".part"));
        CHECK(saved ? all_right(260, 150, "a", "b") : whole(path, is, sizeof is) == n && !memcmp(was, is, n));
        CHECK(!saved || k > 10);
    }
    CHECK(saved);
    end();
}

// How often the card is read: rows side by side come from memory, and the end of a sync takes each block about once.
TEST(the_cards_reads) {
    static index_t other_one;
    char path[STORE_PATH];
    mail_index_rec_t r;
    bool header;
    begin();
    snprintf(path, sizeof path, "%s/x.idx", root);
    index_load(path, 5, &ix);
    for (uint32_t uid = 1000; uid; uid -= 2)        // messages first, then those of which there is the header only
        put(uid, "x");
    for (uint32_t uid = 999; uid; uid = uid > 1 ? uid - 2 : 0)
        put(uid, "x");
    opened = 0;
    CHECK(index_save(path, 5, &ix));
    CHECK(opened <= 1000 / INDEX_BLOCK + 2);
    index_load(path, 5, &ix);
    opened = 0;
    for (int again = 0; again < 5; again++)
        for (uint32_t uid = 1000; uid > 940; uid--)
            CHECK(index_get(&ix, uid, &r, &header));
    CHECK_EQ(opened, 0u);
    for (int again = 0; again < 5; again++)
        for (uint32_t uid = 500; uid > 440; uid--)
            CHECK(index_get(&ix, uid, &r, &header));
    CHECK(opened <= 4);
    opened = 0;                                     // all of them, as a limit does: one opening
    index_hold(&ix);
    for (uint32_t uid = 1000; uid; uid--)
        CHECK(index_get(&ix, uid, &r, &header) && r.uid == uid);
    index_let_go(&ix);
    CHECK_EQ(opened, 1u);
    CHECK_EQ(nfds, 0u);
    for (int how = 0; how < 3; how++) {             // no memory for that, or the card fails at its header, at its records: block by block
        no_memory = how == 0;
        bad_read = (unsigned)how, bad_reads = how > 0;
        opened = 0;
        index_hold(&ix);
        no_memory = false;
        CHECK(!ix.all);
        bad_read = bad_reads = 0;
        for (uint32_t uid = 1000; uid; uid--)
            CHECK(index_get(&ix, uid, &r, &header) && r.uid == uid);
        CHECK(opened <= 1 + 1000 / INDEX_BLOCK + 1);
        index_let_go(&ix);
        CHECK_EQ(nfds, 0u);
    }
    for (int how = 0; how < 3; how++) {             // all at once as it is loaded; or not, as above
        no_memory = how == 0;
        bad_read = how == 2 ? 4 : 0, bad_reads = how == 2;
        index_load_all(path, 5, &ix);
        no_memory = false;
        CHECK(!ix.all == (how != 1));
        bad_read = bad_reads = 0;
        opened = 0;
        for (uint32_t uid = 1000; uid; uid--)
            CHECK(index_get(&ix, uid, &r, &header) && r.uid == uid);
        CHECK(how != 1 || !opened);
        index_let_go(&ix);
    }
    index_hold(&ix);                                // another in its place meanwhile, it has all of the old one
    CHECK(unlink(path) == 0);
    index_load(path, 5, &other_one);
    for (uint32_t uid = 30; uid; uid--)
        index_put(&other_one, uid, false, (const uint8_t *)"Subject: x\r\n\r\n", 14);
    CHECK(index_save(path, 5, &other_one));
    for (uint32_t uid = 1000; uid; uid--)
        CHECK(index_get(&ix, uid, &r, &header) && r.uid == uid);
    index_let_go(&ix);
    index_load(path, 5, &ix);
    index_hold(&ix);
    ix.e[0].at = 900;                               // a record that isn't where it was: read anew, and nothing stays open
    CHECK(index_get(&ix, 1, &r, &header) && ix.n == 30);
    index_let_go(&ix);
    CHECK_EQ(nfds, 0u);
    end();
}

// A folder with more new messages than memory holds summaries of.
TEST(many_at_once) {
    begin();
    opts.cap = 100;
    for (uint32_t uid = 1; uid <= 60; uid++) {
        char subject[16];
        snprintf(subject, sizeof subject, "number %u", (unsigned)uid);
        fake_imap_add(&srv, uid, 0, subject);
    }
    CHECK(clean());
    CHECK_EQ(st.downloaded, 60u);
    CHECK(agree());
    char path[STORE_PATH];
    CHECK(mail_index_path(state, false, path, sizeof path) && !is_there(path, ".new"));
    end();
}

TEST(the_index_itself) {
    static uint8_t b[INDEX_FILE_MAX + 1];
    static store_state_t s;
    char path[STORE_PATH];
    mail_index_rec_t r;
    bool header;
    begin();
    inside = true;
    snprintf(path, sizeof path, "%s/x.idx", root);
    index_load(path, 5, &ix);
    CHECK(ix.n == 0 && !ix.changed);
    put(3, "three"), put(1, "one"), put(2, "two");
    CHECK(index_save(path, 5, &ix));
    put(2, "again");                    // in its place
    CHECK_EQ(ix.n, 3u);
    CHECK(index_get(&ix, 2, &r, &header) && !strcmp(r.s.subject, "again"));
    CHECK(index_get(&ix, 1, &r, &header) && !strcmp(r.s.subject, "one"));
    // The second record twice: what isn't in order is left out.
    uint8_t *second = b + MAIL_INDEX_HEADER + MAIL_INDEX_RECORD;
    CHECK(index_save(path, 5, &ix));
    CHECK_EQ(whole(path, b, sizeof b), (size_t)MAIL_INDEX_HEADER + 3 * MAIL_INDEX_RECORD);
    memcpy(second + MAIL_INDEX_RECORD, second, MAIL_INDEX_RECORD);
    CHECK(store_write(path, b, MAIL_INDEX_HEADER + 3 * MAIL_INDEX_RECORD));
    index_load(path, 5, &ix);
    CHECK(ix.n == 2 && ix.changed);
    // A message that is known but not here has no summary.
    index_none(&ix);
    put(1, "one"), put(2, "two");
    s.uidvalidity = 5;
    s.n = 0;
    CHECK(store_add(&s, 1) && store_add(&s, 2));
    store_find(&s, 2)->state = STORE_HERE;
    index_keep(&ix, &s);
    CHECK(ix.n == 1 && index_has(&ix, 2));
    // Full: no more go in, and a file that is longer is none.
    CHECK(unlink(path) == 0);
    index_load(path, 5, &ix);
    for (uint32_t i = 0; i <= STORE_MAX; i++)
        put(STORE_MAX + 1 - i, "x");
    CHECK_EQ(ix.n, (unsigned)STORE_MAX);
    CHECK(index_save(path, 5, &ix));
    CHECK(!is_there(path, ".new"));
    CHECK_EQ(whole(path, b, sizeof b), (size_t)INDEX_FILE_MAX);
    b[INDEX_FILE_MAX] = 0;
    index_load(path, 5, &ix);
    CHECK(ix.n == STORE_MAX && !ix.changed);
    CHECK(store_write(path, b, sizeof b));
    index_load(path, 5, &ix);
    CHECK_EQ(ix.n, 0u);
    inside = false;
    end();
}

TEST(a_full_state) {
    begin();
    opts.cap = 5;
    fake_imap_add(&srv, 1, 0, "old");
    CHECK(clean());
    CHECK(mark(1, F, 0));
    static store_state_t s;             // records enough, of messages that have gone, and none for this one
    static uint8_t b[STATE_FILE_MAX];
    s.uidvalidity = srv.uidvalidity;
    s.n = 0;
    for (uint32_t i = 0; i < STORE_MAX; i++)
        CHECK(store_add(&s, 1000 + i) != NULL);
    CHECK(!store_add(&s, 1));
    inside = true;
    CHECK(store_state_save(state, &s, b));
    inside = false;
    for (uint32_t i = 5000; i < 5005; i++)
        fake_imap_add(&srv, i, 0, "new");
    CHECK(clean());
    CHECK_EQ(st.left, 1u);
    CHECK_EQ(st.downloaded, 5u);
    CHECK(file_of(1) != NULL);          // it waits till there is room
    CHECK(clean());
    CHECK_EQ(there(1), (unsigned)F);
    CHECK(agree());
    end();
}

TEST(copied_for_one_target_only) {
    for (int how = 0; how < 5; how++) {
        five();
        srv.caps = FAKE_CAP_UIDPLUS;
        CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
        srv.choose = refuse_mark;
        CHECK(clean());
        srv.choose = NULL;
        fake_box_t *work = fake_imap_box(&srv, "Work"), *trash = fake_imap_box(&srv, "Trash");
        CHECK_EQ(work->n, 1u);
        work->n = 0;                    // that copy is removed there
        if (how == 0) {
            CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Trash"));      // elsewhere now
        } else if (how == 1) {          // taken back, and asked again
            CHECK(store_unask(requests, "INBOX", srv.uidvalidity, 20, false));
            CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
        } else if (how == 2) {          // deleted instead
            CHECK(store_unask(requests, "INBOX", srv.uidvalidity, 20, false) && mark(20, T, 0));
        } else if (how == 3) {          // asked again as it is
            CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
        } else {                        // the memory of another target, left by a race
            CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Trash"));
            CHECK(store_copied(requests, "INBOX", srv.uidvalidity, 20, "Work"));
        }
        CHECK(clean());
        CHECK(!msg(20));
        CHECK_EQ(work->n + trash->n, 1u);
        CHECK_EQ(work->n, (unsigned)(how == 1 || how == 3));
        inside = true;                  // and nothing of the request is left
        CHECK(rmdir(requests) == 0);
        inside = false;
        end();
    }
}

static unsigned asked_anew(void *arg, const char *cmd) {
    (void)arg;
    fake_box_t *work = fake_imap_box(&srv, "Work");
    if (!strcmp(cmd, "UID STORE") && work->n) {
        work->n = 0;                    // the copy is removed there, and the move asked for again
        CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
        srv.choose = NULL;
    }
    return 0;
}

TEST(asked_anew_during_the_sync) {
    five();
    srv.caps = FAKE_CAP_UIDPLUS;
    CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
    srv.choose = refuse_mark;
    CHECK(clean());
    CHECK_EQ(fake_imap_box(&srv, "Work")->n, 1u);
    CHECK(mark(10, F, 0));              // its STORE comes before the mark
    srv.choose = asked_anew;
    CHECK(clean());
    CHECK(srv.choose == NULL);
    CHECK(msg(20) != NULL);
    CHECK(clean());
    CHECK(!msg(20));
    CHECK_EQ(fake_imap_box(&srv, "Work")->n, 1u);
    CHECK(agree());
    end();
}

static unsigned elsewhere(void *arg, const char *cmd) {
    (void)arg;
    if (!strcmp(cmd, "UID STORE"))
        CHECK(store_ask(requests, "INBOX", srv.uidvalidity, 20, "Trash"));
    return 0;
}

TEST(another_target_at_the_last_moment) {
    five();
    CHECK(mark(10, F, 0) && store_ask(requests, "INBOX", srv.uidvalidity, 20, "Work"));
    srv.choose = elsewhere;
    CHECK(clean());
    srv.choose = NULL;
    CHECK(msg(20) != NULL);
    CHECK(clean());
    CHECK_EQ(fake_imap_box(&srv, "Work")->n, 0u);
    CHECK_EQ(fake_imap_box(&srv, "Trash")->n, 1u);
    end();
}

TEST(in_portions) {
    begin();
    for (uint32_t i = 1; i <= 30; i++)
        fake_imap_add_sized(&srv, i, 0, 1000);
    fake_imap_add_sized(&srv, 31, 0, 2500);     // the newest is larger than a portion
    opts.bytes_cap = 2000;
    unsigned n = 0;
    do {
        CHECK(clean());
        CHECK(st.downloaded >= 1 && st.downloaded <= 2);
    } while (st.stopped && ++n < 40);
    CHECK(agree());
    opts.bytes_cap = 0;
    end();
    five();                             // stopped by the person, anywhere
    for (unsigned k = 1; k < 12; k++) {
        CHECK(mark(10, k % 2 ? F : 0, k % 2 ? 0 : F) && mark(20, k % 2 ? 0 : R, k % 2 ? R : 0));
        fake_imap_add(&srv, 60 + k, 0, "new");
        stop_after = k;
        CHECK(clean());
        stop_after = 0;
        CHECK(clean());
        CHECK_EQ(there(10) & F, (unsigned)(k % 2 ? F : 0));
        CHECK(agree());
    }
    end();
}

TEST(large_ones) {
    begin();
    fake_imap_add_sized(&srv, 1, 0, 2900);
    fake_imap_add_sized(&srv, 2, 0, 3100);      // over size_cap
    CHECK(clean());
    CHECK_EQ(st.downloaded, 1u);
    CHECK_EQ(st.headers, 1u);
    CHECK(agree());
    fake_imap_add_sized(&srv, 3, 0, 100);
    srv.msgs[2].lie = FAKE_LIE_BIG;             // more than announced: its header is taken
    fake_imap_add_sized(&srv, 4, 0, 100);
    CHECK(clean());
    CHECK_EQ(st.oversized, 1u);
    CHECK_EQ(st.headers, 1u);
    CHECK_EQ(st.downloaded, 1u);
    CHECK(agree());
    srv.lie = FAKE_LIE_BIG;
    srv.big = SYNC_SIZE_CAP + SYNC_SLACK + 1;   // so is the header: given up, and not asked for again
    fake_imap_add_sized(&srv, 5, 0, 100);
    CHECK(clean());
    CHECK(!file_of(5));
    forget_log();
    CHECK(clean());
    CHECK(!sent("BODY"));
    end();
}

static bool part_left(void) {
    char path[200];
    struct stat s;
    snprintf(path, sizeof path, "%s/tmp/sync.part", maildir);
    return stat(path, &s) == 0;
}

// Messages are written as they come, in blocks: sizes around a block's, then every step of one cut or refused by the card,
// and a connection that drops.
TEST(in_blocks) {
    begin();
    opts.size_cap = 30000;
    static const uint32_t size[] = { 4095, 4096, 4097, 8192, 16383, 16384, 16385, 20000 };
    for (uint32_t i = 0; i < sizeof size / sizeof *size; i++)
        fake_imap_add_sized(&srv, i + 1, 0, size[i]);
    CHECK(clean());
    CHECK_EQ(st.downloaded, 8u);
    CHECK(!part_left());
    CHECK(agree());
    uint32_t uid = 9;
    for (int how = 0; how < 3; how++) {
        then = how == 0 ? CUT : how == 1 ? FULL : STAYS_FULL;
        for (unsigned k = 1; k < 200; k++, uid++) {
            fake_imap_drop(&srv, uid - 1);
            fake_imap_add_sized(&srv, uid, 0, 20000);
            at_step = k;
            (void)go();
            bool over = steps < k;      // it had fewer steps
            at_step = 0;
            CHECK(how != 1 || !part_left());
            CHECK(clean());
            CHECK(!part_left());
            CHECK(agree());
            if (over)
                break;
            CHECK(k < 199);
        }
        uid++;
    }
    fake_imap_drop(&srv, uid - 1);
    fake_imap_add_sized(&srv, uid, 0, 20000);
    srv.out_max = 9000;                 // the connection drops in the middle of it
    CHECK_EQ(go(), 0);
    CHECK(!part_left() && !file_of(uid));
    srv.out_max = 0;
    CHECK(clean());
    CHECK(agree());
    end();
}

TEST(a_new_numbering) {
    five();
    CHECK(mark(20, T, 0));
    uint32_t was = srv.uidvalidity;
    srv.uidvalidity = 2000;
    CHECK(clean());
    CHECK(st.reset);
    CHECK_EQ(st.downloaded, 5u);
    CHECK_EQ(srv.n, 5u);                // the delete was for a number that means nothing now
    CHECK(agree());
    inside = true;
    CHECK(store_list(maildir, was, &here));
    inside = false;
    CHECK_EQ(here.n, 0u);
    end();
}

TEST(a_lost_state) {
    five();
    CHECK(mark(10, F, 0));
    CHECK(fake_imap_set_flags(&srv, 20, S));
    fake_imap_drop(&srv, 50);
    FILE *f = fopen(state, "wb");       // what is there isn't one
    fputs("SOSM", f);
    fclose(f);
    CHECK(clean());
    CHECK(st.state_broken);
    CHECK_EQ(st.adopted, 4u);
    CHECK_EQ(st.downloaded, 0u);
    CHECK_EQ(there(10), (unsigned)(S | F));    // set on either side, so on both
    CHECK_EQ(flags_here(20), S);
    CHECK(!file_of(50));
    CHECK(agree());
    f = fopen(state, "wb");             // the firmware's: refused, and nothing is touched
    fputs("SOSMST2\n", f);
    fclose(f);
    forget_log();
    CHECK_EQ(go(), 0);
    CHECK(strstr(why, "another version"));
    CHECK(!sent("SELECT"));
    look();
    CHECK_EQ(here.n, 4u);
    end();
}

TEST(two_files_of_one) {
    five();
    char a[200], b[200];
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, 0, a, sizeof a));
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, F, b, sizeof b));
    char line[450];
    snprintf(line, sizeof line, "cp '%s' '%s'", a, b);
    CHECK(system(line) == 0);
    CHECK(clean());                     // the one with the agreed flags is the old one
    CHECK_EQ(there(20), (unsigned)F);
    CHECK(agree());
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, S, a, sizeof a));
    CHECK(__real_rename(b, a) == 0);
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, R, b, sizeof b));
    snprintf(line, sizeof line, "cp '%s' '%s'", a, b);
    CHECK(system(line) == 0);
    forget_log();
    CHECK(clean());                     // neither is: both stay, and nothing is sent
    CHECK_EQ(st.twice, 1u);
    CHECK(!sent("STORE"));
    CHECK_EQ(there(20), (unsigned)F);
    look();
    CHECK_EQ(here.n, 6u);
    end();
    five();                             // the second one has the change, and newer messages came
    opts.cap = 5;
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, 0, a, sizeof a));
    CHECK(mail_maildir_path(maildir, 20, srv.uidvalidity, F, b, sizeof b));
    snprintf(line, sizeof line, "cp '%s' '%s'", a, b);
    CHECK(system(line) == 0);
    for (uint32_t i = 60; i < 65; i++)
        fake_imap_add(&srv, i, 0, "new");
    CHECK(clean());
    CHECK_EQ(there(20), (unsigned)F);
    CHECK(agree());
    end();
}

TEST(a_server_that_lies) {
    static const unsigned lies[] = { FAKE_LIE_TWICE, FAKE_LIE_OTHER_SEQ, FAKE_LIE_SECTION, FAKE_NO_EXISTS, FAKE_NO_UIDVALID,
        FAKE_FETCH_NO, FAKE_EXPUNGE, FAKE_JUNK, FAKE_DROP, FAKE_REFUSE, FAKE_LIE_SHORT, FAKE_SKIP_MSG, FAKE_WRONG_UID,
        FAKE_UID_AFTER, FAKE_NO_UID, FAKE_REORDER, FAKE_LIST_SHORT };
    for (unsigned i = 0; i < sizeof lies / sizeof *lies; i++) {
        five();
        for (uint32_t k = 60; k < 80; k++)
            fake_imap_add(&srv, k, 0, "more");
        CHECK(mark(10, F, 0));
        lie = lies[i];
        srv.choose = tell;
        at_step = 0;
        go();
        if (lie != FAKE_WRONG_UID) {    // then a text is another's, which nobody can tell
            look();
            for (unsigned k = 1; k < 5; k++)
                CHECK(here.f[k].uid == (k + 1) * 10 || (lie & FAKE_EXPUNGE));
        }
        srv.choose = NULL;
        if (!clean() || (lie != FAKE_WRONG_UID && !agree()))
            CHECK_EQ(lie, 0u);          // says which
        end();
    }
}

// --- a cut, or another program, before each step -------------------------------------------------------

static unsigned seed;
static unsigned any(unsigned n) {
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16) % n;
}

#define N 12
enum { STAYS, TO_TRASH, TO_WORK, GONE, EITHER };
static struct { unsigned flags; int fate; unsigned there; } want[N + 1];   // there: flags changed at the server

static void change_here(void) {
    static const unsigned one[] = { S, F, R };
    uint32_t uid = 1 + any(N);
    const store_file_t *f = file_of(uid);
    if (!f || want[uid].fate != STAYS)
        return;
    unsigned what = any(6);
    if (what < 4) {
        unsigned flag = one[any(3)];
        if (want[uid].there & flag)
            return;                     // both sides at once: tested by itself
        bool on = !(f->flags & flag);
        if (mark(uid, on ? flag : 0, on ? 0 : flag))
            want[uid].flags = on ? want[uid].flags | flag : want[uid].flags & ~flag;
    } else if (what == 4) {
        if (mark(uid, T, 0))
            want[uid].fate = TO_TRASH;
    } else if (store_ask(requests, "INBOX", srv.uidvalidity, uid, "Work")) {
        want[uid].fate = TO_WORK;
    }
}

static void take_back(void) {           // undelete, while the sync may be at it
    for (uint32_t uid = 1; uid <= N; uid++)
        if (want[uid].fate == TO_TRASH && mark(uid, 0, T)) {
            want[uid].fate = EITHER;
            return;
        }
    change_here();
}

static uint32_t next_uid;
static void change_there(void) {
    static const unsigned one[] = { S, F, R };
    uint32_t uid = 1 + any(N);
    fake_msg_t *m = msg(uid);
    if (!any(4))
        fake_imap_add(&srv, next_uid++, 0, "a new one");
    if (!m || want[uid].fate != STAYS)
        return;
    if (any(5)) {
        unsigned flag = one[any(3)];
        const store_file_t *f = file_of(uid);
        if ((want[uid].there & flag) || !f || ((f->flags ^ m->flags) & flag))
            return;
        want[uid].there |= flag;
        want[uid].flags ^= flag;
        fake_imap_set_flags(&srv, uid, m->flags ^ flag);
    } else {
        fake_imap_drop(&srv, uid);
        want[uid].fate = GONE;
    }
}

static unsigned in_box(const char *name, const char *subject) {
    const fake_box_t *b = fake_imap_box(&srv, name);
    unsigned n = 0;
    for (unsigned i = 0; i < b->n; i++)
        n += strstr(b->msgs[i].text, subject) != NULL;
    return n;
}

// no_move: the server has only COPY. again: then a copy may have been made twice, as its answer or the memory of it was lost.
static bool as_wanted(bool no_move, bool again) {
    bool ok = true;
    for (uint32_t uid = 1; uid <= N; uid++) {
        char subject[24];
        snprintf(subject, sizeof subject, "number-%u-", uid);
        fake_msg_t *m = msg(uid);
        if (m && no_move && (m->flags & T))
            m = NULL;                   // the EXPUNGE was refused: marked, and as good as gone
        bool flags = m && (m->flags & 0x1f) == want[uid].flags, good;
        unsigned trash = in_box("Trash", subject), work = in_box("Work", subject);
        switch (want[uid].fate) {
        case STAYS:    good = flags && !trash && !work; break;
        case TO_TRASH: good = !m && (trash == 1 || (no_move && again && trash)) && !work; break;
        case TO_WORK:  good = !m && (work == 1 || (no_move && again && work)) && !trash; break;
        case GONE:     good = !m && !trash && !work; break;
        default:       good = (m ? flags && (!trash || no_move) : trash == 1) && !work; break;
        }
        if (!good)
            printf("  %u: fate %d, flags %x, there %d %x, trash %u, work %u\n", uid, want[uid].fate, want[uid].flags, m != NULL,
                   m ? m->flags : 0, trash, work);
        ok = ok && good;
    }
    return ok;
}

static unsigned commands;
static unsigned at_command(void *arg, const char *cmd) {
    (void)arg;
    if (!strcmp(cmd, "AUTHENTICATE") || !strcmp(cmd, "UID FETCH msg") || ++commands != at_step)
        return 0;
    if (then == DROP)
        return FAKE_DROP;
    if (then == REFUSE)
        return FAKE_REFUSE;
    for (int i = 0; i < 3; i++)
        change_there();
    return 0;
}

// One story from its seed: a folder in step, changes on both sides, a sync that is disturbed at a step; then whole ones.
// How many steps the disturbed one had: at_step beyond them disturbs nothing.
static unsigned story(unsigned number, int how, unsigned at) {
    seed = number * 7919 + 1;
    begin();
    srv.caps = number % 3 ? 0 : FAKE_CAP_UIDPLUS;
    if (number % 5 == 2)
        opts.cap = 8;                   // some are no longer among the newest
    next_uid = N + 1;
    for (uint32_t i = 1; i <= N; i++) {
        char subject[24];
        snprintf(subject, sizeof subject, "number-%u-", i);
        want[i].flags = any(4) * S & (S | F | R);
        want[i].fate = STAYS;
        want[i].there = 0;
        fake_imap_add(&srv, i, want[i].flags, subject);
    }
    bool first = number % 4 == 3;       // the first sync itself is the disturbed one
    if (!first) {
        CHECK(clean());
        for (int i = 0; i < 6; i++) {
            change_here();
            change_there();
        }
    }
    static const char *const names[] = { "", "cut", "another program", "refused", "all refused", "dropped", "the server", "said no" };
    then = how;
    other = number % 2 ? take_back : change_here;
    at_step = at;
    commands = 0;
    if (how >= DROP)
        srv.choose = at_command;
    int r = go();
    srv.choose = NULL;
    unsigned n = how >= DROP ? commands : steps;
    static store_state_t s;
    static uint8_t b[STATE_FILE_MAX];
    state_load_t left = store_state_load(state, &s, b);
    CHECK(left == STATE_OK || left == STATE_NONE);      // never half a state
    bool ok = how == CUT ? r == (n == at ? -1 : 1) : how == OTHER || how == MEANWHILE ? r == 1 : true;
    if (!ok)
        printf("r %d: %s\n", r, why);
    ok = clean() && ok;
    ok = clean() && ok;                 // a rename that lost its race is seen by the next one
    ok = as_wanted(!(number % 3), how == CUT || how == FULL || how == STAYS_FULL || how == DROP) && ok;
    ok = agree() && ok;
    if (!ok)
        printf("story %u, %s before step %u of %u\n", number, names[how], at, n);
    CHECK(ok);
    end();
    return ok ? n : 0;
}

static void stories(int how, unsigned from, unsigned to) {
    unsigned all = 0;
    for (unsigned i = from; i < to; i++)
        for (unsigned at = 1; at <= story(i, how, at) && at < 500; at++)
            all++;
    printf("%u disturbed syncs\n", all);
}

TEST(cut_before_every_step) { stories(CUT, 0, 12); }
TEST(another_program_before_every_step) { stories(OTHER, 0, 12); }
TEST(the_card_refuses_a_step) { stories(FULL, 0, 8); }
TEST(the_card_refuses_all_from_a_step_on) { stories(STAYS_FULL, 0, 8); }
TEST(dropped_after_every_command) { stories(DROP, 0, 40); }
TEST(a_no_to_every_command) { stories(REFUSE, 0, 40); }
TEST(the_server_changes_at_every_command) { stories(MEANWHILE, 0, 40); }

TEST_MAIN(RUN(first_sync);
          RUN(flags_both_ways);
          RUN(delete_goes_to_trash);
          RUN(a_missing_file_is_no_delete);
          RUN(taken_back_at_the_last_moment);
          RUN(marked_deleted_by_another_client);
          RUN(a_file_one_listing_missed);
          RUN(without_move_or_uidplus);
          RUN(a_requests_name_has_one_spelling);
          RUN(for_good_only_with_a_yes);
          RUN(for_good_only_what_was_confirmed);
          RUN(a_yes_is_for_one_numbering);
          RUN(moves);
          RUN(a_refused_change_is_kept);
          RUN(only_the_newest_are_kept);
          RUN(a_number_only_select_may_give);
          RUN(a_lost_state_and_more_new_ones);
          RUN(copied_once_only);
          RUN(copied_for_one_target_only);
          RUN(asked_anew_during_the_sync);
          RUN(summaries);
          RUN(the_index_itself);
          RUN(the_index_in_blocks);
          RUN(another_index_meanwhile);
          RUN(an_index_that_cant_be_read);
          RUN(the_cards_reads);
          RUN(many_at_once);
          RUN(a_full_state);
          RUN(another_target_at_the_last_moment);
          RUN(in_portions);
          RUN(large_ones);
          RUN(in_blocks);
          RUN(a_new_numbering);
          RUN(a_lost_state);
          RUN(two_files_of_one);
          RUN(a_server_that_lies);
          RUN(cut_before_every_step);
          RUN(another_program_before_every_step);
          RUN(the_card_refuses_a_step);
          RUN(the_card_refuses_all_from_a_step_on);
          RUN(dropped_after_every_command);
          RUN(the_server_changes_at_every_command);
          RUN(a_no_to_every_command);)
