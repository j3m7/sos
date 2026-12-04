// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// READDIR through wolfSSH's SFTP server (the patched wolfsftp.c, cmake/wolfssh_patch.cmake), with
// pico-sshd's server.c over the fake lwIP and the card in memory (tests/fuzz/sshd_harness.h), the
// server starting logged in with the client's messages in the clear, as
// tests/test_sftp_setstat_wolfssh.c.
//
// - One reply holds at most WOLFSSH_MAX_SFTP_READDIR entries (32 in the firmware, config/user_settings.h; 5 in this
//   test's build, so the card in memory, 32 entries in all, holds a directory larger than it),
//   and the handle keeps its place: the next READDIR carries on, then EOF.
// - A failed allocation while a READDIR is answered, any one of them, never answers EOF for a
//   directory that has entries, and keeps nothing: ASan and LeakSanitizer see what is left.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "ff.h"
#include "fuzz/fake_lwip.h"
#include "fuzz/memcard.h"
#include "fuzz/sshd_harness.h"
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

static void readdir(uint32_t id) {
    uint8_t b[32];
    const uint8_t handle0[8] = {0};                 // the session's first directory handle
    uint8_t *p = putstr(b, handle0, sizeof(handle0));
    sftp(12, id, b, (size_t)(p - b));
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
    for (int i = 0; i < 4; i++) {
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

#define FX_EOF      1
#define FX_FAILURE  4
#define SSH_STATUS  101
#define SSH_NAME    104

static int status_of(uint32_t id) {
    const uint8_t *r = reply(SSH_STATUS, id);
    return r ? (int)get32(r) : -1;
}

// The entries in the NAME reply to `id`, or -1 if there is none.
static int names_in(uint32_t id) {
    const uint8_t *r = reply(SSH_NAME, id);
    return r ? (int)get32(r) : -1;
}

// /d with `n` files in it, on the card sh_begin() made.
static void big_dir(int n) {
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    for (int i = 0; i < n; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/d/f%02d.txt", i);
        FIL f;
        CHECK_EQ(f_open(&f, path, FA_WRITE | FA_CREATE_NEW), FR_OK);
        CHECK_EQ(f_close(&f), FR_OK);
    }
}

// --- allocations ----------------------------------------------------------------------------

// From the server's first f_readdir() on, the fail_at-th of wolfSSH's allocations fails.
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

TEST_MAIN(
    RUN(a_large_directory_takes_several_replies);
    RUN(a_failed_allocation_in_readdir_keeps_nothing);
)
