// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ends: what reaches a file when a program ends or the card is full, and two limits: a path's and the heap's.
// tests/libc.sh runs each part here and on the PC, and compares.

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static long size_of(const char *path) {
    struct stat st;
    return stat(path, &st) ? -1 : (long)st.st_size;
}

// On a board SOS opens no file that is being written a second time: said here, not found out by the next call.
static FILE *opened(const char *path, const char *how) {
    FILE *f = fopen(path, how);
    if (!f) {
        printf("%s, \"%s\": not opened, errno %d\n", path, how, errno);
        exit(9);
    }
    return f;
}

// Streams left open: all their data is in the files afterwards.
static int leave(int by_exit) {
    FILE *a = opened("a", "w"), *b = opened("b", "w"), *c = opened("c", "w"), *gone = opened("gone", "w");
    FILE *d = fdopen(open("d", O_WRONLY | O_CREAT | O_TRUNC, 0644), "w");
    fwrite("result", 1, 6, a);
    fclose(gone);
    fprintf(b, "line one\nline two");
    for (int i = 0; i < 1000; i++)
        fputc('x', c);
    fprintf(d, "%d", 12345);
    printf("%d", fflush(NULL));
    printf(" %ld %ld %ld %ld\n", size_of("a"), size_of("b"), size_of("c"), size_of("d"));
    fputs(", more", a);
    fputs("the end", d);
    if (by_exit)
        exit(4);
    return 4;
}

// "full" is /dev/full.
static void full(void) {
    static char x[400];
    static const int N[] = {1, 100, 255, 400};
    for (int i = 0; i < 4; i++) {
        FILE *f = opened("full", "w");
        fwrite(x, 1, (size_t)N[i], f);
        errno = 0;
        int r = fclose(f);
        printf("%d: %d %d\n", N[i], r, errno == ENOSPC || i == 3);
    }
    FILE *f = opened("full", "w");
    fprintf(f, "key=%s", "value");
    printf("fflush %d", fflush(f));
    printf(" %d\n", !!ferror(f));
    fseek(f, 0, SEEK_SET);
    fputs("k", f);
    printf("fseek %d\n", fseek(f, 0, SEEK_SET));
    fclose(f);
    f = opened("full", "w");
    setvbuf(f, NULL, _IONBF, 0);
    for (int i = 0; i < 2; i++) {
        int failed = fprintf(f, "%d", 5) < 0;
        printf("fprintf %d %d\n", failed, !!ferror(f));
    }
    f = opened("fine", "w");
    fprintf(f, "key=%s", "value");
    printf("fclose %d\n", fclose(f));
}

// 300 bytes in lines, in one piece, in two, or as bytes without a buffer, and whether anything said that they aren't all there.
static void pieces(char how) {
    static char all[300], own[158];     // musl keeps 8 bytes of a buffer for ungetc()
    FILE *f = opened("pieces", "w");
    for (int i = 0; i < 100; i++)
        sprintf(all + (size_t)i * 3, "%02d%c", i, i < 99 ? '\n' : '\0');
    all[299] = '\n';
    if (how == 'b')
        setvbuf(f, NULL, _IONBF, 0);
    if (how == 'p' || how == 'h')
        setvbuf(f, own, _IOFBF, sizeof own);
    if (how == 'p')
        printf("fwrite %d ", (int)fwrite(all, 1, sizeof all, f));
    else if (how == 'h') {
        fwrite(all, 1, 100, f);     // fits in the buffer, which the next one fills
        printf("fwrite %d ", (int)fwrite(all + 100, 1, 200, f));
    }
    else
        for (int i = 0; i < 300; i += how == 'b' ? 1 : 3) {
            if (how == 'b')
                fputc(all[i], f);
            else
                fprintf(f, "%.3s", all + i);
        }
    int error = !!ferror(f);
    if (how == 'r')
        rewind(f);
    errno = 0;
    int closed = fclose(f);
    printf("ferror %d fclose %d errno %d\n", error, closed, errno);
}

// The standard streams get other files, and a full file's stream one with room.
static void reopen(void) {
    char line[20] = "";
    FILE *f = opened("a", "w");
    fputs("from a\n", f);
    f = freopen("full", "w", f);
    fputs("lost", f);
    f = freopen("b", "w", f);
    fputs("in b", f);
    int error = ferror(f), closed = fclose(f);
    printf("%d %d ", error, closed);
    int in = freopen("a", "r", stdin) == stdin && fgets(line, sizeof line, stdin);
    printf("%d %s", in, line);
    fflush(stdout);
    if (freopen("c", "w", stdout) == stdout)
        printf("in c, %d", freopen("none/x", "r", stdin) == NULL);
    fprintf(stderr, " %d", fclose(stdout));
}

// In which order bytes come out that are printed and written: how stdout is buffered, and that stderr isn't.
static void order(void) {
    char line[20] = "";
    printf("one");
    write(1, "1", 1);
    printf(" two\nand");
    write(1, "2", 1);
    fputs("three", stdout);
    putchar('\n');
    write(1, "3", 1);
    fprintf(stderr, "%s%d", "err", 4);
    write(2, "4", 1);
    printf("Name: ");
    if (fgets(line, sizeof line, stdin))
        write(1, "5", 1);
    printf("%s", line);
    write(1, "6", 1);
}

// The standard streams can be closed, and one that isn't open takes nothing.
static void closed(void) {
    printf("line\n");
    int out = fclose(stdout), in = fclose(stdin);
    FILE *f = opened("a", "w");
    int again = freopen("none/x", "w", f) == NULL;
    fprintf(stderr, "%d %d %d\n", out, in, again);
    fprintf(stderr, "%d\n", freopen("none/x", "w", stderr) == NULL && fprintf(stderr, "x\n") < 0 && ferror(stderr));
}

static void path(void) {
    static char name[256];
    struct {
        char full[PATH_MAX];
        unsigned char guard[160];
    } s;
    memset(&s, '#', sizeof s);
    memset(name, 'a', 120);
    mkdir(name, 0755);
    name[120] = '/';
    memset(name + 121, 'b', 100);
    close(open(name, O_WRONLY | O_CREAT, 0644));
    char *r = realpath(name, s.full);
    int over = 0;
    for (unsigned i = 0; i < sizeof s.guard; i++)
        over += s.guard[i] != '#';
    printf("path %d %d\n", r && strlen(r) >= 222 && !strcmp(r + strlen(r) - 221, name), over);
    unlink(name);
    name[120] = '\0';
    rmdir(name);
}

// A block at the heap's end grows there, whatever is free behind it, and keeps what is in it. Once in a program: the
// heap never gets smaller again.
static void grow(unsigned behind) {
    unsigned char *a = malloc(450000), *b = behind ? malloc(behind) : NULL;
    memset(a, 7, 450000);
    free(b);
    unsigned char *r = realloc(a, 700000);
    int bad = !r;
    for (int k = 0; r && k < 450000; k++)
        bad |= r[k] != 7;
    if (r)
        memset(r, 9, 700000);
    unsigned char *more = malloc(1000);
    bad |= !more || (r && more < r + 700000 && more + 1000 > r);
    printf("grow %u: %d\n", behind, bad);
}

int main(int argc, char **argv) {
    const char *part = argc > 1 ? argv[1] : "";
    if (!strcmp(part, "return") || !strcmp(part, "exit"))
        return leave(part[0] == 'e');
    if (!strncmp(part, "pieces-", 7))
        pieces(part[7]);
    if (!strncmp(part, "grow", 4))
        grow((unsigned)atoi(part + 4));
    if (!strcmp(part, "reopen"))
        reopen();
    if (!strcmp(part, "order"))
        order();
    if (!strcmp(part, "closed"))
        closed();
    if (!strcmp(part, "rest")) {
        full();
        path();
    }
    return 0;
}
