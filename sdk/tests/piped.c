// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Two programs in a line, the second with the whole screen: `piped write 100000 | piped view`.
//
//   write <bytes> [<ms>]   that many bytes of a pattern; with a time between each 1000
//   view                   counts and checks them as they come, in a full screen. Keys: h leaves the pipe alone, g goes on,
//                          q ends it; the count is printed then, and Ctrl-C counts as a key too
//   copy                   the same without a screen, and passes them on
//
// Built as tests/screen.c is; tests/piped.sh runs it in the emulator.

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "edit/taskscreen_abi.h"
#include "native/abi.h"
#include "net/progconn_abi.h"
#include "screen.h"

static int call(int number, uintptr_t a, unsigned b, unsigned c) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}

static char buf[1000];
static long got, wrong;

static char pattern(long i) { return (char)('a' + (i + i / 1000) % 26); }

static void check(int n) {
    for (int i = 0; i < n; i++, got++)
        wrong += buf[i] != pattern(got);
}

static int writes(long bytes, int ms) {
    for (long at = 0; at < bytes;) {
        int n = bytes - at < 1000 ? (int)(bytes - at) : 1000;
        for (int i = 0; i < n; i++)
            buf[i] = pattern(at + i);
        for (int done = 0; done < n;) {
            int w = (int)write(1, buf + done, (size_t)(n - done));
            if (w <= 0)
                return 1;
            done += w;
        }
        at += n;
        if (ms)
            usleep((unsigned)ms * 1000);
    }
    return 0;
}

static int copies(void) {
    int n;
    while ((n = (int)read(0, buf, sizeof buf)) > 0) {
        check(n);
        if (write(1, buf, (size_t)n) != n)
            return 1;
    }
    fprintf(stderr, "copy: %ld bytes, %ld wrong%s\n", got, wrong, n < 0 ? ", cut" : "");
    return wrong || n < 0;
}

static void show(const char *state, int keys) {
    static unsigned char d[100] = { SOS_SCREEN_DRAW_END };
    int n = snprintf((char *)d + 9, sizeof d - 9, "%s %ld bytes, %ld wrong, %d keys", state, got, wrong, keys);
    d[7] = (unsigned char)n;
    call(SOS_CALL_SCREEN_DRAW, (uintptr_t)d, (unsigned)(9 + n), 0);
}

static int views(void) {
    uint32_t keys[70];
    const char *state = "reads";
    int hold = 0, over = 0, count = 0, failed = 0, n = call(SOS_CALL_SCREEN_OPEN, (uintptr_t)keys, 4, 0);
    if (n) {
        fprintf(stderr, "view: no screen: %d\n", -n);
        return 2;
    }
    for (;;) {
        show(state, count);
        sos_poll_t on[2] = { { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ }, { .handle = SOS_POLL_INPUT, .want = SOS_POLL_READ } };
        n = call(SOS_CALL_POLL, (uintptr_t)on, hold || over ? 1 : 2, SOS_POLL_FOREVER);
        if (n < 1) {
            failed = n;
            break;
        }
        if (!hold && !over && on[1].got) {
            n = call(SOS_CALL_READ, 0, (unsigned)(uintptr_t)buf, sizeof buf);
            if (n > 0)
                check(n);
            else
                over = 1, state = n ? "cut" : "end";
        }
        if (on[0].got) {
            n = call(SOS_CALL_SCREEN_KEY, (uintptr_t)keys, sizeof keys, 0);
            int quit = 0;
            for (int i = 0; i < n; i++, count++) {
                int k = (int)keys[i + 1];
                quit |= k == 'q';
                if ((k == 'h' || k == 'g') && !over)
                    hold = k == 'h', state = hold ? "holds" : "reads";
            }
            if (quit)
                break;
        }
    }
    call(SOS_CALL_SCREEN_CLOSE, 0, 0, 0);
    printf("view: %s %ld bytes, %ld wrong, %d keys\n", state, got, wrong, count);
    if (failed)
        fprintf(stderr, "view: the wait: %d\n", failed);
    return wrong || failed;
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "write"))
        return writes(atol(argv[2]), argc > 3 ? atoi(argv[3]) : 0);
    if (argc == 2 && !strcmp(argv[1], "view"))
        return views();
    if (argc == 2 && !strcmp(argv[1], "copy"))
        return copies();
    fprintf(stderr, "usage: piped write <bytes> [<ms>] | view | copy\n");
    return 2;
}
