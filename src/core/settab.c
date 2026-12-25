// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The settings, as tables (see settab.h).

#include "core/settab.h"

#include <string.h>

static void wipe(void *at, size_t len) {
    volatile uint8_t *p = at;
    while (len--)
        *p++ = 0;
}

static uint32_t get_le(const uint8_t *p, size_t n) {
    uint32_t v = 0;
    for (size_t i = n; i-- > 0;)
        v = v << 8 | p[i];
    return v;
}

static size_t number_size(uint8_t kind) {
    switch (kind) {
    case SETTAB_U8:
    case SETTAB_I8:  return 1;
    case SETTAB_U16:
    case SETTAB_I16: return 2;
    case SETTAB_U32: return 4;
    default:         return 0;
    }
}

// Numbers are little-endian when stored, and the host's own in the struct.
static int64_t load_number(const settab_field_t *f, const uint8_t *at) {
    switch (f->kind) {
    case SETTAB_U8:  return *at;
    case SETTAB_I8:  { int8_t v; memcpy(&v, at, sizeof(v)); return v; }
    case SETTAB_U16: { uint16_t v; memcpy(&v, at, sizeof(v)); return v; }
    case SETTAB_I16: { int16_t v; memcpy(&v, at, sizeof(v)); return v; }
    default:         { uint32_t v; memcpy(&v, at, sizeof(v)); return v; }
    }
}

static void store_number(const settab_field_t *f, uint8_t *at, uint32_t v) {
    if (f->size == 1) {
        *at = (uint8_t)v;
    } else if (f->size == 2) {
        uint16_t h = (uint16_t)v;
        memcpy(at, &h, sizeof(h));
    } else {
        memcpy(at, &v, sizeof(v));
    }
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

static bool allowed(const settab_field_t *f, bool sealed) {
    return !(f->flags & (sealed ? SETTAB_UNSEALED : SETTAB_SECRET));
}

// A field's value in the struct against its own bounds.
static settab_result_t check_field(const settab_field_t *f, const uint8_t *rec) {
    const uint8_t *at = rec + f->offset;
    switch (f->kind) {
    case SETTAB_TEXT:
        if (!memchr(at, 0, f->size))
            return SETTAB_DAMAGED;
        return *at && f->text && f->text((const char *)at) ? SETTAB_NEWER : SETTAB_OK;
    case SETTAB_BYTES:
        return f->bytes && !all_zero(at, f->size) ? f->bytes(at, f->size) : SETTAB_OK;
    case SETTAB_ARRAY: {
        uint8_t n = rec[f->count_at];
        if (n > f->max)
            return SETTAB_NEWER;
        return n && f->bytes ? f->bytes(at, (size_t)n * f->size) : SETTAB_OK;
    }
    case SETTAB_LIST:                   // its entries: get() and together()
    case SETTAB_RETIRED:
        return SETTAB_OK;
    default: {
        int64_t v = load_number(f, at);
        return (v == 0 && (f->flags & SETTAB_UNSET)) || (v >= f->min && v <= f->max) ? SETTAB_OK
                                                                                     : SETTAB_NEWER;
    }
    }
}

settab_result_t settab_check(const settab_t *t, const void *rec, uint16_t *tag) {
    for (size_t i = 0; i < t->count; i++) {
        settab_result_t r = check_field(&t->fields[i], rec);
        if (r != SETTAB_OK) {
            if (tag)
                *tag = t->fields[i].tag;
            return r;
        }
    }
    if (tag)
        *tag = 0;
    return t->together ? t->together(rec) : SETTAB_OK;
}

static const settab_field_t *find(const settab_t *t, uint16_t tag) {
    for (size_t i = 0; i < t->count; i++)
        if (t->fields[i].tag == tag)
            return &t->fields[i];
    return NULL;
}

// How many fields with this tag are in the list before `end`.
static unsigned before(const uint8_t *list, size_t end, uint16_t tag) {
    unsigned n = 0;
    size_t pos = 0;
    setrec_field_t f;
    while (setrec_next(list, end, &pos, &f))
        n += f.tag == tag;
    return n;
}

static settab_result_t take(const settab_field_t *f, const setrec_field_t *in, unsigned n,
                            uint8_t *rec) {
    uint8_t *at = rec + f->offset;
    if (f->kind == SETTAB_LIST) {
        if (n >= (unsigned)f->max || in->len > f->longest)
            return SETTAB_NEWER;
        return f->get(rec, n, in->value, in->len);
    }
    if (n)
        return SETTAB_DAMAGED;                      // twice: which one?
    switch (f->kind) {
    case SETTAB_RETIRED:
        return SETTAB_OK;
    case SETTAB_TEXT:
        if (!in->len || memchr(in->value, 0, in->len))
            return SETTAB_DAMAGED;
        if (in->len > f->size - 1u)
            return SETTAB_NEWER;
        memcpy(at, in->value, in->len);             // the rest is zero
        return SETTAB_OK;
    case SETTAB_BYTES:
        if (in->len != f->size)
            return SETTAB_DAMAGED;
        memcpy(at, in->value, in->len);
        return SETTAB_OK;
    case SETTAB_ARRAY:
        if (!in->len || in->len % f->size)
            return SETTAB_DAMAGED;
        if (in->len / f->size > (size_t)f->max)
            return SETTAB_NEWER;
        memcpy(at, in->value, in->len);
        rec[f->count_at] = (uint8_t)(in->len / f->size);
        return SETTAB_OK;
    default:
        if (in->len != number_size(f->kind))
            return SETTAB_DAMAGED;
        store_number(f, at, get_le(in->value, in->len));
        return SETTAB_OK;
    }
}

settab_result_t settab_decode(const settab_t *t, const uint8_t *list, size_t len, bool sealed,
                              void *rec, uint16_t *tag) {
    settab_result_t r = SETTAB_OK, worst = SETTAB_OK;
    uint16_t which = 0;
    size_t pos = 0, at = 0;
    setrec_field_t in;
    memset(rec, 0, t->size);
    if (!setrec_list_ok(list, len) || (!sealed && !t->unsealed))
        worst = SETTAB_DAMAGED;
    // To the end even after something newer: a malformed field further on is still damage.
    while (worst != SETTAB_DAMAGED && setrec_next(list, len, &pos, &in)) {
        const settab_field_t *f = find(t, in.tag);
        if (!f)
            r = in.tag & SETREC_TAG_OPTIONAL ? SETTAB_OK : SETTAB_NEWER;
        else if (!allowed(f, sealed))
            r = SETTAB_DAMAGED;
        else
            r = take(f, &in, before(list, at, in.tag), rec);
        if (r > worst) {
            worst = r;
            which = in.tag;
        }
        at = pos;
    }
    if (worst == SETTAB_OK)
        worst = settab_check(t, rec, &which);
    if (worst != SETTAB_OK)
        wipe(rec, t->size);
    if (tag)
        *tag = which;
    return worst;
}

static bool put_field(const settab_field_t *f, const uint8_t *rec, uint8_t *list, size_t cap,
                      size_t *len) {
    const uint8_t *at = rec + f->offset;
    switch (f->kind) {
    case SETTAB_RETIRED:
        return true;
    case SETTAB_TEXT: {
        size_t n = strnlen((const char *)at, f->size - 1u);
        return !n || setrec_add(list, len, cap, f->tag, at, n);
    }
    case SETTAB_BYTES:
        return all_zero(at, f->size) || setrec_add(list, len, cap, f->tag, at, f->size);
    case SETTAB_ARRAY: {
        size_t n = rec[f->count_at] <= f->max ? rec[f->count_at] : (size_t)f->max;
        return !n || setrec_add(list, len, cap, f->tag, at, n * f->size);
    }
    case SETTAB_LIST: {
        uint8_t v[SETTAB_ENTRY_MAX];
        bool ok = true;
        for (unsigned i = 0; ok && i < (unsigned)f->max; i++) {
            size_t n = f->put(rec, i, v);
            if (!n)
                break;
            ok = setrec_add(list, len, cap, f->tag, v, n);
        }
        if (f->flags & SETTAB_KEY)
            wipe(v, sizeof(v));
        return ok;
    }
    default: {
        uint32_t u = (uint32_t)load_number(f, at);
        uint8_t le[4] = {(uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24)};
        return !u || setrec_add(list, len, cap, f->tag, le, number_size(f->kind));
    }
    }
}

bool settab_encode(const settab_t *t, const void *rec, bool sealed, uint8_t *list, size_t cap,
                   size_t *len) {
    *len = 0;
    bool ok = sealed || t->unsealed;
    for (size_t i = 0; ok && i < t->count; i++)
        if (allowed(&t->fields[i], sealed))
            ok = put_field(&t->fields[i], rec, list, cap, len);
    if (!ok) {
        wipe(list, cap);                            // it may hold a key
        *len = 0;
    }
    return ok;
}

bool settab_replace(const settab_t *t, const void *rec, uint8_t *list, size_t cap, size_t *len) {
    size_t was = *len, pos = 0, at = 0, kept = 0;
    setrec_field_t f;
    while (setrec_next(list, was, &pos, &f)) {
        if ((f.tag & SETREC_TAG_OPTIONAL) && !find(t, f.tag)) {
            memmove(list + kept, list + at, pos - at);
            kept += pos - at;
        }
        at = pos;
    }
    // Out of the way of the new fields, then up to them.
    uint8_t *end = list + cap - kept;
    memmove(end, list, kept);
    if (!settab_encode(t, rec, true, list, cap - kept, len)) {
        wipe(list, cap);
        return false;
    }
    memmove(list + *len, end, kept);
    *len += kept;
    wipe(list + *len, cap - *len);
    return true;
}

size_t settab_longest(const settab_t *t, bool sealed) {
    size_t n = 0;
    for (size_t i = 0; i < t->count && (sealed || t->unsealed); i++) {
        const settab_field_t *f = &t->fields[i];
        if (!allowed(f, sealed))
            continue;
        switch (f->kind) {
        case SETTAB_RETIRED: break;
        case SETTAB_TEXT:    n += 4 + f->size - 1u; break;
        case SETTAB_BYTES:   n += 4 + (size_t)f->size; break;
        case SETTAB_ARRAY:   n += 4 + (size_t)f->max * f->size; break;
        case SETTAB_LIST:    n += (size_t)f->max * (4 + (size_t)f->longest); break;
        default:             n += 4 + number_size(f->kind); break;
        }
    }
    return n;
}
