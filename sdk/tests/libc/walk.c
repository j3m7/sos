// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// walk.c: 6000 calls of open(), dup(), dup2(), dup3(), F_DUPFD, close() and read() in an order that looks random and is
// always the same. Each answer is printed: it is the PC's too when the PC allows 64 files (ulimit -n 64).

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static unsigned seed = 12345;

static int any(int below) {
    seed = seed * 1103515245u + 12345u;
    return (int)(seed >> 16 & 0x7fff) % below;
}

static void close_all(void) {
    for (int fd = 3; fd < 64; fd++)
        close(fd);
}

int main(void) {
    static const char *const names[] = {"walk-a", "walk-b", "walk-c", "walk-d"};
    for (int i = 0; i < 4; i++) {
        int fd = open(names[i], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write(fd, "0123456789abcdefghij", 20);
        close(fd);
    }
    close_all();
    for (int step = 0; step < 6000; step++) {
        int what = any(10), a = any(70) - 2, b = any(70) - 2, r = 0;
        char c = '?';
        errno = 0;
        if (what < 3)
            r = open(names[a & 3], O_RDONLY);
        else if (what == 3)
            r = dup(a);
        else if (what == 4 && b != 1)
            r = dup2(a, b);
        else if (what == 5 && b != 1)
            r = dup3(a, b, 0);
        else if (what == 6)
            r = fcntl(a, F_DUPFD, b);
        else if (what > 6 && what < 9 && a > 2)
            r = close(a);
        else if (what == 9 && a > 2)
            r = (int)read(a, &c, 1);        // copies share the place
        int e = r < 0 ? errno : 0;
        printf("%d %d %d %d: %d %d %c\n", step, what, a, b, r, e, c);
        if (step % 1500 == 1499)
            close_all();
    }
    close_all();
    int n = 0, last = 0, fd;
    while ((fd = open(names[0], O_RDONLY)) >= 0)
        n++, last = fd;
    printf("%d %d %d\n", n, last, errno == EMFILE);     // all can be had again
    close_all();
    close(0), close(2);                                 // they lead to files by now, and SOS removes none that is open
    for (int i = 0; i < 4; i++)
        printf("%d", unlink(names[i]));
    printf("\n");
    return 0;
}
