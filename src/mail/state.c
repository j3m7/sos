// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's sync state (see state.h).

#include "mail/state.h"

#include <string.h>

static const char magic[8] = {'S', 'O', 'S', 'M', 'S', 'T', '2', '\n'};
static const char magic_old[8] = {'S', 'O', 'S', 'M', 'S', 'T', '1', '\n'};

const char *mail_fstate_refused(const uint8_t *buf, size_t len) {
    static const char old[] = MAIL_OLD_STATE, other[] = MAIL_OTHER_STATE;
    if (len < sizeof(magic) || memcmp(buf, magic, 6) != 0 || !memcmp(buf, magic, sizeof(magic)))
        return NULL;                        // this form's, or no state file of any form
    return !memcmp(buf, magic_old, sizeof(magic_old)) ? old : other;
}

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

// The state bits that may go together: header-only only with STORED, or with OVERSIZED (given
// up: even its header was too large, #484); DELETE and MOVE not both, and neither with STORED
// (2d: the file goes once the record says so).
static bool state_ok(uint8_t state) {
    if (state & ~(MAIL_REC_STORED | MAIL_REC_HEADER_ONLY | MAIL_REC_DELETE | MAIL_REC_MOVE |
                  MAIL_REC_PERMANENT | MAIL_REC_OVERSIZED))
        return false;
    if ((state & MAIL_REC_PERMANENT) && !(state & MAIL_REC_DELETE))
        return false;
    if ((state & MAIL_REC_HEADER_ONLY) && !(state & (MAIL_REC_STORED | MAIL_REC_OVERSIZED)))
        return false;
    bool gone = state & (MAIL_REC_DELETE | MAIL_REC_MOVE);
    return !((state & MAIL_REC_DELETE) && (state & MAIL_REC_MOVE)) &&
           !(gone && (state & MAIL_REC_STORED));
}

// pending: bits 0-4 which flags changed, bits 8-12 their new values (email-sync.md §6a).
static bool pending_ok(uint16_t pending) {
    return !(pending & ~0x1f1fu) && !((pending >> 8) & ~pending & 0x1f);
}

const char *mail_fstate_header(const uint8_t *buf, mail_fstate_t *st, uint32_t *count) {
    st->n = 0;
    st->uidvalidity = st->uidnext = 0;
    st->modseq = 0;
    st->trash = false;
    if (memcmp(buf, magic, sizeof(magic)) != 0)
        return "not a state file";
    *count = get32(buf + 24);
    if (*count > MAIL_STATE_MAX)
        return "more records than a folder keeps";
    uint32_t hflags = get32(buf + 28);
    if (hflags & ~1u)
        return "unknown header flags";
    uint32_t uidvalidity = get32(buf + 8);
    if (uidvalidity == 0)
        return "no UIDVALIDITY";
    st->uidvalidity = uidvalidity;
    st->uidnext = get32(buf + 12);
    st->modseq = (uint64_t)get32(buf + 16) | (uint64_t)get32(buf + 20) << 32;
    st->trash = hflags & 1u;
    return NULL;
}

const char *mail_fstate_record(const uint8_t *p, const mail_fstate_t *st, uint32_t last,
                               mail_rec_t *r) {
    *r = (mail_rec_t){
        .uid = get32(p), .size = get32(p + 4), .flags = get16(p + 8),
        .pending = get16(p + 10), .state = p[12], .move_to = p[13],
    };
    if (r->uid <= last)
        return "the records aren't in UID order";
    if (p[14] != 0 || p[15] != 0 || !state_ok(r->state) ||
        !pending_ok(r->pending) || (!(r->state & MAIL_REC_MOVE) && r->move_to))
        return "a record isn't valid";
    if (st->uidnext && r->uid >= st->uidnext)
        return "a record's UID is past UIDNEXT";
    return NULL;
}

bool mail_rec_pending(const mail_rec_t *r) {
    return (r->pending & 0x1f) || (r->state & (MAIL_REC_DELETE | MAIL_REC_MOVE));
}

unsigned mail_rec_name_flags(const mail_rec_t *r) {
    unsigned mask = r->pending & 0x1f, values = (r->pending >> 8) & 0x1f;
    return ((r->flags & ~mask) | values) & 0x1f;
}

const char *mail_fstate_parse(const uint8_t *buf, size_t len, mail_fstate_t *st) {
    uint32_t count = 0;
    if (len < MAIL_STATE_HEADER) {
        st->n = 0;
        return "not a state file";
    }
    const char *why = mail_fstate_header(buf, st, &count);
    if (!why && count > st->cap)
        why = "more records than a folder keeps";
    if (!why && len != MAIL_STATE_HEADER + (size_t)count * MAIL_STATE_RECORD)
        why = "the size doesn't match the record count";
    uint32_t last = 0;
    for (uint32_t i = 0; !why && i < count; i++) {
        why = mail_fstate_record(buf + MAIL_STATE_HEADER + (size_t)i * MAIL_STATE_RECORD, st,
                                 last, &st->r[i]);
        last = st->r[i].uid;
    }
    if (why) {
        st->uidvalidity = st->uidnext = 0;
        st->modseq = 0;
        st->trash = false;
        return why;
    }
    st->n = count;
    return NULL;
}

size_t mail_fstate_write(const mail_fstate_t *st, uint8_t *out, size_t cap) {
    size_t len = MAIL_STATE_HEADER + (size_t)st->n * MAIL_STATE_RECORD;
    if (st->uidvalidity == 0 || st->n > MAIL_STATE_MAX || len > cap)
        return 0;
    for (uint32_t i = 0; i < st->n; i++)
        if (st->r[i].uid == 0 || (i && st->r[i].uid <= st->r[i - 1].uid) ||
            !state_ok(st->r[i].state) || !pending_ok(st->r[i].pending) ||
            (st->uidnext && st->r[i].uid >= st->uidnext))
            return 0;
    memset(out, 0, len);
    memcpy(out, magic, sizeof(magic));
    put32(out + 8, st->uidvalidity);
    put32(out + 12, st->uidnext);
    put32(out + 16, (uint32_t)st->modseq);
    put32(out + 20, (uint32_t)(st->modseq >> 32));
    put32(out + 24, st->n);
    put32(out + 28, st->trash ? 1u : 0u);
    for (uint32_t i = 0; i < st->n; i++) {
        uint8_t *p = out + MAIL_STATE_HEADER + (size_t)i * MAIL_STATE_RECORD;
        const mail_rec_t *r = &st->r[i];
        put32(p, r->uid);
        put32(p + 4, r->size);
        put16(p + 8, r->flags);
        put16(p + 10, r->pending);
        p[12] = r->state;
        p[13] = (r->state & MAIL_REC_MOVE) ? r->move_to : 0;
    }
    return len;
}

// The index of uid, or where it would go (*found false).
static uint32_t locate(const mail_fstate_t *st, uint32_t uid, bool *found) {
    uint32_t lo = 0, hi = st->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (st->r[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    *found = lo < st->n && st->r[lo].uid == uid;
    return lo;
}

mail_rec_t *mail_fstate_find(mail_fstate_t *st, uint32_t uid) {
    bool found;
    uint32_t i = locate(st, uid, &found);
    return found ? &st->r[i] : NULL;
}

bool mail_fstate_add(mail_fstate_t *st, const mail_rec_t *rec) {
    bool found;
    if (rec->uid == 0 || st->n >= st->cap || st->n >= MAIL_STATE_MAX || !state_ok(rec->state) ||
        !pending_ok(rec->pending))
        return false;
    uint32_t i = locate(st, rec->uid, &found);
    if (found)
        return false;
    memmove(&st->r[i + 1], &st->r[i], (st->n - i) * sizeof(st->r[0]));
    st->r[i] = *rec;
    if (!(rec->state & MAIL_REC_MOVE))
        st->r[i].move_to = 0;
    st->n++;
    if (st->uidnext && rec->uid >= st->uidnext)
        st->uidnext = rec->uid + 1;
    return true;
}

void mail_fstate_remove(mail_fstate_t *st, uint32_t uid) {
    bool found;
    uint32_t i = locate(st, uid, &found);
    if (!found)
        return;
    memmove(&st->r[i], &st->r[i + 1], (st->n - i - 1) * sizeof(st->r[0]));
    st->n--;
}

int mail_targets_parse(char *text, size_t n, const char *names[MAIL_TARGETS_MAX]) {
    if (n > MAIL_TARGETS_FILE_MAX || (n && text[n - 1] != '\n'))
        return -1;
    int count = 0;
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n') {
            if (i == start || i - start > MAIL_TARGET_NAME_MAX || count == MAIL_TARGETS_MAX)
                return -1;
            text[i] = '\0';
            names[count++] = text + start;
            start = i + 1;
        } else if (c < 0x20 || c == 0x7f) {
            return -1;
        }
    }
    return count;
}

uint32_t mail_keep_from(uint32_t exists, uint32_t cap) {
    if (exists == 0)
        return 0;
    return cap == 0 || exists <= cap ? 1 : exists - cap + 1;
}
