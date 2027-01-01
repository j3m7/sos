// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
struct a { u x : 3, y : 7; int z : 5; unsigned short w : 9; u : 0; u v : 31; u t : 1; }; struct b { ll p : 33; ull q : 20; int r : 11; } ; struct c { char c; u a : 24; short s; int b : 17, d : 15; _Bool f : 1; };
#pragma pack(1)
struct p { char a; int b; short c; ll d; float f; double g; u h : 13, i : 19; } pk[3];
#pragma pack()
NI static void ua(struct a *p, int i) { p->x += i; p->y = p->x * 9; p->z -= i; p->w ^= p->y << 3; p->v = p->v * 3 + i; p->t = !p->t; T(p->x); T(p->y); T(p->z); T(p->w); T(p->v); T(p->t); T(p->x++ + --p->y); T(p->z > 0 ? p->w : -p->x); } NI static void ub(struct b *p, int i) { p->p += (ll)i << 29; p->q = p->q * 5 + i; p->r -= i * 77; T2(p->p); T2(p->q); T(p->r); T2(p->p >> 3); T(p->p < 0); } NI static void uc(struct c *p, int i) { p->c = i; p->a = p->a * 7 + i; p->s--; p->b = p->a; p->d += p->b; p->f = i & 2; T(p->c); T(p->a); T(p->s); T(p->b); T(p->d); T(p->f); }
int main(void) { struct a a = { 1, 2, 3, 4, 5, 1 }; struct b b = { 1, 2, 3 }; struct c c[2] = { { 1, 2, 3, 4, 5, 1 } }; for (int i = 0; i < 60; i++) { ua(&a, i); ub(&b, i); uc(c + (i & 1), i); struct a d = a; d.z = 9; T(d.z + a.z); } SHOW("fields");
 for (int i = 0; i < 90; i++) { struct p *q = pk + i % 3; q->a++; q->b += i * q->a; q->c ^= q->b; q->d = q->d * 3 + q->c; q->f += 1.5f; q->g += q->f; q->h += i; q->i -= q->h; int *z = &q->b; (void)z; T(q->b); T2(q->d); T((int)q->g); T(q->h); T(q->i); struct p t = *q; T(t.c + (int)t.f); } SHOW("packed"); return 0; }
