// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// READDIR through wolfSSH's SFTP server (the patched wolfsftp.c, cmake/wolfssh_patch.cmake), with
// pico-sshd's server.c over the fake lwIP and the card in memory (tests/fuzz/sshd_harness.h), the
// server starting logged in with the client's messages in the clear, as
// tests/test_sftp_setstat_wolfssh.c.
//
// - One reply holds at most WOLFSSH_MAX_SFTP_READDIR entries (32 in the firmware,
//   config/user_settings.h; 5 in this test's build, so the card in memory, 64 entries in all
//   (src/fs/fs_mem.h), holds a directory larger than it), and the handle keeps its place: the
//   next READDIR carries on, then EOF.
// - What a listing, a STAT and an FSTAT say about each entry, byte for byte as the FatFs port
//   said it (wolfsftp.c's, before #1196 moved it onto the file layer): the long name, the size,
//   the permissions, the times. Changed since: a size of 4 GB or more is whole; a date of 0 with a time that isn't 0
//   lists as a date of 0 with a time of 0 does (the user's decision of 2026-12-12, ext4.md §8,
//   SFTP), and each entry gives its own mode, uid and gid (docs/design/permissions.md §10): the
//   card's files here are root's, 0644.
// - An entry isn't looked up by its path, yet a right taken away from the directory hides the
//   attributes in a listing already open, from the next reply on.
// - Listings left half way, two at once, and names removed meanwhile.
// - A failed allocation while a READDIR is answered, any one of them, never answers EOF for a
//   directory that has entries, and keeps nothing: ASan and LeakSanitizer see what is left.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fuzz/fake_lwip.h"
#include "fuzz/memcard.h"
#include "fuzz/sshd_harness.h"
#include "ssh/sftp_fs.h"

#include <pico-sshd.h>
#include "test.h"

#if WOLFSSH_MAX_SFTP_READDIR != 5
#error "this test is built with WOLFSSH_MAX_SFTP_READDIR=5 (tests/CMakeLists.txt)"
#endif

// --- the client's messages (as tests/test_sftp_setstat_wolfssh.c) ---------------------------

static uint8_t msgs[8192];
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

static void msg(const uint8_t *body, size_t n) {
    msgs[nmsgs++] = (uint8_t)(n >> 8);
    msgs[nmsgs++] = (uint8_t)n;
    memcpy(msgs + nmsgs, body, n);
    nmsgs += n;
}

static void sftp(uint8_t type, uint32_t id, const uint8_t *body, size_t n) {
    uint8_t pkt[512], m[600], *p = pkt + 4;
    *p++ = type;
    if (type != 1)
        p = put32(p, id);
    memcpy(p, body, n);
    p += n;
    put32(pkt, (uint32_t)(p - pkt - 4));
    uint8_t *q = m;
    *q++ = 94;                                      // CHANNEL_DATA
    q = put32(q, 0);
    q = putstr(q, pkt, (size_t)(p - pkt));
    msg(m, (size_t)(q - m));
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

static void opendir(uint32_t id, const char *path) {
    uint8_t b[64];
    uint8_t *p = putstr(b, path, strlen(path));
    sftp(11, id, b, (size_t)(p - b));
}

// A request whose body is the session's nth directory handle (0: the first).
static void on_dir(uint8_t type, uint32_t id, uint8_t nth) {
    uint8_t b[32];
    const uint8_t handle[8] = {0, 0, 0, nth, 0, 0, 0, 0};
    uint8_t *p = putstr(b, handle, sizeof(handle));
    sftp(type, id, b, (size_t)(p - b));
}

static void readdir(uint32_t id) {
    on_dir(12, id, 0);
}

static void remove_path(uint32_t id, const char *path) {
    uint8_t b[64];
    uint8_t *p = putstr(b, path, strlen(path));
    sftp(13, id, b, (size_t)(p - b));               // REMOVE
}

static void stat_path(uint32_t id, const char *path) {
    uint8_t b[300];
    uint8_t *p = putstr(b, path, strlen(path));
    sftp(17, id, b, (size_t)(p - b));               // STAT
}

static void chmod_path(uint32_t id, const char *path, uint32_t mode) {
    uint8_t b[300];
    uint8_t *p = putstr(b, path, strlen(path));
    p = put32(p, 4);                                // PERMISSIONS
    p = put32(p, mode);
    sftp(9, id, b, (size_t)(p - b));                // SETSTAT
}

static void rename_path(uint32_t id, const char *from, const char *to) {
    uint8_t b[300];
    uint8_t *p = putstr(b, from, strlen(from));
    p = putstr(p, to, strlen(to));
    sftp(18, id, b, (size_t)(p - b));               // RENAME
}

static void open_read(uint32_t id, const char *path) {
    uint8_t b[300];
    uint8_t *p = putstr(b, path, strlen(path));
    p = put32(p, 1);                                // READ
    p = put32(p, 0);                                // no attributes
    sftp(3, id, b, (size_t)(p - b));                // OPEN
}

static void fstat_second(uint32_t id) {
    uint8_t b[32];
    const uint8_t handle1[8] = {0, 0, 0, 1, 0, 0, 0, 0};   // the session's second handle
    uint8_t *p = putstr(b, handle1, sizeof(handle1));
    sftp(8, id, b, (size_t)(p - b));                // FSTAT
}

// --- the server's side ----------------------------------------------------------------------

static void event(const uint8_t *e, size_t n) {
    sh_event(&e, &n);
}

static void send_all(void) {
    static uint8_t e[4 + sizeof(msgs)];
    static const uint8_t connect[] = {0x00, 0}, passes[] = {0x70, 15}, ack[] = {0x40, 0xff, 0xff};
    event(connect, sizeof(connect));
    e[0] = 0x10;
    e[1] = (uint8_t)(nmsgs >> 8);
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    event(e, 4 + nmsgs);
    for (int i = 0; i < 8; i++) {
        event(passes, sizeof(passes));
        event(ack, sizeof(ack));
    }
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint8_t stream[65536];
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

// The reply of type `type` to request `id`: its body after the id, or NULL.
static const uint8_t *reply(uint8_t type, uint32_t id) {
    for (size_t off = 0; off + 9 <= nstream;) {
        uint32_t n = get32(stream + off);
        if (n >= 5 && off + 4 + n <= nstream && stream[off + 4] == type &&
            get32(stream + off + 5) == id)
            return stream + off + 9;
        off += 4 + n;
    }
    return NULL;
}

#define FX_OK       0
#define FX_EOF      1
#define FX_NOFILE   2
#define FX_DENIED   3
#define FX_FAILURE  4
#define SSH_STATUS  101
#define SSH_NAME    104
#define SSH_ATTRS   105

static int status_of(uint32_t id) {
    const uint8_t *r = reply(SSH_STATUS, id);
    return r ? (int)get32(r) : -1;
}

// The entries in the NAME reply to `id`, or -1 if there is none.
static int names_in(uint32_t id) {
    const uint8_t *r = reply(SSH_NAME, id);
    return r ? (int)get32(r) : -1;
}

// Attributes at p (SFTP v3's ATTRS) as text into out, at most cap; the bytes they took, or 0.
static size_t attrs_text(const uint8_t *p, const uint8_t *end, char *out, size_t cap) {
    const uint8_t *q = p;
    if (end - q < 4)
        return 0;
    uint32_t flags = get32(q);
    q += 4;
    int n = snprintf(out, cap, "flags=%u", flags);
    if (flags & 1) {                                // SIZE
        if (end - q < 8)
            return 0;
        n += snprintf(out + n, cap - (size_t)n, " size=%llu",
                      (unsigned long long)get32(q) << 32 | get32(q + 4));
        q += 8;
    }
    if (flags & 2) {                                // UIDGID
        if (end - q < 8)
            return 0;
        n += snprintf(out + n, cap - (size_t)n, " uid=%u gid=%u", get32(q), get32(q + 4));
        q += 8;
    }
    if (flags & 4) {                                // PERMISSIONS
        if (end - q < 4)
            return 0;
        n += snprintf(out + n, cap - (size_t)n, " perm=0%o", get32(q));
        q += 4;
    }
    if (flags & 8) {                                // ACMODTIME
        if (end - q < 8)
            return 0;
        n += snprintf(out + n, cap - (size_t)n, " atime=%u mtime=%u", get32(q), get32(q + 4));
        q += 8;
    }
    return (size_t)(q - p);
}

// The NAME reply to `id` as text, one line per entry: "name|long name|attributes".
static void name_text(uint32_t id, char *out, size_t cap) {
    out[0] = 0;
    const uint8_t *r = reply(SSH_NAME, id);
    if (!r)
        return;
    const uint8_t *end = stream + nstream;
    uint32_t count = get32(r);
    const uint8_t *q = r + 4;
    size_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t fl = get32(q);
        const char *name = (const char *)q + 4;
        q += 4 + fl;
        uint32_t ll = get32(q);
        const char *lname = (const char *)q + 4;
        q += 4 + ll;
        n += (size_t)snprintf(out + n, cap - n, "%.*s|%.*s|", (int)fl, name, (int)ll, lname);
        size_t used = attrs_text(q, end, out + n, cap - n);
        n = strlen(out);
        n += (size_t)snprintf(out + n, cap - n, "\n");
        if (!used)
            return;
        q += used;
    }
}

// `in`'s lines sorted, into `out`: a listing over ext4 comes in the directory's own order, hash
// order (the user's choice for phase 3, 2026-12-15), so the twin compares its lines as a set.
static int line_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void lines_sorted(const char *in, char *out, size_t cap) {
    static char copy[4096];
    static char *lines[64];
    snprintf(copy, sizeof copy, "%s", in);
    size_t n = 0;
    for (char *p = copy; *p && n < 64;) {
        lines[n++] = p;
        char *nl = strchr(p, '\n');
        if (!nl)
            break;
        *nl = 0;
        p = nl + 1;
    }
    qsort(lines, n, sizeof *lines, line_cmp);
    size_t used = 0;
    out[0] = 0;
    for (size_t i = 0; i < n && used < cap; i++)
        used += (size_t)snprintf(out + used, cap - used, "%s\n", lines[i]);
}

// The ATTRS reply to `id` as text, or "" if there is none.
static void attrs_reply(uint32_t id, char *out, size_t cap) {
    out[0] = 0;
    const uint8_t *r = reply(SSH_ATTRS, id);
    if (r)
        attrs_text(r, stream + nstream, out, cap);
}

// /d with `n` empty files in it, on the card sh_begin() made.
static void big_dir(int n) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    for (int i = 0; i < n; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/d/f%02d.txt", i);
        CHECK_EQ(fs_mem_put(path, "", 0), FS_OK);
    }
}

// --- allocations ----------------------------------------------------------------------------

// From the server's first readdir on the card (memcard_readdirs) on, the fail_at-th of wolfSSH's
// allocations fails.
static unsigned fail_at, allocs, readdirs_before;
static bool failed;

static void *fail_malloc(size_t n) {
    if (fail_at && memcard_readdirs > readdirs_before && ++allocs == fail_at) {
        failed = true;
        return NULL;
    }
    return malloc(n);
}

static void fail_free(void *p) {
    free(p);
}

static void *fail_realloc(void *p, size_t n) {
    if (fail_at && memcard_readdirs > readdirs_before && ++allocs == fail_at) {
        failed = true;
        return NULL;
    }
    return realloc(p, n);
}

// --- the tests ------------------------------------------------------------------------------

#define FILES 12

TEST(a_large_directory_takes_several_replies) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/d");
    for (uint32_t id = 2; id <= 6; id++)
        readdir(id);
    sh_begin(SH_LOGGED_IN);
    big_dir(FILES);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    collect();
    CHECK_EQ(names_in(2), WOLFSSH_MAX_SFTP_READDIR);
    CHECK_EQ(names_in(3), WOLFSSH_MAX_SFTP_READDIR);
    CHECK_EQ(names_in(4), FILES - 2 * WOLFSSH_MAX_SFTP_READDIR);
    CHECK_EQ(status_of(5), FX_EOF);
    CHECK_EQ(status_of(6), FX_EOF);
    sh_end();
}

// The text is exactly the expected, else both are printed.
#define CHECK_STR_EQ(actual, expected) do {                                                 \
        const char *a_ = (actual), *e_ = (expected);                                        \
        CHECK(!strcmp(a_, e_));                                                             \
        if (strcmp(a_, e_))                                                                 \
            fprintf(stderr, "  got:\n%s\n  expected:\n%s\n", a_, e_);                       \
    } while (0)

TEST(entries_say_what_the_fatfs_port_said) {
    // The board keeps UTC (src/time/utc_libc.c): the host's mktime() and localtime_r() too.
    setenv("TZ", "UTC", 1);
    tzset();
    nmsgs = 0;
    sftp_session();
    opendir(1, "/t");
    readdir(2);
    readdir(3);
    stat_path(4, "/t/noarc.txt");
    stat_path(5, "/");
    stat_path(6, "/t/sub");
    stat_path(7, "/t/missing");
    open_read(8, "/t/ro.txt");
    fstat_second(9);
    stat_path(10, "/t/zero.txt");
    stat_path(11, "/t/notime.txt");
    stat_path(12, "/u");
    stat_path(13, "/v/a:b");
    sh_begin(SH_LOGGED_IN);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/t"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/t/sub"), FS_OK);
    // noarc.txt and ro.txt were made without FAT's archive bit, and read-only and system, for
    // the port. The layer has no FAT attributes, so the two are files as the others, which their
    // lines below still check.
    static const char *const files[] = {"/t/arc.txt", "/t/noarc.txt", "/t/ro.txt",
                                        "/t/zero.txt", "/t/notime.txt", "/u"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        CHECK_EQ(fs_mem_put(files[i], "hello\n", 6 - i), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/v"), FS_OK);
    CHECK_EQ(fs_mem_put("/v/a:b", "hello\n", 6), FS_OK);
    // Both dated 0. Over FatFs notime.txt was a date of 0 with a time (12:00), which the port
    // listed differently; the layer's stat gave it no time, as it now has.
    memcard_set_mtime("/t/zero.txt", 0);
    memcard_set_mtime("/t/notime.txt", 0);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    collect();
    char text[4096];
    // The FatFs port's listing, but for the two cases the user's decision changed (each line
    // says what the port said): the files without the archive bit (noarc.txt, ro.txt) and the
    // date of 0 with a time (notime.txt).
    // A directory's size is the space it takes (docs/design/ext4.md §4.1, fs_stat_t): its
    // blocks (the FatFs port said 0).
    fs_stat_t sub;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/t/sub", &sub), FS_OK);
    CHECK(sub.size > 0);
    // A date of 0 is 1970-01-01, sent as it is (decision of 2026-12-14; the port sent 1979-11-30,
    // what its mktime() made of FAT's date 0).
#define ZERO_DATE "0"
#define ZERO_DATE_LS "Jan  1 00:00"
    char sub_line[256], sub_attrs[96], listing[1024];
    snprintf(sub_attrs, sizeof(sub_attrs),
             "flags=15 size=%llu uid=0 gid=0 perm=040755 atime=1795867200 mtime=1795867200",
             (unsigned long long)sub.size);
    snprintf(sub_line, sizeof(sub_line),
             "sub|drwxr-xr-x   ?          0          0 %8llu Nov 28 12:00 sub|%s\n",
             (unsigned long long)sub.size, sub_attrs);
    snprintf(listing, sizeof(listing), "%s%s",
        "zero.txt|-rw-r--r--   ?          0          0        3 " ZERO_DATE_LS " zero.txt|"
        "flags=15 size=3 uid=0 gid=0 perm=0100644 atime=" ZERO_DATE " mtime=" ZERO_DATE "\n"
        // the port: -r--r--r--, perm=0100444
        "ro.txt|-rw-r--r--   ?          0          0        4 Nov 28 12:00 ro.txt|"
        "flags=15 size=4 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200\n"
        // the port: ----------, perm=0100000
        "noarc.txt|-rw-r--r--   ?          0          0        5 Nov 28 12:00 noarc.txt|"
        "flags=15 size=5 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200\n"
        "arc.txt|-rw-r--r--   ?          0          0        6 Nov 28 12:00 arc.txt|"
        "flags=15 size=6 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200\n",
        sub_line);
    static const char notime[] =
        "notime.txt|-rw-r--r--   ?          0          0        2 " ZERO_DATE_LS " notime.txt|"
        "flags=15 size=2 uid=0 gid=0 perm=0100644 atime=" ZERO_DATE " mtime=" ZERO_DATE "\n";
    // Both replies' entries as one set: in hash order, which name the second reply holds
    // depends on the order.
    static char both[4096], want[4096], got_sorted[4096], want_sorted[4096];
    name_text(2, both, sizeof(both));
    name_text(3, text, sizeof(text));
    CHECK(strchr(text, '\n') == strrchr(text, '\n') && text[0]);     // one entry, as over FAT
    size_t at = strlen(both);
    snprintf(both + at, sizeof(both) - at, "%s", text);
    snprintf(want, sizeof(want), "%s%s", listing, notime);
    lines_sorted(both, got_sorted, sizeof got_sorted);
    lines_sorted(want, want_sorted, sizeof want_sorted);
    CHECK_STR_EQ(got_sorted, want_sorted);
#ifndef SOS_EXT4_TWIN_TEST
    // On the card in memory the order is the one the entries were made in (none was removed):
    // the first reply holds all but the last, the second that one.
    name_text(2, text, sizeof(text));
    CHECK_STR_EQ(text, listing);
    name_text(3, text, sizeof(text));
    CHECK_STR_EQ(text, notime);
#endif
    attrs_reply(4, text, sizeof(text));     // the port: perm=0100000
    CHECK_STR_EQ(text, "flags=15 size=5 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200");
    attrs_reply(5, text, sizeof(text));     // "/": a directory, no stat
    CHECK_STR_EQ(text, "flags=4 perm=040000");
    attrs_reply(6, text, sizeof(text));
    CHECK_STR_EQ(text, sub_attrs);
    attrs_reply(7, text, sizeof(text));     // missing: FAILURE
    CHECK_STR_EQ(text, "");
    CHECK_EQ(status_of(7), FX_FAILURE);
    CHECK(reply(102, 8) != NULL);           // OPEN: a HANDLE
    attrs_reply(9, text, sizeof(text));     // FSTAT; the port: perm=0100444
    CHECK_STR_EQ(text, "flags=15 size=4 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200");
    attrs_reply(10, text, sizeof(text));    // a date of 0: 1970-01-01
    CHECK_STR_EQ(text, "flags=15 size=3 uid=0 gid=0 perm=0100644 atime=" ZERO_DATE " mtime=" ZERO_DATE);
    attrs_reply(11, text, sizeof(text));    // the port: atime=mtime=312811200
    CHECK_STR_EQ(text, "flags=15 size=2 uid=0 gid=0 perm=0100644 atime=" ZERO_DATE " mtime=" ZERO_DATE);
    attrs_reply(12, text, sizeof(text));    // the port took it for "/", so a directory
    CHECK_STR_EQ(text, "flags=15 size=1 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200");
    attrs_reply(13, text, sizeof(text));    // the port took "a:b" for a drive, so a directory
    CHECK_STR_EQ(text, "flags=15 size=6 uid=0 gid=0 perm=0100644 atime=1795867200 mtime=1795867200");
    sh_end();
}

// A relative path starts in the default one (the user's home), whatever its bytes: wolfSSH's own
// settings took "a:x" for a Windows path from "/", and split at '\\' (config/user_settings.h).
TEST(a_relative_name_starts_in_the_home) {
    static const struct { const char *in, *want; } rows[] = {
        {"a:x", "/home/alice/a:x"}, {"1:", "/home/alice/1:"}, {"ab:x", "/home/alice/ab:x"},
        {"a\\b", "/home/alice/a\\b"}, {"\\b", "/home/alice/\\b"}, {"../a:x", "/home/a:x"},
        {"/a:x", "/a:x"}, {"/c/..\\d", "/c/..\\d"}, {".", "/home/alice"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        char in[64], out[128];
        snprintf(in, sizeof(in), "%s", rows[i].in);
        CHECK(wolfSSH_RealPath("/home/alice", in, out, sizeof(out)) >= 0);
        CHECK_STR_EQ(out, rows[i].want);
    }
}

TEST(a_failed_allocation_in_readdir_keeps_nothing) {
    CHECK_EQ(wolfSSL_SetAllocators(fail_malloc, fail_free, fail_realloc), 0);
    unsigned n;
    int failures = 0;
    for (n = 1; n < 200; n++) {
        nmsgs = 0;
        sftp_session();
        opendir(1, "/d");
        readdir(2);
        readdir(3);
        sh_begin(SH_LOGGED_IN);
        big_dir(FILES);
        fail_at = n;
        allocs = 0;
        failed = false;
        readdirs_before = memcard_readdirs;
        send_all();
        collect();
        fail_at = 0;
        // Never EOF for a directory with entries in it: entries, a failure, or (a failure while
        // the reply is sent) no reply at all.
        CHECK(status_of(2) != FX_EOF);
        sh_end();
        if (!failed)
            break;
        failures++;
    }
    CHECK_EQ(wolfSSL_SetAllocators(malloc, free, realloc), 0);
    CHECK(n < 200);
    CHECK(failures > WOLFSSH_MAX_SFTP_READDIR);     // every entry's, and the reply's
}

// The session being served (docs/design/users.md §7): pico-sshd names it around each SFTP step
// (sftp_step_cb), through the real server. With a login that is valid the requests are served as
// its user; once it is not (here: from the moment a directory is open, as a key removed between
// two steps), nothing more is, the directory already open included.
static unsigned step_calls, step_ends;
static bool invalid_once_open;

static void step_cb(void *ctx, ssh_session_t *ss) {
    (void)ctx;
    if (!ss) {
        step_ends++;
        sftp_fs_serving_end();
        return;
    }
    step_calls++;
    sftp_fs_serving(1000, !invalid_once_open || sftp_fs_dirs_open() == 0);
}

static void served_session(bool goes_invalid) {
    nmsgs = 0;
    step_calls = step_ends = 0;
    invalid_once_open = goes_invalid;
    sftp_session();
    opendir(1, "/d");
    readdir(2);
    stat_path(3, "/d/f00.txt");
    open_read(4, "/d/f00.txt");
    sh_begin(SH_LOGGED_IN);
    sh_server()->sftp_step_cb = step_cb;
    big_dir(3);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    collect();
}

TEST(a_session_is_named_around_every_step_and_served_as_its_user) {
    served_session(false);
    CHECK(step_calls > 0);
    CHECK_EQ(step_ends, step_calls);            // every step is closed: no session stays named
    CHECK(sftp_fs_cred() == &FS_USER);          // and none is, after the last one
    CHECK_EQ(names_in(2), 3);
    CHECK(reply(SSH_ATTRS, 3) != NULL);
    sh_server()->sftp_step_cb = NULL;
    sh_end();
}

TEST(a_login_gone_invalid_is_served_nothing_more) {
    served_session(true);
    CHECK_EQ(step_ends, step_calls);
    CHECK_EQ(names_in(2), -1);                  // the directory it had open is read no further
    CHECK_EQ(status_of(2), FX_FAILURE);
    CHECK(reply(SSH_ATTRS, 3) == NULL);         // nor a stat
    CHECK_EQ(status_of(3), FX_FAILURE);
    CHECK_EQ(status_of(4), FX_FAILURE);         // nor an open
    sh_server()->sftp_step_cb = NULL;
    sh_end();
}

// No place for an SFTP session (sftp_admit_cb): its request fails, nothing is served, and the
// connection isn't one that never logged in: it doesn't count against its address, however often.
static bool sftp_places;
static unsigned sftp_asked;
static bool admit_cb(void *ctx, ssh_session_t *ss) {
    (void)ctx; (void)ss;
    sftp_asked++;
    return sftp_places;
}

static unsigned penalty_fails(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < SSH_PENALTY_SLOTS; i++)
        n += sh_server()->penalties[i].fails;
    return n;
}

static void session_that_asks(bool places) {
    static const uint8_t hang_up[] = {0x20, 0};      // its FIN
    nmsgs = 0;
    sftp_asked = 0;
    sftp_places = places;
    sftp_session();
    sh_begin(SH_LOGGED_IN);
    sh_server()->sftp_admit_cb = admit_cb;
    big_dir(3);
    send_all();
    CHECK_EQ(sftp_asked, 1);
    CHECK_EQ(sh_reached() == SH_SFTP, places);
    CHECK_EQ(ssh_server_session(sh_server(), 0)->sftp, places);
    event(hang_up, sizeof(hang_up));
    for (int i = 0; i < 40 && ssh_server_session(sh_server(), 0)->cstate != CS_NONE; i++)
        sh_pass();
}

TEST(sftp_refused_at_its_request_is_no_failed_login) {
    session_that_asks(false);
    CHECK_EQ(ssh_server_session(sh_server(), 0)->cstate, CS_NONE);      // its slot is free
    CHECK_EQ(penalty_fails(), 0);
    sh_end();
    session_that_asks(true);
    sh_end();
}

// The names in the NAME reply to `id`, each followed by a space, added to out.
static void add_names(uint32_t id, char *out, size_t cap) {
    static char text[4096];
    name_text(id, text, sizeof(text));
    for (char *p = text; *p;) {
        size_t n = strcspn(p, "|"), used = strlen(out);
        snprintf(out + used, cap - used, "%.*s ", (int)n, p);
        p += strcspn(p, "\n");
        p += *p == '\n';
    }
}

static int count_of(const char *names, const char *name) {
    int n = 0;
    for (const char *p = names; (p = strstr(p, name)); p++)
        n++;
    return n;
}

TEST(an_empty_directory_is_at_its_end_at_once) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/d");
    readdir(2);
    readdir(3);
    sh_begin(SH_LOGGED_IN);
    big_dir(0);
    send_all();
    collect();
    CHECK_EQ(status_of(2), FX_EOF);
    CHECK_EQ(status_of(3), FX_EOF);
    sh_end();
}

// A client that stops half way: by CLOSE, and by leaving (sh_end() checks what is kept).
TEST(a_listing_left_half_way_keeps_nothing) {
    for (int closes = 0; closes < 2; closes++) {
        nmsgs = 0;
        sftp_session();
        opendir(1, "/d");
        readdir(2);
        if (closes)
            on_dir(4, 3, 0);                        // CLOSE
        sh_begin(SH_LOGGED_IN);
        big_dir(FILES);
        send_all();
        collect();
        CHECK_EQ(names_in(2), WOLFSSH_MAX_SFTP_READDIR);
        CHECK_EQ(sftp_fs_dirs_open(), closes ? 0 : 1);
        if (closes)
            CHECK_EQ(status_of(3), FX_OK);
        sh_end();
        CHECK_EQ(sftp_fs_dirs_open(), 0);
    }
}

// Two directories read in turns: each handle keeps its own place and its own entry.
TEST(two_listings_at_once_keep_apart) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/d");
    opendir(2, "/e");
    for (uint32_t i = 0; i < 4; i++) {
        on_dir(12, 10 + i, 0);
        on_dir(12, 20 + i, 1);
    }
    sh_begin(SH_LOGGED_IN);
    big_dir(FILES);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/e"), FS_OK);
    for (int i = 0; i < 7; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/e/g%02d.txt", i);
        CHECK_EQ(fs_mem_put(path, "12345678", (size_t)i), FS_OK);
    }
    send_all();
    collect();
    char d[512] = "", e[512] = "";
    for (uint32_t i = 0; i < 4; i++) {
        add_names(10 + i, d, sizeof(d));
        add_names(20 + i, e, sizeof(e));
    }
    CHECK_EQ(count_of(d, "f"), FILES);
    CHECK_EQ(count_of(d, "g"), 0);
    CHECK_EQ(count_of(e, "g"), 7);
    CHECK_EQ(count_of(e, "f"), 0);
    CHECK_EQ(status_of(13), FX_EOF);
    CHECK_EQ(status_of(22), FX_EOF);
    sh_end();
}

// Names removed between two replies: each of the others is listed once, and the listing ends.
TEST(names_removed_during_a_listing) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/d");
    readdir(2);
    remove_path(3, "/d/f03.txt");
    remove_path(4, "/d/f10.txt");
    for (uint32_t id = 5; id <= 8; id++)
        readdir(id);
    sh_begin(SH_LOGGED_IN);
    big_dir(FILES);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", 0777), FS_OK);
    send_all();
    collect();
    CHECK_EQ(status_of(3), FX_OK);
    CHECK_EQ(status_of(4), FX_OK);
    char names[512] = "";
    add_names(2, names, sizeof(names));
    for (uint32_t id = 5; id <= 8; id++)
        add_names(id, names, sizeof(names));
    for (int i = 0; i < FILES; i++) {
        char name[16];
        snprintf(name, sizeof(name), "f%02d.txt", i);
        int n = count_of(names, name);
        CHECK(i == 3 || i == 10 ? n <= 1 : n == 1);
    }
    CHECK_EQ(status_of(8), FX_EOF);
    sh_end();
}

// What a user may list (docs/design/permissions.md §4): a directory that can't be read, or can't
// be searched, isn't opened; in one that can, a file the user can't read is listed as the others.
TEST(a_listing_needs_read_and_search_on_the_directory) {
    static const struct { uint32_t mode; bool listed; } rows[] = {
        {0755, true}, {0744, false}, {0711, false}, {0700, false},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        nmsgs = 0;
        sftp_session();
        opendir(1, "/d");
        readdir(2);
        sh_begin(SH_LOGGED_IN);
        big_dir(1);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d/f00.txt", 0600), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", rows[i].mode), FS_OK);
        send_all();
        collect();
        CHECK_EQ(reply(102, 1) != NULL, rows[i].listed);
        CHECK_EQ(names_in(2), rows[i].listed ? 1 : -1);
        if (rows[i].listed) {
            char text[512];
            name_text(2, text, sizeof(text));
            CHECK(strstr(text, "-rw-------") && strstr(text, "perm=0100600"));
        } else {
            CHECK_EQ(status_of(1), FX_DENIED);
        }
        sh_end();
    }
}

// Each request that wolfSSH answers through SFTP_FailStatus() says "permission denied" for a refusal, and the
// next failure its own status: the answer before it isn't kept (told(), src/ssh/sftp_wolf.c).
TEST(a_refusal_is_permission_denied_in_each_request) {
    enum { OPEN = 3, LSTAT = 7, OPENDIR = 11, REMOVE = 13, STAT = 17, RENAME = 18 };
    // mode: /d's. With 0755 the file, 0600, is seen but neither read nor removed: these requests look at it
    // first, and the refusal must be the call's own.
    static const struct { uint8_t type; uint32_t mode; int absent; } rows[] = {
        {OPEN, 0755, FX_FAILURE}, {REMOVE, 0755, FX_FAILURE}, {RENAME, 0755, FX_FAILURE},
        {LSTAT, 0700, FX_FAILURE}, {STAT, 0700, FX_FAILURE}, {OPENDIR, 0700, FX_NOFILE},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        nmsgs = 0;
        sftp_session();
        for (uint32_t id = 1; id <= 2; id++) {      // out of reach; not there, in a directory open to all
            uint8_t b[128];
            uint8_t *p = putstr(b, id == 1 ? "/d/f00.txt" : "/e/absent", id == 1 ? 10 : 9);
            if (rows[i].type == RENAME)
                p = putstr(p, "/e/new", 6);
            if (rows[i].type == OPEN)
                p = put32(put32(p, 1), 0);          // READ, no attributes
            sftp(rows[i].type, id, b, (size_t)(p - b));
        }
        sh_begin(SH_LOGGED_IN);
        big_dir(1);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d/f00.txt", 0600), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", rows[i].mode), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/e"), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/e", 0777), FS_OK);
        send_all();
        collect();
        CHECK_EQ(status_of(1), FX_DENIED);
        CHECK_EQ(status_of(2), rows[i].absent);
        sh_end();
    }
}

// The right to search the directory is asked again for each reply: once it is gone (here by the
// owner's own chmod; back again after it), the names come without attributes.
TEST(a_right_taken_away_hides_the_attributes) {
    nmsgs = 0;
    invalid_once_open = false;
    sftp_session();
    opendir(1, "/d");
    readdir(2);
    chmod_path(3, "/d", 0600);
    readdir(4);
    chmod_path(5, "/d", 0700);
    readdir(6);
    sh_begin(SH_LOGGED_IN);
    sh_server()->sftp_step_cb = step_cb;            // uid 1000
    big_dir(FILES);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/d", 1000, 1000), FS_OK);
    send_all();
    collect();
    CHECK_EQ(status_of(3), FX_OK);
    CHECK_EQ(status_of(5), FX_OK);
    char text[4096];
    name_text(2, text, sizeof(text));
    CHECK_EQ(count_of(text, "|flags=15 "), WOLFSSH_MAX_SFTP_READDIR);
    name_text(4, text, sizeof(text));
    CHECK_EQ(count_of(text, "|flags=0\n"), WOLFSSH_MAX_SFTP_READDIR);
    CHECK_EQ(count_of(text, "|----------"), WOLFSSH_MAX_SFTP_READDIR);
    name_text(6, text, sizeof(text));
    CHECK_EQ(count_of(text, "|flags=15 "), FILES - 2 * WOLFSSH_MAX_SFTP_READDIR);
    sh_server()->sftp_step_cb = NULL;
    sh_end();
}

// The same for the way to the directory, and for a directory moved from under its name, another
// one with the same rights now there.
TEST(a_directory_out_of_reach_or_moved_hides_the_attributes) {
    for (int moved = 0; moved < 3; moved++) {
        nmsgs = 0;
        invalid_once_open = false;
        sftp_session();
        opendir(1, "/p/d");
        readdir(2);
        if (moved == 2) {
            rename_path(3, "/p", "/q");
        } else if (moved) {
            rename_path(3, "/p/d", "/p/old");
            rename_path(4, "/p/e", "/p/d");
        } else {
            chmod_path(3, "/p", 0600);
        }
        readdir(5);
        sh_begin(SH_LOGGED_IN);
        sh_server()->sftp_step_cb = step_cb;        // uid 1000
        static const char *const dirs[] = {"/p", "/p/d", "/p/e"};
        for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
            CHECK_EQ(fs_mkdir(&FS_SYSTEM, dirs[i]), FS_OK);
            CHECK_EQ(fs_set_owner(&FS_SYSTEM, dirs[i], 1000, 1000), FS_OK);
        }
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
        for (int i = 0; i < 2 * WOLFSSH_MAX_SFTP_READDIR; i++) {
            char path[32];
            snprintf(path, sizeof(path), "/p/d/f%02d.txt", i);
            CHECK_EQ(fs_mem_put(path, "", 0), FS_OK);
        }
        send_all();
        collect();
        CHECK_EQ(status_of(3), FX_OK);
        if (moved == 1)
            CHECK_EQ(status_of(4), FX_OK);
        char text[4096];
        name_text(2, text, sizeof(text));
        CHECK_EQ(count_of(text, "|flags=15 "), WOLFSSH_MAX_SFTP_READDIR);
        name_text(5, text, sizeof(text));
        CHECK_EQ(count_of(text, "|flags=0\n"), WOLFSSH_MAX_SFTP_READDIR);
        sh_server()->sftp_step_cb = NULL;
        sh_end();
    }
}

// A name whose whole path is past wolfSSH's 256 bytes has its attributes too (its own readdir
// gave none).
TEST(a_long_name_has_its_attributes) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/home");
    readdir(2);
    sh_begin(SH_LOGGED_IN);
    char path[300];
    snprintf(path, sizeof(path), "/home/%0*d", 250, 7);     // 256 bytes
    CHECK_EQ(fs_mem_put(path, "hello", 5), FS_OK);
    send_all();
    collect();
    char text[4096];
    name_text(2, text, sizeof(text));
    const char *line = strstr(text, path + 6);
    CHECK(line && strstr(line, "|flags=15 size=5 "));
    sh_end();
}

// A name of one letter at the root is what it is (wolfsftp.c's own readdir asked for its
// attributes by its path, "/u", which a STAT took for a directory once).
TEST(a_one_letter_name_at_the_root_lists_as_it_is) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/");
    readdir(2);
    sh_begin(SH_LOGGED_IN);
    CHECK_EQ(fs_mem_put("/u", "hello", 5), FS_OK);
    send_all();
    collect();
    char text[4096];
    name_text(2, text, sizeof(text));
    const char *line = strstr(text, "u|-rw-r--r--");
    CHECK(line != NULL);
    CHECK(line && strstr(line, " size=5 "));
    sh_end();
}

#ifndef SOS_EXT4_TWIN_TEST
// An entry costs one read of the directory and no lookup by its path; a reply costs one lookup,
// the directory's. A read or a lookup that fails is a FAILURE, never the end or bare names.
TEST(no_entry_is_looked_up_and_a_failed_read_is_no_end) {
    for (int fails = 0; fails < 3; fails++) {
        nmsgs = 0;
        sftp_session();
        opendir(1, "/d");
        readdir(2);
        readdir(3);
        sh_begin(SH_LOGGED_IN);
        big_dir(FILES);
        unsigned stats = fs_mem_calls(FS_MEM_STAT);
        if (fails == 1)
            fs_mem_fail(FS_MEM_READDIR, WOLFSSH_MAX_SFTP_READDIR + 2, FS_IO);
        if (fails == 2)
            fs_mem_fail(FS_MEM_STAT, 2, FS_IO);
        send_all();
        collect();
        CHECK_EQ(names_in(2), WOLFSSH_MAX_SFTP_READDIR);
        CHECK_EQ(names_in(3), fails ? -1 : WOLFSSH_MAX_SFTP_READDIR);
        CHECK_EQ(status_of(3), fails ? FX_FAILURE : -1);
        CHECK_EQ(fs_mem_calls(FS_MEM_STAT), stats + 2);     // the directory, for each reply
        sh_end();
    }
}
#endif

// STAT and OPEN of a one-letter name at the root: a file is a file, and one that isn't there isn't.
TEST(a_one_letter_name_at_the_root_is_what_it_is) {
    nmsgs = 0;
    sftp_session();
    stat_path(1, "/a");
    stat_path(2, "/q");
    stat_path(3, "/d");
    stat_path(4, "/");
    open_read(5, "/a");
    sh_begin(SH_LOGGED_IN);
    CHECK_EQ(fs_mem_put("/a", "hello", 5), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    send_all();
    collect();
    char text[512];
    attrs_reply(1, text, sizeof(text));
    CHECK(strstr(text, " size=5 ") != NULL && strstr(text, "perm=0100") != NULL);
    CHECK(status_of(2) > 0);
    attrs_reply(3, text, sizeof(text));
    CHECK(strstr(text, "perm=040") != NULL);
    attrs_reply(4, text, sizeof(text));
    CHECK(strstr(text, "perm=040000") != NULL);
    CHECK(reply(102, 5) != NULL);                   // a handle
    sh_end();
}

#ifndef SOS_EXT4_TWIN_TEST
// A size of 4 GB and more is sent whole, by STAT and in a listing.
TEST(a_large_files_size_is_whole) {
    nmsgs = 0;
    sftp_session();
    stat_path(1, "/big");
    opendir(2, "/");
    readdir(3);
    sh_begin(SH_LOGGED_IN);
    CHECK_EQ(fs_mem_put("/big", "hello", 5), FS_OK);
    CHECK_EQ(fs_mem_set_size("/big", 5368709127ull), FS_OK);
    send_all();
    collect();
    static char text[4096];
    attrs_reply(1, text, sizeof(text));
    CHECK(strstr(text, " size=5368709127 ") != NULL);
    name_text(3, text, sizeof(text));
    CHECK(strstr(text, " size=5368709127 ") != NULL);
    sh_end();
}
#endif

TEST_MAIN(
    RUN(a_one_letter_name_at_the_root_is_what_it_is);
#ifndef SOS_EXT4_TWIN_TEST
    RUN(a_large_files_size_is_whole);
#endif
    RUN(a_large_directory_takes_several_replies);
    RUN(entries_say_what_the_fatfs_port_said);
    RUN(a_relative_name_starts_in_the_home);
    RUN(a_failed_allocation_in_readdir_keeps_nothing);
    RUN(a_session_is_named_around_every_step_and_served_as_its_user);
    RUN(a_login_gone_invalid_is_served_nothing_more);
    RUN(sftp_refused_at_its_request_is_no_failed_login);
    RUN(an_empty_directory_is_at_its_end_at_once);
    RUN(a_listing_left_half_way_keeps_nothing);
    RUN(two_listings_at_once_keep_apart);
    RUN(names_removed_during_a_listing);
    RUN(a_listing_needs_read_and_search_on_the_directory);
    RUN(a_refusal_is_permission_denied_in_each_request);
    RUN(a_right_taken_away_hides_the_attributes);
    RUN(a_directory_out_of_reach_or_moved_hides_the_attributes);
    RUN(a_long_name_has_its_attributes);
    RUN(a_one_letter_name_at_the_root_lists_as_it_is);
#ifndef SOS_EXT4_TWIN_TEST
    RUN(no_entry_is_looked_up_and_a_failed_read_is_no_end);
#endif
)
