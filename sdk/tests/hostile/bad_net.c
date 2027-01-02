// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with "bad_net: ok". The calls on connections (net/progconn_abi.h) asked wrongly, then one connection to
// a server, left open at the end: it needs the network. With `forever`, a wait that nothing ends: for Ctrl-C. An image
// without these calls gets "no such calls here".

#include "net/progconn_abi.h"
#include "sos.h"

static int bad;

static void want(int number, int a, int b, int c, int answer) {
    char line[] = "call 00: a wrong answer\n";
    if (sos_call(number, a, b, c, 0) == answer)
        return;
    line[5] = (char)('0' + number / 10);
    line[6] = (char)('0' + number % 10);
    write(1, line, sizeof line - 1);
    bad = 1;
}

int main(int argc, char **argv) {
    static sos_connect_t to = { .bytes = sizeof to, .port = 443, .flags = SOS_CONN_TLS, .timeout_ms = 20000,
                                .host = "ftp.debian.org" };    // it leaves a silent client alone for 40 s and more
    static sos_poll_t l[SOS_POLL_MAX + 1];
    static char some[16];
    (void)argv;
    if (sos_call(SOS_CALL_RANDOM, (int)some, sizeof some, 0, 0) == -SOS_ENOSYS) {
        write(1, "no such calls here\n", 19);
        return 2;
    }
    static const unsigned AT[] = { 0, 0x10000000, 0x20000000, 0x40000000, 0x11000000, 0xfffffff0 };
    for (unsigned i = 0; i < sizeof AT / sizeof *AT; i++) {
        want(SOS_CALL_CONNECT, (int)AT[i], sizeof to, 0, -SOS_EFAULT);
        want(SOS_CALL_CONN_INFO, SOS_CONN_FIRST, (int)AT[i], 300, -SOS_EFAULT);
        want(SOS_CALL_POLL, (int)AT[i], 2, 0, -SOS_EFAULT);
        want(SOS_CALL_RANDOM, (int)AT[i], 32, 0, -SOS_EFAULT);
        want(SOS_CALL_RANDOM_KEY, (int)AT[i], 32, 0, -SOS_EFAULT);
    }
    want(SOS_CALL_POLL, (int)l, 0, 0, -SOS_EINVAL);
    want(SOS_CALL_POLL, (int)l, SOS_POLL_MAX + 1, 0, -SOS_EINVAL);
    want(SOS_CALL_POLL, (int)l, 0x20000001, 0, -SOS_EINVAL);
    want(SOS_CALL_CONNECT, (int)&to, sizeof to - 1, 0, -SOS_EINVAL);
    to.flags = 0;
    want(SOS_CALL_CONNECT, (int)&to, sizeof to, 0, -SOS_EINVAL);
    to.flags = SOS_CONN_TLS;
    to.port = 0;
    want(SOS_CALL_CONNECT, (int)&to, sizeof to, 0, -SOS_EINVAL);
    to.port = 443;
    to.timeout_ms = SOS_CONN_TIMEOUT_MAX + 1;
    want(SOS_CALL_CONNECT, (int)&to, sizeof to, 0, -SOS_EINVAL);
    to.timeout_ms = 20000;
    static const int NONE[] = { SOS_CONN_FIRST, SOS_CONN_FIRST + 1, SOS_CONN_FIRST + 2, 0, -1, 0x7fffffff };
    for (unsigned i = 0; i < sizeof NONE / sizeof *NONE; i++) {
        want(SOS_CALL_START_TLS, NONE[i], 0, 0, -SOS_EBADF);
        l[0].handle = NONE[i];                          // -1 is the open screen's keys: they can only be read,
        l[0].want = 0;                                  // and there is no screen
        want(SOS_CALL_POLL, (int)l, 1, 1000, NONE[i] == SOS_POLL_KEYS ? -SOS_EINVAL : -SOS_EBADF);
        l[0].want = SOS_POLL_READ;
        want(SOS_CALL_POLL, (int)l, 1, 1000, -SOS_EBADF);
    }
    want(SOS_CALL_CLOSE, SOS_CONN_FIRST, 0, 0, -SOS_EBADF);
    int c = sos_call(SOS_CALL_CONNECT, (int)&to, sizeof to, 0, 0);
    if (c != SOS_CONN_FIRST)
        bad = 1;
    want(SOS_CALL_START_TLS, c, 0, 1, -SOS_EINVAL);     // a word that isn't known
    want(SOS_CALL_START_TLS, c, 0, 0, -SOS_EINVAL);     // it isn't that kind
    for (int i = 0; i < SOS_POLL_MAX; i++)              // one asked after eight times
        l[i] = (sos_poll_t){ c, SOS_POLL_READ, 0 };
    want(SOS_CALL_POLL, (int)l, SOS_POLL_MAX, 5000, 0);     // the server waits for us: the time ends it
    static sos_conn_info_t is;
    if (sos_call(SOS_CALL_CONN_INFO, c, (int)&is, sizeof is, 0) != sizeof is || is.state != SOS_CONN_READY) {
        write(1, "bad_net: not connected in 5 s\n", 30);
        return 1;
    }
    l[0].want = 8;
    want(SOS_CALL_POLL, (int)l, 1, 0, -SOS_EINVAL);
    l[0].want = SOS_POLL_READ;
    if (argc > 1) {
        write(1, "waiting for Ctrl-C\n", 19);
        sos_call(SOS_CALL_POLL, (int)l, SOS_POLL_MAX, -1, 0);
        bad = 1;                                        // the server ended it: too late for the test
    }
    write(1, bad ? "bad_net: wrong\n" : "bad_net: ok\n", bad ? 15 : 12);
    return bad;
}
