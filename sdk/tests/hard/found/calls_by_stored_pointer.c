// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <stdarg.h>
#define NI __attribute__((noinline))
struct t { int a; }; struct s { int a, b; }; struct u { int a, b, c; }; struct q { int a, b, c, d; }; struct big { int a[7]; };
struct c1 { char c; }; struct c3 { char c[3]; }; struct ll { long long x; }; struct fl { float f; }; struct db { double d; }; struct mix { int i; double d; };
struct ops;
typedef int (*sel)(struct ops *, int);
struct ops {
    int pad;
    int (*one)(struct t); int (*two)(struct s, int); int (*twos)(struct s, struct s); int (*three)(struct u, int);
    int (*four)(struct q); int (*big)(struct big, int, struct t); int (*var)(struct t, ...); struct s (*ret)(struct s, int);
    struct big (*bret)(struct t, struct s); int (*c1)(struct c1, struct c3, int); long long (*ll)(struct ll, struct t);
    int (*fl)(struct fl, struct db, struct t); int (*mix)(int, struct mix, struct t); int (*six)(struct t, int, int, int, int, struct s);
    int (*(*get)(struct ops *, struct t))(struct t); struct ops *next; int (*tab[3])(struct s, struct t);
};
NI int h1(struct t x) { return x.a + 1; }
NI int h2(struct s x, int n) { return x.a + 10 * x.b + 100 * n; }
NI int h2s(struct s x, struct s y) { return x.a + 10 * x.b + 100 * y.a + 1000 * y.b; }
NI int h3(struct u x, int n) { return x.a + 10 * x.b + 100 * x.c + 1000 * n; }
NI int h4(struct q x) { return x.a + 10 * x.b + 100 * x.c + 1000 * x.d; }
NI int hbig(struct big x, int n, struct t y) { return x.a[0] + x.a[3] * 10 + x.a[6] * 100 + n * 1000 + y.a * 10000; }
NI int hvar(struct t x, ...) { va_list ap; int s = x.a, i; va_start(ap, x); for (i = 0; i < 3; i++) s = s * 10 + va_arg(ap, int); s += (int)va_arg(ap, double); va_end(ap); return s; }
NI struct s hret(struct s x, int n) { struct s r = { x.a + n, x.b * n }; return r; }
NI struct big hbret(struct t x, struct s y) { struct big r = {{ x.a, y.a, y.b, 4, 5, 6, x.a + y.b }}; return r; }
NI int hc1(struct c1 x, struct c3 y, int n) { return x.c + y.c[0] * 10 + y.c[2] * 100 + n * 1000; }
NI long long hll(struct ll x, struct t y) { return x.x * 3 + y.a; }
NI int hfl(struct fl x, struct db y, struct t z) { return (int)(x.f * 10) + (int)(y.d * 100) + z.a * 1000; }
NI int hmix(int n, struct mix x, struct t y) { return n + x.i * 10 + (int)(x.d * 100) + y.a * 1000; }
NI int hsix(struct t x, int a, int b, int c, int d, struct s y) { return x.a + 2 * a + 3 * b + 4 * c + 5 * d + 6 * y.a + 7 * y.b; }
NI int (*hget(struct ops *o, struct t x))(struct t) { return x.a ? o->one : 0; }
NI int htab(struct s x, struct t y) { return x.a * 100 + x.b * 10 + y.a; }
NI int id(int x) { return x; }
int gi = 3;
NI int T1(struct ops *o, struct t v, struct s w, struct u u3, struct q q4, struct big b)
{
    int s = 0, k = id(2);
    s += o->one(v); s += o->two(w, 7); s += o->twos(w, w); s += o->three(u3, 7); s += o->four(q4);
    s += o->big(b, 7, v); s += o->var(v, 1, 2, 3, 4.5); s += o->ret(w, 3).b; s += o->bret(v, w).a[6];
    s += o->two(w, k * gi + s); s += o->two(o->ret(w, k), o->one(v)); s += o->next->one(v); s += o->next->next->twos(w, o->ret(w, 2));
    s += o->tab[k](w, v); s += o->tab[id(1)](o->ret(w, 1), v); s += o->get(o, v)(v); s += (*o->get(o, v))(v);
    s += (k ? o->one : o->next->one)(v); s += (*(&o->one))(v); s += (&o->one)[0](v); s += (o + 0)->three(u3, k);
    return s;
}
NI long long T2(struct ops *o, struct t v)
{
    struct c1 a = { 'A' }; struct c3 b = { { 1, 2, 3 } }; struct ll l = { 0x123456789LL }; struct fl f = { 1.5f }; struct db d = { 2.25 }; struct mix m = { 7, 0.5 }; struct s w = { 3, 4 };
    long long s = 0;
    s += o->c1(a, b, 7); s += o->ll(l, v); s += o->fl(f, d, v); s += o->mix(1, m, v); s += o->six(v, 1, 2, 3, 4, w);
    s += o->six(v, o->one(v), o->two(w, 1), id(3), o->c1(a, b, 1), o->ret(w, 2));
    return s;
}
NI int T3(sel *tab, struct ops *o, int (**pp)(struct t), int (***ppp)(struct t), struct t v)
{
    int s = 0, i;
    for (i = 0; i < 3; i++) { s += (*pp)(v); s += (**ppp)(v); s += pp[0](v) + (*ppp)[0](v); s += tab[i & 1](o, i); v.a += s & 3; }
    return s;
}
NI int sel0(struct ops *o, int i) { struct t v = { i }; return o->one(v); }
NI int sel1(struct ops *o, int i) { struct s w = { i, i + 1 }; return o->two(w, i); }
int main(void)
{
    struct ops o = { 1, h1, h2, h2s, h3, h4, hbig, hvar, hret, hbret, hc1, hll, hfl, hmix, hsix, hget, &o, { htab, htab, htab } };
    struct t v = { 5 }; struct s w = { 3, 4 }; struct u u3 = { 1, 2, 3 }; struct q q4 = { 1, 2, 3, 4 }; struct big b = {{ 1, 2, 3, 4, 5, 6, 7 }};
    sel tab[2] = { sel0, sel1 }; int (*p)(struct t) = h1; int (**pp)(struct t) = &p;
    printf("%d\n", T1(&o, v, w, u3, q4, b));
    printf("%lld\n", T2(&o, v));
    printf("%d\n", T3(tab, &o, &p, &pp, v));
    return 0;
}
