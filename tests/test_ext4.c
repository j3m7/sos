// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4 under SOS's parameters, on the host (docs/design/ext4.md §9, phase 1): the formats
// SOS makes are clean by e2fsck, files survive a remount, and the shape check (§5.5) accepts
// what `sd format` makes and refuses the rest, a volume made by Linux's mkfs.ext4 with its
// defaults included.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/ext4_shape.h"
#include "test.h"

#define MB (1024u * 1024u)
#define MP "/mp/"

static const uint8_t uuid[16] = {0x53, 0x4f, 0x53, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
static char fsck_out[16384];

static void check_clean(const ramdisk_t *rd)
{
    int r = ramdisk_e2fsck(rd, fsck_out, sizeof fsck_out);
    CHECK_EQ(r, 0);
    if (r != 0)
        fprintf(stderr, "%s", fsck_out);
}

static ext4_shape_t shape(ramdisk_t *rd, const ext4_format_params_t *p, char *why, size_t len)
{
    ext4_shape_want_t want = ext4_format_want(p, rd->bytes);
    return ext4_shape_check(&want, ramdisk_shape_read, rd, why, len);
}

static void mount_rw(ramdisk_t *rd)
{
    CHECK_EQ(ext4_device_register(&rd->bd, "sd"), EOK);
    CHECK_EQ(ext4_mount("sd", MP, false), EOK);
    CHECK_EQ(ext4_recover(MP), EOK);
    CHECK_EQ(ext4_journal_start(MP), EOK);
}

static void umount_rw(void)
{
    CHECK_EQ(ext4_journal_stop(MP), EOK);
    CHECK_EQ(ext4_umount(MP), EOK);
    CHECK_EQ(ext4_device_unregister("sd"), EOK);
}

static void put(const char *path, const void *data, size_t len)
{
    ext4_file f;
    size_t done = 0;
    CHECK_EQ(ext4_fopen(&f, path, "wb"), EOK);
    CHECK_EQ(ext4_fwrite(&f, data, len, &done), EOK);
    CHECK_EQ(done, len);
    CHECK_EQ(ext4_fclose(&f), EOK);
}

static bool same(const char *path, const void *data, size_t len)
{
    ext4_file f;
    if (ext4_fopen(&f, path, "rb") != EOK)
        return false;
    uint8_t *buf = malloc(len + 1);
    size_t done = 0;
    int r = ext4_fread(&f, buf, len + 1, &done);
    bool ok = r == EOK && done == len && !memcmp(buf, data, len);
    free(buf);
    ext4_fclose(&f);
    return ok;
}

static void format_and_check(const ext4_format_params_t *p, uint64_t bytes)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, bytes));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid), EOK);
    char why[128] = "";
    CHECK_EQ(shape(&rd, p, why, sizeof why), EXT4_SHAPE_OK);
    if (why[0])
        fprintf(stderr, "shape: %s\n", why);
    check_clean(&rd);
    ramdisk_close(&rd);
}

TEST(the_default_format_is_clean_and_of_its_shape)
{
    format_and_check(&ext4_format_default, 64 * MB);
}

TEST(the_small_format_is_clean_and_of_its_shape)
{
    format_and_check(&ext4_format_small, 64 * MB);
}

// A workload through the journal, then a remount: what was written reads back, and e2fsck
// finds nothing.
static void files_survive(const ext4_format_params_t *p)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 64 * MB));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid), EOK);
    size_t big_len = 3 * MB + 123;
    uint8_t *big = malloc(big_len);
    for (size_t i = 0; i < big_len; i++)
        big[i] = (uint8_t)(i * 7 + i / 4096);

    mount_rw(&rd);
    CHECK_EQ(ext4_dir_mk(MP "var"), EOK);
    CHECK_EQ(ext4_dir_mk(MP "var/many"), EOK);
    put(MP "var/big", big, big_len);
    for (int i = 0; i < 300; i++) {
        char path[64], text[32];
        snprintf(path, sizeof path, MP "var/many/file%04d.txt", i);
        int n = snprintf(text, sizeof text, "file %d\n", i);
        put(path, text, (size_t)n);
    }
    for (int i = 0; i < 300; i += 3) {
        char path[64];
        snprintf(path, sizeof path, MP "var/many/file%04d.txt", i);
        CHECK_EQ(ext4_fremove(path), EOK);
    }
    put(MP "var/a", "first", 5);
    CHECK_EQ(ext4_frename(MP "var/a", MP "var/b"), EOK);
    umount_rw();
    check_clean(&rd);

    mount_rw(&rd);
    CHECK(same(MP "var/big", big, big_len));
    CHECK(same(MP "var/b", "first", 5));
    CHECK(same(MP "var/many/file0001.txt", "file 1\n", 7));
    CHECK(!same(MP "var/many/file0003.txt", "file 3\n", 7));
    CHECK(!same(MP "var/a", "first", 5));
    ext4_dir d;
    CHECK_EQ(ext4_dir_open(&d, MP "var/many"), EOK);
    int entries = 0;
    for (const ext4_direntry *e; (e = ext4_dir_entry_next(&d));)
        entries += e->name[0] != '.';
    CHECK_EQ(ext4_dir_close(&d), EOK);
    CHECK_EQ(entries, 200);
    umount_rw();
    CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_OK);
    check_clean(&rd);
    free(big);
    ramdisk_close(&rd);
}

TEST(files_survive_a_remount_at_4k)
{
    files_survive(&ext4_format_default);
}

TEST(files_survive_a_remount_at_1k)
{
    files_survive(&ext4_format_small);
}

// Bytes of a good image changed one way at a time: each is refused with its reason.
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

TEST(the_shape_check_refuses_what_sos_does_not_make)
{
    const ext4_format_params_t *p = &ext4_format_default;
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid), EOK);
    uint8_t *sb = rd.image + 1024;
    uint8_t saved[1024];
    memcpy(saved, sb, sizeof saved);
    char why[128];

    struct {
        unsigned off;
        uint32_t xor_bits;
        ext4_shape_t want;
        const char *says;
    } cases[] = {
        {0x38, 0x0001, EXT4_SHAPE_NOT_EXT4, "not an ext4"},     // magic
        {0x60, 0x0080, EXT4_SHAPE_FEATURES, "64bit"},           // incompat 64bit
        {0x60, 0x0200, EXT4_SHAPE_FEATURES, "flex_bg"},
        {0x60, 0x2000, EXT4_SHAPE_FEATURES, "metadata_csum_seed"},
        {0x60, 0x0040, EXT4_SHAPE_FEATURES, "missing: extent"}, // extents cleared
        {0x64, 0x0400, EXT4_SHAPE_FEATURES, "metadata_csum"},   // ro_compat
        {0x64, 0x0020, EXT4_SHAPE_FEATURES, "dir_nlink"},
        {0x5C, 0x0008, EXT4_SHAPE_FEATURES, "ext_attr"},        // compat
        {0x5C, 0x0004, EXT4_SHAPE_FEATURES, "has_journal"},     // journal cleared
        {0x5C, 0x1000, EXT4_SHAPE_FEATURES, "orphan_file"},
        {0x18, 0x0002, EXT4_SHAPE_BLOCK_SIZE, "block size"},    // log 2 -> 0: 1 KB
        {0x58, 0x0180, EXT4_SHAPE_INODE_SIZE, "inode size"},    // 256 -> 128
        {0x04, 0x10000000, EXT4_SHAPE_GEOMETRY, "don't fit"},   // block count
        {0x00, 0x0001, EXT4_SHAPE_GEOMETRY, "inode count"},
        {0xE0, 0x0001, EXT4_SHAPE_JOURNAL, "inode 8"},          // journal inode 9
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        memcpy(sb, saved, sizeof saved);
        put32(sb + cases[i].off, get32(sb + cases[i].off) ^ cases[i].xor_bits);
        why[0] = '\0';
        ext4_shape_t r = shape(&rd, p, why, sizeof why);
        CHECK_EQ(r, cases[i].want);
        CHECK(strstr(why, cases[i].says) != NULL);
        if (r != cases[i].want || !strstr(why, cases[i].says))
            fprintf(stderr, "case %zu: %d \"%s\"\n", i, r, why);
    }
    memcpy(sb, saved, sizeof saved);
    // The needs-recovery flag alone is accepted: a mounted or cut volume has it.
    put32(sb + 0x60, get32(sb + 0x60) | 0x0004);
    CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_OK);
    memcpy(sb, saved, sizeof saved);

    // The journal: longer than this board makes, and its superblock damaged.
    ext4_format_params_t shorter = *p;
    shorter.journal_blocks = p->journal_blocks / 2;
    why[0] = '\0';
    CHECK_EQ(shape(&rd, &shorter, why, sizeof why), EXT4_SHAPE_JOURNAL);
    CHECK(strstr(why, "a journal of 4194304 bytes") != NULL);
    // Find the journal's superblock by its magic, and break it.
    uint8_t magic[4] = {0xC0, 0x3B, 0x39, 0x98};
    uint8_t *jsb = NULL;
    for (uint64_t at = 0; at < rd.bytes; at += p->block_size) {
        if (!memcmp(rd.image + at, magic, 4)) {
            jsb = rd.image + at;
            break;
        }
    }
    CHECK(jsb != NULL);
    if (jsb) {
        jsb[0x0F] ^= 0x01;      // its block size
        CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_JOURNAL);
        jsb[0x0F] ^= 0x01;
        jsb[0x2B] |= 0x40;      // an incompatible journal feature nobody knows
        CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_JOURNAL);
        jsb[0x2B] &= (uint8_t)~0x40;
        CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_OK);
    }

    // A partition smaller than the volume says.
    ext4_shape_want_t want = ext4_format_want(p, rd.bytes - p->block_size);
    CHECK_EQ(ext4_shape_check(&want, ramdisk_shape_read, &rd, NULL, 0), EXT4_SHAPE_GEOMETRY);
    // A read that fails.
    want = ext4_format_want(p, 16 * MB);
    CHECK_EQ(ext4_shape_check(&want, ramdisk_shape_read, &rd, NULL, 0), EXT4_SHAPE_GEOMETRY);
    ramdisk_close(&rd);
}

// The journal's block map as lwext4's ext4_mkfs() makes it: a pointer outside the volume,
// directly in the inode or inside the indirect blocks, is refused.
static uint8_t *journal_iblock(ramdisk_t *rd, uint32_t bs)
{
    uint32_t first = bs == 1024 ? 1 : 0;
    uint32_t table = get32(rd->image + (uint64_t)(first + 1) * bs + 8);
    return rd->image + (uint64_t)table * bs + 7 * 256 + 0x28;
}

static void map_refusals(const ext4_format_params_t *p)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid), EOK);
    CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_OK);
    uint8_t *ib = journal_iblock(&rd, p->block_size);
    uint32_t blocks = (uint32_t)(rd.bytes / p->block_size);
    // A direct block, the single-indirect block, and (at 1 KB) the double-indirect block.
    for (unsigned slot = 5; slot <= 13; slot++) {
        if (slot != 5 && slot != 12 && !(slot == 13 && p->block_size == 1024))
            continue;
        uint32_t was = get32(ib + 4 * slot);
        CHECK(was != 0);
        put32(ib + 4 * slot, blocks + 5);
        CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_JOURNAL);
        put32(ib + 4 * slot, 0);
        CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_JOURNAL);
        put32(ib + 4 * slot, was);
    }
    // A pointer inside the single-indirect block.
    uint8_t *ind = rd.image + (uint64_t)get32(ib + 4 * 12) * p->block_size;
    uint32_t was = get32(ind + 4 * 7);
    put32(ind + 4 * 7, blocks);
    CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_JOURNAL);
    put32(ind + 4 * 7, was);
    if (p->block_size == 1024) {
        // One inside the second level of the double-indirect tree.
        uint8_t *dind = rd.image + (uint64_t)get32(ib + 4 * 13) * p->block_size;
        uint8_t *leaf = rd.image + (uint64_t)get32(dind) * p->block_size;
        was = get32(leaf + 4 * 100);
        put32(leaf + 4 * 100, 0);
        CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_JOURNAL);
        put32(leaf + 4 * 100, was);
    }
    CHECK_EQ(shape(&rd, p, NULL, 0), EXT4_SHAPE_OK);
    ramdisk_close(&rd);
}

TEST(the_journal_block_map_is_checked_at_4k)
{
    map_refusals(&ext4_format_default);
}

TEST(the_journal_block_map_is_checked_at_1k)
{
    map_refusals(&ext4_format_small);
}

// Linux's mkfs.ext4 into a file, read back as an image.
static bool linux_mkfs(ramdisk_t *rd, uint64_t bytes, const char *options)
{
    const char *dir = getenv("TMPDIR");
    char path[256], cmd[1024];
    snprintf(path, sizeof path, "%s/sos-mkfs-XXXXXX", dir && *dir ? dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0)
        return false;
    bool ok = ftruncate(fd, (off_t)bytes) == 0;
    close(fd);
    snprintf(cmd, sizeof cmd, "mkfs.ext4 -q -F %s '%s' >/dev/null 2>&1", options, path);
    ok = ok && system(cmd) == 0 && ramdisk_open(rd, bytes);
    FILE *f = ok ? fopen(path, "rb") : NULL;
    ok = f && fread(rd->image, 1, (size_t)bytes, f) == bytes;
    if (f)
        fclose(f);
    unlink(path);
    return ok;
}

TEST(a_volume_from_linux_mkfs_defaults_is_refused)
{
    ramdisk_t rd;
    CHECK(linux_mkfs(&rd, 64 * MB, "-b 4096"));
    char why[128] = "";
    CHECK_EQ(shape(&rd, &ext4_format_default, why, sizeof why), EXT4_SHAPE_FEATURES);
    CHECK(strstr(why, "features SOS doesn't make") != NULL);
    ramdisk_close(&rd);
}

// The check is of shape, not origin (§5.5): mkfs.ext4 with SOS's options passes, and lwext4
// mounts what it made.
TEST(a_volume_from_linux_mkfs_with_sos_options_passes)
{
    ramdisk_t rd;
    CHECK(linux_mkfs(&rd, 64 * MB,
                     "-b 4096 -I 256 -i 262144 -J size=4 -O ^64bit,^flex_bg,^metadata_csum,"
                     "^metadata_csum_seed,^orphan_file,^huge_file,^dir_nlink,^extra_isize,"
                     "^ext_attr,^resize_inode"));
    char why[128] = "";
    CHECK_EQ(shape(&rd, &ext4_format_default, why, sizeof why), EXT4_SHAPE_OK);
    if (why[0])
        fprintf(stderr, "shape: %s\n", why);
    mount_rw(&rd);
    put(MP "hello", "hello", 5);
    umount_rw();
    check_clean(&rd);
    ramdisk_close(&rd);
}

// Replace on rename (lib/lwext4/SOS-CHANGES.md): the old file moves to the name given, the new
// one takes its place, in one transaction.
TEST(rename_replaces_and_displaces)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid), EOK);
    mount_rw(&rd);
    CHECK_EQ(ext4_dir_mk(MP "d"), EOK);
    CHECK_EQ(ext4_dir_mk(MP "e"), EOK);
    CHECK_EQ(ext4_dir_mk(MP "trash"), EOK);
    put(MP "d/old", "old contents", 12);
    put(MP "d/new", "new", 3);
    CHECK_EQ(ext4_frename_replace(MP "d/new", MP "d/old", MP "trash/1"), EOK);
    CHECK(same(MP "d/old", "new", 3));
    CHECK(same(MP "trash/1", "old contents", 12));
    CHECK(!same(MP "d/new", "new", 3));
    // Across directories.
    put(MP "e/x", "from e", 6);
    CHECK_EQ(ext4_frename_replace(MP "e/x", MP "d/old", MP "trash/2"), EOK);
    CHECK(same(MP "d/old", "from e", 6));
    CHECK(same(MP "trash/2", "new", 3));
    // Nothing at the new name: a plain rename, nothing displaced.
    put(MP "e/y", "y", 1);
    CHECK_EQ(ext4_frename_replace(MP "e/y", MP "d/fresh", MP "trash/3"), EOK);
    CHECK(same(MP "d/fresh", "y", 1));
    CHECK(!same(MP "trash/3", "y", 1));
    // Directories are refused, either way, and nothing moves.
    CHECK_EQ(ext4_frename_replace(MP "d/fresh", MP "e", MP "trash/4"), EISDIR);
    CHECK_EQ(ext4_frename_replace(MP "e", MP "d/fresh", MP "trash/5"), EISDIR);
    CHECK(same(MP "d/fresh", "y", 1));
    // The displaced name must be free.
    put(MP "e/z", "z", 1);
    CHECK_EQ(ext4_frename_replace(MP "e/z", MP "d/fresh", MP "trash/1"), EEXIST);
    CHECK(same(MP "d/fresh", "y", 1));
    CHECK(same(MP "e/z", "z", 1));
    CHECK_EQ(ext4_fremove(MP "trash/1"), EOK);
    CHECK_EQ(ext4_fremove(MP "trash/2"), EOK);
    umount_rw();
    check_clean(&rd);
    ramdisk_close(&rd);
}

// No block outlives the mount: what lwext4 allocates it gives back by the unmount.
TEST(the_mount_gives_back_all_it_allocates)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid), EOK);
    ext4_mem_stats_t st;
    ext4_mem_stats(&st);
    CHECK_EQ(st.now, 0);
    CHECK_EQ(st.blocks, 0);
    mount_rw(&rd);
    put(MP "x", "x", 1);
    umount_rw();
    ext4_mem_stats(&st);
    CHECK_EQ(st.now, 0);
    CHECK_EQ(st.blocks, 0);
    ramdisk_close(&rd);
}

// Over the budget, an allocation is refused, and the call fails rather than taking more.
TEST(the_budget_refuses)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid), EOK);
    ext4_mem_reset_peak();
    ext4_mem_set_budget(6 * 1024);
    CHECK_EQ(ext4_device_register(&rd.bd, "sd"), EOK);
    int r = ext4_mount("sd", MP, false);
    if (r == EOK) {
        r = ext4_recover(MP);
        if (r == EOK)
            r = ext4_journal_start(MP);
        if (r == EOK) {
            ext4_file f;
            r = ext4_fopen(&f, MP "y", "wb");
            if (r == EOK)
                ext4_fclose(&f);
            ext4_journal_stop(MP);
        }
        ext4_umount(MP);
    }
    ext4_device_unregister("sd");
    ext4_mem_stats_t st;
    ext4_mem_stats(&st);
    CHECK(r != EOK);
    CHECK(st.refused > 0);
    CHECK(st.peak <= 6 * 1024);
    ext4_mem_set_budget(0);
    ramdisk_close(&rd);
}

TEST_MAIN(
    if (!ramdisk_have_e2fsck()) {
        fprintf(stderr, "e2fsck not found (e2fsprogs): these tests need it\n");
        return 1;
    }
    RUN(the_default_format_is_clean_and_of_its_shape);
    RUN(the_small_format_is_clean_and_of_its_shape);
    RUN(files_survive_a_remount_at_4k);
    RUN(files_survive_a_remount_at_1k);
    RUN(the_shape_check_refuses_what_sos_does_not_make);
    RUN(the_journal_block_map_is_checked_at_4k);
    RUN(the_journal_block_map_is_checked_at_1k);
    RUN(a_volume_from_linux_mkfs_defaults_is_refused);
    RUN(a_volume_from_linux_mkfs_with_sos_options_passes);
    RUN(rename_replaces_and_displaces);
    RUN(the_mount_gives_back_all_it_allocates);
    RUN(the_budget_refuses);
)
