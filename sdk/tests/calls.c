// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// calls <empty directory>: the calls about files, many times over, for calls-board.py. Exit status 0: each did what it
// should. What it made is removed again.
#include "sos.h"

static char buf[SOS_IO_MAX], path[300], other[300];

static char *put(char *to, const char *s) {
    while (*s)
        *to++ = *s++;
    *to = 0;
    return to;
}

static void name(char *to, const char *dir, const char *kind, int n) {
    to = put(put(put(to, dir), "/"), kind);
    *to++ = '0' + n / 100 % 10;
    *to++ = '0' + n / 10 % 10;
    *to++ = '0' + n % 10;
    *to = 0;
}

static int bad(const char *what) {
    char *end = put(put(buf, what), " failed\n");
    write(2, buf, end - buf);
    return 1;
}

int main(int argc, char **argv) {
    sos_stat_t st;
    long long at;
    if (argc != 2)
        return bad("usage: calls <directory>:");
    const char *dir = argv[1];
    // A file of 2 MB, written, read, read here and there, and removed: the last one frees all its blocks.
    name(path, dir, "big", 0);
    int f = open(path, SOS_O_RDWR | SOS_O_CREAT | SOS_O_TRUNC, 0644);
    if (f < 0)
        return bad("open");
    for (int i = 0; i < 512; i++)
        if (write(f, buf, sizeof buf) != sizeof buf)
            return bad("write");
    if (sos_call(SOS_CALL_FSYNC, f, 0, 0, 0) < 0)
        return bad("fsync");
    at = 0;
    if (seek(f, &at, SOS_SEEK_SET) < 0)
        return bad("lseek");
    for (int i = 0; i < 512; i++)
        if (read(f, buf, sizeof buf) != sizeof buf)
            return bad("read");
    for (int i = 0; i < 200; i++) {
        at = (long long)(i * 7919 % 512) * 4096 + 100;
        if (seek(f, &at, SOS_SEEK_SET) < 0 || read(f, buf, 100) != 100)
            return bad("read here and there");
    }
    close(f);
    // Small files, each written, synced, looked at, renamed.
    for (int i = 0; i < 100; i++) {
        name(path, dir, "a", i);
        name(other, dir, "b", i);
        f = open(path, SOS_O_WRONLY | SOS_O_CREAT, 0644);
        if (f < 0 || write(f, path, 50) != 50 || (i % 10 == 0 && sos_call(SOS_CALL_FSYNC, f, 0, 0, 0) < 0) || close(f) < 0)
            return bad("a small file");
        if (stat(path, &st) < 0 || rename(path, other) < 0)
            return bad("stat, rename");
    }
    // The same onto a name that is there: the file behind it goes.
    for (int i = 0; i < 20; i++) {
        name(path, dir, "a", i);
        name(other, dir, "b", i);
        f = open(path, SOS_O_WRONLY | SOS_O_CREAT, 0644);
        if (f < 0 || write(f, path, 50) != 50 || sos_call(SOS_CALL_FSTAT, f, (int)&st, sizeof st, 0) < 0 || close(f) < 0)
            return bad("a second small file");
        int n = put(buf, path) - buf;
        if (sos_call(SOS_CALL_ACCESS, (int)path, n, SOS_R_OK, 0) < 0 || sos_call(SOS_CALL_CHMOD, (int)path, n, 0600, 0) < 0)
            return bad("access, chmod");
        if (rename(path, other) < 0)
            return bad("rename onto a file");
    }
    for (int round = 0; round < 5; round++) {
        int d = opendir(dir), n = 0;
        if (d < 0)
            return bad("opendir");
        while (sos_call(SOS_CALL_READDIR, d, (int)buf, sizeof buf, 0) > 0)
            n++;                        // each has as many names as fit
        closedir(d);
        if (!n)
            return bad("readdir");
    }
    for (int i = 0; i < 20; i++) {
        name(path, dir, "d", i);
        if (mkdir(path, 0755) < 0 || rmdir(path) < 0)
            return bad("mkdir, rmdir");
    }
    for (int i = 0; i < 100; i++) {
        name(other, dir, "b", i);
        if (unlink(other) < 0)
            return bad("unlink");
    }
    name(path, dir, "big", 0);
    if (unlink(path) < 0)
        return bad("unlink of the big one");
    return 0;
}
