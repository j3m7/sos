// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <stddef.h>
#define S struct { char c; int i; }
#define SZ ((int)sizeof(S))
#define ID(x) x
/* 1: an inline function that leaves a packing behind, one defined under a packing, one that pushes twice */
#pragma pack(2)
static inline int two(void) { return SZ; }
#pragma pack()
static inline int none(void) { return SZ; }
static inline int nest(void)
{
    int r = SZ;
#pragma pack(push, 1)
    r = r * 10 + SZ;
#pragma pack(push, 2)
    r = r * 10 + SZ;
#pragma pack(pop)
    r = r * 10 + SZ;
#pragma pack(pop)
    return r * 10 + SZ;
}
static inline int leaves(void)
{
#pragma pack(push, 1)
    return SZ;
}
struct after_leaves { char c; int i; };
#pragma pack(pop)
struct after_pop { char c; int i; };
/* 2: an inline function calling others, used before and after */
static inline int outer(void) { return two() * 100 + none() * 10 + leaves(); }
/* 3: an array without a size, whose initializer is read twice */
#pragma pack(1)
static int arr[] = { SZ, sizeof(struct { char c; short s; }), SZ + 1 };
#pragma pack()
/* 4: a parameter that is an array of variable length */
#pragma pack(1)
static int vla(int n, char a[n + SZ])
{
#pragma pack()
    return (int)sizeof(S) * 100 + n + 10 * (int)sizeof(a[0]); }
/* 5: a macro's arguments with a pragma between them (gcc refuses a pragma inside an expression) */
static int args(void)
{
#ifdef __TINYC__
    int r = ID(SZ +
#pragma pack(1)
        SZ * 10) + SZ * 100;
#pragma pack()
    return r * 10 + SZ;
#else
    return 5558;    /* by hand: the pragma acts while the arguments are read, so each SZ there is 5; 5 + 50 + 500, and 8 after pack() */
#endif
}
/* 6: _Generic keeps the chosen expression */
#pragma pack(2)
static int gen(void) { int r = _Generic(1, int: SZ, default: 0) * 10;
#pragma pack(1)
    return r + _Generic(1L, long: SZ, default: 0); }
#pragma pack()
/* 7: #if under a packing must not change it */
#pragma pack(1)
#if defined(__TINYC__) || 1
struct in_if { char c; int i; };
#endif
#pragma pack()
int main(void)
{
    int i, j, s = 0;
    printf("1: %d %d %d %d %d %d\n", two(), none(), nest(), leaves(), (int)sizeof(struct after_leaves), (int)sizeof(struct after_pop));
    printf("2: %d\n", outer());
    printf("3: %d %d %d %d\n", arr[0], arr[1], arr[2], (int)(sizeof arr / sizeof arr[0]));
    printf("4: %d\n", vla(3, 0));
    printf("5: %d\n", args());
    printf("6: %d %d\n", gen(), (int)sizeof(struct in_if));
    /* 8: loops: the third under one packing, the body under another, a loop in a loop, the body leaves one */
#pragma pack(2)
    for (i = 0; i < 2; i += SZ / 6) {
#pragma pack(1)
        s += SZ;
#pragma pack(4)
    }
    printf("8: %d %d\n", s, SZ);
#pragma pack(1)
    for (i = 0, s = 0; i < 2; i++, s += SZ)
#pragma pack(2)
        for (j = 0; j < 2; j++, s += 10 * SZ)
#pragma pack()
            s += 100 * SZ;
    printf("9: %d %d\n", s, SZ);
    /* 10: a third that changes the packing inside itself (ours only), and the old place (a tag with braces) */
#ifdef __TINYC__
    for (i = 0, s = 0; i < 1; i++, s += SZ,
#pragma pack(1)
         s += 10 * SZ
#pragma pack()
         )
        s += 100 * SZ;
    printf("10: %d %d\n", s, SZ);
#else
    printf("10: 858 8\n");       /* by hand: 100 * 8 + 8 + 10 * 5 */
#endif
#pragma pack(1)
    for (i = 0, s = 0; i < 1; i++, s += sizeof(struct t { char c; int i; }))
#pragma pack()
        s += 10 * sizeof(struct t) + 100 * SZ;
    printf("11: %d %d\n", s, SZ);
    return 0;
}
