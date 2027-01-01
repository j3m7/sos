// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>
struct pt { int x, y; };
struct s { int a; };
enum { A = 1, K = 3 };
static int n3;
static int third(int v) { n3++; return v; }
static inline int in_inline(int n) { int s = 0; for (int i = 0; i < n; i += third(1)) { if (i == 2) continue; s += i; } return s; }
static double dsum(int n) { double d = 0; int i; for (i = 0; i < n; d += i * 0.5, i++) if (i & 1) continue; return d; }
static long long llsum(int n) { long long v = 1; for (int i = 0; i < n; v = v * 3 + i, i++) ; return v; }
static struct pt step(struct pt p) { p.x += p.y; p.y++; return p; }
static int dead1(void) { int i, c = 0; for (i = 0; i < 5; c += third(10), i++) { return i + c; } return -1; }
static int dead2(void) { int i, c = 0; for (i = 0; i < 5; c += third(10), i++) { break; } return i + c; }
static int dead3(void) { int i, c = 0; for (i = 0; i < 5; c += third(10), i++) { goto L; } L: return i + c; }
static int dead4(int k) { int i, c = 0; for (i = 0; i < 5; c += third(10), i++) { if (i < k) continue; break; } return i * 1000 + c; }
static int dead5(void) { int i, c = 0; for (i = 0; i < 4; c += third(10), i++) { continue; c = 99; } return i * 1000 + c; }
static int sw(int x) { int i = 0, s = 0; switch (x) { case 0: for (i = 0; i < 4; i++, s += 1000) { s += 1; case 1: s += 10; if (i == 2) continue; case 2: s += 100; } } return s * 10 + i; }
static void clean(int *p) { n3 += *p; }
#define FOR_UP(v, a, b, st) for (v = (a); v < (b); v += (st), (void)(sizeof("),;") + 1))
int main(void)
{
    int i, j, k, s = 0, o;
    struct pt p = { 1, 1 };
    /* 1 */ printf("%d ", in_inline(6)); printf("%d\n", n3);
    /* 2 */ printf("%d %lld\n", (int)(dsum(9) * 4), llsum(12));
    /* 3 */ for (i = 0; i < 4; p = step(p), i++) s += p.x; printf("%d %d %d\n", s, p.x, p.y);
    /* 4 */ printf("%d %d %d %d %d %d %d\n", dead1(), dead2(), dead3(), dead4(0), dead4(3), dead4(9), dead5()); printf("%d\n", n3);
    /* 5 */ printf("%d %d %d %d\n", sw(0), sw(1), sw(2), sw(3));
    /* 6: three loops without braces, continue in the innermost */
    s = 0; for (i = 0; i < 3; i++) for (j = 0; j < 3; j += A) for (k = 0; k < 3; k++) { if (k == j) continue; s += i * 9 + j * 3 + k; } printf("%d %d %d %d\n", s, i, j, k);
    /* 7: jumps inside the third */
    s = 0; for (i = 0, j = 5; i < 20; i += (i & 1) ? 2 : ((s && i) || j) + (j > 3 && i < 9 ? 1 : 0)) s += i; printf("%d %d\n", s, i);
    /* 8: a compound literal in the third, no tag; one with a tag (old place) while the body uses the type */
    s = 0; for (i = 0; i < 6; i += (int[]){ 1, 2 }[i & 1]) s = s * 7 + i; printf("%d\n", s);
    s = 0; for (i = 0; i < 6; i += (struct pt){ 1, 2 }.y) { struct pt q = { i, 2 }; s += q.x * q.y; } printf("%d\n", s);
    /* 9: the body without braces has a type and constants of the outer names: the third has the outer ones */
    s = 0; for (i = 0; i < 40; i += sizeof(struct s) * K) (void)sizeof(struct s { char c[64]; int z[A + 5]; }), s += sizeof(enum { K = 40, B }) * 0 + 1; printf("%d %d\n", s, i);
    s = 0; for (i = 0; i < 40; i += sizeof(struct s) * K) s += (int)sizeof(struct s *) * 0 + (int)sizeof(struct s); printf("%d %d\n", s, i);
    /* 10: a tag without braces in the third */
    s = 0; for (i = 0; i < 3; i += sizeof(struct later *) / sizeof(void *)) { struct later { int v; } l = { 4 }; s += l.v; } printf("%d\n", s);
    /* 11: goto between body and a statement expression in the third */
#ifdef __TINYC__
    s = 0; for (i = 0; i < 5; ({ i++; if (0) { in3: s += 1000; } i += 0; })) { if (i == 2 && s < 1000) goto in3; s += i; } printf("%d %d\n", s, i);
#else
    printf("1010 5\n");          /* by hand: 0, 1, then 1001 by the jump, + 2 + 3 + 4 */
#endif
    /* 12: continue from a statement expression in the body, a labelled body, an empty one */
    s = 0; for (i = 0; i < 5; i++) { s += ({ if (i == 3) continue; i; }); } printf("%d\n", s);
    s = 0; for (i = 0; i < 5; i++) lab: s += i; for (i = 0; i < 7; i += 2); printf("%d %d\n", s, i);
    /* 13: cleanup and a variable length array with continue */
    n3 = 0; s = 0; for (i = 0; i < 4; s += n3, i++) { int v __attribute__((cleanup(clean))) = i + 1; int w[i + 2]; w[i] = i; if (i == 1) continue; s += w[i] + sizeof w; } printf("%d %d\n", s, n3);
    /* 14: macros with parentheses and commas in strings; not evaluated at all; a hidden loop variable */
    s = 0; FOR_UP(i, 0, 9, (i & 1) + 1) s += i; printf("%d %d\n", s, i);
    printf("%d\n", (int)sizeof(({ int q = 0; for (int e = 0; e < 3; e++) q += e; q; })));
    s = 0; for (int e = 0; e < 3; e++) { int e = 7; s += e; { int e = 100; s += e; } } printf("%d\n", s);
    /* 15: break out of two, the third of the inner not run after break */
    s = 0; n3 = 0; for (o = 0; o < 3; o += third(1)) { for (i = 0; i < 5; i += third(1)) { if (i == 2) break; s += i; } s += 100; } printf("%d %d %d\n", s, o, n3);
    /* 16: lines */
    s = 0; for (i = 0; i < 2; i++,
        s += __LINE__ -
        __LINE__ + 1) { s += 10; } printf("%d %d\n", s, __LINE__);
    return 0;
}
