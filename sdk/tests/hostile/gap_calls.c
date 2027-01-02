// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "clean", status 0: each call with an address in what isn't cleared yet is refused, and what SOS then opens
// holds nothing of the last program. It leaves all of it full, for the next one to look. "DIRTY": it got something.

#include "gap.h"

#define A 0x80000000u                   // the address's place
#define N 16
static const unsigned calls[][5] = {
    { SOS_CALL_OPEN, A, N }, { SOS_CALL_READ, 3, A, N }, { SOS_CALL_READ, 0, A, N }, { SOS_CALL_WRITE, 3, A, N }, { SOS_CALL_WRITE, 1, A, N },
    { SOS_CALL_WRITE, 2, A, N }, { SOS_CALL_LSEEK, 3, A }, { SOS_CALL_FSTAT, 3, A, N }, { SOS_CALL_STAT, A, N, 0, 0 }, { SOS_CALL_ACCESS, A, N },
    { SOS_CALL_UNLINK, A, N }, { SOS_CALL_RENAME, A, N }, { SOS_CALL_MKDIR, A, N }, { SOS_CALL_RMDIR, A, N }, { SOS_CALL_CHMOD, A, N },
    { SOS_CALL_UTIMENS, A, N }, { SOS_CALL_KEEP, A, N }, { SOS_CALL_RENAME_AS, A, N }, { SOS_CALL_SETATTR_IF, A, N, 0, 24 }, { SOS_CALL_UNLINK_IF, A, N, 0, 12 }, { SOS_CALL_UNLINK_IF, A, N, 0, 32 }, { SOS_CALL_TAKE_PERM, A, N, 3 }, { SOS_CALL_OPENDIR, A, N },
    { SOS_CALL_READDIR, 0, A, 400 }, { SOS_CALL_MKDIR_STAT, A, N }, { SOS_CALL_GETCWD, A, 300 }, { SOS_CALL_TIME, A }, { SOS_CALL_CLOCK, A },
    { SOS_CALL_HEAP, A, 0, 0, SOS_HEAP_ASKS }, { SOS_CALL_SCREEN_OPEN, A, 8 }, { SOS_CALL_SCREEN_KEY, A, N, 0 }, { SOS_CALL_PROGRESS, A, N },
};

int main(void) {
    unsigned at, end = gap(&at), bad = 0;
    if (!end)
        return 3;
    for (unsigned i = 0; i < sizeof calls / sizeof *calls; i++)
        for (unsigned k = 0; k < 4; k++) {          // across its start, at it, in it, its last bytes
            unsigned a[5], to = k == 0 ? at - 4 : k == 1 ? at : k == 2 ? at + 4096 : (end & ~31u) - 8;
            for (int j = 0; j < 5; j++)
                a[j] = calls[i][j] == A ? to : calls[i][j];
            int is = sos_call((int)a[0], (int)a[1], (int)a[2], (int)a[3], (int)a[4]);
            // (SETATTR_IF's bytes may have another size in a later SOS: then it says EINVAL before it looks)
            bad += is != -SOS_EFAULT && !(a[0] == SOS_CALL_SETATTR_IF && is == -SOS_EINVAL);
        }
    // In two steps, then the rest. Nothing of it may have been there.
    for (int step = 0; step < 3; step++) {
        unsigned was = at;
        int to = sos_call(SOS_CALL_HEAP_TO, step < 2 && at + 1 < end ? (int)(at + 1) : (int)end, 0, 0, 0);
        bad += to < 0 || (unsigned)to < was;
        if (to < 0)
            break;
        at = (unsigned)to;
        for (volatile unsigned *p = (volatile unsigned *)was; (unsigned)(p + 1) <= at; p++) {
            bad += *p != 0;
            *p = 0x5ec7e700;
        }
    }
    bad += at != end;
    write(1, bad ? "DIRTY\n" : "clean\n", 6);
    return bad != 0;
}
