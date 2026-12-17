// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The directory tables' side of FatFs (#1008): see dirtable_ff.h and docs/design/dir-table.md
// §4-§5. Everything here runs inside a FatFs call, on the core that runs FatFs.

#include "fs/fat/dirtable_ff.h"
#include "files/namehash.h"

#ifdef SOS_DIRTABLE_HOST_ENV
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#endif

// exFAT's directory entries (the specification's offsets, as ff.c names them).
#define SZDIRE        32
#define XDIR_TYPE     0
#define XDIR_NUMSEC   1
#define XDIR_NUMNAME  35
#define XDIR_NAMEHASH 36
#define XDIR_NAME0    64        // the first name unit: entry 2's byte 2
#define ET_FILEDIR    0x85
#define NO_END        UINT32_MAX
#define MAX_PDRV      16

static unsigned char off[MAX_PDRV];     // tables switched off for this physical drive
static DIR *build_dp;                   // the DIR whose scan feeds the build (hook 2), or NULL
static uint32_t build_hi;               // entries the scan has passed: [0, build_hi)
static uint32_t build_end;              // the scan's first type-0x00 entry, or NO_END
static const DIR *alloc_dp;             // dir_alloc() working from a hint (hook 3), or NULL
static dirtable_ff_stats_t st;
static int verify_off;                  // the self-check switched off (dirtable_ff_verify())

// ---------------------------------------------------------------- the host's environment

#ifdef SOS_DIRTABLE_HOST_ENV
// The host tests' FatFs: tables on every volume, with malloc and a heap that always has room.
// A test that wants another budget or a refusing heap calls dirtable_init() first.
static void *h_alloc(size_t n) { return malloc(n); }
static void h_release(void *p) { free(p); }
static size_t h_largest(void) { return SIZE_MAX / 2; }
static size_t h_reserve(void) { return 0; }
static uint32_t h_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}
static const dirtable_env_t host_env = {h_alloc, h_release, h_largest, h_reserve, h_now, NULL,
                                        false};
#endif

static int active(const FATFS *fs) {
#ifdef SOS_DIRTABLE_HOST_ENV
    if (!dirtable_ready()) dirtable_init(&host_env);
#endif
    return dirtable_ready() && fs->fs_type == FS_EXFAT && fs->pdrv < MAX_PDRV && !off[fs->pdrv];
}

static WORD ld16(const BYTE *p) {
    return (WORD)(p[0] | p[1] << 8);
}

// The directory's size in entries (what it has allocated), within the tables' positions.
static uint32_t entries_of(const DIR *dp) {
    uint64_t n = (uint64_t)dp->obj.objsize / SZDIRE;
    return n > DT_MAX_POS + 1 ? DT_MAX_POS + 1 : (uint32_t)n;
}

static uint32_t sectors_of(uint32_t n_entries) {
    return (n_entries * SZDIRE + 511) / 512;
}

// ---------------------------------------------------------------- names

// The key of the name looked up (§6): the up-cased units up to its end.
static uint16_t key_lfn(const WCHAR *s) {
    uint32_t h = NAMEHASH_INIT;
    for (; *s; s++) h = namehash_step(h, (uint16_t)ff_wtoupper(*s));
    return dirtable_key_fold(h);
}

// The key of the set in fs->dirbuf: its XDIR_NumName units, up to a 0 unit if one comes first.
static uint16_t key_dirbuf(const BYTE *d) {
    uint32_t h = NAMEHASH_INIT;
    unsigned di = XDIR_NAME0;
    for (unsigned nc = d[XDIR_NUMNAME]; nc; nc--, di += 2) {
        if (di % SZDIRE == 0) di += 2;
        WCHAR u = ld16(d + di);
        if (!u) break;
        h = namehash_step(h, (uint16_t)ff_wtoupper(u));
    }
    return dirtable_key_fold(h);
}

// dir_find() skips a set whose NameLength is over FF_MAX_LFN before comparing; name_matches()
// doesn't, which is the same only while FF_MAX_LFN is exFAT's maximum.
_Static_assert(FF_MAX_LFN == 255, "name_matches() relies on FF_MAX_LFN being exFAT's 255");

// The scan's own test of the set in fs->dirbuf (dir_find(), ff.c): NameHash, then the name up to
// case, unit by unit.
static int name_matches(const FATFS *fs, WORD hash) {
    const BYTE *d = fs->dirbuf;
    if (ld16(d + XDIR_NAMEHASH) != hash) return 0;
    unsigned nc = d[XDIR_NUMNAME], di = XDIR_NAME0, ni = 0;
    for (; nc; nc--, di += 2, ni++) {
        if (di % SZDIRE == 0) di += 2;
        if (ff_wtoupper(ld16(d + di)) != ff_wtoupper(fs->lfnbuf[ni])) break;
    }
    return nc == 0 && !fs->lfnbuf[ni];
}

// ---------------------------------------------------------------- the scans, for the self-check

#ifdef SOS_DIRTABLE_VERIFY
// dir_find()'s exFAT scan, unpatched: from entry 0, the first set whose name matches.
static FRESULT plain_find(DIR *dp, WORD hash) {
    FRESULT res = ffx_dir_sdi(dp, 0);
    if (res != FR_OK) return res;
    while ((res = ffx_dir_read_file(dp)) == FR_OK)
        if (name_matches(dp->obj.fs, hash)) break;
    return res;
}

// dir_alloc()'s choice, read-only: the first run of n free entries from entry 0, counting the
// entries past the directory's end as free (dir_alloc() would stretch it there). UINT32_MAX if
// the directory couldn't be read.
static uint32_t plain_fit(const DIR *dp, uint32_t n) {
    DIR dj = *dp;
    FATFS *fs = dj.obj.fs;
    uint32_t run = 0, idx = 0;
    FRESULT res = ffx_dir_sdi(&dj, 0);
    while (res == FR_OK) {
        res = ffx_move_window(fs, dj.sect);
        if (res != FR_OK) return UINT32_MAX;
        idx = dj.dptr / SZDIRE;
        if (!(dj.dir[XDIR_TYPE] & 0x80)) {
            if (++run == n) return idx + 1 - n;
        } else {
            run = 0;
        }
        res = ffx_dir_next(&dj, 0);
    }
    return res == FR_NO_FILE ? idx + 1 - run : UINT32_MAX;
}

static void check_failed(const char *what, const FATFS *fs) {
    dirtable_ff_mismatch(what, fs->lfnbuf);
    dirtable_drop_all();
}
#endif

// ---------------------------------------------------------------- hook 1: lookups and builds

static void start_build(DIR *dp) {
    FATFS *fs = dp->obj.fs;
    if (dirtable_marked(fs->id, dp->obj.sclust)) return;
    // The scan is followed even if no build began: a build that waited for room learns from the
    // scan's progress whether the directory is large (dirtable_build_progress()).
    bool began = dirtable_build_begin(fs->id, dp->obj.sclust, entries_of(dp));
    build_dp = dp;
    build_hi = 0;
    build_end = NO_END;
    if (began) dirtable_build_cluster(0, dp->obj.sclust);
}

// Reads the set the table says is at pos, as the scan would read it (§4.2 step 3). False: it
// isn't there, or isn't a set with that key: the table is stale.
static int read_candidate(DIR *dp, uint32_t pos, uint16_t key) {
    FATFS *fs = dp->obj.fs;
    if (ffx_dir_sdi(dp, pos * SZDIRE) != FR_OK) return 0;
    if (ffx_move_window(fs, dp->sect) != FR_OK) return 0;
    if (dp->dir[XDIR_TYPE] != ET_FILEDIR) return 0;   // first: dir_read() would skip forward
    if (ffx_dir_read_file(dp) != FR_OK) return 0;
    if (dp->blk_ofs != pos * SZDIRE) return 0;
    return key_dirbuf(fs->dirbuf) == key;
}

int dirtable_ff_find(DIR *dp, WORD hash, FRESULT *res) {
    FATFS *fs = dp->obj.fs;
    DWORD scl = dp->obj.sclust;
    build_dp = NULL;
    if (!active(fs) || scl == 0) return 0;
    uint16_t key = key_lfn(fs->lfnbuf);
    uint32_t pos = 0;
    dt_find_t r = dirtable_candidate(fs->id, scl, key, true, 0, &pos);
    if (r == DT_NO_TABLE) {
        dirtable_lookup_end();
        start_build(dp);
        return 0;
    }
    st.lookups++;
    FRESULT ans = FR_NO_FILE;
    while (r == DT_FOUND) {
        if (!read_candidate(dp, pos, key)) {
            // Stale (§4.2 step 4): drop it and scan from entry 0, which answers (and may build).
            dirtable_lookup_end();
            dirtable_drop(fs->id, scl);
            st.stale++;
            if (ffx_dir_sdi(dp, 0) != FR_OK) {
                *res = FR_INT_ERR;          // it worked a moment ago, in dir_find()
                return 1;
            }
            start_build(dp);
            return 0;
        }
        if (name_matches(fs, hash)) {
            ans = FR_OK;
            break;
        }
        st.collisions++;                    // another name with the same key
        r = dirtable_candidate(fs->id, scl, key, false, pos, &pos);
    }
    dirtable_lookup_end();
    if (ans == FR_OK) {
        st.hits++;
    } else {
        st.absent++;
        dp->sect = 0;                       // as a scan's miss leaves it
    }
#ifdef SOS_DIRTABLE_VERIFY
    if (verify_off) {
        *res = ans;
        return 1;
    }
    DIR dj = *dp;
    FRESULT s = plain_find(&dj, hash);
    st.verified++;
    if ((s == FR_OK || s == FR_NO_FILE) &&
        (s != ans || (s == FR_OK && dj.blk_ofs != dp->blk_ofs)))
        check_failed("lookup", fs);
    *dp = dj;                               // the scan's state and answer, whatever happened
    ans = s;
#endif
    *res = ans;
    return 1;
}

void dirtable_ff_entry(const DIR *dp, BYTE b) {
    if (dp != build_dp) return;
    uint32_t idx = dp->dptr / SZDIRE;
    if (idx + 1 > build_hi) build_hi = idx + 1;
    dirtable_build_progress(sectors_of(build_hi));
    if (b == 0) {
        build_end = idx;
    } else if ((b & 0x80) && b != ET_FILEDIR) {
        dirtable_build_used(idx);           // in use, outside any set the scan reads (§4.6)
    }
}

void dirtable_ff_scan_set(DIR *dp) {
    if (dp != build_dp) return;
    const BYTE *d = dp->obj.fs->dirbuf;
    uint32_t pos = dp->blk_ofs / SZDIRE, n = (uint32_t)d[XDIR_NUMSEC] + 1;
    if (pos + n > build_hi) build_hi = pos + n;
    dirtable_build_progress(sectors_of(build_hi));      // also after a build that waited
    if (dirtable_building()) dirtable_build_set(key_dirbuf(d), pos, n);
}

static void finish_build(void) {
    uint32_t end = build_end != NO_END ? build_end : build_hi;
    dirtable_build_end(end, sectors_of(build_hi));
}

FRESULT dirtable_ff_scan_end(DIR *dp, FRESULT res, WORD hash) {
    (void)hash;
    if (dp != build_dp) return res;
    build_dp = NULL;
    if (!dirtable_building()) return res;
    if (res == FR_NO_FILE) {                // a miss: the scan read the whole directory
        finish_build();
        return res;
    }
    if (res != FR_OK || sectors_of(build_hi) < DT_MIN_SECTORS || !dirtable_fits(entries_of(dp))) {
        dirtable_build_abort();
        return res;
    }
    // A hit past DT_MIN_SECTORS: the rest of the directory on a copy, then dp back on the match
    // (§4.6), so the caller sees a plain hit.
    DWORD blk = dp->blk_ofs;
    DIR dj = *dp;
    build_dp = &dj;
    FRESULT r = FR_OK;
    while (dirtable_building() && (r = ffx_dir_read_file(&dj)) == FR_OK) dirtable_ff_scan_set(&dj);
    build_dp = NULL;
    if (dirtable_building() && r == FR_NO_FILE) finish_build();
    else dirtable_build_abort();
    FRESULT back = ffx_dir_sdi(dp, blk);
    if (back == FR_OK) back = ffx_dir_read_file(dp);
    return back;
}

// ---------------------------------------------------------------- hook 9: the cluster map

_Static_assert(FF_MIN_SS == FF_MAX_SS, "a fixed sector size: clusters are csize * FF_MAX_SS");

static DWORD cluster_bytes(const FATFS *fs) {
    return (DWORD)fs->csize * FF_MAX_SS;
}

void dirtable_ff_seek(DIR *dp, DWORD *clst, DWORD *ofs, DWORD csz) {
    FATFS *fs = dp->obj.fs;
    DWORD scl = dp->obj.sclust;
    // Root (no table), a contiguous directory (its walk reads no FAT), or nothing to skip.
    if (*ofs < csz || scl == 0 || *clst != scl || dp->obj.stat == 2 || !active(fs)) return;
    uint32_t idx = *ofs / csz, at = 0, c = 0;
    if (!dirtable_cluster(fs->id, scl, idx, &at, &c)) return;
    if (at == 0 || at > idx || c < 2 || c >= fs->n_fatent) return;     // checked in every build
#ifdef SOS_DIRTABLE_VERIFY
    if (!verify_off) {
        DWORD w = scl;
        for (uint32_t i = 0; i < at && w >= 2 && w < fs->n_fatent; i++)
            w = ffx_get_fat(&dp->obj, w);
        if (w == 0xFFFFFFFF) return;            // a disk error: FatFs's own walk meets it
        st.verified++;
        if (w != c) {
            check_failed("cluster map", fs);
            return;
        }
    }
#endif
    st.seeks++;
    *clst = c;
    *ofs -= at * csz;
}

void dirtable_ff_cluster(const DIR *dp, DWORD ofs) {
    if (dp != build_dp || !dirtable_building()) return;
    dirtable_build_cluster(ofs / cluster_bytes(dp->obj.fs), dp->clust);
}

void dirtable_ff_grew(const DIR *dp, DWORD ofs, DWORD clst) {
    FATFS *fs = dp->obj.fs;
    if (!active(fs) || dp->obj.sclust == 0) return;
    dirtable_grew(fs->id, dp->obj.sclust, ofs / cluster_bytes(fs), clst);
}

// ---------------------------------------------------------------- hook 3: allocation

DWORD dirtable_ff_alloc_start(DIR *dp, UINT n_ent) {
    FATFS *fs = dp->obj.fs;
    alloc_dp = NULL;
    if (!active(fs) || dp->obj.sclust == 0) return 0;
    uint32_t hint;
    if (!dirtable_hint(fs->id, dp->obj.sclust, n_ent, &hint)) return 0;
    st.hints++;
#ifdef SOS_DIRTABLE_VERIFY
    uint32_t plain = verify_off ? hint : plain_fit(dp, n_ent);
    st.verified += !verify_off;
    if (plain == UINT32_MAX) return 0;
    if (plain != hint) {
        check_failed("allocation", fs);
        return 0;
    }
#endif
    // A hint at or past the directory's end: start on its last entry, which is in use (or the
    // hint would be lower), so dir_alloc() stretches the directory as it would have (§4.3).
    uint32_t total = entries_of(dp);
    if (total == 0) return 0;
    if (hint >= total) hint = total - 1;
    alloc_dp = dp;
    return hint * SZDIRE;
}

int dirtable_ff_alloc_check(const DIR *dp, int is_free) {
    if (dp != alloc_dp) return 1;
    const FATFS *fs = dp->obj.fs;
    uint32_t idx = dp->dptr / SZDIRE;
    int ok;
    switch (dirtable_entry(fs->id, dp->obj.sclust, idx)) {
    case DT_ENTRY_FREE: ok = is_free; break;
    case DT_ENTRY_USED: ok = !is_free; break;
    case DT_ENTRY_PAST_END:
        if (is_free) return 1;
        dirtable_mark_offspec(fs->id, dp->obj.sclust);  // in use after the end (§4.3)
        alloc_dp = NULL;
        return 0;
    default: ok = 0; break;                             // the table went: start again
    }
    if (!ok) {
        dirtable_drop(fs->id, dp->obj.sclust);
        alloc_dp = NULL;
    }
    return ok;
}

// ---------------------------------------------------------------- hooks 4-8

void dirtable_ff_register(const DIR *dp, UINT n_ent) {
    const FATFS *fs = dp->obj.fs;
    alloc_dp = NULL;
    dirtable_ff_wrote();
    if (!active(fs) || dp->obj.sclust == 0) return;
    dirtable_insert(fs->id, dp->obj.sclust, key_lfn(fs->lfnbuf), dp->blk_ofs / SZDIRE, n_ent,
                    entries_of(dp));
}

void dirtable_ff_remove(const DIR *dp, DWORD blk_ofs, DWORD last) {
    const FATFS *fs = dp->obj.fs;
    dirtable_ff_wrote();
    if (!active(fs) || dp->obj.sclust == 0) return;
    dirtable_remove(fs->id, dp->obj.sclust, blk_ofs / SZDIRE, (last - blk_ofs) / SZDIRE + 1,
                    entries_of(dp));
}

void dirtable_ff_forget(const FATFS *fs, DWORD sclust) {
    if (dirtable_ready()) dirtable_forget(fs->id, sclust);
}

void dirtable_ff_reset(void) {
    build_dp = NULL;
    alloc_dp = NULL;
    if (dirtable_ready()) dirtable_drop_all();
}

void dirtable_ff_wrote(void) {
    if (dirtable_ready()) dirtable_wrote();
}

dt_leave_t dirtable_ff_group(FRESULT res) {
    switch (res) {
    case FR_OK:
    case FR_NO_FILE:
    case FR_NO_PATH:
    case FR_INVALID_NAME:
    case FR_EXIST:
    case FR_LOCKED:
    case FR_TOO_MANY_OPEN_FILES:
    case FR_WRITE_PROTECTED:
    case FR_INVALID_OBJECT:
    case FR_INVALID_DRIVE:
    case FR_NOT_ENABLED:
    case FR_NO_FILESYSTEM:
    case FR_INVALID_PARAMETER:
        return DT_LEAVE_OK;
    case FR_DENIED:
        return DT_LEAVE_DENIED;
    default:                    // FR_DISK_ERR, FR_INT_ERR, FR_NOT_READY, FR_MKFS_ABORTED,
        return DT_LEAVE_ERROR;  // FR_TIMEOUT, FR_NOT_ENOUGH_CORE
    }
}

FRESULT dirtable_ff_leave(FRESULT res) {
    build_dp = NULL;
    alloc_dp = NULL;
    if (dirtable_ready()) dirtable_leave(dirtable_ff_group(res));
    return res;
}

void dirtable_ff_verify(int on) {
    verify_off = !on;
}

// Any change drops every table, both ways: while off, the hooks don't run, so a table kept across
// an off period would miss the changes made meanwhile (a false "absent", a stale cluster map).
// Called between FatFs calls, never inside one.
void dirtable_ff_enable(BYTE pdrv, int on) {
    if (pdrv >= MAX_PDRV || off[pdrv] == !on) return;
    off[pdrv] = !on;
    if (dirtable_ready()) dirtable_drop_all();
}

dirtable_ff_stats_t dirtable_ff_stats(void) {
    return st;
}
