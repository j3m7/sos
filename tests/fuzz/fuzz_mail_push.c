// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Phase 2d's push (src/mail/sync.c, src/mail/change.c) against a hostile server (#374 2d): the
// input chooses a folder, the account's other folders (a Trash found by SPECIAL-USE or by name,
// or none; move targets), the server's capabilities (MOVE, UIDPLUS), and up to four syncs. Before
// each sync after the first it makes local changes with the real mail_change_*() calls (flag,
// delete, move, and permanent deletes when the folder is Trash itself), each cut at a chosen
// step or not, and other clients' flag changes and expunges on the server. Every server answer
// can lie or fail (tests/mail_fake_server.c). The card is the file layer's card in memory
// (src/fs/fs_mem.c), as ext4 answers, emptied for each input; the card under ext4 itself is
// test_mail_change's twin's, mail_change_ext4: too slow to fuzz on.
//
// After each sync, abort() unless:
// - every STORED record has its file in cur/: after a complete sync under exactly its name,
//   else under some flags (a flag change cut before its rename waits for the rename);
// - a pending flag change that's gone after the sync holds on the server (cleared only after
//   the server took it), unless the message left the folder;
// - every folder name on the wire was in that sync's LIST, quoted properly (or a literal), with
//   no CR, LF or NUL;
// - no plain EXPUNGE and no STORE by sequence number was sent;
// - every UID EXPUNGE named only UIDs this connection had flagged \Deleted;
// - the sync moves only messages the user deleted or moved, and a UID EXPUNGE takes only a
//   message it copied to its target first, or one the user confirmed a permanent delete of
//   (MAIL_REC_PERMANENT, mail_change_delete_permanent()), in a sync of the Trash that LIST
//   marks \Trash;
// - a permanent delete with a UIDVALIDITY older than the folder's is refused;
// - no MOVE or COPY into the folder itself, and no move to it survives a complete sync (the
//   engine drops it and the message comes back);
// - no command is longer than the session's output buffer (a 255-byte target name of quotes
//   and backslashes, up to 40 messages moved at once);
// - COPY only on a server without MOVE, and once per message in a sync (a later sync may copy
//   again after a refused or cut STORE \Deleted: accepted, email-sync.md §6a);
// - nothing outside the folder's Maildir, its state, its index and the targets file is on the
//   card, and the staging area is empty again;
// - the card has bytes and entries to spare (check_room(): a full card is no lie of the server's).
//
// FMS_DEBUG=1 prints each sync, change and lie.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/change.h"
#include "mail/imap.h"
#include "mail/maildir.h"
#include "mail/state.h"
#include "mail/sync.h"
#include "mail_fake_server.h"

#include "fuzz.h"

#define MAILDIR  "/var/mail/work"
#define STATEDIR "/var/mail/_state/work"
#define STATE    STATEDIR "/INBOX.state"
#define TARGETS  STATEDIR "/folders"
// Room for files' bytes: more than four syncs can write (a full card is no lie of the server's).
#define CARD_BYTES (16u << 20)

#define FAIL(why)                                                                         \
    do {                                                                                  \
        fprintf(stderr, "fuzz_mail_push: %s (line %d)\n", why, __LINE__);                \
        abort();                                                                          \
    } while (0)

static const uint8_t *in;
static size_t in_left;
static bool debug;

static uint8_t byte(void) {
    return fuzz_byte(&in, &in_left);
}

static fake_imap_t srv;
static unsigned choose(void *arg, const char *cmd) {
    (void)arg;
    uint8_t b = byte();
    if (b < 192)
        return 0;
    static const unsigned lies[] = {FAKE_REFUSE, FAKE_DROP, FAKE_JUNK, FAKE_MOVE_QUIET,
                                    FAKE_EXPUNGE, FAKE_FETCH_NO, FAKE_LIE_TWICE};
    unsigned lie = lies[b % (sizeof(lies) / sizeof(lies[0]))];
    if (debug)
        fprintf(stderr, "  lie %#x on %s\n", lie, cmd);
    return lie;
}

static mail_rec_t recs[MAIL_STATE_MAX];
static mail_fstate_t st;

static bool read_state(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX + 1];
    fs_file_t f;
    size_t got = 0;
    st = (mail_fstate_t){.cap = MAIL_STATE_MAX, .r = recs};
    if (fs_open(&f, &FS_SYSTEM, STATE, FS_O_READ) != FS_OK)
        return false;
    fs_read(&f, buf, sizeof(buf), &got);
    fs_close(&f);
    return mail_fstate_parse(buf, got, &st) == NULL;
}

static bool in_cur(uint32_t uid, uint32_t uv, unsigned flags) {
    char name[MAIL_FILE_NAME_MAX + 1], p[128];
    fs_stat_t fi;
    if (!mail_maildir_name(uid, uv, flags & 0x1f, name, sizeof(name)))
        return false;
    snprintf(p, sizeof(p), MAILDIR "/cur/%s", name);
    return fs_stat(&FS_SYSTEM, p, &fi) == FS_OK;
}

// A file of message uid in cur/ under any flags (a flag change cut before its rename leaves the
// file under the old flags until a complete sync renames it).
static bool in_cur_any(uint32_t uid, uint32_t uv) {
    for (unsigned f = 0; f < 32; f++)
        if (in_cur(uid, uv, f))
            return true;
    return false;
}

// --- the card ------------------------------------------------------------------------------------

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
            if (!under(p, MAILDIR) && !under(MAILDIR, p) && !under(p, STATEDIR) &&
                !under(STATEDIR, p) && !under(p, "/var/tmp"))
                FAIL("a directory nobody asked for");
            check_tree(p, depth + 1);
        } else if (under(p, "/var/tmp")) {
            FAIL("a staged write left behind");
        } else if (!under(p, MAILDIR "/cur") && !under(p, MAILDIR "/tmp") && strcmp(p, STATE) &&
                   strcmp(p, TARGETS) && strcmp(p, STATEDIR "/INBOX.idx") &&
                   strcmp(p, STATEDIR "/INBOX.idx.new")) {
            FAIL("a file outside the folder, its state, its index and the targets file");
        }
    }
    fs_closedir(&d);
}

// --- the wire ------------------------------------------------------------------------------------

// The folder argument at p in a logged command: a quoted string (with \\ and \" escapes) or a
// literal ({n} or {n+} then its n bytes). Its value in out; false if it's malformed.
static bool folder_at(const char *p, char *out, size_t cap) {
    size_t o = 0;
    if (*p == '"') {
        for (p++; *p != '"'; p++) {
            if (!*p)
                return false;                   // unterminated
            if (*p == '\\') {
                p++;
                if (*p != '\\' && *p != '"')
                    return false;               // only \\ and \" may be escaped
            }
            if (o + 1 >= cap)
                return false;
            out[o++] = *p;
        }
        out[o] = '\0';
        return p[1] == '\0';
    }
    if (*p == '{') {
        char *end;
        unsigned long n = strtoul(p + 1, &end, 10);
        if (*end == '+')
            end++;
        if (*end != '}' || n + 1 > cap || strlen(end + 1) != n)
            return false;
        memcpy(out, end + 1, n);
        out[n] = '\0';
        return true;
    }
    return false;                               // a bare atom: never for a folder name
}

static bool listed_name(const char *name, const char *folder) {
    if (!strcmp(name, folder) || !strcmp(name, "INBOX"))     // the fake server lists INBOX always
        return true;
    for (unsigned i = 0; i < srv.nboxes; i++)
        if (!strcmp(name, srv.boxes[i].name))
            return true;
    return false;
}

// A UID set's UIDs, one call per UID: "3,5,7" (the engine's form; ranges accepted too).
static bool set_has(const char *set, uint32_t uid) {
    const char *p = set;
    while (*p && *p != ' ') {
        char *end;
        unsigned long a = strtoul(p, &end, 10), b = a;
        if (end == p)
            return false;
        p = end;
        if (*p == ':') {
            b = strtoul(p + 1, &end, 10);
            p = end;
        }
        if (uid >= a && uid <= b)
            return true;
        if (*p != ',')
            break;
        p++;
    }
    return false;
}

#define WIRE_MAX 64
static char deleted_sets[WIRE_MAX][1100];       // UID sets this connection stored \Deleted
static unsigned ndeleted_sets;

// Every logged command line of this connection, checked; the UID EXPUNGE sets kept in expunged.
static void check_wire(const char *folder, char expunged[][1100], unsigned *nexp) {
    ndeleted_sets = 0;
    *nexp = 0;
    for (const char *line = srv.log; *line;) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char l[2048];
        snprintf(l, sizeof(l), "%.*s", (int)len, line);
        line += len + (nl ? 1 : 0);
        char tag[16], cmd[16], sub[16] = "", set[1100] = "";
        if (sscanf(l, "%15s %15s", tag, cmd) != 2)
            continue;
        if (len + 2 > MAIL_SESSION_OUT_MAX)     // with its CRLF
            FAIL("a command longer than the session's output buffer");
        const char *rest = l + strlen(tag) + 1 + strlen(cmd);
        if (!strcmp(cmd, "EXPUNGE"))
            FAIL("a plain EXPUNGE");
        if (!strcmp(cmd, "STORE"))
            FAIL("a STORE by sequence number");
        if (!strcmp(cmd, "SELECT") || !strcmp(cmd, "EXAMINE")) {
            char name[256];
            if (!folder_at(rest + 1, name, sizeof(name)) && strcmp(rest + 1, folder))
                FAIL("a SELECT or EXAMINE with a malformed folder name");
            continue;
        }
        if (strcmp(cmd, "UID") || sscanf(rest, " %15s %1099s", sub, set) != 2)
            continue;
        if (strlen(set) > 1000)
            FAIL("a UID set longer than 1000 characters");
        const char *after = strstr(rest, set) + strlen(set);
        if (!strcmp(sub, "MOVE") || !strcmp(sub, "COPY")) {
            char name[256];
            if (*after != ' ' || !folder_at(after + 1, name, sizeof(name)))
                FAIL("a MOVE or COPY with a malformed folder name");
            if (strpbrk(name, "\r\n"))
                FAIL("CR or LF in a folder name on the wire");
            if (!listed_name(name, folder))
                FAIL("a folder name on the wire that wasn't in LIST");
        } else if (!strcmp(sub, "STORE") && strstr(after, "+FLAGS (\\Deleted)")) {
            if (ndeleted_sets < WIRE_MAX)
                snprintf(deleted_sets[ndeleted_sets++], sizeof(deleted_sets[0]), "%s", set);
        } else if (!strcmp(sub, "EXPUNGE")) {
            // Every UID in it must be in a \Deleted STORE earlier on this connection.
            for (const char *p = set; *p;) {
                char *end;
                uint32_t uid = (uint32_t)strtoul(p, &end, 10);
                p = end;
                bool flagged = false;
                for (unsigned k = 0; k < ndeleted_sets && !flagged; k++)
                    flagged = set_has(deleted_sets[k], uid);
                if (!flagged)
                    FAIL("UID EXPUNGE of a UID this sync didn't flag \\Deleted");
                if (*p != ',')
                    break;
                p++;
            }
            if (*nexp < WIRE_MAX)
                snprintf(expunged[(*nexp)++], 1100, "%s", set);
        }
    }
}

// --- local changes -------------------------------------------------------------------------------

static unsigned cut_at;                         // the step the hook stops before (0: never)

static bool hook(void *arg, unsigned step) {
    (void)arg;
    return !cut_at || step < cut_at;
}

#define TRACK_MAX 64
static uint32_t user_deleted[TRACK_MAX], user_moved[TRACK_MAX];
static unsigned ndel, nmov;
static uint32_t user_permanent[TRACK_MAX];      // confirmed permanent deletes
static unsigned nperm;
static const char *targets[8];
static const char *trash;                       // the account's Trash, or NULL
static unsigned ntargets;

static void track(uint32_t *list, unsigned *n, uint32_t uid) {
    if (*n < TRACK_MAX)
        list[(*n)++] = uid;
}

static bool tracked(const uint32_t *list, unsigned n, uint32_t uid) {
    for (unsigned i = 0; i < n; i++)
        if (list[i] == uid)
            return true;
    return false;
}

// A few local changes on stored records, each maybe cut part way.
static void local_changes(void) {
    if (!read_state() || !st.n)
        return;
    mail_change_t c = {.who = &FS_USER, .maildir = MAILDIR, .state_file = STATE, .hook = hook};
    unsigned k = byte() % 5;
    for (unsigned i = 0; i < k; i++) {
        if (!read_state() || !st.n)
            return;
        uint32_t uid = st.r[byte() % st.n].uid;
        uint8_t what = byte();
        cut_at = byte() % 4;                    // 0: never; 1-3: before that step
        const char *why = NULL;
        static const unsigned flags[] = {IMAP_FLAG_SEEN, IMAP_FLAG_FLAGGED, IMAP_FLAG_ANSWERED,
                                         IMAP_FLAG_DRAFT};
        switch (what % 3) {
        case 0:
            why = mail_change_flag(&c, uid, flags[(what / 3) % 4], (what / 12) & 1);
            break;
        case 1:
            if ((what / 3) & 1) {                   // confirmed permanent (meant for Trash)
                uint32_t uv = (what / 6) & 1 ? st.uidvalidity : st.uidvalidity + 1;
                why = mail_change_delete_permanent(&c, uid, uv);
                // Stale: refused before any card step (for that reason, or an earlier one such
                // as no record), never saved and never cut.
                if (uv != st.uidvalidity && (!why || !strcmp(why, "cut")))
                    FAIL("a permanent delete with a stale UIDVALIDITY wasn't refused");
                if (!why || !strcmp(why, "cut"))
                    track(user_permanent, &nperm, uid);
            } else {
                why = mail_change_delete(&c, uid);
            }
            if (!why || !strcmp(why, "cut"))
                track(user_deleted, &ndel, uid);    // (a cut one may still go: it's saved)
            break;
        default:
            if (!srv.nboxes)
                break;
            {
                int index = -1;
                uint8_t t = byte();
                // Now and then the folder itself (b): INBOX, or Trash for a round that syncs
                // Trash. change.c can't know it's the same folder, so it may save the record; the
                // sync must drop it (checked after each sync).
                const char *name = t % 8 == 7 ? "INBOX" : srv.boxes[t % srv.nboxes].name;
                const char *twhy = mail_targets_add(&FS_USER, TARGETS, name, &index, hook,
                                                    NULL);
                if (twhy && strcmp(twhy, "cut") &&
                    strcmp(twhy, "too many different move targets (255, never compacted): "
                                 "use a folder already moved to") &&
                    strcmp(twhy, "the move targets file is full (never compacted): "
                                 "use a folder already moved to")) {
                    fprintf(stderr, "  targets refused: %s\n", twhy);
                    FAIL("mail_targets_add() failed for a reason change.h doesn't list");
                }
                if (twhy || index < 0)
                    break;
                if ((unsigned)index < sizeof(targets) / sizeof(targets[0])) {
                    targets[index] = name;
                    if ((unsigned)index >= ntargets)
                        ntargets = (unsigned)index + 1;
                }
                why = mail_change_move(&c, uid, (unsigned)index);
                if (!why || !strcmp(why, "cut"))
                    track(user_moved, &nmov, uid);
            }
            break;
        }
        if (debug)
            fprintf(stderr, "  change %u on %u (cut %u): %s\n", what % 3, (unsigned)uid, cut_at,
                    why ? why : "ok");
        // change.h's expected refusals; anything else is a card error, and this card has none
        // (check_room()).
        static const char *const expected[] = {
            "cut", "no such message here", "the folder hasn't been synced",
            "the folder's state isn't valid; sync it again", "not a flag that can be changed",
            "no such move target", "the folder changed since the question; nothing deleted",
        };
        bool ok = !why;
        for (unsigned e = 0; e < sizeof(expected) / sizeof(expected[0]) && !ok; e++)
            ok = !strcmp(why, expected[e]);
        if (!ok) {
            fprintf(stderr, "  change refused: %s\n", why);
            FAIL("a local change failed for a reason change.h doesn't list");
        }
    }
    cut_at = 0;
}

// --- one input -----------------------------------------------------------------------------------

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    in = data;
    in_left = size;
    debug = getenv("FMS_DEBUG") != NULL;
    fs_mem_reset();                     // an empty card, as sd format leaves it
    fs_mem_set_capacity(CARD_BYTES);
    fs_init(&fs_mem_backend);    // the sync's calls go through the layer to this card
    // As sd format makes it: protected, not the sync's to make.
    if (fs_mkdir(&FS_SYSTEM, "/var") != FS_OK)
        FAIL("no /var on an empty card");

    fake_imap_init(&srv);
    srv.choose = choose;
    ndel = nmov = nperm = ntargets = 0;
    uint8_t b = byte();
    srv.caps = (b & 3) == 0 ? 0 : (b & 3) == 1 ? FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS
               : (b & 3) == 2 ? FAKE_CAP_UIDPLUS : FAKE_CAP_NONE;
    if (b & 4)
        srv.caps = (srv.caps ? srv.caps : FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS) &
                   ~(unsigned)FAKE_CAP_SPECIALUSE;
    // The account's other folders: a Trash (flagged, or only by name), maybe a target or two.
    static const char *const trash_names[] = {"Trash", "[Gmail]/Trash", "Deleted \"Items\""};
    trash = NULL;
    if (b & 8) {
        trash = trash_names[(b >> 4) % 3];
        fake_imap_add_box(&srv, trash, true);
    }
    static char long_name[256];                 // 255 bytes of quotes and backslashes (c)
    if (!long_name[0]) {
        for (unsigned i = 0; i < 255; i++)
            long_name[i] = "\"\\x"[i % 3];
    }
    static const char *const other_names[] = {"Archive", "Caf\xc3\xa9", long_name};
    for (unsigned i = 0; i < (unsigned)(b >> 6); i++)
        fake_imap_add_box(&srv, other_names[i % 3], false);
    unsigned cap = byte() % 16 + 1;
    unsigned syncs = byte() % 4 + 1;
    unsigned n = byte() % 40;                   // up to 40: many moves at once (c)
    uint32_t uid = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned step = byte() % 2, flags = byte() & 7, len = 40u + byte();    // in this order
        uid += 1 + step;                        // ascending, gaps now and then: never twice
        fake_imap_add_sized(&srv, uid, flags, len);
    }
    // A round syncs INBOX, or Trash itself (the same messages under its name: the fake server
    // selects them whatever the name). Permanent deletes only in a Trash LIST marks, as
    // mail_cmd sets in_trash; in one known only by name, deletes there are self-targets.
    bool marked = trash && (srv.caps == 0 || (srv.caps & FAKE_CAP_SPECIALUSE));
    const char *folder = "INBOX";
    bool in_trash = false;

    for (unsigned round = 0; round < syncs; round++) {
        if (round) {
            local_changes();
            uint8_t c = byte();
            if ((c & 1) && srv.n)                   // another client changes flags
            {
                unsigned k = byte() % srv.n, f = byte() & 0x17;
                fake_imap_set_flags(&srv, srv.msgs[k].uid, f);
            }
            if ((c & 2) && srv.n)                   // ... or expunges a message
                fake_imap_drop(&srv, srv.msgs[byte() % srv.n].uid);
            folder = trash && (c & 4) ? trash : "INBOX";
            in_trash = trash && (c & 4) && marked;
        }
        // Before: the pending flag changes, and what the server holds.
        bool state_ok = read_state();
        uint32_t pend_uid[64];
        uint16_t pend[64];
        unsigned npend = 0;
        uint32_t uv_before = st.uidvalidity;
        for (uint32_t i = 0; state_ok && i < st.n && npend < 64; i++)
            if (st.r[i].pending) {
                pend_uid[npend] = st.r[i].uid;
                pend[npend++] = st.r[i].pending;
            }
        uint32_t server_had[FAKE_IMAP_MSGS_MAX];
        unsigned nhad = srv.n;
        for (unsigned i = 0; i < srv.n; i++)
            server_had[i] = srv.msgs[i].uid;

        srv.log_len = 0;
        srv.log[0] = '\0';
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
            continue;
        mail_sync_t *y = malloc(mail_sync_size(cap));
        if (!y)
            FAIL("out of memory");
        mail_sync_opts_t o = {
            .who = &FS_USER,
            .folder = folder, .folder_len = strlen(folder), .maildir = MAILDIR, .state_file = STATE,
            .cap = cap, .size_cap = 4096, .bytes_cap = 1u << 20,
            .trash = trash, .in_trash = in_trash, .targets = targets, .ntargets = ntargets,
        };
        if (!mail_sync_start(y, &sess, &o))
            FAIL("mail_sync_start() refused good options");
        unsigned stop_at = round ? byte() : 0;  // Ctrl-C after this many steps (0: never)
        mail_sync_result_t r = MAIL_SYNC_RUNNING;
        for (unsigned steps = 0; steps < 50000 && r == MAIL_SYNC_RUNNING; steps++) {
            r = mail_sync_step(y, now);
            now += 3;
            if (stop_at && steps + 1 == stop_at)
                mail_sync_stop(y);
        }
        if (r == MAIL_SYNC_RUNNING)
            FAIL("never finished: a loop");
        const mail_sync_stats_t *ss = mail_sync_stats(y);
        bool complete = r == MAIL_SYNC_DONE && !ss->stopped && !ss->unreliable;
        if (debug)
            fprintf(stderr, "round %u: r %d in_trash %d flags %u del %u perm %u mov %u left %u "
                    "dropped %u\n", round, (int)r, in_trash, ss->pushed_flags,
                    ss->pushed_deletes, ss->permanent, ss->pushed_moves, ss->left_pending,
                    ss->dropped_pending);
        mail_sync_end(y);
        if (debug)
            fprintf(stderr, "%.*s", (int)srv.log_len, srv.log);
        free(y);

        entries = 0;
        check_tree("/", 0);
        check_room();
        char expunged[WIRE_MAX][1100];
        unsigned nexp;
        check_wire(folder, expunged, &nexp);

        // Records and files.
        // Every stored record has its file: after a complete sync under exactly its name, else
        // under some flags (a flag change cut before its rename, renamed by the next complete one).
        bool now_ok = read_state();
        for (uint32_t i = 0; now_ok && i < st.n; i++) {
            if (!(st.r[i].state & MAIL_REC_STORED))
                continue;
            if (!in_cur_any(st.r[i].uid, st.uidvalidity))
                FAIL("a stored record without its file");
            if (complete && !in_cur(st.r[i].uid, st.uidvalidity, mail_rec_name_flags(&st.r[i])))
                FAIL("a stored record not under its name after a complete sync");
        }

        // A pending change that went away holds on the server (or the message left).
        for (unsigned i = 0; now_ok && i < npend; i++) {
            mail_rec_t *rec = mail_fstate_find(&st, pend_uid[i]);
            uint16_t left = rec && st.uidvalidity == uv_before ? rec->pending : 0;
            const fake_msg_t *m = NULL;
            for (unsigned k = 0; k < srv.n; k++)
                if (srv.msgs[k].uid == pend_uid[i])
                    m = &srv.msgs[k];
            if (!m || st.uidvalidity != uv_before)
                continue;                           // gone, or a reset dropped it
            for (unsigned f = 0; f < 5; f++) {
                if (!(pend[i] & (1u << f)) || (left & (1u << f)))
                    continue;                       // not changed, or still pending
                bool want = (pend[i] >> (8 + f)) & 1;
                if (((m->flags >> f) & 1) != want)
                    FAIL("a pending flag change cleared that the server doesn't hold");
            }
        }

        // What the sync took from the folder: every MOVE (ops[]) and every UID EXPUNGE is of a
        // message the user deleted or moved; in Trash itself, a UID EXPUNGE (permanent) only of
        // one the user deleted. (Expunges the server makes up itself, FAKE_EXPUNGE, aren't the
        // sync's doing.)
        for (unsigned k = 0; k < srv.nops; k++)
            if (!srv.ops[k].copy && !tracked(user_deleted, ndel, srv.ops[k].uid) &&
                !tracked(user_moved, nmov, srv.ops[k].uid))
                FAIL("the sync moved a message the user didn't delete or move");
        // A UID EXPUNGE takes a message the user deleted (in Trash: for good), or one the user
        // moved that this sync copied to its target first (the MOVE-less fallback).
        for (unsigned k = 0; k < nexp; k++)
            for (unsigned i = 0; i < nhad; i++) {
                if (!set_has(expunged[k], server_had[i]))
                    continue;
                bool copied = false;
                for (unsigned op = 0; op < srv.nops && !copied; op++)
                    copied = srv.ops[op].copy && srv.ops[op].uid == server_had[i];
                if (!tracked(user_deleted, ndel, server_had[i]) &&
                    !(tracked(user_moved, nmov, server_had[i]) && copied))
                    FAIL("a UID EXPUNGE of a message the user didn't delete or move away");
            }
        // (a) A permanent delete (a UID EXPUNGE of a message not copied first) only in Trash
        // as LIST marks it (\Trash under SPECIAL-USE), never in one found only by name.
        for (unsigned k = 0; k < nexp; k++)
            for (unsigned i = 0; i < nhad; i++) {
                if (!set_has(expunged[k], server_had[i]))
                    continue;
                bool copied = false;
                for (unsigned op = 0; op < srv.nops && !copied; op++)
                    copied = srv.ops[op].copy && srv.ops[op].uid == server_had[i];
                if (!copied && !(in_trash && marked))
                    FAIL("a permanent delete outside a Trash that LIST marks \\Trash");
                if (!copied && !tracked(user_permanent, nperm, server_had[i]))
                    FAIL("a permanent delete the user didn't confirm (no PERMANENT record)");
            }
        // (b) Never a MOVE or COPY into the folder itself, and after a complete sync no MOVE
        // record aimed at it survives (the engine drops it; the message comes back).
        for (unsigned op = 0; op < srv.nops; op++)
            if (!strcmp(srv.ops[op].to, folder))
                FAIL("a MOVE or COPY into the folder itself");
        for (uint32_t i = 0; complete && now_ok && i < st.n; i++)
            if ((st.r[i].state & MAIL_REC_MOVE) && st.r[i].move_to < ntargets &&
                targets[st.r[i].move_to] && !strcmp(targets[st.r[i].move_to], folder))
                FAIL("a move to the folder itself survived a complete sync");
        for (uint32_t i = 0; complete && now_ok && !in_trash && trash && !strcmp(folder, trash) &&
                             i < st.n; i++)
            if (st.r[i].state & MAIL_REC_DELETE)
                FAIL("a delete in a Trash known only by name survived a complete sync");
        // (d) COPY is only the MOVE-less fallback, once per message in a sync. A later sync may
        // COPY the same message again when its STORE \Deleted was refused or cut (accepted in
        // email-sync.md §6a: a duplicate in the target); not after the fallback finished, since
        // the UID EXPUNGE took the message (check_wire: only UIDs this sync STOREd \Deleted).
        for (unsigned op = 0; op < srv.nops; op++) {
            if (!srv.ops[op].copy)
                continue;
            if (srv.caps == 0 || (srv.caps & FAKE_CAP_MOVE))
                FAIL("a COPY on a server that has MOVE");
            for (unsigned k = 0; k < op; k++)
                if (srv.ops[k].copy && srv.ops[k].uid == srv.ops[op].uid)
                    FAIL("the same message copied twice in one sync");
        }
        srv.nops = 0;
    }

    fake_imap_free(&srv);
    fs_mem_reset();                     // the card's files back to the heap
    return 0;
}
