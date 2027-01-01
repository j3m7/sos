// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sshc.c, the SSH client's connection (docs/design/ssh-client.md), against wolfSSH's server
// in this process; and, as test_sshc_openssh (SSHC_OPENSSH), against OpenSSH's sshd, which that
// one skips without (exit status 77).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssh/ssh.h>

#include "pico/stdlib.h"
#include "ssh/sshc.h"
#include "ssh/sshc_key.h"
#include "ssh/sshc_known.h"
#include "sshc_rig.h"
#include "test.h"
#include "wolfssh_host/seed.h"

static bool rnd(void *ctx, uint8_t *out, size_t len) {
    static uint8_t next;
    (void)ctx;
    for (size_t i = 0; i < len; i++)
        out[i] = (uint8_t)(next += 41);
    return true;
}

static const uint8_t sealing[SSHC_KEY_LEN] = {5};
static sshc_key_t user_key;
static unsigned seeds;                      // times the private key was asked for
static bool seed_fails;

static const char *seed(void *arg, uint8_t out[SSHC_KEY_LEN]) {
    (void)arg;
    seeds++;
    return seed_fails ? "no" : sshc_key_open(sealing, 7, &user_key, out);
}

static sshc_t *open_ok(const sshc_opts_t *o) {
    const char *err = "?";
    sshc_t *c = sshc_open(o, &err);
    CHECK(c && !err);
    if (!c) {
        fprintf(stderr, "sshc_open: %s\n", err ? err : "?");
        exit(1);
    }
    return c;
}

// Polls until the state isn't `from`, or 20 s.
static sshc_state_t leave(sshc_t *c, sshc_state_t from) {
    uint64_t end = time_us_64() + 20000000;
    sshc_state_t s;
    while ((s = sshc_poll(c)) == from && time_us_64() < end) {
        rig_server_step();
        if (!sshc_more(c))
            usleep(100);
    }
    return s;
}

static sshc_state_t past_key(sshc_t *c) {
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_HOSTKEY);
    sshc_host_key_accept(c);
    return leave(c, SSHC_CONNECTING);
}

#define CHECK_ERROR(c, text) do {                                                           \
        CHECK(strstr(sshc_error(c), text) != NULL);                                         \
        if (!strstr(sshc_error(c), text))                                                   \
            fprintf(stderr, "    the error was: %s\n", sshc_error(c));                      \
    } while (0)

static void setup(void) {
    if (!user_key.comment[0]) {
        wolfSSH_Init();
        CHECK(!sshc_key_make(sealing, rnd, NULL, 7, "alice@sos", &user_key));
    }
    seeds = 0;
    seed_fails = false;
    rig_write_max = 0;
    rig_heap_free = 400 * 1024;
}

#ifndef SSHC_OPENSSH

static const sshc_target_t here = {.host = "127.0.0.1", .port = 1};

static sshc_opts_t opts(const char *command) {
    sshc_opts_t o = {.to = &here, .user = "alice", .what = SSHC_EXEC, .command = command};
    return o;
}

TEST(nothing_goes_out_about_the_user_before_the_host_key_is_accepted) {
    setup();
    rig_server_start(&(rig_login_t){.password = "sesame"});
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_HOSTKEY);
    size_t len;
    const uint8_t *key = sshc_host_key(c, &len);
    CHECK(len == SSHC_BLOB_LEN && !memcmp(key, rig_server_blob, len));
    for (int i = 0; i < 200; i++) {
        CHECK_EQ(sshc_poll(c), SSHC_HOSTKEY);
        rig_server_step();
    }
    rig_skip_us += 3600ull * 1000000;       // the question has no time limit
    CHECK_EQ(sshc_poll(c), SSHC_HOSTKEY);
    CHECK(!rig_server_user[0]);
    sshc_password(c, "too early");          // not asked for: ignored
    CHECK_EQ(sshc_poll(c), SSHC_HOSTKEY);
    sshc_host_key_accept(c);
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_PASSWORD);
    CHECK_EQ(sshc_password_try(c), 1);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    CHECK(!strcmp(rig_server_user, "alice"));
    CHECK(!strcmp(sshc_login(c), "password"));
    CHECK_EQ(rig_logins, 1);
    sshc_close(c);
    CHECK_EQ(rig_open, 0);
}

TEST(a_password_is_asked_for_three_times) {
    setup();
    rig_server_start(&(rig_login_t){.password = "sesame"});
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    sshc_state_t s = past_key(c);
    for (unsigned i = 1; i <= SSHC_PASSWORD_TRIES; i++) {
        CHECK_EQ(s, SSHC_PASSWORD);
        CHECK_EQ(sshc_password_try(c), i);
        sshc_password(c, "wrong");
        s = leave(c, SSHC_CONNECTING);
        CHECK_EQ(rig_passwords, i);
    }
    CHECK_EQ(s, SSHC_FAILED);
    CHECK_ERROR(c, "login refused");
    sshc_close(c);

    rig_server_start(&(rig_login_t){.password = "sesame"});
    c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "wrong");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    sshc_close(c);
}

TEST(the_key_goes_first_and_the_password_after_it) {
    setup();
    uint8_t blob[SSHC_BLOB_LEN], other[SSHC_BLOB_LEN];
    sshc_key_blob(user_key.pub, blob);
    memcpy(other, blob, sizeof(other));
    other[SSHC_BLOB_LEN - 1] ^= 1;
    sshc_opts_t o = opts("true");
    o.pub = user_key.pub;
    o.seed = seed;

    rig_server_start(&(rig_login_t){.password = "sesame", .key = blob});
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_READY);
    CHECK(!strcmp(sshc_login(c), "key"));
    CHECK_EQ(seeds, 1);
    sshc_close(c);

    rig_server_start(&(rig_login_t){.password = "sesame", .key = other});   // it takes another key
    c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    sshc_close(c);

    rig_server_start(&(rig_login_t){.password = "sesame", .key = blob, .both = true});
    c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    sshc_close(c);

    seed_fails = true;                      // the key can't be opened: as if there were none
    rig_server_start(&(rig_login_t){.password = "sesame", .key = blob});
    c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_close(c);
}

TEST(with_nobody_to_ask_a_password_is_a_refusal) {
    setup();
    uint8_t other[SSHC_BLOB_LEN] = {0};
    sshc_opts_t o = opts("true");
    o.no_password = true;
    rig_server_start(&(rig_login_t){.password = "sesame"});
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_FAILED);
    CHECK_ERROR(c, "nobody to ask for a password");
    sshc_close(c);

    o.pub = user_key.pub;
    o.seed = seed;
    rig_server_start(&(rig_login_t){.key = other});
    c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_FAILED);
    CHECK_ERROR(c, "doesn't take this user's key");
    sshc_close(c);
}

// The host would take a key too, and there is none: no reason to call the login refused when the
// connection ends with a password on its way.
TEST(a_connection_lost_after_a_password_is_no_refusal) {
    setup();
    uint8_t other[SSHC_BLOB_LEN] = {0};
    sshc_opts_t o = opts("true");
    rig_server_start(&(rig_login_t){.password = "sesame", .key = other});
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(sshc_poll(c), SSHC_CONNECTING);
    rig_server_stop();
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_FAILED);
    CHECK(!strstr(sshc_error(c), "refused"));
    sshc_close(c);
}

TEST(a_login_survives_a_transport_that_takes_little) {
    setup();
    rig_write_max = 7;
    rig_server_start(&(rig_login_t){.password = "sesame"});
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    sshc_close(c);
}

static bool heap_limited;                           // only what the client allocates
static int heap_left;

static void *some_malloc(size_t n) {
    return heap_limited && heap_left-- <= 0 ? NULL : malloc(n);
}

static void *some_realloc(void *p, size_t n) {
    return heap_limited && heap_left-- <= 0 ? NULL : realloc(p, n);
}

TEST(too_little_memory_is_said) {
    int failures = 0;
    sshc_state_t s = SSHC_CONNECTING;
    CHECK(!wolfSSL_SetAllocators(some_malloc, free, some_realloc));
    for (int n = 0; n < 5000 && s != SSHC_READY; n++) {
        setup();
        rig_server_start(&(rig_login_t){.password = "sesame"});
        sshc_opts_t o = opts("true");
        sshc_t *c = open_ok(&o);
        heap_left = n;
        uint64_t end = time_us_64() + 5000000;
        do {
            heap_limited = true;
            s = sshc_poll(c);
            if (s == SSHC_HOSTKEY)
                sshc_host_key_accept(c);
            else if (s == SSHC_PASSWORD)
                sshc_password(c, "sesame");
            heap_limited = false;
            rig_server_step();
        } while (s != SSHC_READY && s != SSHC_FAILED && time_us_64() < end);
        if (s == SSHC_FAILED) {
            failures++;
            CHECK_ERROR(c, "memory");
        }
        sshc_close(c);
    }
    CHECK(!wolfSSL_SetAllocators(malloc, free, realloc));
    CHECK_EQ(s, SSHC_READY);
    CHECK(failures > 20);
}

static sshc_t *session(sshc_what_t what);
static void take_in(sshc_t *c);

// The host starts a new exchange of keys when there is no memory for it: the session ends, and says so.
TEST(too_little_memory_for_new_keys_is_said) {
    int failures = 0;
    sshc_state_t s = SSHC_FAILED;
    CHECK(!wolfSSL_SetAllocators(some_malloc, free, some_realloc));
    for (int n = 0; n < 200 && s != SSHC_READY; n++) {
        sshc_t *c = session(SSHC_EXEC);
        CHECK_EQ(wolfSSH_TriggerKeyExchange(rig_server()), WS_SUCCESS);
        heap_left = n;
        for (int i = 0; i < 400 && (s = sshc_poll(c)) != SSHC_FAILED; i++) {
            heap_limited = true;
            take_in(c);
            heap_limited = false;
            wolfSSH_worker(rig_server(), NULL);
        }
        if (s == SSHC_FAILED) {
            failures++;
            CHECK_ERROR(c, "memory");
        }
        sshc_close(c);
    }
    CHECK(!wolfSSL_SetAllocators(malloc, free, realloc));
    CHECK_EQ(s, SSHC_READY);
    CHECK(failures > 5);
}

// What a server says before any key: `text`, then nothing, or its end.
static sshc_t *against(const char *text, size_t len, bool ends) {
    int fds[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    rig_use_fd(fds[1]);
    CHECK_EQ(write(fds[0], text, len), (ssize_t)len);
    if (ends)
        shutdown(fds[0], SHUT_WR);
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    for (int i = 0; i < 2000 && sshc_poll(c) == SSHC_CONNECTING; i++) {
    }
    if (sshc_poll(c) == SSHC_CONNECTING) {
        CHECK(sshc_deadline_us(c) != 0);
        rig_skip_us += 31000000;
        CHECK_EQ(sshc_poll(c), SSHC_FAILED);
    }
    close(fds[0]);
    return c;
}

TEST(a_server_that_isnt_one_is_given_up) {
    setup();
    static const char web[] = "HTTP/1.1 400 Bad Request\r\n\r\n";
    sshc_t *c = against(web, sizeof(web) - 1, true);
    CHECK_EQ(sshc_poll(c), SSHC_FAILED);
    CHECK_ERROR(c, "closed the connection");
    sshc_close(c);
    c = against(web, sizeof(web) - 1, false);
    CHECK_ERROR(c, "doesn't answer");
    sshc_close(c);
    c = against("", 0, true);
    CHECK_ERROR(c, "at once");
    sshc_close(c);
    c = against("SSH-1.5-old\r\n", 13, false);
    CHECK_ERROR(c, "isn't an SSH server");
    sshc_close(c);
    char lines[21 * 3 + 1] = "";
    for (int i = 0; i < 21; i++)
        strcat(lines, "a\r\n");
    c = against(lines, strlen(lines), false);
    CHECK_ERROR(c, "isn't an SSH server");
    sshc_close(c);
    static const char big[] = "SSH-2.0-x\r\n\0\1\0\0\0\0\0\0";     // a packet of 64 KB
    c = against(big, sizeof(big) - 1, false);
    CHECK_ERROR(c, "too large");
    sshc_close(c);
}

TEST(an_endless_stream_before_the_login_ends) {
    setup();
    int fds[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds));
    rig_use_fd(fds[1]);
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(write(fds[0], "SSH-2.0-x\r\n", 11), 11);
    static const uint8_t ignore[16] = {0, 0, 0, 12, 6, 2, 0, 0, 0, 0};      // SSH_MSG_IGNORE
    unsigned polls = 0;
    while (sshc_poll(c) == SSHC_CONNECTING && polls < 100000) {
        while (write(fds[0], ignore, sizeof(ignore)) == sizeof(ignore)) {
        }
        polls++;
    }
    CHECK_EQ(sshc_poll(c), SSHC_FAILED);
    CHECK(polls >= 15);                     // 16 KB a poll at most
    sshc_close(c);
    close(fds[0]);
}

TEST(a_session_needs_its_memory_first) {
    setup();
    CHECK(!sshc_admit(SSHC_HEAP_NEEDED + 64 * 1024, SSHC_BLOCK_NEEDED, 64 * 1024));
    CHECK(sshc_admit(SSHC_HEAP_NEEDED + 64 * 1024 - 1, SSHC_BLOCK_NEEDED, 64 * 1024) != NULL);
    CHECK(sshc_admit(SIZE_MAX / 2, SSHC_BLOCK_NEEDED - 1, 0) != NULL);
    rig_heap_free = 50 * 1024;
    const char *err = NULL;
    sshc_opts_t o = opts("true");
    CHECK(!sshc_open(&o, &err) && err && strstr(err, "memory"));
    CHECK_EQ(rig_open, 0);
}

// Logged in to wolfSSH's server.
static sshc_t *session(sshc_what_t what) {
    setup();
    rig_server_start(&(rig_login_t){.password = "sesame"});
    sshc_opts_t o = opts("true");
    o.what = what;
    o.term = "vt100";
    o.cols = 80;
    o.rows = 24;
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    for (int i = 0; i < 50; i++) {
        rig_server_step();
        sshc_poll(c);
    }
    return c;
}

static void take_in(sshc_t *c) {
    uint8_t buf[256];
    bool err;
    sshc_poll(c);
    while (sshc_read(c, buf, sizeof(buf), &err)) {
    }
}

TEST(a_status_is_never_made_a_success) {
    static const struct {
        uint32_t sent;
        int status;
    } t[] = {{0, 0}, {1, 1}, {255, 255}, {256, 256}, {0x7fffffff, INT32_MAX}, {0x80000000, INT32_MAX},
             {0xfffffffe, INT32_MAX}};
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        sshc_t *c = session(SSHC_EXEC);
        CHECK_EQ(sshc_exit_status(c), -1);
        rig_server_exit(t[i].sent);
        for (int k = 0; k < 20; k++)
            take_in(c);
        CHECK_EQ(sshc_exit_status(c), t[i].status);
        sshc_close(c);
    }
}

// A server that asks and asks, and reads none of the answers.
TEST(answers_that_arent_read_dont_pile_up) {
    static const sshc_what_t whats[] = {SSHC_EXEC, SSHC_SFTP, SSHC_SHELL};
    static const uint8_t ask[] = "what@example.org";
    for (int i = 0; i < 9; i++) {
        sshc_t *c = session(whats[i % 3]);
        rig_write_stuck = true;
        size_t before = rig_read_total;
        for (int k = 0; k < 5000; k++) {
            if (wolfSSH_global_request(rig_server(), ask, sizeof(ask) - 1, 1) != WS_SUCCESS)
                break;                          // nothing more goes in at its end
            take_in(c);
        }
        CHECK(rig_read_total - before < 48 * 1024);
        CHECK_EQ(sshc_poll(c), SSHC_READY);
        if (i < 3) {
            rig_skip_us += 59000000;
            CHECK_EQ(sshc_poll(c), SSHC_READY);
            CHECK_EQ(sshc_write(c, "x", 1), 0);
            rig_skip_us += 2000000;
            CHECK_EQ(sshc_poll(c), SSHC_FAILED);
            CHECK_ERROR(c, "doesn't take what it is sent");
        } else {                                // it does read after all: on it goes
            rig_write_stuck = false;
            rig_write_max = i >= 6 ? 1 : 0;     // at once, or a little at a time
            size_t sent = 0;
            uint8_t got[8];
            int n = 0;
            for (int k = 0; k < 20000 && n <= 0; k++) {
                take_in(c);
                if (!sent)
                    sent = sshc_write(c, "hello", 5);
                n = wolfSSH_stream_read(rig_server(), got, sizeof(got));
            }
            CHECK_EQ(sent, 5);
            CHECK(n == 5 && !memcmp(got, "hello", 5));
            CHECK_EQ(sshc_poll(c), SSHC_READY);
        }
        rig_write_stuck = false;
        rig_write_max = 0;
        sshc_close(c);
        CHECK_EQ(rig_open, 0);
    }
}

TEST(an_idle_session_is_tried_now_and_then) {
    sshc_t *c = session(SSHC_SHELL);
    rig_skip_us += 61000000;
    CHECK_EQ(sshc_poll(c), SSHC_READY);
    wolfSSH_worker(rig_server(), NULL);
    CHECK_EQ(wolfSSH_get_error(rig_server()), 0);       // something came
    CHECK_EQ(sshc_poll(c), SSHC_READY);
    wolfSSH_worker(rig_server(), NULL);
    CHECK_EQ(wolfSSH_get_error(rig_server()), WS_WANT_READ);    // once a minute
    sshc_close(c);
}

TEST(a_close_without_an_end_of_output_is_the_end) {
    sshc_t *c = session(SSHC_EXEC);
    rig_server_close_channel();
    for (int i = 0; i < 100; i++)
        take_in(c);
    CHECK_EQ(sshc_poll(c), SSHC_CLOSED);
    sshc_close(c);
}

TEST(a_host_that_doesnt_hold_its_key_is_refused) {
    setup();
    rig_server_start(&(rig_login_t){.password = "sesame"});
    rig_server_bad_signature = true;
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_FAILED);   // never offered for accepting
    CHECK(!rig_server_bad_signature && !rig_server_user[0]);
    sshc_close(c);
}

TEST(a_new_exchange_of_keys_keeps_the_host_key) {
    for (int other = 0; other < 2; other++) {
        sshc_t *c = session(SSHC_EXEC);
        if (other)
            rig_server_new_key();
        CHECK_EQ(wolfSSH_TriggerKeyExchange(rig_server()), WS_SUCCESS);
        for (int i = 0; i < 2000; i++) {
            take_in(c);
            wolfSSH_worker(rig_server(), NULL);
        }
        CHECK_EQ(sshc_poll(c), other ? SSHC_FAILED : SSHC_READY);
        if (other)
            CHECK_ERROR(c, "changed its key during the session");
        else
            CHECK_EQ(sshc_write(c, "x", 1), 1);         // the exchange is over
        sshc_close(c);
    }
}

TEST(a_password_that_is_too_long_isnt_cut) {
    setup();
    rig_server_start(&(rig_login_t){.password = "sesame"});
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    char pw[SSHC_PASSWORD_MAX + 2];
    memset(pw, 'p', sizeof(pw));
    pw[SSHC_PASSWORD_MAX + 1] = '\0';
    sshc_password(c, pw);
    CHECK_EQ(sshc_poll(c), SSHC_FAILED);
    CHECK_ERROR(c, "longer than 128 bytes");
    CHECK_EQ(rig_passwords, 0);
    sshc_close(c);
}

static char sizes[80];
static int size_cb(WOLFSSH *ssh, word32 cols, word32 rows, word32 w, word32 h, void *ctx) {
    (void)ssh; (void)w; (void)h; (void)ctx;
    size_t n = strlen(sizes);
    snprintf(sizes + n, sizeof(sizes) - n, "%ux%u ", cols, rows);
    return WS_SUCCESS;
}

TEST(a_new_size_waits_for_the_new_keys) {
    sshc_t *c = session(SSHC_SHELL);
    WOLFSSH *s = rig_server();
    wolfSSH_SetTerminalResizeCb(s, size_cb);
    sizes[0] = '\0';
    sshc_resize(c, 100, 30, false);
    wolfSSH_worker(s, NULL);
    CHECK(!strcmp(sizes, "100x30 "));
    // The server starts an exchange of keys, and the size changes before it is over.
    CHECK_EQ(wolfSSH_TriggerKeyExchange(s), WS_SUCCESS);
    wolfSSH_worker(s, NULL);                            // this sends the request for it
    take_in(c);
    CHECK(wolfSSH_RekeyPending(s));
    sshc_resize(c, 90, 20, false);
    sshc_resize(c, 91, 21, true);
    CHECK(!strcmp(sizes, "100x30 "));
    for (int i = 0; i < 2000; i++) {
        take_in(c);
        int ret = wolfSSH_worker(s, NULL);
        CHECK(ret == WS_SUCCESS || wolfSSH_get_error(s) == WS_WANT_READ ||
              wolfSSH_get_error(s) == WS_CHAN_RXD || wolfSSH_get_error(s) == WS_REKEYING);
    }
    CHECK(!strcmp(sizes, "100x30 91x20 91x21 "));       // the last one, once, and a redraw
    CHECK_EQ(sshc_poll(c), SSHC_READY);
    sshc_close(c);
}

TEST(without_a_reader_the_end_is_still_seen) {
    sshc_t *c = session(SSHC_SHELL);
    static uint8_t much[40000];
    size_t sent = 0;
    uint64_t quiet = sshc_quiet_us(c);
    CHECK(quiet && quiet <= time_us_64());
    rig_skip_us += 120000000;                           // what keeps it alive, both ways, isn't data
    CHECK_EQ(wolfSSH_SendIgnore(rig_server(), much, 10), WS_SUCCESS);
    for (int i = 0; i < 20; i++) {
        sshc_poll(c);
        sshc_pump(c);
        rig_server_step();
    }
    CHECK_EQ(sshc_quiet_us(c), quiet);
    CHECK(wolfSSH_stream_send(rig_server(), much, 10) == 10);
    for (int i = 0; i < 20; i++) {
        sshc_poll(c);
        sshc_pump(c);
    }
    CHECK(sshc_quiet_us(c) >= quiet + 120000000);
    bool err;
    uint8_t got[16];
    rig_skip_us += 1000000;
    uint64_t now = time_us_64();
    CHECK(sshc_read(c, got, sizeof(got), &err) == 10 && sshc_quiet_us(c) >= now);
    rig_skip_us += 1000000;
    now = time_us_64();
    CHECK(sshc_write(c, "x", 1) == 1 && sshc_quiet_us(c) >= now);
    for (int i = 0; i < 400; i++) {
        int n = wolfSSH_stream_send(rig_server(), much, sizeof(much));
        sent += n > 0 ? (size_t)n : 0;
        sshc_poll(c);
        sshc_pump(c);
    }
    CHECK(sent > 0 && sent <= 17 * 1024);               // the window bounds what is kept
    CHECK_EQ(sshc_quiet_us(c), 0);                      // full: the server has more
    CHECK_EQ(sshc_poll(c), SSHC_READY);
    rig_server_stop();
    for (int i = 0; i < 10; i++) {
        sshc_poll(c);
        sshc_pump(c);
    }
    CHECK_EQ(sshc_poll(c), SSHC_FAILED);
    sshc_close(c);
}

// A login that ends at any point leaves nothing behind (the address sanitizer looks).
TEST(it_can_be_closed_at_any_time) {
    setup();
    sshc_opts_t o = opts("true");
    for (int polls = 0; polls < 40; polls += 3) {
        rig_server_start(&(rig_login_t){.password = "sesame"});
        sshc_t *c = open_ok(&o);
        for (int i = 0; i < polls; i++) {
            if (sshc_poll(c) == SSHC_HOSTKEY)
                sshc_host_key_accept(c);
            rig_server_step();
        }
        sshc_close(c);
        CHECK_EQ(rig_open, 0);
    }
    sshc_close(NULL);
}

// --record <file>: a session's bytes from the server, for tests/fuzz/fuzz_sshc.c.
static void record(const char *path) {
    setup();
    rig_server_start(&(rig_login_t){.password = "sesame"});
    wolfssh_host_seed_reset(0);
    rig_record = fopen(path, "wb");
    fputc(0, rig_record);
    sshc_opts_t o = opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_PASSWORD);
    sshc_password(c, "wrong");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_PASSWORD);
    sshc_password(c, "sesame");
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
    fclose(rig_record);
    rig_record = NULL;
    sshc_close(c);
}

TEST_MAIN(
    if (argc == 3 && !strcmp(argv[1], "--record")) {
        record(argv[2]);
        rig_server_stop();
        return test_failures != 0;
    }
    RUN(nothing_goes_out_about_the_user_before_the_host_key_is_accepted);
    RUN(a_password_is_asked_for_three_times);
    RUN(the_key_goes_first_and_the_password_after_it);
    RUN(with_nobody_to_ask_a_password_is_a_refusal);
    RUN(a_connection_lost_after_a_password_is_no_refusal);
    RUN(a_login_survives_a_transport_that_takes_little);
    RUN(too_little_memory_is_said);
    RUN(too_little_memory_for_new_keys_is_said);
    RUN(a_server_that_isnt_one_is_given_up);
    RUN(an_endless_stream_before_the_login_ends);
    RUN(a_session_needs_its_memory_first);
    RUN(it_can_be_closed_at_any_time);
    RUN(a_status_is_never_made_a_success);
    RUN(answers_that_arent_read_dont_pile_up);
    RUN(an_idle_session_is_tried_now_and_then);
    RUN(a_close_without_an_end_of_output_is_the_end);
    RUN(a_host_that_doesnt_hold_its_key_is_refused);
    RUN(a_new_exchange_of_keys_keeps_the_host_key);
    RUN(a_new_size_waits_for_the_new_keys);
    RUN(without_a_reader_the_end_is_still_seen);
    RUN(a_password_that_is_too_long_isnt_cut);
    rig_server_stop();
)

#else // against sshd

static sshc_target_t to;

static sshc_opts_t sshd_opts(const char *command) {
    snprintf(to.host, sizeof(to.host), "127.0.0.1");
    to.port = rig_port;
    sshc_opts_t o = {.to = &to, .user = rig_user(), .what = SSHC_EXEC, .command = command,
                     .pub = user_key.pub, .seed = seed};
    return o;
}

static bool start(const char *extra) {
    setup();
    if (!rig_sshd_start(extra))
        return false;
    rig_authorize(user_key.pub);
    return true;
}

typedef struct {
    size_t out, err;                        // bytes of each
    uint32_t sum;                           // of the output
    char head[64], err_head[64];
    int status;
    sshc_state_t end;
} result_t;

// Runs a command to its end, sending `in` bytes of 'x' first.
static result_t command(const char *line, size_t in) {
    result_t r = {0};
    sshc_opts_t o = sshd_opts(line);
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_READY);
    uint8_t buf[3000];
    char x[1000];
    memset(x, 'x', sizeof(x));
    uint64_t end = time_us_64() + 60000000;
    bool eof = false;
    while ((r.end = sshc_poll(c)) == SSHC_READY && time_us_64() < end) {
        size_t n, took = 0;
        bool err;
        while ((n = sshc_read(c, buf, sizeof(buf), &err)) > 0) {
            char *head = err ? r.err_head : r.head;
            size_t *count = err ? &r.err : &r.out;
            for (size_t i = 0; i < n; i++) {
                if (*count + i < 63)
                    head[*count + i] = (char)buf[i];
                if (!err)
                    r.sum = r.sum * 31 + buf[i];
            }
            *count += n;
        }
        if (in)
            in -= took = sshc_write(c, x, in < sizeof(x) ? in : sizeof(x));
        if (!in && !eof) {
            sshc_eof(c);
            eof = true;
        }
        if (!took && !sshc_more(c))
            usleep(100);
    }
    if (r.end == SSHC_FAILED)
        fprintf(stderr, "%s: %s\n", line, sshc_error(c));
    r.status = sshc_exit_status(c);
    sshc_close(c);
    CHECK_EQ(rig_open, 0);
    return r;
}

TEST(a_command_runs_and_its_status_comes_back) {
    CHECK(start(NULL));
    result_t r = command("echo hello; echo oops >&2; exit 3", 0);
    CHECK_EQ(r.end, SSHC_CLOSED);
    CHECK(!strcmp(r.head, "hello\n"));
    CHECK(!strcmp(r.err_head, "oops\n"));
    CHECK_EQ(r.status, 3);
    CHECK_EQ(command("true", 0).status, 0);
    CHECK_EQ(command("kill -9 $$", 0).status, -1);          // a signal: no status
}

TEST(output_larger_than_every_buffer_arrives_whole) {
    result_t r = command("head -c 3000000 /dev/zero | tr '\\0' a; head -c 300000 /dev/zero >&2", 0);
    CHECK_EQ(r.end, SSHC_CLOSED);
    CHECK_EQ(r.out, 3000000);
    CHECK_EQ(r.err, 300000);
    uint32_t sum = 0;
    for (int i = 0; i < 3000000; i++)
        sum = sum * 31 + 'a';
    CHECK_EQ(r.sum, sum);
    rig_write_max = 100;
    r = command("wc -c", 400000);
    rig_write_max = 0;
    CHECK_EQ(atoi(r.head), 400000);
    CHECK_EQ(r.status, 0);
}

TEST(a_new_exchange_of_keys_in_the_middle_loses_nothing) {
    CHECK(start("RekeyLimit 200K\n"));
    result_t r = command("cat; cat /dev/zero | head -c 1500000", 1000000);
    CHECK_EQ(r.end, SSHC_CLOSED);
    CHECK_EQ(r.out, 2500000);
    CHECK_EQ(r.status, 0);
}

TEST(the_host_key_is_the_one_asked_for) {
    CHECK(start(NULL));
    static const char *const names[] = {"host_ed25519", "host_ecdsa"};
    static const unsigned types[] = {KNOWN_ED25519, KNOWN_P256};
    for (int i = 0; i < 2; i++) {
        uint8_t blob[KNOWN_BLOB_MAX];
        size_t want = rig_host_blob(names[i], blob, sizeof(blob)), len;
        char algos[KNOWN_ALGOS_MAX];
        known_algos(types[i], algos);
        sshc_opts_t o = sshd_opts("true");
        o.algos = algos;
        sshc_t *c = open_ok(&o);
        CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_HOSTKEY);
        const uint8_t *key = sshc_host_key(c, &len);
        CHECK(len == want && !memcmp(key, blob, len));
        sshc_host_key_accept(c);
        CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_READY);
        sshc_close(c);
    }
    sshc_opts_t o = sshd_opts("true");
    o.algos = "ecdsa-sha2-nistp521";
    sshc_t *c = open_ok(&o);
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_FAILED);
    CHECK_ERROR(c, "no key of a type");
    sshc_close(c);
}

TEST(a_key_the_host_doesnt_know_is_refused) {
    rig_authorize(NULL);
    sshc_opts_t o = sshd_opts("true");
    sshc_t *c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_FAILED);
    CHECK_ERROR(c, "doesn't take this user's key");
    sshc_close(c);
    o.pub = NULL;
    c = open_ok(&o);
    CHECK_EQ(past_key(c), SSHC_FAILED);
    CHECK_ERROR(c, "wants a key, and there is none");
    sshc_close(c);
}

TEST(a_host_that_isnt_there_is_an_error) {
    sshc_opts_t o = sshd_opts("true");
    rig_sshd_stop();
    sshc_t *c = open_ok(&o);
    CHECK_EQ(leave(c, SSHC_CONNECTING), SSHC_FAILED);
    CHECK_ERROR(c, "connect");
    sshc_close(c);
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    if (!start(NULL)) {
        printf("no sshd to test against: skipped\n");
        return 77;
    }
    if (argc == 3 && !strcmp(argv[1], "--record")) {        // as test_sshc's: a key's login
        wolfssh_host_seed_reset(0);
        rig_record = fopen(argv[2], "wb");
        fputc(8, rig_record);
        result_t r = command("echo hello; echo oops >&2; exit 3", 0);
        fclose(rig_record);
        rig_record = NULL;
        return r.status != 3;
    }
    RUN(a_command_runs_and_its_status_comes_back);
    RUN(output_larger_than_every_buffer_arrives_whole);
    RUN(a_new_exchange_of_keys_in_the_middle_loses_nothing);
    RUN(the_host_key_is_the_one_asked_for);
    RUN(a_key_the_host_doesnt_know_is_refused);
    RUN(a_host_that_isnt_there_is_an_error);
    printf("%d checks, %d failures\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
#endif
