// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Functions called through pointers of every origin, each of which finds its own data: with -mfdpic a pointer brings
// that data's address along. Prints "good", or "bad" and returns which was wrong.

int write(int file, const void *from, unsigned bytes);

static int calls;
static int zeroed[50];
int step = 3;

static int counts(int by) { calls += by; return calls; }
int fills(int at) { zeroed[at] += step; return zeroed[at]; }
typedef int (*fn_t)(int);

fn_t in_data = counts;
static const fn_t in_constants[] = {counts, fills};
static struct { char c; fn_t f; } __attribute__((packed)) unaligned = {1, fills};

static fn_t pick(int which) { return which ? fills : counts; }
static int twice(fn_t f, int v) { f(v); return f(v); }

int main(int argc, char **argv) {
    (void)argv;
    fn_t volatile here = argc > 100 ? fills : counts;
    int bad = 0;
    if (in_data(1) != 1 || calls != 1)
        bad |= 1;
    if (in_constants[1](40) != 3 || in_constants[0](1) != 2 || zeroed[40] != 3)
        bad |= 2;
    if (unaligned.f(40) != 6)
        bad |= 4;
    if (twice(pick(0), 5) != 12 || twice(pick(1), 7) != 6 || here(0) != 12)
        bad |= 8;
    if (pick(0) != in_data || pick(1) == in_data || in_constants[1] != unaligned.f || here != counts)
        bad |= 16;                      // one function, one address
    write(1, bad ? "bad\n" : "good\n", bad ? 4 : 5);
    return bad;
}
