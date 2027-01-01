// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Paths of up to 511 bytes in SFTP requests (#1427), through wolfSSH's SFTP server (the patched
// wolfsftp.c, cmake/wolfssh_patch.cmake, built by src/ssh/sftp_wolf.c with WOLFSSH_MAX_FILENAME
// at 512), with pico-sshd's server.c over the fake lwIP and the card in memory
// (tests/fuzz/sshd_harness.h), the server starting logged in with the client's messages in the
// clear, as tests/test_sftp_readdir_wolfssh.c. The trees are tests/longtree.h's.
//
// - Every request that names a path takes one of 511 bytes, the longest the file layer takes, and
//   answers with that entry's bytes and attributes: OPEN to read and to write, READ, WRITE, CLOSE,
//   FSTAT, FSETSTAT, STAT, LSTAT, SETSTAT, OPENDIR, READDIR, MKDIR, RMDIR, REMOVE, RENAME (one
//   name long or both, onto a file that is there, onto itself spelled another way), REALPATH.
// - A path of 512 bytes or more is answered with a FAILURE status by every one of them, and the
//   session goes on. Nothing is made, changed or removed, least of all the entry its first 511
//   bytes name, which is on the card with one at 512 beside it.
// - A relative name is joined to the start directory: 511 bytes in all are taken, one more is
//   refused, with the start directory long, and at 511 bytes itself.
// - A listing of a directory at 511 bytes gives the names in it, which no path reaches.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfsftp.h>

#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fuzz/fake_lwip.h"
#include "fuzz/memcard.h"
#include "fuzz/sshd_harness.h"
#include "ssh/sftp_fs.h"

#include <pico-sshd.h>
#include "fs_own.h"
#include "longtree.h"
#include "test.h"

// --- the client's messages (as tests/test_sftp_readdir_wolfssh.c, with room for long paths) ---

#define PATH_ROOM 4096          // the longest path sent here has 3000 bytes
#define DATA_MAX  1024          // a request longer than this goes in several packets

static uint8_t msgs[60000];
static size_t nmsgs;

static uint8_t *put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    return p + 4;
}

static uint8_t *putstr(uint8_t *p, const void *s, size_t n) {
    p = put32(p, (uint32_t)n);
    memcpy(p, s, n);
    return p + n;
}

static uint8_t *putpath(uint8_t *p, const char *path) {
    CHECK(strlen(path) < PATH_ROOM);
    return putstr(p, path, strlen(path));
}

static void msg(const uint8_t *body, size_t n) {
    if (nmsgs + 2 + n > sizeof(msgs)) {
        CHECK(!"no room for the message");
        return;
    }
    msgs[nmsgs++] = (uint8_t)(n >> 8);
    msgs[nmsgs++] = (uint8_t)n;
    memcpy(msgs + nmsgs, body, n);
    nmsgs += n;
}

static void sftp(uint8_t type, uint32_t id, const uint8_t *body, size_t n) {
    static uint8_t pkt[2 * PATH_ROOM + 64], m[2 * PATH_ROOM + 128];
    uint8_t *p = pkt + 4;
    *p++ = type;
    if (type != 1)
        p = put32(p, id);
    memcpy(p, body, n);
    p += n;
    put32(pkt, (uint32_t)(p - pkt - 4));
    // In pieces of at most DATA_MAX bytes, as a client keeps to the packet size the server gave.
    for (size_t at = 0, len = (size_t)(p - pkt); at < len;) {
        size_t piece = len - at < DATA_MAX ? len - at : DATA_MAX;
        uint8_t *q = m;
        *q++ = 94;                                  // CHANNEL_DATA
        q = put32(q, 0);
        q = putstr(q, pkt + at, piece);
        msg(m, (size_t)(q - m));
        at += piece;
    }
}

static void sftp_session(void) {
    uint8_t b[256], *p = b;
    p = putstr(p, "session", 7);
    p = put32(p, 0);
    p = put32(p, 0x200000);
    p = put32(p, 0x8000);
    uint8_t open[64];
    open[0] = 90;                                   // CHANNEL_OPEN
    memcpy(open + 1, b, (size_t)(p - b));
    msg(open, 1 + (size_t)(p - b));
    p = b;
    *p++ = 98;                                      // CHANNEL_REQUEST subsystem sftp
    p = put32(p, 0);
    p = putstr(p, "subsystem", 9);
    *p++ = 1;
    p = putstr(p, "sftp", 4);
    msg(b, (size_t)(p - b));
    const uint8_t version[4] = {0, 0, 0, 3};
    sftp(1, 0, version, sizeof(version));           // INIT
}

enum {
    FXP_OPEN = 3, FXP_CLOSE, FXP_READ, FXP_WRITE, FXP_LSTAT, FXP_FSTAT, FXP_SETSTAT, FXP_FSETSTAT,
    FXP_OPENDIR, FXP_READDIR, FXP_REMOVE, FXP_MKDIR, FXP_RMDIR, FXP_REALPATH, FXP_STAT, FXP_RENAME,
};
#define PF_READ  0x01
#define PF_WRITE 0x02
#define PF_CREAT 0x08
#define PF_TRUNC 0x10
#define ATTR_SIZE 0x1
#define ATTR_PERM 0x4

static uint8_t body[2 * PATH_ROOM + 64];

// STAT, LSTAT, OPENDIR, REMOVE, RMDIR, REALPATH: the path alone.
static void by_path(uint8_t type, uint32_t id, const char *path) {
    uint8_t *p = putpath(body, path);
    sftp(type, id, body, (size_t)(p - body));
}

static void open_path(uint32_t id, const char *path, uint32_t pflags) {
    uint8_t *p = putpath(body, path);
    p = put32(p, pflags);
    p = put32(p, ATTR_PERM);
    p = put32(p, 0640);
    sftp(FXP_OPEN, id, body, (size_t)(p - body));
}

static void mkdir_path(uint32_t id, const char *path) {
    uint8_t *p = putpath(body, path);
    p = put32(p, ATTR_PERM);
    p = put32(p, 0750);
    sftp(FXP_MKDIR, id, body, (size_t)(p - body));
}

static void chmod_path(uint32_t id, const char *path, uint32_t mode) {
    uint8_t *p = putpath(body, path);
    p = put32(p, ATTR_PERM);
    p = put32(p, mode);
    sftp(FXP_SETSTAT, id, body, (size_t)(p - body));
}

static void rename_path(uint32_t id, const char *from, const char *to) {
    uint8_t *p = putpath(body, from);
    p = putpath(p, to);
    sftp(FXP_RENAME, id, body, (size_t)(p - body));
}

// A handle as the server gave it.
typedef struct {
    uint8_t h[32];
    uint32_t n;
} handle_t;

// CLOSE, FSTAT, READDIR: the handle alone.
static void by_handle(uint8_t type, uint32_t id, const handle_t *h) {
    uint8_t *p = putstr(body, h->h, h->n);
    sftp(type, id, body, (size_t)(p - body));
}

static void read_at(uint32_t id, const handle_t *h, uint32_t at, uint32_t n) {
    uint8_t *p = putstr(body, h->h, h->n);
    p = put32(p, 0);
    p = put32(p, at);
    p = put32(p, n);
    sftp(FXP_READ, id, body, (size_t)(p - body));
}

static void write_at(uint32_t id, const handle_t *h, uint32_t at, const void *data, size_t n) {
    uint8_t *p = putstr(body, h->h, h->n);
    p = put32(p, 0);
    p = put32(p, at);
    p = putstr(p, data, n);
    sftp(FXP_WRITE, id, body, (size_t)(p - body));
}

static void fchmod_handle(uint32_t id, const handle_t *h, uint32_t mode) {
    uint8_t *p = putstr(body, h->h, h->n);
    p = put32(p, ATTR_PERM);
    p = put32(p, mode);
    sftp(FXP_FSETSTAT, id, body, (size_t)(p - body));
}

// --- the server's side ----------------------------------------------------------------------

static void event(const uint8_t *e, size_t n) {
    sh_event(&e, &n);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint8_t stream[200000];          // all the server has sent on the channel
static size_t nstream;

static void collect(void) {
    size_t len;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    nstream = 0;
    for (size_t off = 0; off + 5 <= len;) {
        uint32_t plen = get32(out + off);
        if (plen < 1 || off + 4 + plen > len)
            break;
        const uint8_t *pay = out + off + 5;
        size_t paylen = plen - 1 - out[off + 4];
        if (paylen >= 9 && pay[0] == 94) {          // CHANNEL_DATA: recipient, string
            uint32_t n = get32(pay + 5);
            if (9 + n <= paylen && nstream + n <= sizeof(stream)) {
                memcpy(stream + nstream, pay + 9, n);
                nstream += n;
            }
        }
        off += 4 + plen;
    }
}

// The reply to request `id`: its type (0 with none), its body after the id in *at, the body's
// length in *n.
static uint8_t reply_to(uint32_t id, const uint8_t **at, size_t *n) {
    for (size_t off = 0; off + 9 <= nstream;) {
        uint32_t len = get32(stream + off);
        if (len >= 5 && off + 4 + len <= nstream && stream[off + 4] != 2 &&
            get32(stream + off + 5) == id) {
            *at = stream + off + 9;
            *n = len - 5;
            return stream[off + 4];
        }
        off += 4 + len;
    }
    return 0;
}

static bool answered(uint32_t id) {
    const uint8_t *r;
    size_t n;
    return reply_to(id, &r, &n) != 0;
}

// The first event of a session: the client connects, opens its channel and starts SFTP.
static void connect_sftp(void) {
    static const uint8_t connect[] = {0x00, 0};
    nmsgs = 0;
    event(connect, sizeof(connect));
    sftp_session();
}

// The messages queued are sent and served, until request `last` has its reply (or for a while).
static void go(uint32_t last) {
    static uint8_t e[4 + sizeof(msgs)];
    static const uint8_t passes[] = {0x70, 15}, ack[] = {0x40, 0xff, 0xff};
    e[0] = 0x10;
    e[1] = (uint8_t)(nmsgs >> 8);
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    event(e, 4 + nmsgs);
    nmsgs = 0;
    for (int i = 0; i < 60; i++) {
        event(passes, sizeof(passes));
        event(ack, sizeof(ack));
        collect();
        if (i >= 2 && answered(last))
            break;
    }
}

#define FX_OK       0
#define FX_EOF      1
#define FX_FAILURE  4
#define SSH_STATUS  101
#define SSH_HANDLE  102
#define SSH_DATA    103
#define SSH_NAME    104
#define SSH_ATTRS   105

// The status answered to `id`: -1 with no reply, -2 with a reply that is no status.
static int status_of(uint32_t id) {
    const uint8_t *r;
    size_t n;
    uint8_t type = reply_to(id, &r, &n);
    return type == SSH_STATUS && n >= 4 ? (int)get32(r) : type ? -2 : -1;
}

static bool handle_of(uint32_t id, handle_t *h) {
    const uint8_t *r;
    size_t n;
    memset(h, 0, sizeof(*h));
    if (reply_to(id, &r, &n) != SSH_HANDLE || n < 4 || get32(r) > sizeof(h->h) || get32(r) + 4 > n)
        return false;
    h->n = get32(r);
    memcpy(h->h, r + 4, h->n);
    return true;
}

// The DATA answered to `id` is these bytes.
static bool data_is(uint32_t id, const void *want, size_t len) {
    const uint8_t *r;
    size_t n;
    return reply_to(id, &r, &n) == SSH_DATA && n >= 4 && get32(r) == len && 4 + len <= n &&
           !memcmp(r + 4, want, len);
}

// The ATTRS answered to `id` (SFTP v3: flags, then size, uid and gid, permissions, times as the
// flags say): the size, or -1 with no ATTRS or no size in them; the permissions' low bits in *perm.
static long long attrs_size(uint32_t id, unsigned *perm) {
    const uint8_t *r;
    size_t n;
    *perm = 0;
    if (reply_to(id, &r, &n) != SSH_ATTRS || n < 4)
        return -1;
    uint32_t flags = get32(r);
    if (!(flags & ATTR_SIZE) || n < 12)
        return -1;
    long long size = (long long)((unsigned long long)get32(r + 4) << 32 | get32(r + 8));
    size_t at = 12 + ((flags & 2) ? 8 : 0);
    if ((flags & ATTR_PERM) && at + 4 <= n)
        *perm = get32(r + at) & 07777;
    return size;
}

// The NAME answered to `id`: how many entries (-1 with none), and whether one of them is `name`.
static int names_in(uint32_t id, const char *name, bool *has) {
    const uint8_t *r;
    size_t n;
    *has = false;
    if (reply_to(id, &r, &n) != SSH_NAME || n < 4)
        return -1;
    const uint8_t *end = r + n, *q = r + 4;
    uint32_t count = get32(r);
    for (uint32_t i = 0; i < count; i++) {
        if (end - q < 4 || (size_t)(end - q) < 4 + (size_t)get32(q))
            return -1;
        uint32_t fl = get32(q);
        if (fl == strlen(name) && !memcmp(q + 4, name, fl))
            *has = true;
        q += 4 + fl;
        if (end - q < 4 || (size_t)(end - q) < 4 + (size_t)get32(q))
            return -1;
        q += 4 + get32(q);                          // the long name
        if (end - q < 4)
            return -1;
        uint32_t flags = get32(q);                  // its attributes
        q += 4 + ((flags & 1) ? 8 : 0) + ((flags & 2) ? 8 : 0) + ((flags & 4) ? 4 : 0) +
             ((flags & 8) ? 8 : 0);
        if (q > end)
            return -1;
    }
    return (int)count;
}

// REALPATH's answer to `id` is `path`, alone.
static bool realpath_is(uint32_t id, const char *path) {
    bool has;
    return names_in(id, path, &has) == 1 && has;
}

// --- the card -------------------------------------------------------------------------------

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static fs_stat_t stat_of(const char *path) {
    fs_stat_t st = {0};
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    return st;
}

// A directory's entries, counted by the system.
static int entries_in(const char *dir) {
    static fs_dir_t d;
    static fs_stat_t st;
    int n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, dir), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n += strcmp(st.name, ".") && strcmp(st.name, "..");
    CHECK_EQ(fs_closedir(&d), FS_OK);
    return n;
}

// A file's first bytes are `want`, and its size `size`.
static bool file_is(const char *path, const char *want, size_t size) {
    static fs_file_t f;
    char got[64] = {0};
    size_t n = 0;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) != FS_OK)
        return false;
    bool ok = fs_size(&f) == size && fs_read(&f, got, sizeof(got) - 1, &n) == FS_OK &&
              n >= strlen(want) && !memcmp(got, want, strlen(want));
    CHECK_EQ(fs_close(&f), FS_OK);
    return ok;
}

// `dir`/<n times c>, in one of eight buffers.
static const char *in_dir(const char *dir, char c, size_t n) {
    static char p[8][PATH_ROOM];
    static unsigned next;
    char *out = p[next++ % 8];
    size_t len = strlen(dir);
    CHECK(len + 1 + n < PATH_ROOM);
    memcpy(out, dir, len);
    out[len] = '/';
    memset(out + len + 1, c, n);
    out[len + 1 + n] = '\0';
    return out;
}

// The tree of tests/longtree.h, the session's own ("nobody": no session is named to sftp_fs.c).
// With `over`, an entry at 512 bytes (t->over) and a file of its own at that path's first 511
// (cut): what a path cut at the limit would name.
static longtree_t t;
static char cut[LONGTREE_PATH];

static void long_card(bool over) {
    longtree_long(&t, over);
    own_paths(FS_UID_NOBODY, "/t", "/t/short", t.a, t.b, t.file, t.empty, NULL);
    cut[0] = '\0';
    if (over) {
        strcpy(cut, t.over);
        cut[511] = '\0';
        longtree_file(cut);
        own_paths(FS_UID_NOBODY, cut, NULL);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, cut, 0644), FS_OK);
    }
}

// What the refusals must leave: every entry of the tree with its bytes and mode, nothing more.
static void card_untouched(void) {
    CHECK(file_is(t.file, "0123456789", LONGTREE_FILE));
    CHECK(file_is("/t/short", "0123456789", LONGTREE_FILE));
    CHECK(there(t.empty));
    CHECK_EQ(entries_in("/t"), 2);
    CHECK_EQ(entries_in(t.empty), 0);
    if (cut[0]) {
        CHECK(file_is(cut, "0123456789", LONGTREE_FILE));
        CHECK_EQ(stat_of(cut).mode, 0644);
        CHECK_EQ(entries_in(t.b), 4);               // the file, the directory, the two x's
    } else {
        CHECK_EQ(entries_in(t.b), 2);
    }
    CHECK_EQ(sftp_fs_dirs_open(), 0);
}

// --- tests ----------------------------------------------------------------------------------

TEST(every_request_takes_a_path_of_511_bytes) {
    sh_begin(SH_LOGGED_IN);
    long_card(false);
    const char *up = in_dir(t.b, 'u', 106), *made = in_dir(t.b, 'd', 106);
    const char *moved = in_dir(t.b, 'm', 106);
    CHECK_EQ(strlen(up), 511);
    handle_t h, d;
    unsigned perm;
    bool has;
    char piece[1000];
    memset(piece, 'P', sizeof(piece));

    connect_sftp();
    by_path(FXP_STAT, 1, t.file);
    by_path(FXP_LSTAT, 2, t.empty);
    open_path(3, t.file, PF_READ);
    go(3);
    CHECK_EQ(sh_reached(), SH_SFTP);
    CHECK_EQ(attrs_size(1, &perm), LONGTREE_FILE);
    CHECK_EQ(perm, 0644);
    CHECK(attrs_size(2, &perm) >= 0);
    CHECK_EQ(perm, 0755);
    CHECK(handle_of(3, &h));

    read_at(4, &h, 0, 100);                         // a download
    by_handle(FXP_FSTAT, 5, &h);
    by_handle(FXP_CLOSE, 6, &h);
    open_path(7, up, PF_WRITE | PF_CREAT | PF_TRUNC);
    go(7);
    CHECK(data_is(4, "0123456789", LONGTREE_FILE));
    CHECK_EQ(attrs_size(5, &perm), LONGTREE_FILE);
    CHECK_EQ(status_of(6), FX_OK);
    CHECK(handle_of(7, &h));

    write_at(8, &h, 0, "an upload at 511", 16);     // an upload, in three pieces
    write_at(9, &h, 16, piece, sizeof(piece));
    write_at(10, &h, 1016, piece, sizeof(piece));
    fchmod_handle(11, &h, 0600);
    by_handle(FXP_FSTAT, 12, &h);
    by_handle(FXP_CLOSE, 13, &h);
    open_path(14, up, PF_READ);
    go(14);
    CHECK_EQ(status_of(8), FX_OK);
    CHECK_EQ(status_of(9), FX_OK);
    CHECK_EQ(status_of(10), FX_OK);
    CHECK_EQ(status_of(11), FX_OK);
    CHECK_EQ(attrs_size(12, &perm), 2016);
    CHECK_EQ(perm, 0600);
    CHECK_EQ(status_of(13), FX_OK);
    CHECK(handle_of(14, &h));
    CHECK(file_is(up, "an upload at 511PPPP", 2016));
    CHECK_EQ(stat_of(up).mode, 0600);
    CHECK_EQ(entries_in(t.b), 3);                   // one file more, under its whole name

    read_at(15, &h, 0, 16);                         // its bytes read back
    read_at(16, &h, 1016, 1000);
    by_handle(FXP_CLOSE, 17, &h);
    chmod_path(18, up, 0644);
    mkdir_path(19, made);
    by_path(FXP_OPENDIR, 20, t.b);
    go(20);
    CHECK(data_is(15, "an upload at 511", 16));
    CHECK(data_is(16, piece, sizeof(piece)));
    CHECK_EQ(status_of(17), FX_OK);
    CHECK_EQ(status_of(18), FX_OK);
    CHECK_EQ(stat_of(up).mode, 0644);
    CHECK_EQ(status_of(19), FX_OK);
    CHECK(stat_of(made).kind == FS_KIND_DIR);
    CHECK_EQ(stat_of(made).mode, 0750);
    CHECK(handle_of(20, &d));

    by_handle(FXP_READDIR, 21, &d);                 // the listing of a directory at 404 bytes
    by_handle(FXP_READDIR, 22, &d);
    by_handle(FXP_CLOSE, 23, &d);
    by_path(FXP_OPENDIR, 24, made);                 // and of one at 511
    go(24);
    CHECK_EQ(names_in(21, strrchr(up, '/') + 1, &has), 4);
    CHECK(has);
    CHECK_EQ(names_in(21, strrchr(t.file, '/') + 1, &has), 4);
    CHECK(has);
    CHECK_EQ(status_of(22), FX_EOF);
    CHECK_EQ(status_of(23), FX_OK);
    CHECK(handle_of(24, &d));

    char relative[LONGTREE_PATH];                   // `moved` spelled from the start directory, "/"
    snprintf(relative, sizeof(relative), "%s", moved + 1);
    by_handle(FXP_READDIR, 25, &d);
    by_handle(FXP_CLOSE, 26, &d);
    rename_path(27, up, moved);                     // both names at 511
    by_path(FXP_STAT, 28, moved);
    by_path(FXP_STAT, 29, up);
    rename_path(30, moved, t.file);                 // onto a file that is there: refused
    rename_path(31, moved, relative);               // onto itself, spelled another way: refused
    rename_path(32, moved, "/t/down");              // the first name long
    rename_path(33, "/t/down", moved);              // the second
    by_path(FXP_REALPATH, 34, t.file);
    by_path(FXP_REALPATH, 35, relative);
    by_path(FXP_RMDIR, 36, made);
    by_path(FXP_REMOVE, 37, moved);
    by_path(FXP_REMOVE, 38, t.file);
    by_path(FXP_STAT, 39, "/t/short");
    go(39);
    CHECK_EQ(status_of(25), FX_EOF);                // empty
    CHECK_EQ(status_of(26), FX_OK);
    CHECK_EQ(status_of(27), FX_OK);
    CHECK_EQ(attrs_size(28, &perm), 2016);
    CHECK(status_of(29) > FX_OK);                   // gone from its old name
    CHECK_EQ(status_of(30), FX_FAILURE);
    CHECK_EQ(status_of(31), FX_FAILURE);            // as OpenSSH's server
    CHECK_EQ(status_of(32), FX_OK);
    CHECK_EQ(status_of(33), FX_OK);
    CHECK(realpath_is(34, t.file));
    CHECK(realpath_is(35, moved));
    CHECK_EQ(status_of(36), FX_OK);
    CHECK_EQ(status_of(37), FX_OK);
    CHECK_EQ(status_of(38), FX_OK);
    CHECK_EQ(attrs_size(39, &perm), LONGTREE_FILE);
    CHECK(!there(up) && !there(moved) && !there(made) && !there(t.file) && !there("/t/down"));
    CHECK_EQ(entries_in(t.b), 1);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    sh_end();
}

// /t/./././short, `len` bytes of it (a second '/' before "short" makes an odd length).
static void dotted(char *out, size_t len) {
    strcpy(out, "/t");
    while (strlen(out) + 2 + 6 + (len & 1) <= len)
        strcat(out, "/.");
    strcat(out, len & 1 ? "//short" : "/short");
    CHECK_EQ(strlen(out), len);
}

// Every request that names a path, with `path`, which is too long: `first` is the first id, the
// ids used go up to first + N_REFUSED - 1. /t/short is the short name of the renames.
#define N_REFUSED 13

static void all_refused(uint32_t first, const char *path) {
    by_path(FXP_STAT, first, path);
    by_path(FXP_LSTAT, first + 1, path);
    open_path(first + 2, path, PF_READ);
    open_path(first + 3, path, PF_WRITE | PF_CREAT | PF_TRUNC);
    by_path(FXP_OPENDIR, first + 4, path);
    chmod_path(first + 5, path, 0600);
    mkdir_path(first + 6, path);
    by_path(FXP_RMDIR, first + 7, path);
    by_path(FXP_REMOVE, first + 8, path);
    rename_path(first + 9, path, "/t/moved");
    rename_path(first + 10, "/t/short", path);
    rename_path(first + 11, path, path);
    by_path(FXP_REALPATH, first + 12, path);
}

static void check_refused(uint32_t first) {
    for (uint32_t i = 0; i < N_REFUSED; i++)
        if (status_of(first + i) != FX_FAILURE) {
            fprintf(stderr, "request %u of the %u from id %u: status %d\n", i, N_REFUSED, first,
                    status_of(first + i));
            CHECK(!"a path too long is answered FAILURE");
        }
}

TEST(a_path_of_512_bytes_or_more_is_refused_with_a_status) {
    sh_begin(SH_LOGGED_IN);
    long_card(true);
    unsigned perm;
    connect_sftp();
    // 512 bytes: an entry that is on the card, and a name that isn't. Then 513, and well beyond.
    all_refused(100, t.over);
    go(100 + N_REFUSED - 1);
    CHECK_EQ(sh_reached(), SH_SFTP);
    check_refused(100);
    static const size_t more[] = {107, 108, 255, 1095, 2595};
    for (size_t i = 0; i < sizeof(more) / sizeof(more[0]); i++) {
        uint32_t first = 200 + 100 * (uint32_t)i;
        all_refused(first, in_dir(t.b, 'n', more[i]));
        go(first + N_REFUSED - 1);
        check_refused(first);
    }
    // Too long as it is sent, though its "." names add nothing: refused as it stands.
    char dots[600];
    dotted(dots, 512);
    all_refused(800, dots);
    // The session is still served, and a path of 511 bytes as sent is one it takes.
    dotted(dots, 511);
    by_path(FXP_STAT, 900, dots);
    by_path(FXP_STAT, 901, cut);
    by_path(FXP_REALPATH, 902, dots);
    go(902);
    check_refused(800);
    CHECK_EQ(attrs_size(900, &perm), LONGTREE_FILE);
    CHECK_EQ(attrs_size(901, &perm), LONGTREE_FILE);
    CHECK(realpath_is(902, "/t/short"));
    CHECK(!there("/t/moved"));
    CHECK(!there(in_dir(t.b, 'n', 106)));           // nothing under a name cut at 511 bytes
    card_untouched();
    sh_end();
}

// The start directory of the sessions below: set before each step, as src/ssh/sshd.c sets a
// user's home before a session's first request.
static const char *start_dir;
static int start_set;

static void step_cb(void *ctx, ssh_session_t *ss) {
    (void)ctx;
    if (ss && ss->ssh && start_dir)
        start_set = wolfSSH_SFTP_SetDefaultPath(ss->ssh, start_dir);
}

static void begin_in(const char *dir, bool over) {
    sh_begin(SH_LOGGED_IN);
    start_dir = dir;
    start_set = -1;
    sh_server()->sftp_step_cb = step_cb;
    long_card(over);
    connect_sftp();
}

static void end_in(void) {
    sh_server()->sftp_step_cb = NULL;
    start_dir = NULL;
    sh_end();
}

TEST(a_relative_name_is_joined_to_a_long_start_directory) {
    char f[108], x[108], n[108], e[108], back[400], deeper[400], inside[400];
    memset(f, 'f', 106), f[106] = '\0';             // t.file's name
    memset(e, 'e', 106), e[106] = '\0';             // t.empty's
    memset(x, 'x', 107), x[107] = '\0';             // t.over's: 512 bytes once joined
    memset(n, 'n', 107), n[107] = '\0';             // as long, and not there
    snprintf(back, sizeof(back), "%s/../%s", e, f); // 511 bytes on the way, 511 at the end
    snprintf(deeper, sizeof(deeper), "%s/%s/../../%s", e, f, f);   // more on the way: refused
    snprintf(inside, sizeof(inside), "%s/y", e);    // 513
    unsigned perm;
    handle_t h;
    longtree_paths(&t, 200, true);                  // t.b, as long_card() leaves it
    begin_in(t.b, true);
    by_path(FXP_REALPATH, 1, ".");
    by_path(FXP_REALPATH, 2, f);
    by_path(FXP_REALPATH, 3, back);
    by_path(FXP_STAT, 4, f);
    open_path(5, f, PF_READ);
    by_path(FXP_OPENDIR, 6, e);
    go(6);
    CHECK_EQ(sh_reached(), SH_SFTP);
    CHECK_EQ(start_set, WS_SUCCESS);
    CHECK(realpath_is(1, t.b));
    CHECK(realpath_is(2, t.file));
    CHECK(realpath_is(3, t.file));
    CHECK_EQ(attrs_size(4, &perm), LONGTREE_FILE);
    CHECK(handle_of(5, &h));
    by_handle(FXP_CLOSE, 7, &h);
    CHECK(handle_of(6, &h));
    by_handle(FXP_CLOSE, 8, &h);
    // One byte more once joined: the entry at 512 bytes, a name that isn't there, a name below
    // the directory at 511, and a path that is 511 bytes only after its ".." are taken.
    all_refused(100, x);
    all_refused(200, n);
    all_refused(300, inside);
    all_refused(400, deeper);
    by_path(FXP_STAT, 500, f);
    go(500);
    CHECK_EQ(status_of(7), FX_OK);
    CHECK_EQ(status_of(8), FX_OK);
    check_refused(100);
    check_refused(200);
    check_refused(300);
    check_refused(400);
    CHECK_EQ(attrs_size(500, &perm), LONGTREE_FILE);
    CHECK(!there("/t/moved"));
    CHECK(!there(in_dir(t.b, 'n', 106)));
    card_untouched();
    end_in();
}

// The start directory at 511 bytes itself: it is listed and named, and no name below it is taken.
TEST(a_start_directory_of_511_bytes) {
    unsigned perm;
    handle_t h;
    longtree_paths(&t, 200, false);                 // t.empty, as long_card() leaves it
    begin_in(t.empty, false);
    by_path(FXP_REALPATH, 1, ".");
    by_path(FXP_REALPATH, 2, "");
    by_path(FXP_STAT, 3, ".");
    by_path(FXP_OPENDIR, 4, ".");
    go(4);
    CHECK_EQ(start_set, WS_SUCCESS);
    CHECK(realpath_is(1, t.empty));
    CHECK(realpath_is(2, t.empty));
    CHECK(attrs_size(3, &perm) >= 0);
    CHECK_EQ(perm, 0755);
    CHECK(handle_of(4, &h));
    by_handle(FXP_READDIR, 5, &h);
    by_handle(FXP_CLOSE, 6, &h);
    all_refused(100, "y");
    by_path(FXP_REALPATH, 200, "..");
    go(200);
    CHECK_EQ(status_of(5), FX_EOF);
    CHECK_EQ(status_of(6), FX_OK);
    check_refused(100);
    CHECK(realpath_is(200, t.b));
    CHECK(!there("/t/moved"));
    card_untouched();
    end_in();
    // One of 512 bytes is not taken for a start directory: the session keeps the one it had.
    static char longer[LONGTREE_PATH];
    longtree_paths(&t, 200, true);
    strcpy(longer, t.over);
    begin_in(longer, true);
    by_path(FXP_REALPATH, 1, ".");
    go(1);
    CHECK(start_set != WS_SUCCESS);
    CHECK(realpath_is(1, "/"));
    card_untouched();
    end_in();
}

// A directory at 511 bytes holding a name of 255 (longtree_worst()): the listing gives the name
// with its attributes, read from the directory, and no request can name the file.
TEST(a_listing_at_511_bytes_gives_names_no_path_reaches) {
    sh_begin(SH_LOGGED_IN);
    longtree_worst(&t);
    own_paths(FS_UID_NOBODY, "/t", t.a, t.b, t.file, t.empty, NULL);
    cut[0] = '\0';
    handle_t h;
    bool has;
    connect_sftp();
    by_path(FXP_OPENDIR, 1, t.empty);
    go(1);
    CHECK(handle_of(1, &h));
    by_handle(FXP_READDIR, 2, &h);
    by_handle(FXP_READDIR, 3, &h);
    by_handle(FXP_CLOSE, 4, &h);
    all_refused(100, t.over);                       // 767 bytes
    go(100 + N_REFUSED - 1);
    CHECK_EQ(names_in(2, t.over_name, &has), 1);
    CHECK(has);
    const uint8_t *r;
    size_t n;
    if (has && reply_to(2, &r, &n) == SSH_NAME) {   // name, long name, then ATTRS: flags, size
        const uint8_t *attrs = r + 4 + 4 + 255;
        attrs += 4 + get32(attrs);
        CHECK(get32(attrs) & ATTR_SIZE);
        CHECK_EQ(get32(attrs + 8), LONGTREE_FILE);
    }
    CHECK_EQ(status_of(3), FX_EOF);
    CHECK_EQ(status_of(4), FX_OK);
    check_refused(100);
    CHECK_EQ(entries_in(t.empty), 1);
    CHECK_EQ(entries_in(t.b), 2);
    CHECK(!there("/t/moved"));
    CHECK_EQ(entries_in("/t"), 1);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    sh_end();
}

TEST_MAIN(
    RUN(every_request_takes_a_path_of_511_bytes);
    RUN(a_path_of_512_bytes_or_more_is_refused_with_a_status);
    RUN(a_relative_name_is_joined_to_a_long_start_directory);
    RUN(a_start_directory_of_511_bytes);
    RUN(a_listing_at_511_bytes_gives_names_no_path_reaches);
)
