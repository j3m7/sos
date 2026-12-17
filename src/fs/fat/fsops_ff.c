// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs removal trace's records and checks (fs/fat/fsops_ff.h says what and why). FatFs runs
// on core 0 only and isn't reentrant (FF_FS_REENTRANT 0): one call at a time, so one intent.

#include "fs/fat/fsops_ff.h"
#include "files/fsops.h"

#include <stdio.h>
#include <string.h>

#define SZDIRE 32
#define SET_MAX 19                      // a file entry, a stream extension, 17 name entries
#define X_NUMSEC 1                      // in the file entry: how many entries follow
#define X_NUMNAME (SZDIRE + 3)          // in the stream extension (the set's second entry)
#define X_FSTCLUS (SZDIRE + 20)
#define X_SIZE (SZDIRE + 24)
#define FSOPS_FA_MODIFIED 0x40          // ff.c's private FA_MODIFIED: written since the sync

static struct {
    bool armed;                         // a lookup in this call, until LEAVE_FF
    bool removed, chained;              // its dir_remove() and remove_chain() happened
    uint8_t op;
    uint32_t dir, ofs, last;
    uint32_t clst, size;
    unsigned n;                         // entries in set
    uint8_t set[SET_MAX * SZDIRE];      // as the lookup read it (fs->dirbuf)
} in;

// The set read back by fsops_ff_remove() or fsops_ff_ftrunc(): static, not on the stack, which
// is deep when a removal comes from an SSH session's shell (FatFs isn't reentrant: one at a
// time).
static uint8_t card[SET_MAX * SZDIRE];
static char want_name[28], card_name[28];

static fsops_rec_t ring[FSOPS_RING];
static fsops_stats_t st;
static char owner[16], line[24];

static uint32_t ld32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// The set's name, UTF-8, cut to fit n bytes (with its '\0'); '?' for what isn't decodable.
static void set_name(const uint8_t *set, unsigned entries, char *out, size_t n) {
    size_t k = 0;
    unsigned len = entries >= 2 ? set[X_NUMNAME] : 0;
    for (unsigned i = 0; i < len && k + 4 < n; i++) {
        unsigned e = 2 + i / 15;
        if (e >= entries)
            break;
        const uint8_t *c = set + e * SZDIRE + 2 + (i % 15) * 2;
        unsigned w = c[0] | (unsigned)c[1] << 8;
        if (w < 0x80) {
            out[k++] = w >= 0x20 ? (char)w : '?';
        } else if (w < 0x800) {
            out[k++] = (char)(0xC0 | w >> 6);
            out[k++] = (char)(0x80 | (w & 0x3F));
        } else if (w >= 0xD800 && w < 0xE000) {
            out[k++] = '?';             // half of a pair: not worth joining in a trace
        } else {
            out[k++] = (char)(0xE0 | w >> 12);
            out[k++] = (char)(0x80 | (w >> 6 & 0x3F));
            out[k++] = (char)(0x80 | (w & 0x3F));
        }
    }
    out[k] = 0;
}

static fsops_rec_t *rec(int kind) {
    fsops_rec_t *r = &ring[st.seq % FSOPS_RING];
    memset(r, 0, sizeof *r);
    r->seq = ++st.seq;
    r->kind = (uint8_t)kind;
    r->us = fsops_port_now_us();
    if (line[0])
        snprintf(r->ctx, sizeof r->ctx, "%.15s|%.23s", owner, line);
    else
        snprintf(r->ctx, sizeof r->ctx, "%.15s", owner);
    return r;
}

// Records the MISMATCH, latches, reports; FR_INT_ERR for the caller to return before it frees
// or clears anything. `want` is the set looked up (in.set, or NULL), `got` the one read back
// (card, or NULL); op names the call (an FTRUNC's, or the intent's).
static FRESULT mismatch(int why, int op, uint32_t dir, uint32_t ofs, uint32_t last,
                        uint32_t clst, uint32_t pclst, uint32_t want_clst, const uint8_t *want,
                        unsigned want_n, const uint8_t *got, unsigned got_n) {
    fsops_rec_t *r = rec(FSOPS_MISMATCH);
    r->why = (uint8_t)why;
    r->dir = dir;
    r->ofs = ofs;
    r->last = last;
    r->clst = clst;
    r->pclst = pclst;
    r->res = FR_INT_ERR;
    strcpy(want_name, "-");
    strcpy(card_name, "-");
    if (want && want_n)
        set_name(want, want_n, want_name, sizeof want_name);
    if (got && got_n)
        set_name(got, got_n, card_name, sizeof card_name);
    snprintf(r->text, sizeof r->text, "op %s want %s@%lu card %s@%lu",
             op ? fsops_kind_name(op) : "none", want_name, (unsigned long)want_clst, card_name,
             (unsigned long)(got && got_n >= 2 ? ld32(got + X_FSTCLUS) : 0));
    st.mismatches++;
    st.latched = true;
    fsops_port_mismatch(r);
    return FR_INT_ERR;
}

static FRESULT refuse(fsops_rec_t *r) {
    r->why = FSOPS_LATCHED;
    r->res = FR_INT_ERR;
    st.refused++;
    return FR_INT_ERR;
}

void fsops_ff_intend(int op, const DIR *dp, const TCHAR *path, const TCHAR *path2) {
    FATFS *fs = dp->obj.fs;
    memset(&in, 0, sizeof in);
    in.armed = true;
    in.op = (uint8_t)op;
    in.dir = dp->obj.sclust;
    in.ofs = dp->blk_ofs;
    in.last = dp->dptr;
    if (fs->fs_type == FS_EXFAT) {
        unsigned n = fs->dirbuf[X_NUMSEC] + 1u;
        in.n = n > SET_MAX ? SET_MAX : n;
        memcpy(in.set, fs->dirbuf, in.n * SZDIRE);
        if (in.n >= 2) {
            in.clst = ld32(in.set + X_FSTCLUS);
            in.size = ld32(in.set + X_SIZE);
        }
    }
    op == FSOPS_UNLINK ? st.unlinks++ : op == FSOPS_RENAME ? st.renames++ : st.truncs++;
    fsops_rec_t *r = rec(op);
    r->dir = in.dir;
    r->ofs = in.ofs;
    r->last = in.last;
    r->clst = in.clst;
    r->size = in.size;
    snprintf(r->text, sizeof r->text, path2 ? "%s -> %s" : "%s", path ? path : "?",
             path2 ? path2 : "");
}

FRESULT fsops_ff_remove(DIR *dp, DWORD last) {
    FATFS *fs = dp->obj.fs;
    fsops_rec_t *r = rec(FSOPS_REMOVE);
    r->dir = dp->obj.sclust;
    r->ofs = dp->blk_ofs;
    r->last = last;
    if (st.latched)
        return refuse(r);
    if (fs->fs_type != FS_EXFAT) {
        st.removes++;
        return FR_OK;                   // SOS mounts exFAT only; a FAT test volume isn't checked
    }
    // The set as FatFs sees it now, through its window (the card's sectors, or a sector changed
    // in the window and not yet written back): what dir_remove() is about to clear. dp is at its
    // first entry (dir_sdi(dp, blk_ofs)); a copy walks it, so dir_remove() starts from where it
    // was. The window may move (and write back a changed sector first, as dir_remove()'s own
    // walk would); dir_remove() moves it back.
    unsigned n = 0;
    DIR d = *dp;
    FRESULT res;
    for (;;) {
        res = ffx_move_window(fs, d.sect);
        if (res != FR_OK)
            break;
        memcpy(card + n * SZDIRE, d.dir, SZDIRE);
        if (++n == SET_MAX || d.dptr >= last)
            break;
        res = ffx_dir_next(&d, 0);
        if (res != FR_OK)
            break;
    }
    if (res != FR_OK) {
        r->res = (uint8_t)res;
        return res == FR_NO_FILE ? FR_INT_ERR : res;   // as dir_remove() would end
    }
    if (n >= 2) {
        r->clst = ld32(card + X_FSTCLUS);
        r->size = ld32(card + X_SIZE);
    }
    set_name(card, n, r->text, sizeof r->text);
    if (!in.armed || (in.op != FSOPS_UNLINK && in.op != FSOPS_RENAME))
        return mismatch(FSOPS_NO_INTENT, in.armed ? in.op : 0, r->dir, r->ofs, last, r->clst, 0,
                        in.clst, in.armed ? in.set : NULL, in.n, card, n);
    if (in.dir != dp->obj.sclust || in.ofs != dp->blk_ofs || in.last != last)
        return mismatch(FSOPS_PLACE, in.armed ? in.op : 0, r->dir, r->ofs, last, r->clst, 0,
                        in.clst, in.armed ? in.set : NULL, in.n, card, n);
    if (n != in.n || memcmp(card, in.set, n * SZDIRE))
        return mismatch(FSOPS_SET, in.armed ? in.op : 0, r->dir, r->ofs, last, r->clst, 0,
                        in.clst, in.armed ? in.set : NULL, in.n, card, n);
    in.removed = true;
    st.removes++;
    return FR_OK;
}

FRESULT fsops_ff_chain(const FFOBJID *obj, DWORD clst, DWORD pclst) {
    fsops_rec_t *r = rec(FSOPS_CHAIN);
    r->dir = obj->sclust;
    r->clst = clst;
    r->pclst = pclst;
    r->stat = obj->stat;
    r->size = (uint32_t)obj->objsize;
    if (st.latched)
        return refuse(r);
    if (!in.armed || (in.op == FSOPS_UNLINK && !in.removed)) {
        st.chains++;
        st.chains_alone++;              // f_truncate(), f_mkdir()'s failure: nothing to check
        return FR_OK;
    }
    if (obj->fs->fs_type != FS_EXFAT) {
        st.chains++;
        return FR_OK;
    }
    if (in.op == FSOPS_RENAME || in.chained)
        return mismatch(FSOPS_CHAIN_EXTRA, in.op, in.dir, in.ofs, in.last, clst, pclst, in.clst,
                        in.set, in.n, NULL, 0);
    if (pclst != 0 || clst != in.clst)
        return mismatch(FSOPS_CHAIN_START, in.op, in.dir, in.ofs, in.last, clst, pclst, in.clst,
                        in.set, in.n, NULL, 0);
    in.chained = true;
    st.chains++;
    return FR_OK;
}

FRESULT fsops_ff_ftrunc(FIL *fp) {
    FATFS *fs = fp->obj.fs;
    fsops_rec_t *r = rec(FSOPS_FTRUNC);
    r->dir = fp->obj.c_scl;
    r->ofs = fp->obj.c_ofs;
    r->clst = fp->obj.sclust;
    r->pclst = (uint32_t)fp->fptr;
    r->stat = fp->obj.stat;
    r->size = (uint32_t)fp->obj.objsize;
    if (st.latched)
        return refuse(r);
    // Written since its last sync, the file's entry on the card is older than the FIL: nothing
    // to compare with. An empty file frees nothing.
    if (fs->fs_type != FS_EXFAT || (fp->flag & FSOPS_FA_MODIFIED) || fp->obj.sclust == 0) {
        st.ftruncs++;
        return FR_OK;
    }
    // The entry set, through FatFs's window, into a buffer of ours: f_truncate() holds no name
    // buffer (fs->dirbuf is only set inside the calls that make one).
    BYTE *keep = fs->dirbuf;
    fs->dirbuf = card;
    DIR d;
    memset(&d, 0, sizeof d);
    FRESULT res = ffx_load_obj_xdir(&d, &fp->obj);
    fs->dirbuf = keep;
    if (res != FR_OK) {
        r->res = (uint8_t)res;
        return res;
    }
    unsigned n = card[X_NUMSEC] + 1u;
    n = n > SET_MAX ? SET_MAX : n;
    set_name(card, n, r->text, sizeof r->text);
    if (ld32(card + X_FSTCLUS) != fp->obj.sclust)
        return mismatch(FSOPS_ENTRY, FSOPS_FTRUNC, fp->obj.c_scl, fp->obj.c_ofs, 0,
                        fp->obj.sclust, (uint32_t)fp->fptr, fp->obj.sclust, NULL, 0, card, n);
    st.ftruncs++;
    return FR_OK;
}

FRESULT fsops_ff_leave(FRESULT res) {
    in.armed = false;
    return res;
}

void fsops_owner(const char *o) {
    snprintf(owner, sizeof owner, "%s", o ? o : "");
    line[0] = 0;
}

void fsops_line(const char *l) {
    snprintf(line, sizeof line, "%s", l ? l : "");
}

fsops_stats_t fsops_ff_stats(void) {
    return st;
}

const fsops_rec_t *fsops_ff_rec(uint32_t seq) {
    if (seq == 0 || seq > st.seq || st.seq - seq >= FSOPS_RING)
        return NULL;
    return &ring[(seq - 1) % FSOPS_RING];
}

bool fsops_latched(void) {
    return st.latched;
}

const char *fsops_kind_name(int kind) {
    static const char *const names[] = {"?", "unlink", "rename", "trunc", "remove", "chain",
                                        "ftrunc", "MISMATCH"};
    return kind > 0 && kind <= FSOPS_MISMATCH ? names[kind] : "?";
}

const char *fsops_why_name(int why) {
    static const char *const names[] = {"", "no-intent", "place", "set", "chain-start",
                                        "chain-extra", "entry", "latched"};
    return why >= 0 && why <= FSOPS_LATCHED ? names[why] : "?";
}

void fsops_ff_reset(void) {
    memset(&in, 0, sizeof in);
    memset(ring, 0, sizeof ring);
    memset(&st, 0, sizeof st);
    owner[0] = line[0] = 0;
}
