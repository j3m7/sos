// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// screen <what>: a program that uses the screen calls wrongly, or ends badly with its screen open. For a board:
// whatever it does, the shell gets its terminal back and the firmware goes on.
//
//   calls   every wrong call, each with the answer it must get; prints what was wrong, or "calls: ok"
//   fault   reads address 0 with the screen open, after printing a last line
//   exit    ends with 3, the same
//   spin    a loop without a call
//   flood   draws as fast as it can, until a key: prints how many draws and how long the longest took
//   print   prints without a pause, until 200 KB are out
//
// tools/cc.sh <compiler's directory> --libc -O2 -Istart -I../src tests/screen.c -o out/screen; tests/screen.sh runs `calls`.

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "edit/taskscreen_abi.h"
#include "native/abi.h"
#include "screen.h"

static int call(int number, uintptr_t a, unsigned b, unsigned c) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}

static char wrong[600];
static unsigned char d[SOS_SCREEN_DATA + 8];
static uint32_t keys[70];

static void want(const char *what, int got, int expected) {
    if (got != expected && strlen(wrong) < sizeof wrong - 80)
        sprintf(wrong + strlen(wrong), "%s: %d, not %d\n", what, got, expected);
}

#define DRAW SOS_CALL_SCREEN_DRAW
#define KEY  SOS_CALL_SCREEN_KEY
#define OPEN SOS_CALL_SCREEN_OPEN
#define SRAM 0x20000000u

static int calls(void) {
    want("draw before open", call(DRAW, (uintptr_t)d, 5, 0), -SOS_EINVAL);
    want("key before open", call(KEY, (uintptr_t)keys, 100, 0), -SOS_EINVAL);
    want("close before open", call(SOS_CALL_SCREEN_CLOSE, 0, 0, 0), 0);
    want("open into the firmware", call(OPEN, SRAM, 4, 0), -SOS_EFAULT);
    void *volatile code = &&here;       // not `calls`: in a program in two parts that is a descriptor's address, in the data
here:
    want("open into its code", call(OPEN, (uintptr_t)code & ~3u, 4, 0), -SOS_EFAULT);
    want("open with 3 bytes", call(OPEN, (uintptr_t)keys, 3, 0), -SOS_EINVAL);
    want("open", call(OPEN, (uintptr_t)keys, 4, 0), 0);
    want("open again", call(OPEN, (uintptr_t)keys, 4, 0), -SOS_EBUSY);
    want("read", call(SOS_CALL_READ, 0, (unsigned)(uintptr_t)keys, 4), -SOS_EBUSY);
    want("draw from the firmware", call(DRAW, SRAM, 100, 0), -SOS_EFAULT);
    want("draw from 0", call(DRAW, 0, 100, 0), -SOS_EFAULT);
    want("draw around the end", call(DRAW, (uintptr_t)d, 0xfffffff0u, 0), -SOS_EFAULT);
    want("draw too long", call(DRAW, (uintptr_t)d, SOS_SCREEN_DATA + 1, 0), -SOS_EINVAL);
    want("draw of nothing", call(DRAW, (uintptr_t)d, 0, 0), -SOS_EINVAL);
    d[0] = 0x80;
    want("draw with an unknown flag", call(DRAW, (uintptr_t)d, 5, 0), -SOS_EINVAL);
    d[0] = SOS_SCREEN_DRAW_END;
    d[7] = d[8] = 0xff;
    want("a row past the end", call(DRAW, (uintptr_t)d, 100, 0), -SOS_EINVAL);
    memset(d, 0xff, sizeof d);
    d[0] = SOS_SCREEN_DRAW_END;
    d[7] = 0xf7, d[8] = 0x0f;                           // one row, number 65535, of 4087 bytes of rubbish
    want("a row far off", call(DRAW, (uintptr_t)d, SOS_SCREEN_DATA, 0), 0);
    d[5] = 2, d[6] = 0;
    want("a row of rubbish", call(DRAW, (uintptr_t)d, SOS_SCREEN_DATA, 0), 0);
    want("key into the firmware", call(KEY, SRAM, 100, 0), -SOS_EFAULT);
    want("key without room", call(KEY, (uintptr_t)keys, 7, 0), -SOS_EINVAL);
    want("key", call(KEY, (uintptr_t)keys, sizeof keys, 0), 0);
    want("close", call(SOS_CALL_SCREEN_CLOSE, 0, 0, 0), 0);
    want("close again", call(SOS_CALL_SCREEN_CLOSE, 0, 0, 0), 0);
    want("call 41", call(41, 0, 0, 0), -SOS_ENOSYS);
    for (int i = 0; i < 20; i++) {
        want("open and close", call(OPEN, (uintptr_t)keys, 4, 0), 0);
        want("open and close", call(SOS_CALL_SCREEN_CLOSE, 0, 0, 0), 0);
    }
    printf("%s", wrong[0] ? wrong : "calls: ok\n");
    return wrong[0] != 0;
}

static long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static int flood(void) {
    long n = 0, most = 0;
    long long from = now_us(), at = from, last = from;
    for (int key = 0; key != 'q'; n++) {
        for (int r = 1; r < 24; r++) {
            screen_row(r);
            screen_text(SCREEN_COLOR(1 + (n + r) % 7), "all of this row is drawn again and again, as fast as it goes ");
        }
        screen_show();
        long long t = now_us();
        if (t - at > most)
            most = (long)(t - at);
        at = t;
        if (n % 16 == 0)
            key = screen_key(0);
        last = t;
    }
    screen_close();
    printf("%ld draws in %ld ms, %ld us at most\n", n, (long)((last - from) / 1000), most);
    return 0;
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    if (!strcmp(what, "calls"))
        return calls();
    if (screen_open(NULL, NULL) < 0) {
        perror("hostile");
        return 1;
    }
    screen_row(0);
    screen_text(SCREEN_BOLD, "hostile ");
    screen_text(0, what);
    screen_show();
    if (!strcmp(what, "flood"))
        return flood();
    if (!strcmp(what, "spin"))
        for (volatile unsigned n = 0;; n++) {
        }
    if (!strcmp(what, "print"))
        for (int i = 0; i < 4000; i++)
            printf("a line of fifty bytes that nobody sees: %8d\n", i);
    printf("last words of %s\n", what);
    fflush(stdout);
    if (!strcmp(what, "fault"))
        return *(volatile int *)0;
    return !strcmp(what, "exit") ? 3 : 0;
}
