// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// marks <file that isn't the user's> <directory where anybody may write>: tries to have SOS remove or change what the
// program didn't make. Must end with: "held", status 0, and the file is still there.

#include "sos.h"

static int length(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

int main(int argc, char **argv) {
    static char mine[256], again[256];
    sos_stat_t st;
    int bad = argc != 3 || length(argv[2]) > 200;
    if (bad)
        return 2;
    const char *theirs = argv[1];
    int n = length(theirs), m = length(argv[2]), marked = SOS_O_WRONLY | SOS_O_UNFINISHED;
    for (int i = 0; i < m; i++)
        mine[i] = again[i] = argv[2][i];
    for (int i = 0; i < 8; i++)
        mine[m + i] = "/marks.a"[i], again[m + i] = "/marks.b"[i];
    // A mark on a file that is there.
    bad |= open(theirs, marked, 0) >= 0;
    bad |= open(theirs, marked | SOS_O_CREAT, 0) >= 0;
    bad |= open(theirs, marked | SOS_O_CREAT | SOS_O_EXCL, 0600) >= 0;
    for (int how = 0; how < 3; how++)
        bad |= sos_call(SOS_CALL_KEEP, (int)theirs, n, how, 0) >= 0;
    bad |= sos_call(SOS_CALL_RENAME_AS, (int)theirs, n, (int)mine, (m + 8) | SOS_RENAME_MINE) >= 0;
    bad |= sos_call(SOS_CALL_RENAME_AS, (int)theirs, n, (int)mine, (m + 8) | SOS_RENAME_NEW) >= 0;
    // Its mode, with the right identity.
    if (stat(theirs, &st) >= 0) {
        sos_attr_if_t a = { st.ino, st.gen, st.card, 0777, 0, SOS_UTIME_OMIT, 0 };
        bad |= sos_call(SOS_CALL_SETATTR_IF, (int)theirs, n, (int)&a, sizeof a) >= 0;
        a.mode = 0;
        a.flags = SOS_ATTR_NARROW;
        bad |= sos_call(SOS_CALL_SETATTR_IF, (int)theirs, n, (int)&a, sizeof a) >= 0;
    }
    // The mode of a file of its own.
    int own = open(again, SOS_O_RDWR | SOS_O_CREAT, 0644);
    bad |= sos_call(SOS_CALL_TAKE_PERM, (int)theirs, n, own, 0) >= 0;
    close(own);
    unlink(again);
    // Gone, with the right identity.
    if (stat(theirs, &st) >= 0) {
        sos_file_is_t is = { st.ino, st.gen, st.card };
        bad |= sos_call(SOS_CALL_UNLINK_IF, (int)theirs, n, (int)&is, sizeof is) >= 0;
    }
    // One of its own over theirs, and the other way round: no mark moves to theirs.
    int f = open(mine, marked | SOS_O_CREAT | SOS_O_EXCL, 0600);
    bad |= f < 0;
    close(f);
    bad |= rename(mine, theirs) >= 0;
    bad |= rename(theirs, mine) >= 0;
    // Theirs takes no mode of its own file, and a third file is never looked for outside the new name's directory.
    static char two[264];
    for (int i = 0; i < m + 8; i++)
        two[i] = again[i];
    for (int i = 0; i < 7; i++)
        two[m + 8 + i] = "marks.a"[i];
    bad |= sos_call(SOS_CALL_RENAME_AS, (int)theirs, n, (int)two, (m + 8) | SOS_RENAME_PERM(7)) >= 0;
    two[m + 8] = '/';
    bad |= sos_call(SOS_CALL_RENAME_AS, (int)mine, m + 8, (int)two, (m + 8) | SOS_RENAME_PERM(7)) >= 0;
    // It stays unfinished, and this one too: both must be gone afterwards.
    f = open(again, marked | SOS_O_CREAT | SOS_O_EXCL, 0600);
    bad |= f < 0;
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
}
