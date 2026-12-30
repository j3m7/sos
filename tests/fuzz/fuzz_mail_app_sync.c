// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/sync.c, the mail program's, against a hostile server (mail_fake_server.c), over files in a directory of the PC's. The
// input chooses the folder, up to three syncs, what the user and other clients do between them, what happens to the state's file, and
// what each answer of the server does wrong. apps/mail/proto/sync.c has fuzz_mail_sync.c.
//
// After each sync, abort() unless:
// - the state parses, but for damage of this input's own that no sync has replaced yet;
// - every file in cur/ has a name the store makes, is no larger than a message or a header may be, and holds exactly the body of an answer
//   labelled with its UID;
// - nothing was asked of the server that no file's name and no request said: messages that the user left alone are there as before,
//   with the flags they had, and those that had a file have one;
// - with an uncertain list nothing was removed.
// And at the end, after honest syncs: the files are the newest messages of the server, by name and flags, and one more sync sends
// nothing.
//
// FMS_DEBUG=1 in the environment prints each round and each lie (to read a crash).

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "proto/imap.h"
#include "proto/maildir.h"
#include "mail_fake_server.h"
#include "store.h"
#include "sync.h"

#include "fuzz.h"

#define FAIL(why)                                                                                                      \
    do {                                                                                                               \
        fprintf(stderr, "fuzz_mail_app_sync: %s (line %d)\n", why, __LINE__);                                          \
        abort();                                                                                                       \
    } while (0)

#define T   IMAP_FLAG_DELETED
#define ALL (IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED | IMAP_FLAG_FLAGGED | T)

static const uint8_t *in;
static size_t in_left;
static uint8_t byte(void) { return fuzz_byte(&in, &in_left); }

static bool debug, honest;
static bool expunges;                   // the server removed a message by itself during this sync

// Per answer: mostly honest, some lies (two at once now and then).
static unsigned choose(void *arg, const char *cmd) {
    (void)arg;
    static const unsigned of_message[] = { FAKE_SKIP_MSG, FAKE_WRONG_UID, FAKE_UID_AFTER, FAKE_NO_UID, FAKE_LIE_BIG,
                                           FAKE_LIE_TWICE, FAKE_LIE_OTHER_SEQ, FAKE_LIE_SECTION, FAKE_LIE_SHORT };
    static const unsigned of_command[] = { FAKE_LIE_BIG, FAKE_LIE_TWICE, FAKE_LIE_OTHER_SEQ, FAKE_LIE_SECTION, FAKE_NO_EXISTS,
                                           FAKE_NO_UIDVALID, FAKE_FETCH_NO, FAKE_EXPUNGE, FAKE_JUNK, FAKE_DROP, FAKE_REFUSE,
                                           FAKE_LIE_SHORT, FAKE_REORDER, FAKE_MOVE_QUIET, FAKE_LIST_SHORT };
    const unsigned nm = sizeof of_message / sizeof *of_message, nc = sizeof of_command / sizeof *of_command;
    if (honest)
        return 0;
    uint8_t b = byte();
    if (b < 176)
        return 0;
    unsigned lie = !strcmp(cmd, "UID FETCH msg") ? of_message[b % nm] : of_command[b % nc] | (b >= 240 ? of_command[b / 3 % nc] : 0);
    expunges |= (lie & FAKE_EXPUNGE) != 0;
    if (debug)
        fprintf(stderr, "  lie %#x on %s\n", lie, cmd);
    return lie;
}

static fake_imap_t srv;
static char root[64], maildir[100], state[120], requests[120];
static store_files_t here;
static store_state_t agreed;
static bool have_state;
static uint32_t ms;

// All that is in it. (Not nftw(): MemorySanitizer can't see what it gives its callback.)
static void empty(const char *dir) {
    char path[400];
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (unlink(path) < 0) {
            empty(path);
            rmdir(path);
        }
    }
    if (d)
        closedir(d);
}
static void remove_root(void) {
    empty(root);
    rmdir(root);
}

static uint32_t now_ms(void *arg) { return (void)arg, ms; }
static void idle(void *arg) { (void)arg, ms += 200; }
static unsigned stop_after;             // asked so often, it says stop; 0: never
static bool stopping(void *arg) { return (void)arg, stop_after && !--stop_after; }

static void path_of(const store_file_t *f, unsigned flags, char *out, size_t cap) {
    if (!mail_maildir_path(maildir, f->uid, srv.uidvalidity, flags, out, cap))
        FAIL("no path");
}

static void look(void) {
    static uint8_t buf[STATE_FILE_MAX];
    if (!store_list(maildir, srv.uidvalidity, &here))
        FAIL("cur/ can't be read");
    have_state = store_state_load(state, &agreed, buf) == STATE_OK && agreed.uidvalidity == srv.uidvalidity;
}

// --- the user, and another program ---------------------------------------------------------------------

static void change_files(void) {
    look();
    for (unsigned k = byte() % 5; k && here.n; k--) {
        const store_file_t *f = &here.f[byte() % here.n];
        char from[200], to[200];
        uint8_t what = byte(), bits = byte();
        path_of(f, f->flags, from, sizeof from);
        path_of(f, f->flags ^ (bits & ALL), to, sizeof to);
        if (debug)
            fprintf(stderr, "  user: %u what %u flags %x -> %x\n", f->uid, what % 8, f->flags, f->flags ^ (bits & ALL));
        switch (what % 8) {
        case 0:
            unlink(from);
            break;
        case 1:
            if (link(from, to) < 0) {   // a second file of it, or the same name: nothing
            }
            break;
        case 2:
            if (!store_ask(requests, "INBOX", srv.uidvalidity, f->uid, bits & 1 ? "Work" : "Nowhere"))
                FAIL("can't ask");
            break;
        case 3:
            if (!store_ask(requests, "INBOX", srv.uidvalidity, f->uid, NULL))
                FAIL("can't ask");
            break;
        default:
            rename(from, to);
        }
        look();
    }
}

// --- what must hold ------------------------------------------------------------------------------------

typedef struct { uint32_t uid; unsigned flags; bool kept; } left_t;
static left_t left[FAKE_IMAP_MSGS_MAX];         // the server's messages that nobody here has changed
static unsigned nleft;

static void remember(unsigned cap) {
    unsigned n, bad;
    store_req_t *r;
    look();
    if (!store_requests(requests, "INBOX", srv.uidvalidity, &r, &n, NULL, &bad))
        FAIL("the requests can't be read");
    nleft = 0;
    for (unsigned i = 0; i < srv.n; i++) {
        uint32_t uid = srv.msgs[i].uid;
        unsigned files;
        const store_file_t *f = store_files_of(&here, uid, &files);
        const store_rec_t *a = have_state ? store_find(&agreed, uid) : NULL;
        // Without a record nobody knows what was agreed: the flags in the name count as the user's.
        bool changed = files > 1 || (a && a->state & STORE_TRASHED) || (files && (f->flags & T || f->flags != (a ? a->flags : srv.msgs[i].flags)));
        for (unsigned k = 0; k < n; k++)
            changed |= r[k].uid == uid;
        if (!changed)
            left[nleft++] = (left_t){ uid, srv.msgs[i].flags, a && a->state & STORE_HERE && files && i + cap >= srv.n && !(srv.msgs[i].flags & T) };
    }
    free(r);
}

static void check_left_alone(void) {
    look();
    for (unsigned i = 0; i < nleft; i++) {
        const fake_msg_t *m = NULL;
        for (unsigned k = 0; k < srv.n; k++)
            if (srv.msgs[k].uid == left[i].uid)
                m = &srv.msgs[k];
        if (!m && !expunges) {
            fprintf(stderr, "  %u\n%s", left[i].uid, srv.log);
            FAIL("a message has gone from the server that nobody deleted or moved");
        }
        unsigned files;
        store_files_of(&here, left[i].uid, &files);
        if (m && left[i].kept && !files) {
            fprintf(stderr, "  %u\n%s", left[i].uid, srv.log);
            FAIL("a file has gone whose message the server still has");
        }
        if (m && m->flags != left[i].flags) {
            fprintf(stderr, "  %u: %x, was %x\n%s", left[i].uid, m->flags, left[i].flags, srv.log);
            FAIL("the server got a flag that nobody changed");
        }
    }
}

// `lost`: without its state the sync can't know that a file is only a header, which the server's wrong size made it.
static void check_files(uint32_t size_cap, bool lost) {
    static uint8_t buf[4096];
    char path[400];
    look();
    snprintf(path, sizeof path, "%s/cur", maildir);
    DIR *d = opendir(path);
    if (srv.nanswers >= FAKE_IMAP_ANSWERS_MAX)
        FAIL("the fake server's answers don't fit (raise FAKE_IMAP_ANSWERS_MAX)");
    for (struct dirent *e; d && (e = readdir(d));) {
        uint32_t uid, uv, h = FAKE_FNV_BASIS, len = 0;
        if (e->d_name[0] == '.')
            continue;
        if (!mail_maildir_parse(e->d_name, &uid, &uv))
            FAIL("a file that the store didn't name");
        snprintf(path, sizeof path, "%s/cur/%s", maildir, e->d_name);
        int fd = open(path, O_RDONLY);
        for (ssize_t n; fd >= 0 && (n = read(fd, buf, sizeof buf)) > 0; len += (uint32_t)n)
            h = fake_fnv(h, buf, (size_t)n);
        close(fd);
        const store_rec_t *r = have_state ? store_find(&agreed, uid) : NULL;
        if (len > (r && !(r->state & STORE_HEADER) && !lost ? size_cap : SYNC_SIZE_CAP) + SYNC_SLACK)    // a header may be as large as it likes
            FAIL("more than a message may be");
        bool ok = false;
        for (unsigned a = 0; a < srv.nanswers && !ok; a++)
            ok = srv.answers[a].label == uid && srv.answers[a].uidvalidity == uv &&
                 (!srv.answers[a].known || (srv.answers[a].hash == h && srv.answers[a].len == len));
        if (!ok) {
            fprintf(stderr, "  %s: %u bytes\n", e->d_name, len);
            FAIL("a file holds what no answer for its message said");
        }
    }
    if (d)
        closedir(d);
}

// Both sides the same. A message the server said the wrong size of may be missing; its record says so.
static void check_agree(unsigned cap) {
    look();
    if (!have_state)
        FAIL("no state after an honest sync");
    unsigned k = 0;
    for (unsigned i = srv.n > cap ? srv.n - cap : 0; i < srv.n; i++) {
        const fake_msg_t *m = &srv.msgs[i];
        const store_rec_t *a = store_find(&agreed, m->uid);
        if (m->flags & T)
            continue;
        if (k < here.n && here.f[k].uid == m->uid) {
            if (here.f[k].flags != (m->flags & ALL))
                FAIL("the flags differ after honest syncs");
            k++;
        } else if (!a || !(a->state & STORE_OVERSIZED)) {
            fprintf(stderr, "  %u\n", m->uid);
            FAIL("a message is missing after honest syncs");
        }
    }
    if (k != here.n)
        FAIL("a file is left that the server hasn't");
}

// --- one input -----------------------------------------------------------------------------------------

// False: the server refused before the folder.
static bool go(const sync_opts_t *o, sync_stats_t *st, bool *done) {
    static mail_session_t s;
    mail_io_t io = fake_imap_io(&srv);
    sync_env_t env = { .now_ms = now_ms, .idle = idle, .stop = stopping };
    expunges = false;
    srv.list_expunges = 0;
    fake_imap_connect(&srv);
    if (!mail_session_start(&s, &io, "me", "pw", 2, ms))
        FAIL("the session wouldn't start");
    for (int i = 0; i < 2000 && mail_session_step(&s, ms) != MAIL_S_READY && s.st != MAIL_S_FAILED && s.st != MAIL_S_DONE; i++)
        ms += 10;
    if (s.st != MAIL_S_READY)
        return false;
    sync_t *y = sync_new(&s, &env);
    if (!y)
        FAIL("no memory");
    memset(st, 0, sizeof *st);
    *done = sync_folder(y, o, st);
    if (*done != !sync_error(y)[0])
        FAIL("failed without a reason, or done with one");
    if (debug)
        fprintf(stderr, "  %s: %s; new %u removed %u uncertain %d stopped %d reset %d twice %u\n", *done ? "done" : "failed", sync_error(y),
                st->downloaded, st->removed, st->uncertain, st->stopped, st->reset, st->twice);
    sync_free(y);
    mail_session_wipe(&s);
    return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const char *folders[] = { "INBOX", "Trash", "Work" };
    static const unsigned caps[] = { 0, FAKE_CAP_MOVE, FAKE_CAP_UIDPLUS, FAKE_CAP_NONE };
    in = data;
    in_left = size;
    if (!root[0]) {
        debug = getenv("FMS_DEBUG") != NULL;
        snprintf(root, sizeof root, "%s/mailsyncXXXXXX", access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm");
        if (!mkdtemp(root))
            FAIL("no directory");
        atexit(remove_root);
        snprintf(maildir, sizeof maildir, "%s/work", root);
        snprintf(state, sizeof state, "%s/_state/INBOX.state", root);
        snprintf(requests, sizeof requests, "%s/_state/requests", root);
    }
    empty(root);
    ms = 1000;
    fake_imap_init(&srv);
    srv.choose = choose;
    srv.out_max = 1u << 20;
    srv.big = 20000;
    fake_imap_add_box(&srv, "Trash", true);
    fake_imap_add_box(&srv, "Work", false);
    unsigned syncs = byte() % 3 + 1, cap = byte() % 24 + 1;
    uint32_t size_cap = 256u + (uint32_t)byte() * 64u, some = byte();
    srv.uidvalidity = 1000u + byte();
    srv.piece = 1 + byte() % 200;
    uint8_t kind = byte();
    srv.caps = caps[kind % 4];
    sync_opts_t o = { .folder = "INBOX", .maildir = maildir, .state = state, .requests = requests, .cap = cap, .size_cap = size_cap,
                      .bytes_cap = 1024u + some * some * 8u, .trash = kind & 4 ? NULL : "Trash", .in_trash = kind & 8, .folders = folders, .nfolders = 3 };
    uint32_t next = 1;
    bool damaged = false, lost = false, done;
    sync_stats_t st;
    for (unsigned round = 0; round < syncs; round++) {
        for (unsigned add = byte() % (round ? 6u : 20u); add && next < UINT32_MAX - 8 && srv.n < FAKE_IMAP_MSGS_MAX; add--) {
            uint32_t uid = next + (uint32_t)(byte() % 4), b = byte();
            next = uid + 1;
            b = 40 + b * (uint32_t)(byte() % 64 + 1);
            fake_imap_add_sized(&srv, uid, byte() & 7, b);
        }
        if (round) {
            uint8_t b = byte();
            if ((b & 3) == 3 && srv.n)
                fake_imap_drop(&srv, srv.msgs[byte() % srv.n].uid);
            if (b & 4 && srv.n) {
                uint32_t uid = srv.msgs[byte() % srv.n].uid;
                fake_imap_set_flags(&srv, uid, byte() & 7);
            }
            if ((b & 0x18) == 0x18)
                srv.uidvalidity++;
            change_files();
            if ((b & 0x60) == 0x60) {
                unlink(state);
                lost = true;
            } else if ((b & 0x60) == 0x40) {
                int fd = open(state, O_WRONLY);
                uint8_t junk = byte();
                if (fd >= 0) {
                    damaged = lost = pwrite(fd, &junk, 1, 8 + byte()) == 1;   // before that is the version, which it refuses
                    close(fd);
                }
            }
        }
        stop_after = byte() & 0x3f;
        if (debug)
            fprintf(stderr, "round %u: %u messages, cap %u, size cap %u, uidvalidity %u, stop %u\n", round, srv.n, cap, size_cap,
                    srv.uidvalidity, stop_after);
        remember(cap);
        srv.log_len = 0;
        srv.log[0] = '\0';
        if (!go(&o, &st, &done))
            continue;
        if (st.uncertain && st.removed)
            FAIL("an uncertain list removed something");
        if (!damaged)                   // damage that parses may say that a flag was agreed that wasn't
            check_left_alone();
        check_files(size_cap, lost);
        static uint8_t buf[STATE_FILE_MAX];
        static store_state_t s;
        if (store_state_load(state, &s, buf) == STATE_BROKEN && !damaged)
            FAIL("it wrote a state that it can't read");
    }
    // An honest server from here on, and all the room there is.
    honest = true;
    stop_after = 0;
    o.bytes_cap = 0;
    unsigned more = 0;
    do {
        if (!go(&o, &st, &done) || !done)
            FAIL("an honest sync failed");
        if (++more > 6)
            FAIL("honest syncs always find something to do");
    } while (more < 3 || st.downloaded || st.flags_sent || st.deleted || st.purged || st.moved || st.removed || st.renamed);
    if (!st.twice && !st.left && !st.unconfirmed && !st.no_target)      // those wait for the user
        check_agree(cap);
    honest = false;
    fake_imap_free(&srv);
    return 0;
}
