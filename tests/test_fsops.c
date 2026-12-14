// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs removal trace (src/fs/fat/fsops_ff.h, SOS_FSOPS_LOG): each hook's record through
// FatFs's own calls (f_unlink(), f_rename(), f_open() FA_CREATE_ALWAYS, f_truncate()), none
// for a file just created, the context copied into it, and the checks: a removal at another
// place, of another set, a chain that isn't the object's or one too many, a removal with no
// lookup (the intent ends with the call), a truncate whose entry names another chain. A
// MISMATCH latches: later removals are refused and write nothing.
//
// Every other FatFs test runs with the trace on too (tests/CMakeLists.txt), and fails on a
// MISMATCH: that is the check that it never fires falsely.

#include <stdbool.h>
#include <string.h>

#include "ff.h"
#include "fs/fat/dirtable_ff.h"
#include "fs/fat/fsops_ff.h"
#include "files/fsops.h"
#include "fsck_disk.h"
#include "test.h"

extern int fsops_mismatch_expected;     // tests/dirtable_mismatch.c

static BYTE dirbuf[19 * 32];            // FatFs's own lives only inside a call
static WCHAR lfnbuf[FF_MAX_LFN + 1];

static fsck_disk_t *setup(void) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    CHECK(fsck_disk_put_file("/d/a.txt", 5000, 1));
    CHECK(fsck_disk_put_file("/d/b.txt", 100, 2));
    CHECK(fsck_disk_put_file("/d/c.txt", 3000, 3));
    fsops_ff_reset();
    return disk;
}

static void teardown(fsck_disk_t *disk) {
    fsops_mismatch_expected = 0;
    fsops_ff_reset();
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static const fsops_rec_t *rec(uint32_t seq) {
    const fsops_rec_t *r = fsops_ff_rec(seq);
    CHECK(r != NULL);
    return r;
}

// dp at the set of `name` in /d, as a lookup leaves it (fs->dirbuf holds the set, dp->blk_ofs
// its first entry, dp->dptr its last), done by hand outside a FatFs call.
static void find_set(DIR *dp, const char *name) {
    FATFS *fs = fsck_disk_fs();
    fs->dirbuf = dirbuf;
    fs->lfnbuf = lfnbuf;
    CHECK_EQ(f_opendir(dp, "/d"), FR_OK);
    fs->dirbuf = dirbuf;                // f_opendir()'s was freed when it returned
    fs->lfnbuf = lfnbuf;
    for (;;) {
        CHECK_EQ(ffx_dir_read_file(dp), FR_OK);
        char got[64];
        unsigned len = dirbuf[32 + 3], k = 0;
        for (unsigned i = 0; i < len && k + 1 < sizeof got; i++)
            got[k++] = (char)dirbuf[(2 + i / 15) * 32 + 2 + (i % 15) * 2];
        got[k] = 0;
        if (!strcmp(got, name))
            return;
        CHECK_EQ(ffx_dir_next(dp, 0), FR_OK);
    }
}

TEST(each_removal_is_recorded_with_its_context) {
    fsck_disk_t *disk = setup();
    FILINFO fi;
    fsops_owner("shell");
    fsops_line("rm /d/a.txt");
    CHECK_EQ(f_unlink("/d/a.txt"), FR_OK);
    fsops_stats_t s = fsops_ff_stats();
    CHECK_EQ(s.seq, 3u);
    CHECK_EQ(s.unlinks, 1u);
    CHECK_EQ(s.removes, 1u);
    CHECK_EQ(s.chains, 1u);
    CHECK_EQ(s.mismatches, 0u);
    const fsops_rec_t *u = rec(1), *r = rec(2), *c = rec(3);
    CHECK_EQ(u->kind, FSOPS_UNLINK);
    CHECK(!strcmp(u->text, "/d/a.txt"));
    CHECK(!strcmp(u->ctx, "shell|rm /d/a.txt"));
    CHECK_EQ(u->size, 5000u);
    CHECK(u->clst >= 2);
    CHECK_EQ(r->kind, FSOPS_REMOVE);
    CHECK(!strcmp(r->text, "a.txt"));       // the name on the card, read before clearing
    CHECK_EQ(r->dir, u->dir);
    CHECK_EQ(r->ofs, u->ofs);
    CHECK_EQ(r->last, u->last);
    CHECK_EQ(r->clst, u->clst);
    CHECK_EQ(r->size, 5000u);
    CHECK_EQ(c->kind, FSOPS_CHAIN);
    CHECK_EQ(c->clst, u->clst);
    CHECK_EQ(c->pclst, 0u);
    CHECK(!strcmp(c->ctx, "shell|rm /d/a.txt"));
    CHECK(u->seq == 1 && c->seq == 3 && u->us < c->us);

    // A rename removes the old set and frees no chain.
    fsops_owner("cron");                    // the owner clears the line
    CHECK_EQ(f_rename("/d/b.txt", "/d/e.txt"), FR_OK);
    s = fsops_ff_stats();
    CHECK_EQ(s.seq, 5u);
    CHECK_EQ(s.renames, 1u);
    CHECK_EQ(s.chains, 1u);
    CHECK_EQ(rec(4)->kind, FSOPS_RENAME);
    CHECK(!strcmp(rec(4)->text, "/d/b.txt -> /d/e.txt"));
    CHECK(!strcmp(rec(4)->ctx, "cron"));
    CHECK_EQ(rec(5)->kind, FSOPS_REMOVE);
    CHECK(!strcmp(rec(5)->text, "b.txt"));
    CHECK_EQ(f_stat("/d/e.txt", &fi), FR_OK);

    // Overwriting an existing file frees its chain: R4, then R2 for that chain.
    FIL f;
    CHECK_EQ(f_open(&f, "/d/c.txt", FA_CREATE_ALWAYS | FA_WRITE), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    s = fsops_ff_stats();
    CHECK_EQ(s.seq, 7u);
    CHECK_EQ(s.truncs, 1u);
    CHECK_EQ(rec(6)->kind, FSOPS_TRUNC);
    CHECK(!strcmp(rec(6)->text, "/d/c.txt"));
    CHECK_EQ(rec(6)->size, 3000u);
    CHECK_EQ(rec(7)->kind, FSOPS_CHAIN);
    CHECK_EQ(rec(7)->clst, rec(6)->clst);

    // f_truncate() on an open file: its entry on the card names the chain (FTRUNC), then the
    // chain, with no removal in the call.
    CHECK_EQ(f_open(&f, "/d/e.txt", FA_WRITE), FR_OK);
    uint32_t e_clst = f.obj.sclust;
    CHECK_EQ(f_truncate(&f), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    s = fsops_ff_stats();
    CHECK_EQ(s.ftruncs, 1u);
    CHECK_EQ(s.chains_alone, 1u);
    CHECK_EQ(rec(s.seq - 1)->kind, FSOPS_FTRUNC);
    CHECK(!strcmp(rec(s.seq - 1)->text, "e.txt"));
    CHECK_EQ(rec(s.seq - 1)->clst, e_clst);
    CHECK_EQ(rec(s.seq)->kind, FSOPS_CHAIN);
    CHECK_EQ(rec(s.seq)->clst, e_clst);

    // Written since its sync, a file's entry on the card is older: not compared, no mismatch.
    CHECK(fsck_disk_put_file("/d/w.txt", 3000, 9));
    CHECK_EQ(f_open(&f, "/d/w.txt", FA_WRITE), FR_OK);
    UINT n;
    CHECK_EQ(f_lseek(&f, 3000), FR_OK);
    CHECK_EQ(f_write(&f, "more", 4, &n), FR_OK);
    CHECK_EQ(f_lseek(&f, 100), FR_OK);
    CHECK_EQ(f_truncate(&f), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);

    // A directory's removal: its own cluster is the chain.
    CHECK_EQ(f_mkdir("/d/sub"), FR_OK);
    uint32_t before = fsops_ff_stats().seq;
    CHECK_EQ(f_unlink("/d/sub"), FR_OK);
    s = fsops_ff_stats();
    CHECK_EQ(s.seq, before + 3);
    CHECK_EQ(rec(before + 3)->clst, rec(before + 1)->clst);
    CHECK_EQ(s.mismatches, 0u);
    CHECK(!s.latched);
    teardown(disk);
}

TEST(a_new_file_records_nothing) {
    fsck_disk_t *disk = setup();
    FIL f;
    UINT n;
    CHECK_EQ(f_open(&f, "/d/n1.txt", FA_CREATE_ALWAYS | FA_WRITE), FR_OK);
    CHECK_EQ(f_write(&f, "x", 1, &n), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    CHECK_EQ(f_open(&f, "/d/n2.txt", FA_OPEN_ALWAYS | FA_WRITE), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    CHECK_EQ(f_open(&f, "/d/n3.txt", FA_OPEN_APPEND | FA_WRITE), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    // ...nor does overwriting an existing empty file: it has no chain to free.
    CHECK_EQ(f_open(&f, "/d/n2.txt", FA_CREATE_ALWAYS | FA_WRITE), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    CHECK_EQ(fsops_ff_stats().seq, 0u);
    CHECK_EQ(fsops_ff_stats().truncs, 0u);
    teardown(disk);
}

TEST(a_truncate_whose_entry_names_another_chain_is_a_mismatch) {
    fsck_disk_t *disk = setup();
    fsops_mismatch_expected = 1;
    FIL f;
    CHECK_EQ(f_open(&f, "/d/a.txt", FA_WRITE), FR_OK);
    DWORD real = f.obj.sclust;
    f.obj.sclust = real + 5;            // the FIL disagrees with the card: f_truncate() refuses
    CHECK_EQ(f_truncate(&f), FR_INT_ERR);
    fsops_stats_t s = fsops_ff_stats();
    CHECK_EQ(s.mismatches, 1u);
    CHECK_EQ(s.chains, 0u);             // nothing freed
    CHECK_EQ(rec(s.seq)->why, FSOPS_ENTRY);
    CHECK(strstr(rec(s.seq)->text, "card a.txt@") != NULL);
    f.obj.sclust = real;
    CHECK_EQ(f_close(&f), FR_OK);
    teardown(disk);
}

TEST(a_removal_elsewhere_than_looked_up_is_refused_and_latches) {
    fsck_disk_t *disk = setup();
    fsops_mismatch_expected = 1;
    DIR db, da;
    find_set(&da, "a.txt");                 // FatFs about to clear a.txt's set...
    find_set(&db, "b.txt");                 // ...having looked up b.txt (f_opendir() in
    fsops_ff_intend(FSOPS_UNLINK, &db, "/d/b.txt", NULL);  // find_set() ends an intent)
    DWORD last = da.dptr;
    CHECK_EQ(ffx_dir_sdi(&da, da.blk_ofs), FR_OK);
    CHECK_EQ(fsops_ff_remove(&da, last), FR_INT_ERR);
    fsops_stats_t s = fsops_ff_stats();
    CHECK_EQ(s.mismatches, 1u);
    CHECK(s.latched && fsops_latched());
    const fsops_rec_t *m = rec(s.seq);
    CHECK_EQ(m->kind, FSOPS_MISMATCH);
    CHECK_EQ(m->why, FSOPS_PLACE);
    CHECK(strstr(m->text, "want b.txt@") != NULL);
    CHECK(strstr(m->text, "card a.txt@") != NULL);
    fsops_ff_leave(FR_OK);
    CHECK_EQ(f_closedir(&db), FR_OK);
    CHECK_EQ(f_closedir(&da), FR_OK);

    // Latched: a real removal is refused before it writes; the file stays.
    FILINFO fi;
    CHECK_EQ(f_unlink("/d/a.txt"), FR_INT_ERR);
    CHECK_EQ(f_stat("/d/a.txt", &fi), FR_OK);
    CHECK_EQ(fi.fsize, 5000u);
    s = fsops_ff_stats();
    CHECK_EQ(s.refused, 1u);
    CHECK_EQ(rec(s.seq)->why, FSOPS_LATCHED);
    CHECK_EQ(s.mismatches, 1u);             // a refusal isn't another mismatch
    CHECK_EQ(s.removes, 0u);                // nor a removal
    teardown(disk);
}

TEST(a_set_that_changed_since_the_lookup_is_a_mismatch) {
    fsck_disk_t *disk = setup();
    fsops_mismatch_expected = 1;
    FATFS *fs = fsck_disk_fs();
    DIR d;
    find_set(&d, "a.txt");
    fsops_ff_intend(FSOPS_UNLINK, &d, "/d/a.txt", NULL);
    DWORD last = d.dptr;
    CHECK_EQ(ffx_dir_sdi(&d, d.blk_ofs), FR_OK);
    CHECK_EQ(ffx_move_window(fs, d.sect), FR_OK);
    d.dir[4] ^= AM_RDO;                     // the file entry's attributes, in the window only
    CHECK_EQ(fsops_ff_remove(&d, last), FR_INT_ERR);
    CHECK_EQ(rec(fsops_ff_stats().seq)->why, FSOPS_SET);
    d.dir[4] ^= AM_RDO;
    fsops_ff_leave(FR_OK);
    CHECK_EQ(f_closedir(&d), FR_OK);
    teardown(disk);
}

TEST(the_chain_freed_must_be_the_objects_once) {
    fsck_disk_t *disk = setup();
    fsops_mismatch_expected = 1;
    FATFS *fs = fsck_disk_fs();
    DIR d;
    find_set(&d, "a.txt");
    fsops_ff_intend(FSOPS_UNLINK, &d, "/d/a.txt", NULL);
    uint32_t clst = rec(1)->clst;
    DWORD last = d.dptr;
    CHECK_EQ(ffx_dir_sdi(&d, d.blk_ofs), FR_OK);
    CHECK_EQ(fsops_ff_remove(&d, last), FR_OK);
    FFOBJID obj = {.fs = fs, .sclust = clst + 7};
    CHECK_EQ(fsops_ff_chain(&obj, clst + 7, 0), FR_INT_ERR);
    CHECK_EQ(rec(fsops_ff_stats().seq)->why, FSOPS_CHAIN_START);
    fsops_ff_leave(FR_OK);
    fsops_ff_reset();
    CHECK_EQ(f_closedir(&d), FR_OK);

    // The right chain passes once; a second is one too many.
    find_set(&d, "a.txt");
    fsops_ff_intend(FSOPS_UNLINK, &d, "/d/a.txt", NULL);
    last = d.dptr;
    CHECK_EQ(ffx_dir_sdi(&d, d.blk_ofs), FR_OK);
    CHECK_EQ(fsops_ff_remove(&d, last), FR_OK);
    obj.sclust = clst;
    CHECK_EQ(fsops_ff_chain(&obj, clst, 0), FR_OK);
    CHECK_EQ(fsops_ff_chain(&obj, clst, 0), FR_INT_ERR);
    CHECK_EQ(rec(fsops_ff_stats().seq)->why, FSOPS_CHAIN_EXTRA);
    fsops_ff_leave(FR_OK);
    fsops_ff_reset();
    CHECK_EQ(f_closedir(&d), FR_OK);

    // A rename frees no chain at all.
    find_set(&d, "a.txt");
    fsops_ff_intend(FSOPS_RENAME, &d, "/d/a.txt", "/d/z.txt");
    CHECK_EQ(fsops_ff_chain(&obj, clst, 0), FR_INT_ERR);
    CHECK_EQ(rec(fsops_ff_stats().seq)->why, FSOPS_CHAIN_EXTRA);
    fsops_ff_leave(FR_OK);
    CHECK_EQ(f_closedir(&d), FR_OK);
    teardown(disk);
}

TEST(the_intent_ends_with_the_call) {
    fsck_disk_t *disk = setup();
    fsops_mismatch_expected = 1;
    DIR d;
    FILINFO fi;
    find_set(&d, "a.txt");
    fsops_ff_intend(FSOPS_UNLINK, &d, "/d/a.txt", NULL);
    CHECK_EQ(f_stat("/d/c.txt", &fi), FR_OK);  // any call's LEAVE_FF ends the intent
    CHECK_EQ(f_closedir(&d), FR_OK);
    find_set(&d, "a.txt");
    DWORD last = d.dptr;
    CHECK_EQ(ffx_dir_sdi(&d, d.blk_ofs), FR_OK);
    CHECK_EQ(fsops_ff_remove(&d, last), FR_INT_ERR);
    CHECK_EQ(rec(fsops_ff_stats().seq)->why, FSOPS_NO_INTENT);
    CHECK_EQ(f_closedir(&d), FR_OK);
    teardown(disk);
}

TEST(the_ring_keeps_the_last_records) {
    fsck_disk_t *disk = setup();
    for (int i = 0; i < FSOPS_RING + 10; i++) {
        CHECK(fsck_disk_put_file("/d/t.txt", 10, (uint32_t)i));
        CHECK_EQ(f_unlink("/d/t.txt"), FR_OK);
    }
    fsops_stats_t s = fsops_ff_stats();
    CHECK(s.seq > FSOPS_RING);
    CHECK(fsops_ff_rec(s.seq - FSOPS_RING) == NULL);
    CHECK(fsops_ff_rec(s.seq - FSOPS_RING + 1) != NULL);
    CHECK_EQ(rec(s.seq)->seq, s.seq);
    CHECK(fsops_ff_rec(s.seq + 1) == NULL);
    CHECK(fsops_ff_rec(0) == NULL);
    CHECK_EQ(s.mismatches, 0u);
    teardown(disk);
}

TEST_MAIN(
    RUN(each_removal_is_recorded_with_its_context);
    RUN(a_new_file_records_nothing);
    RUN(a_truncate_whose_entry_names_another_chain_is_a_mismatch);
    RUN(a_removal_elsewhere_than_looked_up_is_refused_and_latches);
    RUN(a_set_that_changed_since_the_lookup_is_a_mismatch);
    RUN(the_chain_freed_must_be_the_objects_once);
    RUN(the_intent_ends_with_the_call);
    RUN(the_ring_keeps_the_last_records);
)
