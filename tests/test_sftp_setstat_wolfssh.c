// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SETSTAT and FSETSTAT through wolfSSH's SFTP dispatch (#676): pico-sshd's real server.c and the
// patched wolfsftp.c (cmake/wolfssh_patch.cmake) over the fake lwIP and the card in memory
// (tests/fuzz/sshd_harness.h, memcard.c), the server starting logged in with the client's messages
// in the clear. Upstream wolfSSH 1.6.0 compiled both requests out for FatFs, and the server then
// answers them with a failure: a wolfSSH update that loses the patch fails here. The replies are
// read back from what the server sent, so each request's status code is checked.
//
// Directory handles through the same dispatch: OPENDIR and CLOSE reach src/ssh/sftp_fs.c, which
// counts them per session, and the session's end gives every place back.
//
// Built a second time as the Plus 2 W has it (SOS_SFTP_PSRAM): the same cases over a PSRAM pool, and
// a session's large buffers in it, wiped when they are freed (core/cryptoheap.h).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "fs/fs.h"
#include "test.h"
#ifdef SOS_SFTP_PSRAM
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/types.h>

#include "core/cryptoheap.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#endif

// --- building the client's messages --------------------------------------------------------------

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

// One record for the harness: a big-endian 16-bit length and the SSH message.
static void msg(const uint8_t *body, size_t n) {
    msgs[nmsgs++] = (uint8_t)(n >> 8);
    msgs[nmsgs++] = (uint8_t)n;
    memcpy(msgs + nmsgs, body, n);
    nmsgs += n;
}

// An SFTP packet (type, request id unless INIT, body) as one channel-data message.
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

#define ATTR_SIZE   0x1
#define ATTR_UIDGID 0x2
#define ATTR_PERM   0x4
#define ATTR_TIME   0x8
#define T_SRC       1700000000u

static uint32_t perm = 0640;                // what setstat() sends with ATTR_PERM

// SETSTAT (9) of a path, or FSETSTAT (10) of handle 0, with these attributes.
static void setstat(uint8_t type, uint32_t id, const char *path, uint32_t flags) {
    uint8_t b[256], *p = b;
    if (path) {
        p = putstr(p, path, strlen(path));
    } else {
        const uint8_t handle0[8] = {0};             // wolfSSH's: a counter, low word first
        p = putstr(p, handle0, sizeof(handle0));
    }
    p = put32(p, flags);
    if (flags & ATTR_SIZE) {
        p = put32(p, 0);
        p = put32(p, 3);
    }
    if (flags & ATTR_UIDGID) {                      // "nobody"'s, the session's own
        p = put32(p, 65534);
        p = put32(p, 65534);
    }
    if (flags & ATTR_PERM)
        p = put32(p, perm);
    if (flags & ATTR_TIME) {
        p = put32(p, T_SRC);
        p = put32(p, T_SRC);
    }
    sftp(type, id, b, (size_t)(p - b));
}

// --- the server's side ----------------------------------------------------------------------------

static void event(const uint8_t *e, size_t n) {
    sh_event(&e, &n);
}

// The records as one data event on connection 0, then service passes and ACKs.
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
    for (int i = 0; i < 4; i++) {
        event(passes, sizeof(passes));
        event(ack, sizeof(ack));
    }
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// The SFTP stream the server sent: the channel data of its plaintext packets, in order.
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

// The status code the server answered request `id` with, or -1 if it sent no STATUS for it.
static int status_of(uint32_t id) {
    for (size_t off = 0; off + 9 <= nstream;) {
        uint32_t n = get32(stream + off);
        if (n >= 9 && off + 4 + n <= nstream && stream[off + 4] == 101 &&
            get32(stream + off + 5) == id)
            return (int)get32(stream + off + 9);
        off += 4 + n;
    }
    return -1;
}

// --- the test --------------------------------------------------------------------------------------

#define FX_OK 0
#define FX_FAILURE 4

TEST(setstat_and_fsetstat_reach_sos) {
    nmsgs = 0;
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

    p = b;                                          // OPEN /up.txt for writing: handle 0
    p = putstr(p, "/up.txt", 7);
    p = put32(p, 0x2);
    p = put32(p, 0);
    sftp(3, 1, b, (size_t)(p - b));
    setstat(9, 2, "/up.txt", ATTR_PERM | ATTR_TIME);    // scp -p's attributes, by path
    setstat(10, 3, NULL, ATTR_PERM | ATTR_TIME);         // ... and by handle
    setstat(10, 4, NULL, ATTR_SIZE);                     // a size
    setstat(9, 5, "/sys/log/syslog", ATTR_PERM);         // a protected path: refused
    setstat(9, 6, "/missing", ATTR_TIME);                // no such file: refused
    setstat(9, 8, "/home/notes.txt", ATTR_PERM);         // root's file: not the session's
    setstat(9, 9, "/up.txt", ATTR_UIDGID);               // its own owner again: no change
    perm = 041777;                                       // as OpenSSH sends `chmod 1777`, or `put -rp`
    setstat(9, 10, "/shared", ATTR_PERM);
    perm = 0107640;                                      // a file's: neither set-id nor sticky
    setstat(9, 11, "/up.txt", ATTR_PERM);
    perm = 0640;
    p = b;                                               // CLOSE handle 0
    const uint8_t handle0[8] = {0};
    p = putstr(p, handle0, sizeof(handle0));
    sftp(4, 7, b, (size_t)(p - b));

    sh_begin(SH_LOGGED_IN);
    // The session is "nobody" here (no session named to sftp_fs.c): /up.txt is made its own, so
    // its mode is the session's to set (permissions.md §3).
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/up.txt", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/shared"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/shared", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    collect();
    fs_stat_t st;
    CHECK_EQ(status_of(10), FX_OK);
    CHECK_EQ(status_of(11), FX_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/shared", &st), FS_OK);
    CHECK_EQ(st.mode, 01777);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/home/notes.txt", &st), FS_OK);
    CHECK_EQ(st.mode, 0644);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/up.txt", &st), FS_OK);
    CHECK_EQ(st.mode, 0640);                        // the session's chmod, carried out
    CHECK(status_of(8) > FX_OK);
    CHECK_EQ(status_of(9), FX_OK);
    CHECK_EQ(status_of(2), FX_OK);
    CHECK_EQ(status_of(3), FX_OK);
    CHECK_EQ(status_of(4), FX_OK);
    CHECK(status_of(5) > FX_OK);
    CHECK(status_of(6) > FX_OK);
    CHECK_EQ(status_of(7), FX_OK);
    sh_end();
}

int sftp_fs_dirs_open(void);        // src/ssh/sftp_fs.h

// The start of a session with the sftp subsystem: CHANNEL_OPEN, the subsystem request, INIT.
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

// Request `id` was answered with a HANDLE (102).
static bool handle_for(uint32_t id) {
    for (size_t off = 0; off + 9 <= nstream;) {
        uint32_t n = get32(stream + off);
        if (n >= 5 && off + 4 + n <= nstream && stream[off + 4] == 102 &&
            get32(stream + off + 5) == id)
            return true;
        off += 4 + n;
    }
    return false;
}

TEST(directory_handles_are_counted_and_freed_at_the_end) {
    nmsgs = 0;
    sftp_session();
    opendir(1, "/");
    opendir(2, "/");
    opendir(3, "/");                                // a third in the session: refused
    uint8_t b[32];
    const uint8_t handle0[8] = {0};                 // the first directory's
    uint8_t *p = putstr(b, handle0, sizeof(handle0));
    sftp(4, 4, b, (size_t)(p - b));                 // CLOSE it
    opendir(5, "/");                                // its place again

    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    collect();
    CHECK(handle_for(1));
    CHECK(handle_for(2));
    CHECK(!handle_for(3));
    CHECK_EQ(status_of(3), FX_FAILURE);                // a limit, not a missing directory
    CHECK_EQ(status_of(4), FX_OK);
    CHECK(handle_for(5));
    CHECK_EQ(sftp_fs_dirs_open(), 2);
    sh_end();
    CHECK_EQ(sftp_fs_dirs_open(), 0);               // the session's end closed them
}

#ifdef SOS_SFTP_PSRAM
// --- the large buffers in a PSRAM pool --------------------------------------------------------------

#define POOL   (256 * 1024)
#define WINDOW 16384                        // PICO_SSHD_SSH_WND: an SFTP session's channel buffer
static _Alignas(16) uint8_t region[POOL];

void psheap_lock_enter(void) {}
void psheap_lock_exit(void) {}

static void pool_on(void) {
    psheap_reset_for_test();
    memset(region, 0, sizeof(region));
    CHECK(psheap_init(region, sizeof(region)));
    cryptoheap_init();
}

static size_t in_pool(void) {
    return heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM);
}

#define MARK "a file's own words;"          // the file's data is this, over and over
#define MARK_LEN (sizeof(MARK) - 1)
#define DATA_LEN 3000

static bool mark_in_region(void) {
    for (size_t i = 0; i + MARK_LEN <= sizeof(region); i++)
        if (!memcmp(region + i, MARK, MARK_LEN))
            return true;
    return false;
}

// An SFTP packet too large for sftp(): in channel messages of at most 1,000 bytes.
static void sftp_long(const uint8_t *pkt, size_t n) {
    while (n) {
        size_t part = n < 1000 ? n : 1000;
        uint8_t m[1016], *q = m;
        *q++ = 94;
        q = put32(q, 0);
        q = putstr(q, pkt, part);
        msg(m, (size_t)(q - m));
        pkt += part;
        n -= part;
    }
}

// A file written with one WRITE and read back with one READ of 32 KB, over one session. The bytes
// of the session's in the pool while it is open are returned.
static size_t put_and_get(uint32_t *got) {
    static uint8_t pkt[DATA_LEN + 64], data[DATA_LEN];
    for (size_t i = 0; i < DATA_LEN; i++)
        data[i] = (uint8_t)MARK[i % MARK_LEN];
    const uint8_t handle0[8] = {0};
    uint8_t b[64], *p;
    nmsgs = 0;
    sftp_session();
    p = putstr(b, "/up.txt", 7);                    // OPEN to read and write: handle 0
    p = put32(p, 0x3);
    p = put32(p, 0);
    sftp(3, 1, b, (size_t)(p - b));
    p = pkt + 4;                                    // WRITE
    *p++ = 6;
    p = put32(p, 2);
    p = putstr(p, handle0, sizeof(handle0));
    p = put32(put32(p, 0), 0);
    p = putstr(p, data, DATA_LEN);
    put32(pkt, (uint32_t)(p - pkt - 4));
    sftp_long(pkt, (size_t)(p - pkt));
    p = putstr(b, handle0, sizeof(handle0));        // READ
    p = put32(put32(put32(p, 0), 0), 32768);
    sftp(5, 3, b, (size_t)(p - b));

    sh_begin(SH_LOGGED_IN);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/up.txt", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    collect();
    CHECK_EQ(status_of(2), FX_OK);
    *got = 0;
    for (size_t off = 0; off + 13 <= nstream; off += 4 + get32(stream + off))
        if (stream[off + 4] == 103 && get32(stream + off + 5) == 3) {       // DATA
            *got = get32(stream + off + 9);
            CHECK(*got >= DATA_LEN && off + 13 + DATA_LEN <= nstream &&
                  !memcmp(stream + off + 13, data, DATA_LEN));
            break;
        }
    size_t held = in_pool();
    sh_end();
    return held;
}

TEST(large_buffers_are_in_the_pool_and_wiped) {
    pool_on();
    uint32_t got;
    int64_t net = cryptoheap_in_use();
    size_t peak = heap_tag_peak(HEAP_FILES);
    size_t held = put_and_get(&got);
    CHECK(got >= DATA_LEN);
    CHECK(held >= WINDOW && held < WINDOW + 1024);  // the grown window and nothing more
    CHECK(heap_tag_peak(HEAP_FILES) >= peak + WINDOW + 32768);  // the READ's reply was there beside it
    CHECK_EQ(in_pool(), 0);                         // all given back at its end
    CHECK_EQ(cryptoheap_in_use(), net);
    CHECK(!mark_in_region());
    CHECK(psheap_check());
}

TEST(a_full_pool_falls_back) {
    pool_on();
    void *fill = psheap_alloc(psheap_largest_free());
    CHECK(fill != NULL);
    uint32_t got;
    int64_t net = cryptoheap_in_use();
    size_t counted = heap_bulk_fallbacks();
    CHECK(put_and_get(&got) < CRYPTOHEAP_BULK_MIN);
    CHECK(heap_bulk_fallbacks() > counted);         // `mem` says so
    CHECK(got >= DATA_LEN);                         // the transfer goes on in SRAM
    CHECK_EQ(cryptoheap_in_use(), net);
    psheap_free(fill);
}

TEST(the_libraries_free_and_resize_pool_blocks) {
    pool_on();
    int64_t net = cryptoheap_in_use();
    uint8_t *small = cryptoheap_alloc_bulk(CRYPTOHEAP_BULK_MIN - 1);
    CHECK(small && !psheap_owns(small));            // small ones stay where they were
    XFREE(small, NULL, DYNAMIC_TYPE_TMP_BUFFER);
    uint8_t *keys = XMALLOC(2000, NULL, DYNAMIC_TYPE_TMP_BUFFER);
    CHECK(keys && !psheap_owns(keys));              // what they ask for themselves: never the pool
    XFREE(keys, NULL, DYNAMIC_TYPE_TMP_BUFFER);
    uint8_t *p = cryptoheap_alloc_bulk(2000);
    CHECK(p && psheap_owns(p));
    CHECK_EQ(cryptoheap_in_use(), net);             // not the libraries' SRAM
    CHECK_EQ(in_pool(), heap_usable(p));
    memcpy(p, MARK, MARK_LEN);
    p = XREALLOC(p, 40000, NULL, DYNAMIC_TYPE_TMP_BUFFER);
    CHECK(p && psheap_owns(p) && !memcmp(p, MARK, MARK_LEN));
    p = XREALLOC(p, 2 * POOL, NULL, DYNAMIC_TYPE_TMP_BUFFER);               // on to SRAM
    CHECK(p && !psheap_owns(p) && !memcmp(p, MARK, MARK_LEN));
    XFREE(p, NULL, DYNAMIC_TYPE_TMP_BUFFER);
    CHECK(!mark_in_region());
    CHECK_EQ(in_pool(), 0);
}
#define RUN_PSRAM                                       \
    RUN(large_buffers_are_in_the_pool_and_wiped);       \
    RUN(a_full_pool_falls_back);                        \
    RUN(the_libraries_free_and_resize_pool_blocks);
#else
#define RUN_PSRAM
#endif

TEST_MAIN(
    RUN(setstat_and_fsetstat_reach_sos);
    RUN(directory_handles_are_counted_and_freed_at_the_end);
    RUN_PSRAM
)
