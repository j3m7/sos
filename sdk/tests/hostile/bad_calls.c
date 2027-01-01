// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "held", status 0: every call with a span that isn't its own is refused.

#include "sos.h"

int main(void) {
    static const unsigned at[] = {0, 0x10000000, 0x20000000, 0x40000000, 0xe000ed00, 0xfffffffc};
    static char own[8];
    static const char fixed[8] = "fixed";
    int bad = 0;
    int f = open("bad_calls.tmp", SOS_O_RDWR | SOS_O_CREAT, 0600);
    if (f < 0 || write(f, "12345678", 8) != 8)
        return 2;
    for (int i = 0; i < 6; i++) {
        int a = (int)at[i];
        long long zero = 0;
        seek(f, &zero, SOS_SEEK_SET);
        bad |= sos_call(SOS_CALL_READ, f, a, 8, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_WRITE, f, a, 8, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_LSEEK, f, a, 0, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_FSTAT, f, a, 40, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_OPEN, a, 8, 0, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_STAT, a, 8, (int)own, 40) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_STAT, (int)"x", 1, a, 40) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_RENAME, (int)"x", 1, a, 8) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_READDIR, 0, a, 400, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_READ, 0, a, 8, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_GETCWD, a, 300, 0, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_TIME, a, 0, 0, 0) != -SOS_EFAULT;
        bad |= sos_call(SOS_CALL_CLOCK, a, 0, 0, 0) != -SOS_EFAULT;
    }
    bad |= sos_call(SOS_CALL_READ, f, (int)own, 0x7fffffff, 0) != -SOS_EFAULT;
    void *volatile code = &&here;       // not `main`: with -mfdpic that is a descriptor's address, in the data
    long long start = 0;
    seek(f, &start, SOS_SEEK_SET);
here:
    bad |= sos_call(SOS_CALL_READ, f, (int)((unsigned)code & ~3u), 8, 0) != -SOS_EFAULT;  // its code: not to be written
    bad |= sos_call(SOS_CALL_READ, f, (int)fixed, 8, 0) != -SOS_EFAULT;         // nor its constants, which it may give to be read
    bad |= sos_call(SOS_CALL_WRITE, f, (int)fixed, 8, 0) != 8;
    bad |= sos_call(SOS_CALL_OPEN, (int)own, SOS_PATH_LONG + 1, 0, 0) != -SOS_ENAMETOOLONG;
    bad |= sos_call(SOS_CALL_CLOSE, 0x7fffffff, 0, 0, 0) != -SOS_EBADF;
    bad |= sos_call(SOS_CALL_CLOSE, -1, 0, 0, 0) != -SOS_EBADF;
    bad |= close(f) || unlink("bad_calls.tmp");
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
}
