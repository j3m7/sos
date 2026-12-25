// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Every file call once, in the directory it is started in. "good", or the number of the first check that isn't.

#include "sos.h"

static int bad(int n) {
    char s[] = "bad 00\n";
    s[4] += n / 10;
    s[5] += n % 10;
    write(1, s, 7);
    return 1;
}

int main(void) {
    char b[320];
    long long at = 0;
    sos_stat_t st;
    if (mkdir("files.d", 0755)) return bad(1);
    int f = open("files.d/a", SOS_O_RDWR | SOS_O_CREAT | SOS_O_EXCL, 0600);
    if (f != SOS_FD_FIRST) return bad(2);
    if (write(f, "hello world", 11) != 11) return bad(3);
    if (seek(f, &at, SOS_SEEK_CUR) || at != 11) return bad(4);
    at = 6;
    if (seek(f, &at, SOS_SEEK_SET) || at != 6) return bad(5);
    if (read(f, b, sizeof b) != 5 || b[0] != 'w' || b[4] != 'd') return bad(6);
    if (read(f, b, sizeof b) != 0) return bad(7);
    at = 9000;                          // zeros are written behind it
    if (seek(f, &at, SOS_SEEK_SET) || write(f, "!", 1) != 1) return bad(8);
    if (sos_call(SOS_CALL_FSTAT, f, (int)&st, sizeof st, 0) != sizeof st || st.size != 9001) return bad(9);
    if (open("files.d/a", SOS_O_WRONLY, 0) != -SOS_EBUSY) return bad(10);
    if (close(f) || close(f) != -SOS_EBADF) return bad(11);
    if (rename("files.d/a", "files.d/b") || stat("files.d/a", &st) != -SOS_ENOENT) return bad(12);
    if (stat("files.d/b", &st) != sizeof st || (st.mode & 0777) != 0600) return bad(13);
    int d = opendir("files.d");
    if (d < 0) return bad(14);
    int n = sos_call(SOS_CALL_READDIR, d, (int)b, sizeof b, 0);
    sos_dirent_t *e = (sos_dirent_t *)b;
    if (n <= 0 || e->kind != SOS_DT_REG || b[e->name_at] != 'b' || b[e->name_at + 1]) return bad(15);
    if (sos_call(SOS_CALL_READDIR, d, (int)b, sizeof b, 0) != 0 || closedir(d)) return bad(16);
    if (rmdir("files.d") != -SOS_ENOTEMPTY) return bad(17);
    if (unlink("files.d/b") || rmdir("files.d")) return bad(18);
    write(1, "good\n", 5);
    return 0;
}
