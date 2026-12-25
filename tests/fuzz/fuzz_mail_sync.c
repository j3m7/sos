// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/sync.c against a hostile server (#430): the input chooses a folder (UIDs, flags,
// sizes, UIDVALIDITY), up to three syncs with changes between them (expunges, new mail, a new
// UIDVALIDITY, a lost or broken state file, a stop part way), and what each answer of the server
// (tests/mail_fake_server.c) does wrong: bodies larger or shorter than announced, data for the
// wrong message or section, no EXISTS or UIDVALIDITY, expunges mid-answer, NO, junk lines and
// dropped connections. The card is the file layer's card in memory (src/fs/fs_mem.c), as ext4
// answers, emptied for each input; the card under ext4 itself (lwext4 on a RAM disk, e2fsck after
// each write) is test_mail_sync's twin's, mail_sync_ext4: too slow to fuzz on.
//
// After each sync, abort() unless:
// - every file in cur/ has a name the engine makes and is within what its message may be (its
//   announced size plus slack, or the size cap for a header);
// - no more message bytes than the sync's byte cap were written;
// - tmp/ is empty after a finished sync;
// - the state file parses, its records are in UID order and below UIDNEXT, and every stored
//   record's file is in cur/ under some flags after any run, and under exactly its record's
//   after a complete sync (skipped only while the state still holds this input's own damage);
// - after a complete sync (DONE, not stopped, the listing trusted): cur/'s names are exactly
//   records' names (any state), no more than the cap (orphans, duplicates and renamed copies
//   are reconciled), adopted + cleaned is at most the files cur/ held before, and every message
//   among the server's newest `cap` that had a file before still has one, when it also had a
//   record or a file under its exact current name (adopted, not downloaded); only a message
//   whose file had other flags and no record may lose it, when its new download fails;
// - a listing that saw an EXPUNGE marks the sync unreliable, and an unreliable sync removes,
//   cleans and deletes nothing that was in cur/ (it may rename a file to the listing's flags);
// - nothing outside the folder's Maildir and its state file is there, and the staging area
//   (/var/tmp) is empty again;
// - every file in cur/ holds exactly the body of an answer labelled with its UID (§5a: batches
//   of messages per UID FETCH, each answer lying on its own: left out, wrong or no UID, the UID
//   after the body, answers in reverse order, a short or long body for one of several);
// - no step finishes more than one download (one rename a step, the session held meanwhile);
// - the card has bytes and entries to spare (check_room(): a full card is no lie of the server's).
// Between syncs the input can also rename a message's file to other flags (it must be renamed
// back to its record's) or put a copy beside it under other flags (it must be cleaned).
//
// FMS_DEBUG=1 in the environment prints each round and each lie (to read a crash).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/imap.h"
#include "mail/index.h"
#include "mail/maildir.h"
#include "mail/state.h"
#include "mail/sync.h"
#include "mail_fake_server.h"

#include "fuzz.h"

#define MAILDIR "/var/mail/work"
#define STATE   "/var/mail/_state/work/INBOX.state"
#define IDX     "/var/mail/_state/work/INBOX.idx"         // its summary index (#961)
#define IDX_NEW "/var/mail/_state/work/INBOX.idx.new"
#define CAP_MAX 24
// Room for files' bytes: more than three syncs can write (FS_NOSPC is no lie of the server's).
#define CARD_BYTES (16u << 20)

// An invariant broken: say which (to find it in a crash), then abort for libFuzzer.
#define FAIL(why)                                                                         \
    do {                                                                                  \
        fprintf(stderr, "fuzz_mail_sync: %s (line %d)\n", why, __LINE__);                \
        abort();                                                                          \
    } while (0)

static const uint8_t *in;
static size_t in_left;

static uint8_t byte(void) {
    return fuzz_byte(&in, &in_left);
}

// Per answer: mostly honest, some lies (several bits at once).
static unsigned choose(void *arg, const char *cmd) {
    (void)arg;
    uint8_t b = byte();
    if (b < 176)
        return 0;
    // Each answer within a batch's UID FETCH (#439) lies on its own.
    static const unsigned msg_lies[] = {
        FAKE_SKIP_MSG, FAKE_WRONG_UID, FAKE_UID_AFTER, FAKE_NO_UID, FAKE_LIE_BIG,
        FAKE_LIE_TWICE, FAKE_LIE_OTHER_SEQ, FAKE_LIE_SECTION, FAKE_LIE_SHORT,
    };
    if (!strcmp(cmd, "UID FETCH msg")) {
        unsigned lie = msg_lies[b % (sizeof(msg_lies) / sizeof(msg_lies[0]))];
        if (getenv("FMS_DEBUG"))
            fprintf(stderr, "  lie %#x on one answer\n", lie);
        return lie;
    }
    static const unsigned lies[] = {
        FAKE_LIE_BIG, FAKE_LIE_TWICE, FAKE_LIE_OTHER_SEQ, FAKE_LIE_SECTION, FAKE_NO_EXISTS,
        FAKE_NO_UIDVALID, FAKE_FETCH_NO, FAKE_EXPUNGE, FAKE_JUNK, FAKE_DROP, FAKE_REFUSE,
        FAKE_LIE_SHORT, FAKE_REORDER,
    };
    unsigned lie = lies[b % (sizeof(lies) / sizeof(lies[0]))];
    if (b >= 240)                               // now and then two at once
        lie |= lies[(b / 3) % (sizeof(lies) / sizeof(lies[0]))];
    if (getenv("FMS_DEBUG"))
        fprintf(stderr, "  lie %#x on %s\n", lie, cmd);
    return lie;
}

static fake_imap_t srv;

// --- what's on the card --------------------------------------------------------------------------

static void check_tree(const char *dir, unsigned depth);

// Entries check_tree() last saw: the card in memory holds FS_MEM_ENTRIES (fs_mem.h).
static unsigned entries;

// The card never runs out of room or entries here (its FS_NOSPC would be a failure the engine
// reports, not one of the server's lies): stop rather than let an input go quiet on it. A sync
// holds a few more at once than it leaves (a download in tmp/, a staged file, an index's .new).
static void check_room(void) {
    uint64_t total, free_bytes;
    if (entries + 16 > FS_MEM_ENTRIES)
        FAIL("the card in memory nearly out of entries (raise FS_MEM_ENTRIES)");
    if (fs_space(&total, &free_bytes) != FS_OK || free_bytes < (4u << 20))
        FAIL("the card in memory nearly full (raise CARD_BYTES)");
}

static bool under(const char *p, const char *prefix) {
    size_t n = strlen(prefix);
    return !strncmp(p, prefix, n) && (p[n] == '\0' || p[n] == '/');
}

// The index sync wrote (#961): a header of some UIDVALIDITY, the size its count says, records
// that parse, UIDs strictly increasing. (Whether each record is its message's, test_mail_sync
// checks.)
static void check_index(void) {
    static uint8_t b[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * MAIL_STATE_MAX + 1];
    fs_file_t f;
    size_t got = 0;
    if (fs_open(&f, &FS_SYSTEM, IDX, FS_O_READ) != FS_OK)
        return;
    fs_read(&f, b, sizeof(b), &got);
    fs_close(&f);
    uint32_t uv, n, last = 0;
    if (got < MAIL_INDEX_HEADER || mail_index_header_parse(b, &uv, &n) ||
        !mail_index_size_ok(got, n))
        FAIL("an index that doesn't parse");
    for (uint32_t k = 0; k < n; k++) {
        mail_index_rec_t r;
        if (mail_index_rec_parse(b + MAIL_INDEX_HEADER + k * MAIL_INDEX_RECORD, &r) ||
            r.uid <= last)
            FAIL("an index record that doesn't parse, or out of order");
        last = r.uid;
    }
}

// Everything on the card is the folder's, its state, or a directory leading to them.
static void check_tree(const char *dir, unsigned depth) {
    fs_dir_t d;
    fs_stat_t fi;
    if (depth > 8 || fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        char p[300];
        snprintf(p, sizeof(p), "%s/%s", strcmp(dir, "/") ? dir : "", fi.name);
        entries++;
        if (fi.kind == FS_KIND_DIR) {
            if (!under(p, MAILDIR) && !under(MAILDIR, p) && !under(STATE, p) &&
                !under(p, "/var/tmp"))
                FAIL("a directory nobody asked for");
            if (under(p, MAILDIR) && depth >= 4) // MAILDIR/{cur,new,tmp} and nothing deeper
                FAIL("a directory deeper than the Maildir's cur/new/tmp");
            check_tree(p, depth + 1);
        } else if (under(p, "/var/tmp")) {
            FAIL("a staged write left behind");
        } else if (!under(p, MAILDIR "/cur") && !under(p, MAILDIR "/tmp") && strcmp(p, STATE) &&
                   strcmp(p, IDX) && strcmp(p, IDX_NEW)) {
            FAIL("a file outside the folder, its state and its index");
        }
    }
    fs_closedir(&d);
}

static unsigned count(const char *dir) {
    fs_dir_t d;
    fs_stat_t fi;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// The file of message uid in cur/, whatever its flags: its size, or -1 if there's none.
static long cur_file(uint32_t uid, uint32_t uv) {
    for (unsigned f = 0; f < 32; f++) {
        char name[MAIL_FILE_NAME_MAX + 1], p[128];
        fs_stat_t fi;
        if (!mail_maildir_name(uid, uv, f, name, sizeof(name)))
            return -1;
        snprintf(p, sizeof(p), MAILDIR "/cur/%s", name);
        if (fs_stat(&FS_SYSTEM, p, &fi) == FS_OK)
            return (long)fi.size;
    }
    return -1;
}

static mail_rec_t recs[MAIL_STATE_MAX];
static mail_fstate_t st_now;            // the state file as last read (read_state())

// The state file parsed into st_now: false if there's none or it doesn't parse.
static bool read_state(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX + 1];
    fs_file_t f;
    size_t got = 0;
    st_now = (mail_fstate_t){.cap = MAIL_STATE_MAX, .r = recs};
    if (fs_open(&f, &FS_SYSTEM, STATE, FS_O_READ) != FS_OK)
        return false;
    fs_read(&f, buf, sizeof(buf), &got);
    fs_close(&f);
    return mail_fstate_parse(buf, got, &st_now) == NULL;
}

static void check_state(void) {
    if (!read_state()) {
        fs_file_t f;
        if (fs_open(&f, &FS_SYSTEM, STATE, FS_O_READ) != FS_OK)
            return;                             // none yet (nothing saved)
        fs_close(&f);
        FAIL("the engine wrote something it can't read");
    }
    for (uint32_t i = 0; i < st_now.n; i++) {
        const mail_rec_t *r = &st_now.r[i];
        if (i && r->uid <= st_now.r[i - 1].uid)
            FAIL("out of order or repeated");
        if (st_now.uidnext && r->uid >= st_now.uidnext)
            FAIL("a record at or past UIDNEXT");
        // Under its record's flags or, until a complete sync, others: a rename the sync was
        // stopped before or after (the state is saved apart), or this input's own (touch_cur).
        if ((r->state & MAIL_REC_STORED) && cur_file(r->uid, st_now.uidvalidity) < 0)
            FAIL("a stored record without its file");
    }
}

static bool in_cur(const char *name);

// After a complete sync: every file of ours in cur/ is exactly a record's (any state: a pending
// delete still has its file), at most `cap` of them, and every stored record's file is under the
// name its flags give (a file under other flags was renamed).
static void check_exact(unsigned cap) {
    fs_dir_t d;
    fs_stat_t fi;
    unsigned files = 0;
    if (fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur") == FS_OK) {
        while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
            uint32_t uid, uv;
            if (!mail_maildir_parse(fi.name, &uid, &uv))
                continue;                       // not ours: left alone
            files++;
            bool named = false;
            for (uint32_t i = 0; i < st_now.n && !named; i++) {
                char name[MAIL_FILE_NAME_MAX + 1];
                const mail_rec_t *r = &st_now.r[i];
                named = mail_maildir_name(r->uid, st_now.uidvalidity, mail_rec_name_flags(r),
                                          name, sizeof(name)) && !strcmp(name, fi.name);
            }
            if (!named) {
                fprintf(stderr, "  stray: %s; state uv %u:", fi.name, (unsigned)st_now.uidvalidity);
                for (uint32_t i = 0; i < st_now.n; i++)
                    fprintf(stderr, " %u/%#x/%#x", (unsigned)st_now.r[i].uid, st_now.r[i].state,
                            mail_rec_name_flags(&st_now.r[i]));
                fprintf(stderr, "\n");
                FAIL("a file in cur/ no record names after a complete sync");
            }
        }
        fs_closedir(&d);
    }
    if (files > cap)
        FAIL("more messages kept than the cap");
    for (uint32_t i = 0; i < st_now.n; i++) {
        char name[MAIL_FILE_NAME_MAX + 1];
        const mail_rec_t *r = &st_now.r[i];
        if ((r->state & MAIL_REC_STORED) &&
            !(mail_maildir_name(r->uid, st_now.uidvalidity, mail_rec_name_flags(r), name,
                                sizeof(name)) && in_cur(name)))
            FAIL("a stored record's file isn't under its flags after a complete sync");
    }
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
// for a UID here). Returns how many there are.
static unsigned check_cur(uint32_t size_cap, const uint32_t *sizes_uid, const uint32_t *sizes,
                          unsigned nsizes) {
    fs_dir_t d;
    fs_stat_t fi;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur") != FS_OK)
        return 0;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        uint32_t uid, uv;
        if (!mail_maildir_parse(fi.name, &uid, &uv))
            FAIL("a file the engine didn't name");
        n++;
        uint64_t most = (uint64_t)size_cap + MAIL_SYNC_SLACK;
        for (unsigned i = 0; i < nsizes; i++)
            if (sizes_uid[i] == uid)
                most = limit_of(sizes[i], size_cap);
        if (fi.size > most)
            FAIL("more than the message may be");
    }
    fs_closedir(&d);
    return n;
}

// The names in cur/ now, to see later whether any went (an unreliable sync deletes none).
#define CUR_MAX 128
static char cur_names[CUR_MAX][MAIL_FILE_NAME_MAX + 1];
static unsigned ncur;

static void snapshot_cur(void) {
    fs_dir_t d;
    fs_stat_t fi;
    ncur = 0;
    if (fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur") != FS_OK)
        return;
    while (ncur < CUR_MAX && fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        // Cut to the longest mail file name (a longer one is no message of ours anyway).
        size_t n = strnlen(fi.name, sizeof(cur_names[0]) - 1);
        memcpy(cur_names[ncur], fi.name, n);
        cur_names[ncur++][n] = '\0';
    }
    fs_closedir(&d);
}

static bool in_cur(const char *name) {
    char p[128];
    fs_stat_t fi;
    if ((size_t)snprintf(p, sizeof(p), MAILDIR "/cur/%s", name) >= sizeof(p))
        return false;                   // longer than any mail file's path: not there
    return fs_stat(&FS_SYSTEM, p, &fi) == FS_OK;
}

// Between syncs: the k-th file of cur/ renamed to other flags (no canonical copy left), or a
// copy of it beside it under other flags (a duplicate).
static void touch_cur(unsigned k, unsigned flags, bool copy) {
    snapshot_cur();
    if (!ncur)
        return;
    const char *from = cur_names[k % ncur];
    uint32_t uid, uv;
    char to[MAIL_FILE_NAME_MAX + 1], pf[128], pt[128];
    if (!mail_maildir_parse(from, &uid, &uv) ||
        !mail_maildir_name(uid, uv, flags & 0x1f, to, sizeof(to)) || in_cur(to))
        return;
    snprintf(pf, sizeof(pf), MAILDIR "/cur/%s", from);
    snprintf(pt, sizeof(pt), MAILDIR "/cur/%s", to);
    if (getenv("FMS_DEBUG"))
        fprintf(stderr, "  %s %s -> %s\n", copy ? "copy" : "rename", from, to);
    if (!copy) {
        (void)fs_rename(&FS_SYSTEM, pf, pt, 0);
        return;
    }
    fs_file_t a, b;
    if (fs_open(&a, &FS_SYSTEM, pf, FS_O_READ) != FS_OK)
        return;
    if (fs_open(&b, &FS_SYSTEM, pt, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) == FS_OK) {
        uint8_t buf[512];
        size_t got, put;
        while (fs_read(&a, buf, sizeof(buf), &got) == FS_OK && got)
            fs_write(&b, buf, got, &put);
        fs_close(&b);
    }
    fs_close(&a);
}

// --- one input -----------------------------------------------------------------------------------

// The engine never misroutes what it was given (#439): every file in cur/ holds exactly the body
// of an answer labelled with its UID (under its UIDVALIDITY), or one whose literal swallowed
// what followed (FAKE_LIE_SHORT: no telling what it held). A lying server can still label one
// message's body as another's (the server is trusted for content); a body under the wrong UID
// otherwise is the engine's doing.
static void check_routing(void) {
    if (srv.nanswers >= FAKE_IMAP_ANSWERS_MAX)  // an input makes ~200 at most: never silent
        FAIL("the fake server's answer log overflowed (raise FAKE_IMAP_ANSWERS_MAX)");
    fs_dir_t d;
    fs_stat_t fi;
    if (fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur") != FS_OK)
        return;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        uint32_t uid, uv;
        if (!mail_maildir_parse(fi.name, &uid, &uv))
            continue;
        char p[300];
        snprintf(p, sizeof(p), MAILDIR "/cur/%s", fi.name);
        fs_file_t f;
        if (fs_open(&f, &FS_SYSTEM, p, FS_O_READ) != FS_OK)
            FAIL("a file in cur/ can't be read");
        uint32_t h = FAKE_FNV_BASIS, len = 0;
        static uint8_t buf[4096];
        size_t got;
        while (fs_read(&f, buf, sizeof(buf), &got) == FS_OK && got) {
            h = fake_fnv(h, buf, got);
            len += (uint32_t)got;
        }
        fs_close(&f);
        bool ok = false;
        for (unsigned a = 0; a < srv.nanswers && !ok; a++) {
            const fake_answer_t *an = &srv.answers[a];
            ok = an->label == uid && an->uidvalidity == uv &&
                 (!an->known || (an->hash == h && an->len == len));
        }
        if (!ok) {
            fprintf(stderr, "  %s: %u bytes, no answer labelled %u sent that\n", fi.name,
                    (unsigned)len, (unsigned)uid);
            for (unsigned a = 0; a < srv.nanswers; a++)
                fprintf(stderr, "  answer %u: uv %u label %u len %u%s\n", a,
                        (unsigned)srv.answers[a].uidvalidity, (unsigned)srv.answers[a].label,
                        (unsigned)srv.answers[a].len, srv.answers[a].known ? "" : " (unknown)");
            FAIL("a file holds a body its UID's answers never carried (misrouted)");
        }
    }
    fs_closedir(&d);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    in = data;
    in_left = size;
    fs_mem_reset();                     // an empty card, as sd format leaves it
    fs_mem_set_capacity(CARD_BYTES);
    fs_init(&fs_mem_backend);    // the sync's calls go through the layer to this card
    // As sd format makes it: protected, not the sync's to make.
    if (fs_mkdir(&FS_SYSTEM, "/var") != FS_OK)
        FAIL("no /var on an empty card");

    fake_imap_init(&srv);
    srv.choose = choose;
    srv.out_max = 1u << 20;
    srv.big = 20000;
    unsigned syncs = byte() % 3 + 1;
    unsigned cap = byte() % CAP_MAX + 1;
    uint32_t size_cap = 256u + (uint32_t)byte() * 64u;          // 256 B to 16 KB
    uint32_t bb = byte();                   // per sync: 1 KB to ~520 KB, small ones common
    uint32_t bytes_cap = 1024u + bb * bb * 8u;                  // (full batches need room, §5a)
    srv.uidvalidity = 1000u + byte();
    srv.piece = 1 + byte() % 200;

    // Every UID's size, remembered: a message's size never changes on this server.
    static uint32_t sz_uid[FAKE_IMAP_MSGS_MAX * 4], sz[FAKE_IMAP_MSGS_MAX * 4];
    unsigned nsz = 0;
    uint32_t next_uid = 1;
    bool topped = false;                    // UID 2^32-1 given: nothing can come after it
    bool damaged = false;                   // the state file holds this input's damage still
    for (unsigned round = 0; round < syncs; round++) {
        unsigned add = round == 0 ? byte() % 20 : byte() % 6;
        for (unsigned i = 0; i < add && srv.n < FAKE_IMAP_MSGS_MAX && !topped; i++) {
            uint8_t b = byte();
            uint32_t uid = b == 255 ? UINT32_MAX : next_uid + b % 4;
            topped = uid == UINT32_MAX;
            next_uid = uid + 1;
            uint32_t b1 = byte(), b2 = byte();      // in this order (an argument list or an
            uint32_t msize = 40u + b1 * (b2 % 64 + 1);  // operand pair has none in C)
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
                fs_remove(&FS_SYSTEM, STATE);
                broke_state = damaged = true;
            } else if (b & 16) {
                fs_file_t f;
                if (fs_open(&f, &FS_SYSTEM, STATE, FS_O_WRITE) == FS_OK) {
                    size_t w;
                    uint8_t junk[8];
                    for (unsigned i = 0; i < sizeof(junk); i++)
                        junk[i] = byte();
                    fs_seek(&f, byte() % 64);
                    fs_write(&f, junk, sizeof(junk), &w);
                    fs_close(&f);
                    broke_state = damaged = true;
                }
            }
            if (b & 32) {                           // a file renamed to other flags
                unsigned k = byte(), f = byte();
                touch_cur(k, f, false);
            }
            if (b & 64) {                           // a duplicate under other flags
                unsigned k = byte(), f = byte();
                touch_cur(k, f, true);
            }
        }
        // 0: never; else Ctrl-C after this many steps, or with the top bit the sync's time limit
        // (MAIL_SYNC_TIME_LIMIT_MS) up after about (stop_at & 0x7f) * 4 steps.
        unsigned stop_at = byte();
        bool by_limit = stop_at & 0x80;
        unsigned before = check_cur(size_cap, sz_uid, sz, nsz);  // files cur/ holds now
        snapshot_cur();
        // A listed message with a file but no record at the start (the state lost or damaged,
        // or its download came after the last save of a cut sync) is adopted when the file has
        // its exact name (its current flags), never downloaded; a file under other flags is
        // downloaded again, and goes if that download fails (NO means gone): no check then.
        // The same for a record that doesn't say the message is stored (MAIL_REC_STORED): a
        // lost state and an over-limit size leave one with only OVERSIZED or HEADER_ONLY, and the
        // engine keeps a file under other flags only for a stored message (#900).
        bool state_ok = !broke_state && read_state();

        // Who had a file before, and the server's newest `cap` (prune must keep their files).
        bool had[FAKE_IMAP_MSGS_MAX] = {0};
        for (unsigned i = 0; i < srv.n; i++)
            had[i] = cur_file(srv.msgs[i].uid, srv.uidvalidity) >= 0;
        uint32_t list_uid[FAKE_IMAP_MSGS_MAX];
        bool list_had[FAKE_IMAP_MSGS_MAX];
        unsigned nlist = 0, first = srv.n > cap ? srv.n - cap : 0;
        for (unsigned i = first; i < srv.n; i++) {
            bool recorded = false;
            for (uint32_t k = 0; state_ok && k < st_now.n; k++)
                recorded |= st_now.r[k].uid == srv.msgs[i].uid &&
                            st_now.uidvalidity == srv.uidvalidity &&
                            (st_now.r[k].state & MAIL_REC_STORED);
            char exact[MAIL_FILE_NAME_MAX + 1];
            bool exact_file = mail_maildir_name(srv.msgs[i].uid, srv.uidvalidity,
                                                srv.msgs[i].flags & 0x1f, exact, sizeof(exact)) &&
                              in_cur(exact);
            list_uid[nlist] = srv.msgs[i].uid;
            list_had[nlist++] = had[i] && (recorded || exact_file);
        }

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
            .who = &FS_USER,
            .folder = "INBOX", .folder_len = 5, .maildir = MAILDIR, .state_file = STATE,
            .cap = cap, .size_cap = size_cap, .bytes_cap = bytes_cap,
            .deadline = by_limit, .deadline_ms = now + (stop_at & 0x7fu) * 4u * 3u,
        };
        if (!mail_sync_start(y, &sess, &o))
            FAIL("mail_sync_start() refused good options");
        mail_sync_result_t r = MAIL_SYNC_RUNNING;
        unsigned steps = 0;
        int dl_at_limit = -1;                       // downloads when the limit came (-1: not yet)
        for (; steps < 50000 && r == MAIL_SYNC_RUNNING; steps++) {
            unsigned dl_before = mail_sync_stats(y)->downloaded;
            if (by_limit && dl_at_limit < 0 && mail_sync_past(now, o.deadline_ms))
                dl_at_limit = (int)dl_before;
            r = mail_sync_step(y, now);
            if (mail_sync_stats(y)->downloaded > dl_before + 1)
                FAIL("two downloads finished in one step (one rename a step, §5a)");
            // Past the limit, only an answer decided before it may still be saved.
            if (dl_at_limit >= 0 && mail_sync_stats(y)->downloaded > (unsigned)dl_at_limit + 1)
                FAIL("downloads went on past the sync's time limit");
            now += 3;
            if (stop_at && !by_limit && steps + 1 == stop_at)
                mail_sync_stop(y);
        }
        if (r == MAIL_SYNC_RUNNING)
            FAIL("never finished: a loop");
        const mail_sync_stats_t *st = mail_sync_stats(y);
        if (st->bytes > bytes_cap)
            FAIL("past the sync's byte cap");
        if (st->late && (!by_limit || !st->stopped))
            FAIL("late without a time limit, or late and not stopped");
        bool finished = r == MAIL_SYNC_DONE;
        if (getenv("FMS_DEBUG"))
            fprintf(stderr, "round %u: cap %u uv %u n %u broke %d stop_at %u -> r %d stopped %d "
                    "why %s err %s reset %d dl %u rm %u cmds %u unrel %d cl %u ad %u\n", round, cap,
                    (unsigned)srv.uidvalidity,
                    srv.n, broke_state, stop_at, (int)r, st->stopped,
                    st->stop_why ? st->stop_why : "-",
                    r == MAIL_SYNC_FAILED ? mail_sync_error(y) : "-", st->reset, st->downloaded,
                    st->removed, srv.commands, st->unreliable, st->cleaned, st->adopted);
        bool stopped = st->stopped, unreliable = st->unreliable;
        if (finished && srv.list_expunges && !unreliable)
            FAIL("an EXPUNGE inside the listing didn't make it unreliable");
        if (unreliable && (st->removed || st->cleaned))
            FAIL("an unreliable listing removed or cleaned");
        bool complete = finished && !stopped && !unreliable;
        if (complete && st->adopted + st->cleaned > before)
            FAIL("adopted and cleaned more files than cur/ held");
        mail_sync_end(y);
        free(y);

        entries = 0;
        check_tree("/", 0);
        check_room();
        check_index();
        check_cur(size_cap, sz_uid, sz, nsz);
        check_routing();
        if (unreliable)
            for (unsigned i = 0; i < ncur; i++) {
                // A message's file may have been renamed to the flags the listing gave.
                uint32_t uid, uv;
                if (!in_cur(cur_names[i]) &&
                    !(mail_maildir_parse(cur_names[i], &uid, &uv) && cur_file(uid, uv) >= 0))
                    FAIL("an unreliable sync deleted a file");
            }
        if (finished && count(MAILDIR "/tmp"))
            FAIL("a download left in tmp/ after DONE");
        // The state is checked unless it still holds this input's damage (no sync has
        // finished since: a failed one may not get to write it).
        if (finished)
            damaged = false;                        // a finished sync wrote the state anew
        if (!damaged)
            check_state();
        if (complete)
            check_exact(cap);                       // renamed copies have their records' names
        // After a complete sync, every listed message that had a file (any flags: a renamed
        // only copy is kept, not deleted) still has one.
        if (complete) {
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
    fs_mem_reset();                     // the card's files back to the heap
    return 0;
}
