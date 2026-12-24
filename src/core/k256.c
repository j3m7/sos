// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See k256.h. SEC 1 §4.1.4, with u1 G + u2 Q in one pass over the bits (Shamir's trick) in Jacobian
// coordinates: (X, Y, Z) is the point (X/Z^2, Y/Z^3), and Z = 0 the point at infinity.

#include "core/k256.h"

#include <stdbool.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sp_int.h>

#include "core/heaptag.h"

#define BITS 256
#define ROOM (2 * BITS + SP_WORD_SIZE)      // a product, before it is reduced

// A number with room for ROOM bits: sp_int itself has room for RSA-4096.
typedef struct {
    _Alignas(sp_int) uint8_t room[MP_INT_SIZEOF(MP_BITS_CNT(ROOM))];
} num_t;

static sp_int *sp(num_t *a) {
    return (sp_int *)(void *)a->room;
}

typedef struct {
    num_t x, y, z;
} point_t;

typedef struct {
    num_t p, n, r, s, e, u1, u2;
    num_t t[5];                             // the point operations'
    point_t g, q, gq, sum;                  // g, q and gq = g + q with z = 1
    int err;                                // the first error; nothing counts after it
} work_t;

static const uint8_t P[32] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xfc, 0x2f};
static const uint8_t N[32] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
    0xba, 0xae, 0xdc, 0xe6, 0xaf, 0x48, 0xa0, 0x3b, 0xbf, 0xd2, 0x5e, 0x8c, 0xd0, 0x36, 0x41, 0x41};
static const uint8_t G[64] = {
    0x79, 0xbe, 0x66, 0x7e, 0xf9, 0xdc, 0xbb, 0xac, 0x55, 0xa0, 0x62, 0x95, 0xce, 0x87, 0x0b, 0x07,
    0x02, 0x9b, 0xfc, 0xdb, 0x2d, 0xce, 0x28, 0xd9, 0x59, 0xf2, 0x81, 0x5b, 0x16, 0xf8, 0x17, 0x98,
    0x48, 0x3a, 0xda, 0x77, 0x26, 0xa3, 0xc4, 0x65, 0x5d, 0xa4, 0xfb, 0xfc, 0x0e, 0x11, 0x08, 0xa8,
    0xfd, 0x17, 0xb4, 0x48, 0xa6, 0x85, 0x54, 0x19, 0x9c, 0x47, 0xd0, 0x8f, 0xfb, 0x10, 0xd4, 0xb8};

static void note(work_t *w, int err) {
    if (!w->err)
        w->err = err;
}

static void init(work_t *w, num_t *a) {
    note(w, sp_init_size(sp(a), MP_BITS_CNT(ROOM)));
}
static void load(work_t *w, num_t *to, const uint8_t from[32]) {
    note(w, sp_read_unsigned_bin(sp(to), from, 32));
}
static void copy(work_t *w, num_t *from, num_t *to) {
    note(w, sp_copy(sp(from), sp(to)));
}

// Modulo p.
static void mul(work_t *w, num_t *a, num_t *b, num_t *to) {
    note(w, sp_mulmod(sp(a), sp(b), sp(&w->p), sp(to)));
}
static void sub(work_t *w, num_t *a, num_t *b, num_t *to) {
    note(w, sp_submod(sp(a), sp(b), sp(&w->p), sp(to)));
}
static void twice(work_t *w, num_t *a, num_t *to) {
    note(w, sp_addmod_ct(sp(a), sp(a), sp(&w->p), sp(to)));
}

static bool infinite(point_t *a) {
    return sp_iszero(sp(&a->z));
}

// a = 2 a. The curve has no point with y = 0.
static void point_double(work_t *w, point_t *a) {
    num_t *s = &w->t[0], *m = &w->t[1], *yy = &w->t[2], *v = &w->t[3];
    if (infinite(a))
        return;
    mul(w, &a->y, &a->y, yy);
    mul(w, &a->x, yy, s);
    twice(w, s, s);
    twice(w, s, s);                         // S = 4 X Y^2
    mul(w, &a->x, &a->x, m);
    twice(w, m, v);
    note(w, sp_addmod_ct(sp(m), sp(v), sp(&w->p), sp(m)));    // M = 3 X^2 (the curve's a is 0)
    mul(w, &a->y, &a->z, &a->z);
    twice(w, &a->z, &a->z);                 // Z' = 2 Y Z
    mul(w, m, m, &a->x);
    sub(w, &a->x, s, &a->x);
    sub(w, &a->x, s, &a->x);                // X' = M^2 - 2 S
    sub(w, s, &a->x, s);
    mul(w, m, s, m);
    mul(w, yy, yy, yy);
    for (int i = 0; i < 3; i++)
        twice(w, yy, yy);
    sub(w, m, yy, &a->y);                   // Y' = M (S - X') - 8 Y^4
}

// a = a + b, where b has z = 1.
static void point_add(work_t *w, point_t *a, point_t *b) {
    num_t *zz = &w->t[0], *hh = &w->t[1], *h = &w->t[2], *r = &w->t[3], *v = &w->t[4];
    if (infinite(a)) {
        copy(w, &b->x, &a->x);
        copy(w, &b->y, &a->y);
        copy(w, &b->z, &a->z);
        return;
    }
    mul(w, &a->z, &a->z, zz);
    mul(w, &b->x, zz, h);
    sub(w, h, &a->x, h);                    // H = X2 Z1^2 - X1
    mul(w, zz, &a->z, zz);
    mul(w, &b->y, zz, r);
    sub(w, r, &a->y, r);                    // R = Y2 Z1^3 - Y1
    if (sp_iszero(sp(h))) {                 // the same x: the same point, or its opposite
        if (sp_iszero(sp(r)))
            point_double(w, a);
        else
            sp_zero(sp(&a->z));
        return;
    }
    mul(w, &a->z, h, &a->z);                // Z3 = Z1 H
    mul(w, h, h, hh);
    mul(w, &a->x, hh, v);                   // V = X1 H^2
    mul(w, hh, h, hh);                      // H^3
    mul(w, r, r, &a->x);
    sub(w, &a->x, hh, &a->x);
    sub(w, &a->x, v, &a->x);
    sub(w, &a->x, v, &a->x);                // X3 = R^2 - H^3 - 2 V
    sub(w, v, &a->x, v);
    mul(w, r, v, r);
    mul(w, &a->y, hh, hh);
    sub(w, r, hh, &a->y);                   // Y3 = R (V - X3) - Y1 H^3
}

// To z = 1. `a` isn't infinite.
static void to_affine(work_t *w, point_t *a) {
    num_t *i = &w->t[0], *ii = &w->t[1];
    note(w, sp_invmod(sp(&a->z), sp(&w->p), sp(i)));
    mul(w, i, i, ii);
    mul(w, &a->x, ii, &a->x);
    mul(w, ii, i, ii);
    mul(w, &a->y, ii, &a->y);
    note(w, sp_set(sp(&a->z), 1));
}

static bool on_curve(work_t *w, point_t *q) {     // y^2 = x^3 + 7, both below p
    num_t *a = &w->t[0], *b = &w->t[1];
    if (sp_cmp(sp(&q->x), sp(&w->p)) != MP_LT || sp_cmp(sp(&q->y), sp(&w->p)) != MP_LT)
        return false;
    mul(w, &q->x, &q->x, a);
    mul(w, a, &q->x, a);
    note(w, sp_set(sp(b), 7));
    note(w, sp_addmod_ct(sp(a), sp(b), sp(&w->p), sp(a)));
    mul(w, &q->y, &q->y, b);
    return !w->err && sp_cmp(sp(a), sp(b)) == MP_EQ;
}

static bool in_range(work_t *w, num_t *a) {     // 1 to n - 1
    return !sp_iszero(sp(a)) && sp_cmp(sp(a), sp(&w->n)) == MP_LT;
}

static bool bit(num_t *a, int i) {
    const sp_int *v = sp(a);
    unsigned d = (unsigned)i / SP_WORD_SIZE;
    return d < v->used && (v->dp[d] >> ((unsigned)i % SP_WORD_SIZE) & 1);
}

static bool verify(work_t *w, const uint8_t pubkey[64], const uint8_t sig[64],
                   const uint8_t hash[32]) {
    load(w, &w->p, P);
    load(w, &w->n, N);
    load(w, &w->g.x, G);
    load(w, &w->g.y, G + 32);
    note(w, sp_set(sp(&w->g.z), 1));
    load(w, &w->q.x, pubkey);
    load(w, &w->q.y, pubkey + 32);
    note(w, sp_set(sp(&w->q.z), 1));
    load(w, &w->r, sig);
    load(w, &w->s, sig + 32);
    load(w, &w->e, hash);
    if (w->err || !in_range(w, &w->r) || !in_range(w, &w->s) || !on_curve(w, &w->q))
        return false;

    note(w, sp_invmod(sp(&w->s), sp(&w->n), sp(&w->s)));
    note(w, sp_mulmod(sp(&w->e), sp(&w->s), sp(&w->n), sp(&w->u1)));
    note(w, sp_mulmod(sp(&w->r), sp(&w->s), sp(&w->n), sp(&w->u2)));

    copy(w, &w->g.x, &w->gq.x);
    copy(w, &w->g.y, &w->gq.y);
    copy(w, &w->g.z, &w->gq.z);
    point_add(w, &w->gq, &w->q);
    bool gq_infinite = infinite(&w->gq);    // the key is -G
    if (!gq_infinite)
        to_affine(w, &w->gq);

    sp_zero(sp(&w->sum.z));
    for (int i = BITS - 1; i >= 0 && !w->err; i--) {
        point_double(w, &w->sum);
        bool one = bit(&w->u1, i), two = bit(&w->u2, i);
        if (one && two) {
            if (!gq_infinite)
                point_add(w, &w->sum, &w->gq);
        } else if (one) {
            point_add(w, &w->sum, &w->g);
        } else if (two) {
            point_add(w, &w->sum, &w->q);
        }
    }
    if (w->err || infinite(&w->sum))
        return false;
    to_affine(w, &w->sum);
    note(w, sp_mod(sp(&w->sum.x), sp(&w->n), sp(&w->sum.x)));
    return !w->err && sp_cmp(sp(&w->sum.x), sp(&w->r)) == MP_EQ;
}

k256_result_t k256_verify(const uint8_t pubkey[64], const uint8_t sig[64],
                          const uint8_t hash[32]) {
    work_t *w = heap_zalloc(HEAP_NET, sizeof(*w));      // wolfCrypt's tag
    if (!w)
        return K256_FAILED;
    num_t *all[] = {&w->p, &w->n, &w->r, &w->s, &w->e, &w->u1, &w->u2};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        init(w, all[i]);
    for (unsigned i = 0; i < sizeof(w->t) / sizeof(w->t[0]); i++)
        init(w, &w->t[i]);
    point_t *points[] = {&w->g, &w->q, &w->gq, &w->sum};
    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        init(w, &points[i]->x);
        init(w, &points[i]->y);
        init(w, &points[i]->z);
    }
    bool ok = verify(w, pubkey, sig, hash);
    k256_result_t r = w->err ? K256_FAILED : ok ? K256_GOOD : K256_BAD;
    heap_release(HEAP_NET, w);
    return r;
}
