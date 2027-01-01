// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// less <file>, or <command> | less: a text a screen at a time, with libscreen's pager (sdk/view/libscreen.h), which has the keys.
// A file is read as it is looked at, whatever its size. What comes through a pipe is kept, KEEP bytes at most, and is there to
// read while more arrives. Without a terminal to show it on, the text goes on as it is, as `cat` has it.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "libscreen.h"
#include "native/abi.h"
#include "net/progconn_abi.h"

#define BLOCK 16384u
#define KEEP  (256u * 1024u)            // build.sh has the heap for it

// The pipe's text, in blocks that stay where they are, and behind it why it isn't all of it.
static char *block[KEEP / BLOCK];
static size_t kept;
static const char *note = "";
static bool live = true;                // more may come

static int call(int number, uintptr_t a, unsigned b, unsigned c) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}

static int fails(const char *what, const char *why) {
    fprintf(stderr, "less: %s%s%s\n", what, *what ? ": " : "", why);
    return 1;
}

static size_t from_file(void *ctx, size_t off, char *to, size_t n) {
    int fd = *(int *)ctx;
    size_t had = 0;
    ssize_t k = 0;
    if (lseek(fd, (off_t)off, SEEK_SET) < 0)
        return 0;
    while (had < n && (k = read(fd, to + had, n - had)) > 0)
        had += (size_t)k;
    return k < 0 ? 0 : had;
}

static size_t from_pipe(void *ctx, size_t off, char *to, size_t n) {
    (void)ctx;
    size_t had = 0, all = kept + strlen(note);
    if (off > all)
        return 0;
    if (n > all - off)
        n = all - off;
    while (had < n && off + had < kept) {
        size_t in = (off + had) % BLOCK, k = BLOCK - in < n - had ? BLOCK - in : n - had;
        k = k < kept - off - had ? k : kept - off - had;
        memcpy(to + had, block[(off + had) / BLOCK] + in, k);
        had += k;
    }
    if (had < n)
        memcpy(to + had, note + (off + had - kept), n - had);
    return n;
}

static bool room(void) {
    char **b = &block[kept / BLOCK];
    return *b || (*b = malloc(BLOCK)) != NULL;
}

static void no_more(const char *why) {
    live = false;
    note = why;
}

// One read of the pipe. It waits if nothing is there.
static void take(void) {
    char more;
    bool full = kept == KEEP;
    if (!full && !room())
        return no_more("\n[cut here: not enough memory for the rest]\n");
    ssize_t k = full ? read(STDIN_FILENO, &more, 1) : read(STDIN_FILENO, block[kept / BLOCK] + kept % BLOCK, BLOCK - kept % BLOCK);
    if (k <= 0)
        return no_more(k ? "\n[cut here: the rest couldn't be read]\n" : "");
    if (full)
        return no_more("\n[cut here: less takes 256 KB at most]\n");
    kept += (size_t)k;
}

// What is there by now, a block's worth at most, so that a command with many short lines isn't drawn at each.
static void take_ready(void) {
    size_t before = kept;
    sos_poll_t in = { .handle = SOS_POLL_INPUT, .want = SOS_POLL_READ };
    do
        take();
    while (live && kept - before < BLOCK && call(SOS_CALL_POLL, (uintptr_t)&in, 1, 0) > 0);
}

// Waits for a key or the pipe: is it the pipe?
static int piped_in(void) {
    sos_poll_t on[2] = { { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ }, { .handle = SOS_POLL_INPUT, .want = SOS_POLL_READ } };
    int n = call(SOS_CALL_POLL, (uintptr_t)on, 2, SOS_POLL_FOREVER);
    return n < 0 ? n : on[1].got != 0;
}

static int shows(ui_pager *p) {
    bool stopped = false;
    for (;;) {
        int did = ui_pager_next(p, live ? 0 : -1);
        if (did == UI_QUIT)
            return 0;
        if (did == UI_FAILED)
            return -1;
        if (did == UI_KEY) {            // Ctrl-C: the command first, then the pager
            if (!live)
                return 0;
            stopped = true, no_more("");
        } else if (live && did == UI_IDLE && !ui_screen_busy(ui_pager_screen(p))) {
            int n = piped_in();
            if (n < 0)
                return errno = -n, -1;
            if (!n)
                continue;
            take_ready();
            ui_pager_grew(p, kept + strlen(note));
        } else {
            continue;
        }
        if (!live) {
            ui_pager_complete(p);
            if (stopped)
                ui_pager_message(p, "stopped");
        }
    }
}

static int writes(const char *b, size_t n) {
    while (n) {
        ssize_t k = write(STDOUT_FILENO, b, n);
        if (k <= 0)
            return -1;
        b += k;
        n -= (size_t)k;
    }
    return 0;
}

// Nowhere to show it: on it goes. block[0] has what came from the pipe so far.
static int passes_on(int fd, const char *name) {
    if (!block[0] && !(block[0] = malloc(BLOCK)))
        return fails("", "not enough memory");
    ssize_t k = (ssize_t)kept;
    do
        if (writes(block[0], (size_t)k) < 0)
            return fails("output", strerror(errno));
    while ((k = read(fd, block[0], BLOCK)) > 0);
    return k ? fails(fd ? name : "", strerror(errno)) : 0;
}

int main(int argc, char **argv) {
    static const int ctrl_c[] = { 0x03, 0 };
    const char *name = argc == 2 ? argv[1] : "less";
    int fd = STDIN_FILENO;
    ui_text text = { .size = sizeof text, .ctx = &fd };
    if (argc == 1 && !isatty(STDIN_FILENO)) {
        take();                         // before there is a screen: nothing may come for long, and Ctrl-C is the line's until then
        if (!kept)
            return *note ? fails("", "what was piped in can't be read") : (fputs("less: no output\n", stderr), 0);
        text.read = from_pipe;
        text.length = kept + strlen(note);
        text.growing = live;
    } else {
        struct stat st;
        if (argc != 2 || !*name)
            return fputs("usage: less <file>\n       <command> | less\n", stderr), 2;
        fd = open(name, O_RDONLY);
        if (fd < 0 || fstat(fd, &st) < 0)
            return fails(name, strerror(errno));
        if (S_ISDIR(st.st_mode))
            return fails(name, "is a directory");
        if ((uint64_t)st.st_size > SIZE_MAX)
            return fails(name, "too big for the pager");
        live = false;
        text.read = from_file;
        text.length = (size_t)st.st_size;
    }
    ui_pager *p = ui_pager_new(name, &text, NULL, text.growing ? ctrl_c : NULL);
    if (!p)
        return fails("", errno == ENOMEM ? "not enough memory" : strerror(errno));
    if (ui_open() < 0)
        return errno == ENOTTY ? passes_on(fd, name) : fails("screen", strerror(errno));
    int r = shows(p), e = errno;
    ui_close();
    return r < 0 ? fails("screen", strerror(e)) : 0;
}
