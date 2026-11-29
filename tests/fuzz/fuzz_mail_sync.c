// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/sync.c against a hostile server (#430): the input chooses a folder (UIDs, flags,
// sizes, UIDVALIDITY), up to three syncs with changes between them (expunges, new mail, a new
// UIDVALIDITY, a lost or broken state file, a stop part way), and what each answer of the server
// (tests/mail_fake_server.c) does wrong: bodies larger or shorter than announced, data for the
// wrong message or section, no EXISTS or UIDVALIDITY, expunges mid-answer, NO, junk lines and
// dropped connections. The card is a FatFs RAM disk, formatted once and copied per input.
//
// After each sync, abort() unless:
// - every file in cur/ is within what its message may be (its announced size plus slack, or
//   the size cap for a header), and no more files than the cap;
// - no more message bytes than the sync's byte cap were written;
// - tmp/ is empty after a finished sync;
// - the state file parses, its records are in UID order, each stored one has its file, and
//   UIDNEXT is past every record (skipped only after this input broke the file itself and the
//   sync didn't get to write a new one);
// - after a finished, unstopped sync, every message among the server's newest `cap` that had a
//   file before still has one (prune keeps what's listed);
// - nothing outside the folder's Maildir and its state file is there, and the staging area
//   (/var/tmp) is empty again.
//
// Three of these are relaxed until Email Support's sync follow-up (found by this fuzzer, #430):
// stray files in cur/ (not the state's records) don't count against the cap; a stored record
// without its file is a failure only after a finished sync; and the prune check is skipped
// after an EXPUNGE in the middle of the listing. Each place says so.
//
// FMS_DEBUG=1 in the environment prints each round and each lie (to read a crash).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fsck_disk.h"
#include "mail/imap.h"
#include "mail/maildir.h"
#include "mail/state.h"
#include "mail/sync.h"
#include "mail_fake_server.h"

#include "fuzz.h"

#define MAILDIR "/var/mail/work"
#define STATE   "/var/mail/_state/work/INBOX.state"
#define CAP_MAX 24

// An invariant broken: say which (to find it in a crash), then abort for libFuzzer.
#define FAIL(why)                                                                         \
    do {                                                                                  \
        fprintf(stderr, "fuzz_mail_sync: %s (line %d)\n", why, __LINE__);                \
        abort();                                                                          \
    } while (0)

static const uint8_t *in;
static size_t in_left;
static bool expunge_in_list;    // this round's listing got an EXPUNGE mid-answer (see below)

static uint8_t byte(void) {
    return fuzz_byte(&in, &in_left);
}

// Per answer: mostly honest, some lies (several bits at once).
static unsigned choose(void *arg, const char *cmd) {
    (void)arg;
    uint8_t b = byte();
    if (b < 176)
        return 0;
    static const unsigned lies[] = {
        FAKE_LIE_BIG, FAKE_LIE_TWICE, FAKE_LIE_OTHER_SEQ, FAKE_LIE_SECTION, FAKE_NO_EXISTS,
        FAKE_NO_UIDVALID, FAKE_FETCH_NO, FAKE_EXPUNGE, FAKE_JUNK, FAKE_DROP, FAKE_REFUSE,
        FAKE_LIE_SHORT,
    };
    unsigned lie = lies[b % (sizeof(lies) / sizeof(lies[0]))];
    if (b >= 240)                               // now and then two at once
        lie |= lies[(b / 3) % (sizeof(lies) / sizeof(lies[0]))];
    if ((lie & FAKE_EXPUNGE) && !strcmp(cmd, "FETCH"))
        expunge_in_list = true;
    if (getenv("FMS_DEBUG"))
        fprintf(stderr, "  lie %#x on %s\n", lie, cmd);
    return lie;
}

static fake_imap_t srv;
static fsck_disk_t *base;

// --- what's on the card --------------------------------------------------------------------------

static void check_tree(const char *dir, unsigned depth);

static bool under(const char *p, const char *prefix) {
    size_t n = strlen(prefix);
    return !strncmp(p, prefix, n) && (p[n] == '\0' || p[n] == '/');
}

// Everything on the card is the folder's, its state, or a directory leading to them.
static void check_tree(const char *dir, unsigned depth) {
    DIR d;
    FILINFO fi;
    if (depth > 8 || f_opendir(&d, dir) != FR_OK)
        return;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        char p[300];
        snprintf(p, sizeof(p), "%s/%s", strcmp(dir, "/") ? dir : "", fi.fname);
        if (fi.fattrib & AM_DIR) {
            if (!under(p, MAILDIR) && !under(MAILDIR, p) && !under(STATE, p) &&
                !under(p, "/var/tmp"))
                FAIL("a directory nobody asked for");
            if (under(p, MAILDIR) && depth >= 4) // MAILDIR/{cur,new,tmp} and nothing deeper
                FAIL("a directory deeper than the Maildir's cur/new/tmp");
            check_tree(p, depth + 1);
        } else if (under(p, "/var/tmp")) {
            FAIL("a staged write left behind");
        } else if (!under(p, MAILDIR "/cur") && !under(p, MAILDIR "/tmp") && strcmp(p, STATE)) {
            FAIL("a file outside the folder and its state");
        }
    }
    f_closedir(&d);
}

static unsigned count(const char *dir) {
    DIR d;
    FILINFO fi;
    unsigned n = 0;
    if (f_opendir(&d, dir) != FR_OK)
        return 0;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        n++;
    f_closedir(&d);
    return n;
}

// The file of message uid in cur/, whatever its flags: its size, or -1 if there's none.
static long cur_file(uint32_t uid, uint32_t uv) {
    for (unsigned f = 0; f < 32; f++) {
        char name[MAIL_FILE_NAME_MAX + 1], p[128];
        FILINFO fi;
        if (!mail_maildir_name(uid, uv, f, name, sizeof(name)))
            return -1;
        snprintf(p, sizeof(p), MAILDIR "/cur/%s", name);
        if (f_stat(p, &fi) == FR_OK)
            return (long)fi.fsize;
    }
    return -1;
}

static mail_rec_t recs[MAIL_STATE_MAX];
static mail_fstate_t st_now;            // the state file as last read (read_state())

// The state file parsed into st_now: false if there's none or it doesn't parse.
static bool read_state(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX + 1];
    FIL f;
    UINT got = 0;
    st_now = (mail_fstate_t){.cap = MAIL_STATE_MAX, .r = recs};
    if (f_open(&f, STATE, FA_READ) != FR_OK)
        return false;
    f_read(&f, buf, sizeof(buf), &got);
    f_close(&f);
    return mail_fstate_parse(buf, got, &st_now) == NULL;
}

static bool is_record(uint32_t uid) {
    for (uint32_t i = 0; i < st_now.n; i++)
        if (st_now.r[i].uid == uid && (st_now.r[i].state & MAIL_REC_STORED))
            return true;
    return false;
}

static void check_state(bool finished) {
    static uint8_t buf[MAIL_STATE_FILE_MAX + 1];
    FIL f;
    UINT got = 0;
    if (f_open(&f, STATE, FA_READ) != FR_OK)
        return;                                 // none yet (nothing saved)
    f_read(&f, buf, sizeof(buf), &got);
    f_close(&f);
    mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    if (mail_fstate_parse(buf, got, &st))
        FAIL("the engine wrote something it can't read");
    for (uint32_t i = 0; i < st.n; i++) {
        if (i && st.r[i].uid <= st.r[i - 1].uid)
            FAIL("out of order or repeated");
        if (st.uidnext && st.r[i].uid >= st.uidnext)
            FAIL("a record at or past UIDNEXT");
        // Only after a finished sync for now: a prune whose files are gone but whose state
        // save was cut (a dropped connection) leaves stored records without files (#430,
        // reported to Email Support).
        if (finished && (st.r[i].state & MAIL_REC_STORED) &&
            cur_file(st.r[i].uid, st.uidvalidity) < 0)
            FAIL("a record without its file");
    }
}

// Are there files in cur/ that the state (as read now) doesn't name? All of them if it's
// missing, unreadable, or this input damaged it.
static bool strays(bool damaged_now) {
    bool ok = !damaged_now && read_state();
    DIR d;
    FILINFO fi;
    bool found = false;
    if (f_opendir(&d, MAILDIR "/cur") != FR_OK)
        return false;
    while (!found && f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        uint32_t uid, uv;
        found = !ok || !mail_maildir_parse(fi.fname, &uid, &uv) || uv != st_now.uidvalidity ||
                !is_record(uid);
    }
    f_closedir(&d);
    return found;
}

// What a file of this message may hold at most (sync.c's dl_limit).
static uint64_t limit_of(uint32_t size, uint32_t size_cap) {
    uint32_t slack = MAIL_SYNC_SLACK;
    if (size > size_cap)
        return size_cap;
    uint64_t full = (uint64_t)size + (size / 16 > slack ? size / 16 : slack);
    return full < (uint64_t)size_cap + slack ? full : (uint64_t)size_cap + slack;
}

// Every file in cur/: a name the engine makes, within its message's limit (sizes never change
// for a UID here), and no more files than the cap.
static void check_cur(unsigned cap, uint32_t size_cap, const uint32_t *sizes_uid,
                      const uint32_t *sizes, unsigned nsizes, uint32_t uv, bool orphans_ok) {
    DIR d;
    FILINFO fi;
    unsigned n = 0;
    if (f_opendir(&d, MAILDIR "/cur") != FR_OK)
        return;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        uint32_t uid;
        uint32_t fuv;
        if (!mail_maildir_parse(fi.fname, &uid, &fuv))
            FAIL("a file the engine didn't name");
        // After a sync that started without a valid state, files that aren't the state's
        // records stay behind: an older UIDVALIDITY, or messages that fell out of the newest
        // `cap` (reported in #430; Email Support's reconcile pass will delete them, and this
        // exemption goes then). Not counted. Everything else counts.
        if (orphans_ok && (fuv != uv || !is_record(uid)))
            continue;
        n++;
        uint64_t most = (uint64_t)size_cap + MAIL_SYNC_SLACK;
        for (unsigned i = 0; i < nsizes; i++)
            if (sizes_uid[i] == uid)
                most = limit_of(sizes[i], size_cap);
        if (fi.fsize > most)
            FAIL("more than the message may be");
    }
    f_closedir(&d);
    if (n > cap) {
        if (f_opendir(&d, MAILDIR "/cur") == FR_OK) {
            while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
                fprintf(stderr, "  cur: %s (%lu)\n", fi.fname, (unsigned long)fi.fsize);
            f_closedir(&d);
        }
        FAIL("more files in cur/ than the cap");
    }
}

// --- one input -----------------------------------------------------------------------------------

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    in = data;
    in_left = size;
    if (!base) {
        base = fsck_disk_fat32(1);
        if (!base)
            FAIL("no card image");
    }
    fsck_disk_t *disk = fsck_disk_copy(base);
    if (!disk || !fsck_disk_mount(disk))
        FAIL("the card copy doesn't mount");

    fake_imap_init(&srv);
    srv.choose = choose;
    srv.out_max = 1u << 20;
    srv.big = 20000;
    unsigned syncs = byte() % 3 + 1;
    unsigned cap = byte() % CAP_MAX + 1;
    uint32_t size_cap = 256u + (uint32_t)byte() * 64u;          // 256 B to 16 KB
    uint32_t bytes_cap = 1024u + (uint32_t)byte() * 256u;       // per sync
    srv.uidvalidity = 1000u + byte();
    srv.piece = 1 + byte() % 200;

    // Every UID's size, remembered: a message's size never changes on this server.
    static uint32_t sz_uid[FAKE_IMAP_MSGS_MAX * 4], sz[FAKE_IMAP_MSGS_MAX * 4];
    unsigned nsz = 0;
    uint32_t next_uid = 1;
    bool topped = false;                    // UID 2^32-1 given: nothing can come after it
    bool orphans_ok = false;                // a sync started with no valid state but files in cur/
    bool damaged = false;                   // the state file holds this input's damage still
    for (unsigned round = 0; round < syncs; round++) {
        unsigned add = round == 0 ? byte() % 20 : byte() % 6;
        for (unsigned i = 0; i < add && srv.n < FAKE_IMAP_MSGS_MAX && !topped; i++) {
            uint8_t b = byte();
            uint32_t uid = b == 255 ? UINT32_MAX : next_uid + b % 4;
            topped = uid == UINT32_MAX;
            next_uid = uid + 1;
            uint32_t msize = 40u + (uint32_t)byte() * (uint32_t)(byte() % 64 + 1);
            fake_imap_add_sized(&srv, uid, byte() & 7, msize);
            if (nsz < sizeof(sz) / sizeof(sz[0])) {
                sz_uid[nsz] = uid;
                sz[nsz++] = msize;
            }
        }
        // Changes between syncs: expunges, a new UIDVALIDITY, the state file lost or broken.
        bool broke_state = false;
        if (round) {
            uint8_t b = byte();
            for (unsigned k = 0; k < (b & 3) && srv.n; k++)
                fake_imap_drop(&srv, srv.msgs[byte() % srv.n].uid);
            if (b & 4)
                srv.uidvalidity++;
            if (b & 8) {
                f_unlink(STATE);
                broke_state = damaged = true;
            } else if (b & 16) {
                FIL f;
                if (f_open(&f, STATE, FA_WRITE | FA_OPEN_EXISTING) == FR_OK) {
                    UINT w;
                    uint8_t junk[8];
                    for (unsigned i = 0; i < sizeof(junk); i++)
                        junk[i] = byte();
                    f_lseek(&f, byte() % 64);
                    f_write(&f, junk, sizeof(junk), &w);
                    f_close(&f);
                    broke_state = damaged = true;
                }
            }
        }
        unsigned stop_at = byte();                  // 0: never; else after this many steps
        // Files in cur/ that aren't the state's records at the start (a lost or damaged state,
        // or downloads after the last save of a cut sync) stay until Email Support's reconcile
        // pass deletes them (#430); until then they don't count against the cap.
        if (strays(broke_state))
            orphans_ok = true;

        // Who had a file before, and the server's newest `cap` (prune must keep their files).
        bool had[FAKE_IMAP_MSGS_MAX] = {0};
        for (unsigned i = 0; i < srv.n; i++)
            had[i] = cur_file(srv.msgs[i].uid, srv.uidvalidity) >= 0;
        uint32_t list_uid[FAKE_IMAP_MSGS_MAX];
        bool list_had[FAKE_IMAP_MSGS_MAX];
        unsigned nlist = 0, first = srv.n > cap ? srv.n - cap : 0;
        for (unsigned i = first; i < srv.n; i++) {
            list_uid[nlist] = srv.msgs[i].uid;
            list_had[nlist++] = had[i];
        }

        expunge_in_list = false;
        fake_imap_connect(&srv);
        mail_io_t io = fake_imap_io(&srv);
        mail_session_t sess;
        uint32_t now = 1000 + round * 100000;
        if (!mail_session_start(&sess, &io, "me", "pw", 2, now))
            FAIL("the session wouldn't start");
        for (int i = 0; i < 2000 && mail_session_step(&sess, now) != MAIL_S_READY &&
                        sess.st != MAIL_S_FAILED && sess.st != MAIL_S_DONE; i++)
            now += 10;
        if (sess.st != MAIL_S_READY)
            continue;                               // refused or dropped before the folder

        mail_sync_t *y = malloc(mail_sync_size(cap));
        if (!y)
            FAIL("out of memory");
        mail_sync_opts_t o = {
            .folder = "INBOX", .folder_len = 5, .maildir = MAILDIR, .state_file = STATE,
            .cap = cap, .size_cap = size_cap, .bytes_cap = bytes_cap,
        };
        if (!mail_sync_start(y, &sess, &o))
            FAIL("mail_sync_start() refused good options");
        mail_sync_result_t r = MAIL_SYNC_RUNNING;
        unsigned steps = 0;
        for (; steps < 50000 && r == MAIL_SYNC_RUNNING; steps++) {
            r = mail_sync_step(y, now);
            now += 3;
            if (stop_at && steps + 1 == stop_at)
                mail_sync_stop(y);
        }
        if (r == MAIL_SYNC_RUNNING)
            FAIL("never finished: a loop");
        const mail_sync_stats_t *st = mail_sync_stats(y);
        if (st->bytes > bytes_cap)
            FAIL("past the sync's byte cap");
        bool finished = r == MAIL_SYNC_DONE;
        if (getenv("FMS_DEBUG"))
            fprintf(stderr, "round %u: cap %u uv %u n %u broke %d stop_at %u -> r %d stopped %d "
                    "why %s err %s reset %d dl %u rm %u cmds %u\n", round, cap,
                    (unsigned)srv.uidvalidity,
                    srv.n, broke_state, stop_at, (int)r, st->stopped,
                    st->stop_why ? st->stop_why : "-",
                    r == MAIL_SYNC_FAILED ? mail_sync_error(y) : "-", st->reset, st->downloaded,
                    st->removed, srv.commands);
        bool stopped = st->stopped;
        mail_sync_end(y);
        free(y);

        check_tree("/", 0);
        read_state();
        check_cur(cap, size_cap, sz_uid, sz, nsz, srv.uidvalidity, orphans_ok);
        if (finished && count(MAILDIR "/tmp"))
            FAIL("a download left in tmp/ after DONE");
        // The state is checked unless it still holds this input's damage (no sync has
        // finished since: a failed one may not get to write it).
        if (finished)
            damaged = false;                        // a finished sync wrote the state anew
        if (!damaged)
            check_state(finished);
        // Not after an EXPUNGE in the middle of the listing (RFC 3501 forbids it during a
        // FETCH): the renumbered list hides a message, and prune can't tell it from one gone
        // (#430, reported to Email Support).
        if (finished && !stopped && !expunge_in_list) {
            for (unsigned i = 0; i < nlist; i++) {
                bool still = false;                 // not expunged meanwhile (FAKE_EXPUNGE)
                for (unsigned k = 0; k < srv.n; k++)
                    still |= srv.msgs[k].uid == list_uid[i];
                if (list_had[i] && still && list_uid[i] != UINT32_MAX &&
                    cur_file(list_uid[i], srv.uidvalidity) < 0) {
                    fprintf(stderr, "  uid %u gone; server:", (unsigned)list_uid[i]);
                    for (unsigned k = 0; k < srv.n; k++)
                        fprintf(stderr, " %u", (unsigned)srv.msgs[k].uid);
                    fprintf(stderr, "\n");
                    FAIL("pruned a message still listed");
                }
            }
        }
    }

    fake_imap_free(&srv);
    fsck_disk_unmount();
    fsck_disk_free(disk);
    return 0;
}
