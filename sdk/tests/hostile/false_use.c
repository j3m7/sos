// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "held", status 0: it says false things of the memory it uses, and keeps them where nothing may be read or where
// they can't be. `time` shows no more than it was given.

#include "sos.h"

#define USE_BYTES 12

int main(void) {
    static const unsigned outside[] = {0, 1, 0x10000000, 0x20000000, 0x40000000, 0xe000ed00, 0xfffffff8, 0xfffffffc};
    static const unsigned fixed[3] = {1, 2, 3};
    static const int sizes[] = {0, 8, 16, -1};
    static unsigned own[8];
    unsigned heap[2];
    void *volatile code = &&here;
    int bad = 0;
here:
    bad |= sos_call(SOS_CALL_HEAP, (int)heap, 0, 0, 0) != 0;
    unsigned end = (heap[1] + 0xfffff) & ~0xfffffu;         // at the end of its memory, or behind it
    for (int i = 0; i < 8; i++)
        bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)outside[i], USE_BYTES, 0) != 0;
    for (int i = -8; i <= 8; i += 4)
        bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)end + i, USE_BYTES, 0) != 0;
    bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)((unsigned)code & ~3u), USE_BYTES, 0) != 0;
    bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)fixed, USE_BYTES, 0) != 0;
    bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)own + 1, USE_BYTES, 0) != 0;
    for (int i = 0; i < 4; i++)
        bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)own, sizes[i], 0) != 0;
    // Now where it may be, with every word as large as it gets.
    own[0] = own[1] = own[2] = 0xffffffff;
    bad |= sos_call(SOS_CALL_HEAP, (int)heap, (int)own, USE_BYTES, 0) != 0;
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
}
