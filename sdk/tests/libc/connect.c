// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// connect.c: a connection's handle in read(), write() and close(). What is sent comes back (connect.py).

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "net/progconn_abi.h"

static int call(int number, const void *a, int b, int c) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r3 __asm__("r3") = 0;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return r0;
}

int main(void) {
    sos_connect_t to = { .bytes = sizeof to, .port = 7, .flags = 3, .timeout_ms = 10000, .host = "echo.example" };
    int c = call(SOS_CALL_CONNECT, &to, sizeof to, 0), n = 0, sent;
    sos_poll_t wait = { .handle = c, .want = SOS_POLL_WRITE };
    char text[8] = "";

    while ((sent = write(c, "hello\n", 6)) < 0 && errno == EAGAIN)
        call(SOS_CALL_POLL, &wait, 1, 1000);
    wait.want = SOS_POLL_READ;
    while (n < 6) {
        int r = read(c, text + n, 6 - n);
        if (r > 0)
            n += r;
        else if (!r || errno != EAGAIN)
            break;
        else
            call(SOS_CALL_POLL, &wait, 1, 1000);
    }
    text[strcspn(text, "\n")] = 0;
    printf("%d %d %s", sent, n, text);
    printf(" %d", close(c));
    int again = close(c);
    printf(" %d\n", again < 0 && errno == EBADF);
    return 0;
}
