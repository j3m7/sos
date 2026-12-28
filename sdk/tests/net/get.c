// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// net-get <host> <path> [<port> [plain]]: a file over HTTPS, read and dropped: how many bytes came, how fast, and
// how often it asked core 0. For docs/design/program-net.md §10, step 2: `time native net-get...` beside `time
// fetch <url> - | wc -c`. Needs an image with the test commands, which has the calls.

#include "net/progconn_abi.h"
#include "sos.h"

static char buf[SOS_IO_MAX], text[1024];
static unsigned len;

static void add(const char *s) {
    while (*s && len < sizeof text)
        text[len++] = *s++;
}

static void number(unsigned long n) {
    char d[12];
    int i = sizeof d - 1;
    d[i] = 0;
    do
        d[--i] = (char)('0' + n % 10);
    while (n /= 10);
    add(d + i);
}

static void say(void) {
    write(1, text, len);
    len = 0;
}

static int fail(const char *what, int conn) {
    static sos_conn_info_t i;
    add("net-get: ");
    add(what);
    if (conn >= 0 && sos_call(SOS_CALL_CONN_INFO, conn, (int)&i, sizeof i, 0) > 0) {
        add(": ");
        add(i.error);
    }
    add("\n");
    say();
    return 1;
}

int main(int argc, char **argv) {
    static sos_connect_t to = { .bytes = sizeof to, .port = 443, .flags = SOS_CONN_TLS, .timeout_ms = 20000 };
    if (argc < 3 || argc > 5)
        return fail("usage: net-get <host> <path> [<port> [plain]]", -1);
    for (unsigned i = 0; argv[1][i]; i++) {
        if (i == sizeof to.host - 1)
            return fail("the host is too long", -1);
        to.host[i] = argv[1][i];
    }
    if (argc > 3) {
        to.port = 0;
        for (const char *s = argv[3]; *s >= '0' && *s <= '9'; s++)
            to.port = (uint16_t)(to.port * 10 + (*s - '0'));
    }
    if (argc > 4)
        to.flags = SOS_CONN_PLAIN;
    long long t0, t1, t2;
    clock_us(&t0);
    int c = sos_call(SOS_CALL_CONNECT, (int)&to, sizeof to, 0, 0);
    if (c < 0)
        return fail("no connection", -1);
    sos_poll_t on = { c, SOS_POLL_WRITE, 0 };
    unsigned long calls = 2, waits = 1, bytes = 0;
    if (sos_call(SOS_CALL_POLL, (int)&on, 1, 30000, 0) <= 0 || (on.got & SOS_POLL_FAILED))
        return fail("can't connect", c);
    add("GET ");
    add(argv[2]);
    add(" HTTP/1.1\r\nHost: ");
    add(argv[1]);
    add("\r\nUser-Agent: net-get\r\nConnection: close\r\n\r\n");
    if (len == sizeof text) {
        len = 0;
        return fail("the path is too long", -1);
    }
    int n = write(c, text, len);
    if (n != (int)len)
        return fail("can't ask", c);
    len = 0;
    clock_us(&t1);
    on.want = SOS_POLL_READ;
    int first = 1;
    for (;;) {
        n = read(c, buf, sizeof buf);
        calls++;
        if (n > 0) {
            if (first) {                // the status line
                for (int i = 0; i < n && i < 80 && buf[i] >= ' '; i++)
                    text[len++] = buf[i];
                add("\n");
                say();
                first = 0;
            }
            bytes += (unsigned long)n;
        } else if (!n) {
            break;
        } else if (n == -SOS_EAGAIN) {
            calls++;
            waits++;
            if (sos_call(SOS_CALL_POLL, (int)&on, 1, 30000, 0) <= 0)
                return fail("nothing came for 30 s", c);
        } else {
            return fail("cut short", c);
        }
    }
    clock_us(&t2);
    close(c);
    unsigned long open_ms = (unsigned long)((t1 - t0) / 1000), ms = (unsigned long)((t2 - t1) / 1000);
    number(bytes);
    add(" bytes with the header, connected in ");
    number(open_ms);
    add(" ms, read in ");
    number(ms);
    add(" ms, ");
    number(ms ? bytes / ms : 0);
    add(" KB/s; ");
    number(calls);
    add(" calls, ");
    number(waits);
    add(" of them waits\n");
    say();
    return 0;
}
