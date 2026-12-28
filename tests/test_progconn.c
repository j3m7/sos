// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/progconn.c: a program's connections (docs/design/program-net.md §2), over tests/fake_tls.c. What a
// hostile program would ask is among it: handles of others and closed ones, structures cut short.

#include <string.h>

#include "fake_tls.h"
#include "native/abi.h"
#include "net/progconn.h"

#include "test.h"

static progconn_t p;
static uint8_t data[SOS_IO_MAX];
static openfiles_ans_t ans;
static uint64_t now, due;

static void fresh(void) {
    progconn_end(&p);
    memset(&p, 0, sizeof p);
    fake_tls_reset();
    now = 1000;
}

static bool served(uint32_t number, uint32_t a0, uint32_t a1, const void *from, uint32_t len) {
    openfiles_req_t r = { .number = number, .arg = { a0, a1 }, .len = len };
    if (from && len <= sizeof data)
        memcpy(data, from, len);
    CHECK(progconn_takes(&r));
    return progconn_serve(&p, &r, data, now, &ans, &due);
}

static int32_t call(uint32_t number, uint32_t a0, uint32_t a1, const void *from, uint32_t len) {
    CHECK(served(number, a0, a1, from, len));
    return ans.value;
}

static int32_t opens(const char *host, uint16_t flags) {
    sos_connect_t a = { .bytes = sizeof a, .port = 993, .flags = flags, .timeout_ms = 5000 };
    strncpy(a.host, host, sizeof a.host);
    return call(SOS_CALL_CONNECT, 0, 0, &a, sizeof a);
}

static int32_t reads(int32_t h, uint32_t n) { return call(SOS_CALL_READ, (uint32_t)h, n, NULL, 0); }
static int32_t writes(int32_t h, const char *s) { return call(SOS_CALL_WRITE, (uint32_t)h, 0, s, (uint32_t)strlen(s)); }

// One handle: what is ready, or -1 while it waits.
static int polls(int32_t h, uint16_t want, uint32_t ms) {
    sos_poll_t l = { .handle = h, .want = want, .got = 0xffff };
    if (!served(SOS_CALL_POLL, ms, 0, &l, sizeof l))
        return -1;
    if (ans.value < 0)
        return ans.value;
    CHECK_EQ(ans.len, sizeof l);
    memcpy(&l, data, sizeof l);
    CHECK_EQ(l.handle, h);
    CHECK_EQ(ans.value, l.got != 0);
    return l.got;
}

TEST(whose) {
    static const struct { uint32_t number, arg; bool ours; } S[] = {
        { SOS_CALL_CONNECT, 0, true }, { SOS_CALL_START_TLS, 3, true }, { SOS_CALL_CONN_INFO, 0, true },
        { SOS_CALL_POLL, 0, true }, { 45, 64, false }, { SOS_CALL_RANDOM, 64, false },
        { SOS_CALL_READ, 0, false }, { SOS_CALL_READ, 8, false }, { SOS_CALL_READ, 63, false },
        { SOS_CALL_READ, 64, true }, { SOS_CALL_READ, 65, true }, { SOS_CALL_READ, 66, false },
        { SOS_CALL_WRITE, 64, true }, { SOS_CALL_CLOSE, 65, true }, { SOS_CALL_CLOSE, 0xffffffff, false },
        { SOS_CALL_LSEEK, 64, false }, { SOS_CALL_FSTAT, 64, false },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++)
        CHECK_EQ(progconn_takes(&(openfiles_req_t){ .number = S[i].number, .arg = { S[i].arg } }), S[i].ours);
}

TEST(connect) {
    fresh();
    CHECK_EQ(opens("mail.example", SOS_CONN_TLS), SOS_CONN_FIRST);
    CHECK(!strcmp(fake_tls[0].host, "mail.example"));
    CHECK_EQ(fake_tls[0].port, 993);
    CHECK_EQ(fake_tls[0].timeout_ms, 5000);
    CHECK(!fake_tls[0].plain && !fake_tls[0].clear_first);
    CHECK_EQ(opens("b", SOS_CONN_CLEAR_FIRST), SOS_CONN_FIRST + 1);
    CHECK(!fake_tls[1].plain && fake_tls[1].clear_first);
    CHECK_EQ(opens("c", SOS_CONN_PLAIN), -SOS_EMFILE);
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_CONN_FIRST, 0, NULL, 0), 0);
    CHECK_EQ(opens("c", SOS_CONN_PLAIN), SOS_CONN_FIRST);
    CHECK(fake_tls[0].plain);
    progconn_end(&p);
    CHECK_EQ(fake_tls_closed, 3);
    fake_tls_none = true;
    CHECK_EQ(opens("d", SOS_CONN_TLS), -SOS_ENOMEM);
    fresh();

    struct { sos_connect_t a; uint8_t more[8]; } x;
    sos_connect_t good = { .bytes = sizeof good, .port = 1, .flags = SOS_CONN_TLS, .timeout_ms = 1, .host = "h" };
#define REFUSED(change, len) do { \
        memset(&x, 0, sizeof x); \
        x.a = good; \
        change; \
        CHECK_EQ(call(SOS_CALL_CONNECT, 0, 0, &x, len), -SOS_EINVAL); \
    } while (0)
    REFUSED(, 0);
    REFUSED(, sizeof good - 1);
    REFUSED(, sizeof good + 1);
    REFUSED(x.a.bytes = 0, sizeof good);
    REFUSED((x.a.bytes = sizeof x, x.more[7] = 1), sizeof x);
    REFUSED(x.a.port = 0, sizeof good);
    REFUSED(x.a.flags = 0, sizeof good);
    REFUSED(x.a.flags = 4, sizeof good);
    REFUSED(x.a.timeout_ms = 0, sizeof good);
    REFUSED(x.a.timeout_ms = SOS_CONN_TIMEOUT_MAX + 1, sizeof good);
    REFUSED(x.a.host[0] = 0, sizeof good);
    REFUSED(memset(x.a.host, 'h', sizeof x.a.host), sizeof good);
    REFUSED(memcpy(x.a.host, "a\x1b[1m", 6), sizeof good);
    REFUSED(memcpy(x.a.host, "a b", 4), sizeof good);
    CHECK_EQ(fake_tls_opened, 0);
    x.a = good;                         // a later form, with nothing new asked for
    x.a.bytes = sizeof x;
    memset(x.more, 0, sizeof x.more);
    CHECK_EQ(call(SOS_CALL_CONNECT, 0, 0, &x, sizeof x), SOS_CONN_FIRST);
}

TEST(not_open) {
    fresh();
    static const uint32_t CALLS[] = { SOS_CALL_READ, SOS_CALL_WRITE, SOS_CALL_CLOSE, SOS_CALL_START_TLS,
                                      SOS_CALL_CONN_INFO };
    for (size_t i = 0; i < 5; i++)
        CHECK_EQ(call(CALLS[i], SOS_CONN_FIRST, 4096, NULL, 0), -SOS_EBADF);
    static const uint32_t OTHERS[] = { 0, 3, 63, 66, 0x7fffffff, 0xffffffff };
    for (size_t i = 0; i < 6; i++) {
        CHECK_EQ(call(SOS_CALL_START_TLS, OTHERS[i], 0, NULL, 0), -SOS_EBADF);
        CHECK_EQ(polls((int32_t)OTHERS[i], SOS_POLL_READ, 0), -SOS_EBADF);
    }
}

TEST(reading) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    tls_conn_t *c = &fake_tls[0];
    CHECK_EQ(reads(h, 10), -SOS_EAGAIN);        // opening
    c->state = TLS_READY;
    CHECK_EQ(reads(h, 10), -SOS_EAGAIN);
    fake_tls_gives(c, "hello world");
    CHECK_EQ(reads(h, 0), 0);
    CHECK_EQ(reads(h, 5), 5);
    CHECK(ans.len == 5 && !memcmp(data, "hello", 5));
    CHECK_EQ(polls(h, SOS_POLL_READ, 0), SOS_POLL_READ);
    CHECK_EQ(polls(h, SOS_POLL_READ, 0), SOS_POLL_READ);    // it stays so until it is read
    c->then = TLS_CLOSED;
    CHECK_EQ(reads(h, 2), 2);
    CHECK_EQ(reads(h, 100), 4);
    CHECK(!memcmp(data, "orld", 4));
    CHECK(!ans.end);
    CHECK_EQ(reads(h, 100), 0);
    CHECK(ans.end);
    CHECK_EQ(writes(h, "x"), -SOS_EIO);
    CHECK_EQ(polls(h, SOS_POLL_READ, 100), SOS_POLL_READ);

    fresh();                                    // cut short: what came first, then the error
    h = opens("h", SOS_CONN_PLAIN);
    c->state = TLS_READY;
    fake_tls_gives(c, "half");
    c->then = TLS_FAILED;
    CHECK_EQ(polls(h, SOS_POLL_READ, 0), SOS_POLL_READ);
    c->state = TLS_FAILED;
    CHECK_EQ(polls(h, SOS_POLL_READ, 0), SOS_POLL_READ | SOS_POLL_FAILED);
    CHECK_EQ(reads(h, 100), 4);
    CHECK_EQ(reads(h, 100), -SOS_EIO);
    CHECK_EQ(polls(h, 0, 0), SOS_POLL_FAILED);

    fresh();                                    // more than is read ahead, in order and whole
    h = opens("h", SOS_CONN_TLS);
    c->state = TLS_READY;
    for (int i = 0; i < 300; i++)
        fake_tls_gives(c, (char[]){ (char)('a' + i % 26), (char)('A' + i % 7), '.', '\0' });
    size_t at = 0;
    while (polls(h, SOS_POLL_READ, 0) == SOS_POLL_READ) {
        int32_t n = reads(h, 100);
        CHECK(n > 0 && !memcmp(data, c->in + at, (size_t)n));
        at += (size_t)n;
    }
    CHECK_EQ(at, 900);
}

TEST(writing) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    tls_conn_t *c = &fake_tls[0];
    CHECK_EQ(writes(h, "early"), -SOS_EAGAIN);
    CHECK_EQ(polls(h, SOS_POLL_WRITE, 0), 0);
    c->state = TLS_READY;
    CHECK_EQ(polls(h, SOS_POLL_WRITE, 0), SOS_POLL_WRITE);
    CHECK_EQ(writes(h, ""), 0);
    c->room = 3;
    CHECK_EQ(writes(h, "abcdef"), 6);           // taken whole
    CHECK_EQ(c->sent_len, 3);
    CHECK_EQ(writes(h, "OTHER"), -SOS_EAGAIN);  // and TLS is given the same rest again
    CHECK_EQ(polls(h, SOS_POLL_WRITE, 0), 0);
    c->room = 1;
    progconn_tick(&p);
    CHECK_EQ(c->sent_len, 4);
    c->room = 100;
    CHECK_EQ(polls(h, SOS_POLL_WRITE, 0), SOS_POLL_WRITE);
    CHECK_EQ(writes(h, "ghi"), 3);
    CHECK(c->sent_len == 9 && !memcmp(c->sent, "abcdefghi", 9));
    CHECK_EQ(c->broken, 0);
    CHECK_EQ(call(SOS_CALL_WRITE, (uint32_t)h, 0, NULL, SOS_IO_MAX + 1), -SOS_EINVAL);
    c->room = 0;
    CHECK_EQ(writes(h, "lost"), 4);
    fake_tls_fails(c, "reset");
    CHECK_EQ(writes(h, "x"), -SOS_EIO);
    CHECK_EQ(polls(h, SOS_POLL_WRITE, 50), SOS_POLL_WRITE | SOS_POLL_FAILED);
}

TEST(waiting) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    tls_conn_t *c = &fake_tls[0];
    c->state = TLS_READY;
    CHECK_EQ(polls(h, SOS_POLL_READ, 20), -1);
    CHECK_EQ(due, 21000);
    now = 20999;                                // the time counts from the first look
    CHECK_EQ(polls(h, SOS_POLL_READ, 20), -1);
    CHECK_EQ(due, 21000);
    now = 21000;
    CHECK_EQ(polls(h, SOS_POLL_READ, 20), 0);
    CHECK_EQ(polls(h, SOS_POLL_READ, 20), -1);  // the next wait has its own
    CHECK_EQ(due, 41000);
    fake_tls_gives(c, "x");
    CHECK_EQ(polls(h, SOS_POLL_READ, 20), SOS_POLL_READ);
    CHECK_EQ(reads(h, 9), 1);
    CHECK_EQ(polls(h, SOS_POLL_READ, SOS_POLL_FOREVER), -1);
    CHECK_EQ(due, UINT64_MAX);
    now = UINT64_MAX / 2;
    CHECK_EQ(polls(h, SOS_POLL_READ, SOS_POLL_FOREVER), -1);
    fake_tls_fails(c, "gone");
    CHECK_EQ(polls(h, SOS_POLL_READ, SOS_POLL_FOREVER), SOS_POLL_READ | SOS_POLL_FAILED);

    // Two at once, and lists that are none.
    fresh();
    int32_t a = opens("a", SOS_CONN_TLS), b = opens("b", SOS_CONN_TLS);
    fake_tls[0].state = fake_tls[1].state = TLS_READY;
    fake_tls_gives(&fake_tls[1], "x");
    sos_poll_t l[9] = { { a, SOS_POLL_READ, 9 }, { b, SOS_POLL_READ, 9 }, { a, SOS_POLL_WRITE, 9 } };
    CHECK_EQ(call(SOS_CALL_POLL, 1000, 0, l, 3 * sizeof *l), 2);
    memcpy(l, data, 3 * sizeof *l);
    CHECK_EQ(l[0].got, 0);
    CHECK_EQ(l[1].got, SOS_POLL_READ);
    CHECK_EQ(l[2].got, SOS_POLL_WRITE);
    CHECK_EQ(call(SOS_CALL_POLL, 0, 0, l, 0), -SOS_EINVAL);
    CHECK_EQ(call(SOS_CALL_POLL, 0, 0, l, 7), -SOS_EINVAL);
    CHECK_EQ(call(SOS_CALL_POLL, 0, 0, l, sizeof l), -SOS_EINVAL);
    l[0].want = SOS_POLL_FAILED;
    CHECK_EQ(call(SOS_CALL_POLL, 0, 0, l, sizeof *l), -SOS_EINVAL);
}

// Each step of a handshake may take long: one a pass, whatever the program asks for meanwhile.
TEST(steps) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    tls_conn_t *c = &fake_tls[0];
    c->state = TLS_HANDSHAKE;
    sos_poll_t l[8];
    for (int i = 0; i < 8; i++)
        l[i] = (sos_poll_t){ h, SOS_POLL_READ | SOS_POLL_WRITE, 0 };
    CHECK(!served(SOS_CALL_POLL, 1000, 0, l, sizeof l));
    p.waiting = false;
    CHECK_EQ(reads(h, 10), -SOS_EAGAIN);
    CHECK_EQ(writes(h, "x"), -SOS_EAGAIN);
    CHECK_EQ(call(SOS_CALL_START_TLS, (uint32_t)h, 0, NULL, 0), -SOS_EINVAL);
    CHECK_EQ(call(SOS_CALL_CONN_INFO, (uint32_t)h, 4096, NULL, 0), sizeof(sos_conn_info_t));
    CHECK_EQ(c->steps, 0);
    progconn_tick(&p);
    CHECK_EQ(c->steps, 1);
}

// The server said why and went: the write that finds out doesn't take that along.
TEST(last_words) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    fake_tls[0].state = TLS_READY;
    fake_tls_gives(&fake_tls[0], "* BYE");
    fake_tls[0].gone = true;
    CHECK_EQ(writes(h, "NOOP"), 4);
    CHECK_EQ(reads(h, 100), 5);
    CHECK(!memcmp(data, "* BYE", 5));
    CHECK_EQ(reads(h, 100), -SOS_EIO);

    fresh();                                    // it has ended, which nobody has read yet: nothing is taken
    h = opens("h", SOS_CONN_PLAIN);
    fake_tls[0].state = TLS_READY;
    fake_tls[0].then = TLS_CLOSED;
    CHECK_EQ(writes(h, "x"), -SOS_EIO);
    CHECK_EQ(reads(h, 100), 0);
}

TEST(start_tls) {
    fresh();
    int32_t h = opens("h", SOS_CONN_CLEAR_FIRST);
    tls_conn_t *c = &fake_tls[0];
    CHECK_EQ(call(SOS_CALL_START_TLS, (uint32_t)h, 0, NULL, 0), -SOS_EINVAL);
    c->state = TLS_CLEAR;
    c->room = 0;
    CHECK_EQ(writes(h, "STARTTLS\r\n"), 10);
    CHECK_EQ(call(SOS_CALL_START_TLS, (uint32_t)h, 0, NULL, 0), -SOS_EAGAIN);
    c->room = 100;
    fake_tls_gives(c, "220 go\r\n");
    CHECK_EQ(polls(h, SOS_POLL_READ, 0), SOS_POLL_READ);
    CHECK_EQ(reads(h, 100), 8);
    CHECK_EQ(call(SOS_CALL_START_TLS, (uint32_t)h, 0, NULL, 0), 0);
    CHECK_EQ(c->state, TLS_HANDSHAKE);
    CHECK_EQ(polls(h, SOS_POLL_READ | SOS_POLL_WRITE, 0), 0);
    CHECK_EQ(writes(h, "x"), -SOS_EAGAIN);
    c->state = TLS_READY;
    CHECK_EQ(writes(h, "x"), 1);
    CHECK_EQ(call(SOS_CALL_START_TLS, (uint32_t)h, 0, NULL, 0), -SOS_EINVAL);

    for (int ahead = 0; ahead < 2; ahead++) {   // someone put bytes behind the answer: read ahead, or not yet
        fresh();
        h = opens("h", SOS_CONN_CLEAR_FIRST);
        c->state = TLS_CLEAR;
        fake_tls_gives(c, "220 go\r\nEVIL");
        if (ahead)
            CHECK_EQ(polls(h, SOS_POLL_READ, 0), SOS_POLL_READ);
        CHECK_EQ(reads(h, 8), 8);
        CHECK_EQ(call(SOS_CALL_START_TLS, (uint32_t)h, 0, NULL, 0), -SOS_EIO);
        CHECK_EQ(c->state, TLS_FAILED);
    }
}

TEST(info) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    tls_conn_t *c = &fake_tls[0];
    sos_conn_info_t i;
    static const struct { tls_state_t is; uint16_t told; } S[] = {
        { TLS_RESOLVING, SOS_CONN_OPENING }, { TLS_CONNECTING, SOS_CONN_OPENING }, { TLS_CLEAR, SOS_CONN_CLEAR },
        { TLS_HANDSHAKE, SOS_CONN_HANDSHAKE }, { TLS_READY, SOS_CONN_READY }, { TLS_CLOSED, SOS_CONN_ENDED },
        { TLS_FAILED, SOS_CONN_FAILED },
    };
    for (size_t k = 0; k < 7; k++) {
        c->state = S[k].is;
        CHECK_EQ(call(SOS_CALL_CONN_INFO, (uint32_t)h, 4096, NULL, 0), sizeof i);
        CHECK_EQ(ans.len, sizeof i);
        memcpy(&i, data, sizeof i);
        CHECK_EQ(i.state, S[k].told);
    }
    CHECK(i.bytes == sizeof i && !i.flags && !i.error[0]);
    c->stats = (tls_stats_t){ .tls12 = true, .dates_unchecked = true, .cert_known = true, .cert_subject = "h",
                              .cert_issuer = "/CN=R" };
    c->error = "a reason longer than the room there is for it: ................................................."
               ".............................................";
    CHECK_EQ(call(SOS_CALL_CONN_INFO, (uint32_t)h, 4096, NULL, 0), sizeof i);
    memcpy(&i, data, sizeof i);
    CHECK_EQ(i.flags, SOS_CONN_IS_TLS12 | SOS_CONN_DATES_UNCHECKED | SOS_CONN_CERT_KNOWN);
    CHECK(!strcmp(i.subject, "h") && !strcmp(i.issuer, "/CN=R"));
    CHECK_EQ(strlen(i.error), sizeof i.error - 1);
    CHECK_EQ(call(SOS_CALL_CONN_INFO, (uint32_t)h, 20, NULL, 0), 20);
    CHECK(!memcmp(data + 8, "a reason lo", 12));
    CHECK_EQ(call(SOS_CALL_CONN_INFO, (uint32_t)h, 8, NULL, 0), 8);
    CHECK_EQ(ans.len, 8);
    CHECK_EQ(call(SOS_CALL_CONN_INFO, (uint32_t)h, 7, NULL, 0), -SOS_EINVAL);
}

TEST(closing) {
    fresh();
    int32_t h = opens("h", SOS_CONN_TLS);
    tls_conn_t *c = &fake_tls[0];
    c->state = TLS_READY;
    c->room = 1;
    CHECK_EQ(writes(h, "bye"), 3);
    CHECK(!served(SOS_CALL_CLOSE, (uint32_t)h, 0, NULL, 0));
    CHECK_EQ(due, now + PROGCONN_CLOSE_US);
    c->room = 100;
    CHECK_EQ(call(SOS_CALL_CLOSE, (uint32_t)h, 0, NULL, 0), 0);
    CHECK(c->sent_len == 3 && !c->open);

    h = opens("h", SOS_CONN_TLS);               // a server that takes no more
    c->state = TLS_READY;
    c->room = 0;
    CHECK_EQ(writes(h, "bye"), 3);
    CHECK(!served(SOS_CALL_CLOSE, (uint32_t)h, 0, NULL, 0));
    now += PROGCONN_CLOSE_US;
    CHECK_EQ(call(SOS_CALL_CLOSE, (uint32_t)h, 0, NULL, 0), 0);
    CHECK(!c->open);
    CHECK_EQ(call(SOS_CALL_CLOSE, (uint32_t)h, 0, NULL, 0), -SOS_EBADF);
    CHECK_EQ(reads(h, 1), -SOS_EBADF);

    h = opens("h", SOS_CONN_TLS);               // nothing of the last one's is left in its place
    CHECK_EQ(polls(h, SOS_POLL_READ | SOS_POLL_WRITE, 0), 0);
    progconn_end(&p);
    CHECK_EQ(fake_tls_opened, fake_tls_closed);
}

TEST_MAIN(RUN(whose); RUN(connect); RUN(not_open); RUN(reading); RUN(writing); RUN(waiting); RUN(steps); RUN(last_words);
          RUN(start_tls); RUN(info);
          RUN(closing);)
