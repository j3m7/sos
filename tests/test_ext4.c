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
#include <ext4_inode.h>
#include <ext4_fs.h>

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
    CHECK_EQ(ext4_format(&rd.bd, p, uuid, NULL), EOK);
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

static uint32_t sb32(const ramdisk_t *rd, unsigned off)
{
    const uint8_t *p = rd->image + 1024 + off;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// With sparse_super, groups 0 and 1 and the powers of 3, 5 and 7 hold a superblock, and a copy of
// the group descriptors after it.
static bool has_copy(uint32_t g)
{
    if (g < 2)
        return true;
    for (uint32_t b = 3; b <= 7; b += 2) {
        uint32_t n = b;
        while (n < g)
            n *= b;
        if (n == g)
            return true;
    }
    return false;
}

// No copy of the group descriptors says BLOCK_UNINIT or INODE_UNINIT, and e2fsck, sent to a
// backup by a wiped main superblock, doesn't say so either.
static void no_copy_is_marked(const ext4_format_params_t *p, uint64_t bytes, unsigned want_copies,
                              unsigned want_blocks)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, bytes));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid, NULL), EOK);
    // s_first_data_block, s_blocks_per_group
    const uint32_t first = sb32(&rd, 0x14), per_group = sb32(&rd, 0x20);
    const uint32_t groups = ext4_format_geometry(p, bytes).groups;
    CHECK_EQ((groups * 32 + p->block_size - 1) / p->block_size, want_blocks);
    unsigned copies = 0;
    for (uint32_t g = 0; g < groups; g++) {
        if (!has_copy(g))
            continue;
        copies++;
        const uint8_t *d = rd.image + (first + (uint64_t)g * per_group + 1) * p->block_size;
        unsigned marked = 0;
        for (uint32_t i = 0; i < groups; i++)
            marked += (d[i * 32 + 0x12] & 0x03) != 0;   // bg_flags: INODE_UNINIT 1, BLOCK_UNINIT 2
        CHECK_EQ(marked, 0);
    }
    CHECK_EQ(copies, want_copies);
    memset(rd.image + 1024, 0, 1024);
    CHECK_EQ(ramdisk_e2fsck(&rd, fsck_out, sizeof fsck_out), 4);    // the backup's counts are old
    CHECK(strstr(fsck_out, "trying backup blocks") != NULL);
    CHECK(strstr(fsck_out, "uninitialized") == NULL);
    CHECK(strstr(fsck_out, "UNINIT") == NULL);
    ramdisk_close(&rd);
}

// lwext4's formatter marks every group BLOCK_UNINIT and INODE_UNINIT for its own second step,
// which makes the bitmaps and clears the marks in the main copy of the descriptors. The backup
// copies went out with the marks and kept them (#1705), on a volume without the feature that
// allows them. e2fsck reads a backup when the main superblock is damaged: looking only, it then
// took every inode for unused and complained of every name in every directory.
TEST(no_backup_descriptor_is_marked_uninitialised)
{
    no_copy_is_marked(&ext4_format_default, 260 * MB, 2, 1);    // 3 groups, a backup in group 1
    // 1 KB blocks: 33 groups of 8 MB, their descriptors in two blocks, backups up to group 27.
    no_copy_is_marked(&ext4_format_small, 264 * MB, 8, 2);
}

// `sd format inodes <KB>` (ext4.md §5.6), on sizes that end in a full group, a partial one
// kept and a partial one dropped (with its inodes), at ratios from the least to the most: what
// ext4_format_geometry() says is what the superblock has; the volume is clean, takes files,
// and passes the shape check of this board's default parameters, as a mount checks it
// (ext4_card.c attaches with the ratio but the check reads only blocks and journal).
TEST(another_inode_ratio_formats_clean_and_mounts_as_the_default)
{
    // MB: one group at the least the card takes; one and a sliver (the sliver dropped at 4 and
    // 8 KB, whose inode tables don't fit it); two groups exactly; two and a partial kept; and
    // seven and a partial, past the backup in group 5.
    static const uint32_t mb[] = {64, 129, 256, 260, 1000};
    static const uint32_t kb[] = {EXT4_INODE_RATIO_MIN_KB, 7, 8, 64, 256, EXT4_INODE_RATIO_MAX_KB};
    unsigned dropped = 0, above_floor = 0;
    for (unsigned m = 0; m < sizeof mb / sizeof mb[0]; m++)
        for (unsigned i = 0; i < sizeof kb / sizeof kb[0]; i++) {
            const uint64_t bytes = (uint64_t)mb[m] * MB;
            ext4_format_params_t p = ext4_format_default;
            p.bytes_per_inode = kb[i] << 10;
            ramdisk_t rd;
            CHECK(ramdisk_open(&rd, bytes));
            CHECK_EQ(ext4_format(&rd.bd, &p, uuid, NULL), EOK);
            ext4_format_geometry_t g = ext4_format_geometry(&p, bytes);
            CHECK_EQ(sb32(&rd, 0x28), g.inodes_per_group);  // s_inodes_per_group
            CHECK_EQ(sb32(&rd, 0x00), g.inodes);            // s_inodes_count
            CHECK(g.inodes_per_group <= 8u * p.block_size);
            if (g.inodes < ext4_format_inodes(&p, bytes))
                dropped++;
            if (!g.floored)
                above_floor++;
            CHECK_EQ(shape(&rd, &ext4_format_default, NULL, 0), EXT4_SHAPE_OK);
            mount_rw(&rd);
            CHECK_EQ(ext4_dir_mk(MP "var"), EOK);
            put(MP "var/one", "one\n", 4);
            umount_rw();
            check_clean(&rd);
            ramdisk_close(&rd);
        }
    CHECK(dropped > 0);         // the sizes reach the dropped group
    CHECK(above_floor > 10);    // and the ratios count, not only min_inodes
    // 4 KB a group's most: 32,768 inodes, an inode bitmap of one block.
    ext4_format_params_t p = ext4_format_default;
    p.bytes_per_inode = EXT4_INODE_RATIO_MIN_KB << 10;
    CHECK_EQ(ext4_format_geometry(&p, 256 * MB).inodes_per_group, 8u * p.block_size);
    // A 128 GB card: the default's 487,936 (the figure man sd gives); at the largest ratio the
    // floor decides.
    CHECK_EQ(ext4_format_geometry(&ext4_format_default, 127865454592ull - 8192 * 512).inodes,
             487936u);
    p.bytes_per_inode = EXT4_INODE_RATIO_MAX_KB << 10;
    ext4_format_geometry_t big = ext4_format_geometry(&p, 128ull << 30);
    CHECK(big.floored);
    CHECK(big.inodes >= ext4_format_default.min_inodes);
}

// A workload through the journal, then a remount: what was written reads back, and e2fsck
// finds nothing.
static void files_survive(const ext4_format_params_t *p)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 64 * MB));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid, NULL), EOK);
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
    CHECK_EQ(ext4_format(&rd.bd, p, uuid, NULL), EOK);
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
    CHECK_EQ(ext4_format(&rd.bd, p, uuid, NULL), EOK);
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

static struct ext4_time clock_now;
static struct ext4_time the_clock(void)
{
    return clock_now;
}

// The time hook (lib/lwext4/SOS-CHANGES.md): a new inode takes the hook's time as its access,
// change, modification and creation times, and the superblock its making time; without the
// hook they stay 0, as upstream.
TEST(new_inodes_take_the_hooks_time)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    clock_now = (struct ext4_time){1765000000, 123456789};
    ext4_time_hook = the_clock;
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
    mount_rw(&rd);
    struct ext4_sblock *sb;
    CHECK_EQ(ext4_get_sblock(MP, &sb), EOK);
    CHECK_EQ(to_le32(sb->mkfs_time), 1765000000u);
    struct ext4_time t = {0, 0};
    CHECK_EQ(ext4_mtime_get(MP "lost+found", &t), EOK);
    CHECK_EQ(t.sec, 1765000000u);
    CHECK_EQ(t.nsec, 123456789u);
    clock_now = (struct ext4_time){1765000100, 987654321};
    put(MP "f", "x", 1);
    CHECK_EQ(ext4_dir_mk(MP "d"), EOK);
    const char *paths[] = {MP "f", MP "d"};
    for (size_t i = 0; i < 2; i++) {
        CHECK_EQ(ext4_atime_get(paths[i], &t), EOK);
        CHECK_EQ(t.sec, 1765000100u);
        CHECK_EQ(t.nsec, 987654321u);
        CHECK_EQ(ext4_ctime_get(paths[i], &t), EOK);
        CHECK_EQ(t.sec, 1765000100u);
        CHECK_EQ(t.nsec, 987654321u);
        CHECK_EQ(ext4_mtime_get(paths[i], &t), EOK);
        CHECK_EQ(t.sec, 1765000100u);
        CHECK_EQ(t.nsec, 987654321u);
        CHECK_EQ(ext4_crtime_get(paths[i], &t), EOK);
        CHECK_EQ(t.sec, 1765000100u);
        CHECK_EQ(t.nsec, 987654321u);
    }
    ext4_time_hook = NULL;
    put(MP "g", "y", 1);
    CHECK_EQ(ext4_mtime_get(MP "g", &t), EOK);
    CHECK_EQ(t.sec, 0u);
    CHECK_EQ(t.nsec, 0u);
    umount_rw();
    check_clean(&rd);
    ramdisk_close(&rd);
}

// The nanoseconds of an inode's times, by the room the inode says it has: none in a 128-byte one,
// where the next inode begins, and field by field in one whose extra_isize ends between them. The
// two epoch bits are written as 0 and not read.
TEST(an_inodes_nanoseconds_stay_in_its_own_room)
{
    struct {
        struct ext4_inode inode;
        uint8_t next[256];
    } is;
    struct ext4_sblock sb;
    const struct ext4_time want = {1765000000, 999999999};
    memset(&sb, 0, sizeof sb);
    sb.inode_size = to_le16(128);
    memset(&is, 0xAA, sizeof is);
    ext4_inode_set_modif_time(&sb, &is.inode, want);
    ext4_inode_set_change_inode_time(&sb, &is.inode, want);
    ext4_inode_set_access_time(&sb, &is.inode, want);
    const uint8_t *raw = (const uint8_t *)&is;
    for (size_t i = 128; i < sizeof is; i++)
        CHECK_EQ(raw[i], 0xAA);
    CHECK_EQ(ext4_inode_get_modif_time(&sb, &is.inode).sec, want.sec);
    CHECK_EQ(ext4_inode_get_modif_time(&sb, &is.inode).nsec, 0u);

    sb.inode_size = to_le16(256);
    memset(&is, 0, sizeof is);
    ext4_inode_set_extra_isize(&sb, &is.inode, 12);     // up to the modification time's
    is.inode.atime_extra = to_le32(0xAAAAAAA8);
    ext4_inode_set_modif_time(&sb, &is.inode, want);
    ext4_inode_set_access_time(&sb, &is.inode, want);
    CHECK_EQ(to_le32(is.inode.mtime_extra), 999999999u << 2);
    CHECK_EQ(to_le32(is.inode.atime_extra), 0xAAAAAAA8);
    CHECK_EQ(ext4_inode_get_modif_time(&sb, &is.inode).nsec, 999999999u);
    CHECK_EQ(ext4_inode_get_access_time(&sb, &is.inode).nsec, 0u);
    is.inode.mtime_extra = to_le32(5u << 2 | 1);        // an epoch bit
    CHECK_EQ(ext4_inode_get_modif_time(&sb, &is.inode).sec, want.sec);
    CHECK_EQ(ext4_inode_get_modif_time(&sb, &is.inode).nsec, 5u);
    is.inode.mtime_extra = to_le32(1000000000u << 2);   // more than a second: damage
    CHECK_EQ(ext4_inode_get_modif_time(&sb, &is.inode).nsec, 0u);
    ext4_inode_set_modif_time(&sb, &is.inode, (struct ext4_time){7, 0});
    CHECK_EQ(to_le32(is.inode.mtime_extra), 0u);        // no old fraction left
}

// The hash seed (lib/lwext4/SOS-CHANGES.md): the caller's, or lwext4's fixed one with none.
TEST(the_hash_seed_is_the_callers)
{
    static const uint32_t seed[4] = {0xa1b2c3d4, 0x01020304, 0xdeadbeef, 0x5eed0001};
    const uint32_t *want[2] = {seed, (const uint32_t[4]){0x11111111, 0x22222222, 0x33333333,
                                                         0x44444444}};
    for (int k = 0; k < 2; k++) {
        ramdisk_t rd;
        CHECK(ramdisk_open(&rd, 32 * MB));
        CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, k ? NULL : seed), EOK);
        mount_rw(&rd);
        struct ext4_sblock *sb;
        CHECK_EQ(ext4_get_sblock(MP, &sb), EOK);
        for (int i = 0; i < 4; i++)
            CHECK_EQ(to_le32(sb->hash_seed[i]), want[k][i]);
        // A large directory hashes its names with it, and e2fsck agrees.
        CHECK_EQ(ext4_dir_mk(MP "many"), EOK);
        char path[64];
        for (int i = 0; i < 400; i++) {
            snprintf(path, sizeof path, MP "many/a-long-file-name-%04d", i);
            put(path, "z", 1);
        }
        umount_rw();
        check_clean(&rd);
        ramdisk_close(&rd);
    }
}

static uint32_t inode_of(const char *path)
{
    ext4_file f;
    if (ext4_fopen(&f, path, "rb") != EOK)
        return 0;
    uint32_t ino = f.inode;
    ext4_fclose(&f);
    return ino;
}

// The accessors (lib/lwext4/SOS-CHANGES.md): the mount's file system; a generation that tells a
// reused inode from its last occupant; a directory's entries one at a time from an offset that
// stays good when the entry it pointed at is removed.
TEST(the_accessors)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
    mount_rw(&rd);
    CHECK(ext4_mount_fs(MP) != NULL);
    CHECK(ext4_mount_fs("/nothing/") == NULL);

    // Generations: a reused inode number comes back with another generation.
    int reused = 0;
    uint32_t last_ino = 0, last_gen = 0;
    for (int i = 0; i < 8; i++) {
        put(MP "g", "x", 1);
        uint32_t ino = inode_of(MP "g"), gen = 0;
        CHECK(ino != 0);
        CHECK_EQ(ext4_inode_generation(MP, ino, &gen), EOK);
        CHECK(gen != 0);
        if (ino == last_ino) {
            reused++;
            CHECK(gen != last_gen);
        }
        last_ino = ino;
        last_gen = gen;
        CHECK_EQ(ext4_fremove(MP "g"), EOK);
    }
    CHECK(reused > 0);

    // Entries: all of them, once each, "." and ".." among them.
    CHECK_EQ(ext4_dir_mk(MP "d"), EOK);
    char path[64];
    enum { N = 60 };
    for (int i = 0; i < N; i++) {
        snprintf(path, sizeof path, MP "d/entry-%02d", i);
        put(path, "e", 1);
    }
    ext4_dir dh;
    CHECK_EQ(ext4_dir_open(&dh, MP "d"), EOK);
    uint32_t dir_ino = dh.f.inode;
    CHECK_EQ(ext4_dir_close(&dh), EOK);
    bool seen[N] = {false};
    int dots = 0, total = 0;
    uint64_t off = 0;
    uint32_t ino;
    uint8_t type;
    char name[256];
    int r;
    while ((r = ext4_dir_entry_at(MP, dir_ino, &off, &ino, &type, name)) == EOK) {
        total++;
        int k;
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            dots++;
        else if (sscanf(name, "entry-%d", &k) == 1 && k >= 0 && k < N && !seen[k]) {
            seen[k] = true;
            CHECK_EQ(type, EXT4_DE_REG_FILE);
        } else
            CHECK(!"an unexpected or repeated entry");
    }
    CHECK_EQ(r, ENOENT);
    CHECK_EQ(dots, 2);
    CHECK_EQ(total, N + 2);

    // An offset that falls inside a record gives the entry after it. Removing the entry at the
    // offset and the one before it merges both into the record before them; a new name of 20
    // characters (28 bytes) goes into that space, so its record covers the offset.
    off = 0;
    char before[256] = "", at[256] = "";
    for (int i = 0; i < 10; i++)
        CHECK_EQ(ext4_dir_entry_at(MP, dir_ino, &off, &ino, &type, before), EOK);
    uint64_t saved = off;
    CHECK_EQ(ext4_dir_entry_at(MP, dir_ino, &off, &ino, &type, at), EOK);
    char after[256];
    CHECK_EQ(ext4_dir_entry_at(MP, dir_ino, &off, &ino, &type, after), EOK);
    char gone[300];
    snprintf(gone, sizeof gone, MP "d/%s", at);
    CHECK_EQ(ext4_fremove(gone), EOK);
    snprintf(gone, sizeof gone, MP "d/%s", before);
    CHECK_EQ(ext4_fremove(gone), EOK);
    put(MP "d/new-entry-name-1234", "n", 1);
    off = saved;
    CHECK_EQ(ext4_dir_entry_at(MP, dir_ino, &off, &ino, &type, name), EOK);
    CHECK(!strcmp(name, after));

    // A file isn't a directory.
    off = 0;
    CHECK_EQ(ext4_dir_entry_at(MP, inode_of(MP "d/entry-00"), &off, &ino, &type, name),
             ENOTDIR);
    umount_rw();
    check_clean(&rd);
    ramdisk_close(&rd);
}

static uint64_t dir_size(const char *path)
{
    ext4_dir d;
    if (ext4_dir_open(&d, path) != EOK)
        return 0;
    uint64_t size = d.f.fsize;
    ext4_dir_close(&d);
    return size;
}

static const char *long_name(char *out, size_t len, const char *dir, int i)
{
    snprintf(out, len, "%s/%04d-%0200d", dir, i, 0);
    return out;
}

// Refusals and a full card leave the card writable (lib/lwext4/SOS-CHANGES.md, "no writes after
// an error"): only an error after a change makes the device refuse writes.
TEST(refusals_and_a_full_card_leave_it_writable)
{
    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
    mount_rw(&rd);
    ext4_file f;
    // lwext4's own refusals; the file layer adds its own before these calls (an existing
    // directory, a missing parent: lwext4 succeeds at the first and makes the second).
    CHECK_EQ(ext4_dir_mk(MP "a"), EOK);
    put(MP "f", "f", 1);
    CHECK_EQ(ext4_frename(MP "missing", MP "other"), ENOENT);
    CHECK_EQ(ext4_fremove(MP "missing"), ENOENT);
    // Refused after its transaction started, before any change.
    CHECK_EQ(ext4_frename_replace(MP "f", MP "a", MP "displaced"), EISDIR);
    CHECK_EQ(rd.bd.write_error, 0);

    CHECK_EQ(ext4_dir_mk(MP "disp"), EOK);
    put(MP "g", "g", 1);
    put(MP "h", "h", 1);
    // A directory one long name short of a new block: how many fit, learned in a probe.
    char lname[300];
    int fit = 0;
    CHECK_EQ(ext4_dir_mk(MP "probe"), EOK);
    for (uint64_t sz0 = dir_size(MP "probe"); fit < 100 && dir_size(MP "probe") == sz0; fit++)
        put(long_name(lname, sizeof lname, MP "probe", fit), "x", 1);
    CHECK_EQ(ext4_dir_mk(MP "edge"), EOK);
    for (int i = 0; i < fit - 1; i++)
        put(long_name(lname, sizeof lname, MP "edge", i), "x", 1);

    // Fill it.
    static uint8_t chunk[64 * 1024];
    memset(chunk, 0xa5, sizeof chunk);
    CHECK_EQ(ext4_fopen(&f, MP "big", "wb"), EOK);
    size_t done = sizeof chunk;
    int r = EOK;
    uint64_t total = 0;
    while (r == EOK && done == sizeof chunk) {
        r = ext4_fwrite(&f, chunk, sizeof chunk, &done);
        total += done;
    }
    CHECK_EQ(ext4_fclose(&f), EOK);
    CHECK(total > 16 * MB);
    CHECK_EQ(rd.bd.write_error, 0);
    CHECK_EQ(ext4_dir_mk(MP "b"), ENOSPC);
    CHECK_EQ(ext4_fopen(&f, MP "c", "wb"), ENOSPC);
    CHECK_EQ(rd.bd.write_error, 0);

    // Across the threshold: room made two blocks at a time; at each step, calls that add one
    // or several names (missing parents, a replace's two) succeed or are refused whole, and the
    // device never refuses writes.
    ext4_file big;
    CHECK_EQ(ext4_fopen(&big, MP "big", "r+"), EOK);
    uint64_t size = total;
    int made = 0, refused = 0;
    for (int k = 0; size >= 8192 && k < 200; k++) {
        size -= 8192;
        CHECK_EQ(ext4_ftruncate(&big, size), EOK);
        char path[64], disp[64];
        snprintf(path, sizeof path, MP "p%d/q/r", k);
        r = ext4_dir_mk(path);
        CHECK(r == EOK || r == ENOSPC);
        r == EOK ? made++ : refused++;
        snprintf(path, sizeof path, MP "n%d", k);
        r = ext4_fopen(&f, path, "wb");
        CHECK(r == EOK || r == ENOSPC);
        if (r == EOK) {
            ext4_fclose(&f);
            snprintf(disp, sizeof disp, MP "disp/%d", k);
            r = ext4_frename_replace(path, MP "g", disp);
            CHECK(r == EOK || r == ENOSPC);
        }
        r == EOK ? made++ : refused++;
        CHECK_EQ(rd.bd.write_error, 0);
        if (rd.bd.write_error)
            break;
        struct ext4_mount_stats st;
        CHECK_EQ(ext4_mount_point_stats(MP, &st), EOK);
        if (st.free_blocks_count > 200)
            break;
    }
    // Exactly 16 free blocks, room for one name: a replace into "edge" (whose next name needs
    // a new block) adds two, and is refused before its first change.
    struct ext4_mount_stats st;
    for (int k = 0; k < 200; k++) {
        CHECK_EQ(ext4_mount_point_stats(MP, &st), EOK);
        if (st.free_blocks_count == 16)
            break;
        size_t w;
        if (st.free_blocks_count > 16) {
            CHECK_EQ(ext4_fseek(&big, 0, SEEK_END), EOK);
            CHECK_EQ(ext4_fwrite(&big, chunk, 4096, &w), EOK);
        } else {
            size -= 4096;
            CHECK_EQ(ext4_ftruncate(&big, size), EOK);
        }
        size = ext4_fsize(&big);
    }
    CHECK_EQ(st.free_blocks_count, 16);
    CHECK_EQ(ext4_frename_replace(MP "h", MP "g",
                                  long_name(lname, sizeof lname, MP "edge", fit - 1)), ENOSPC);
    CHECK_EQ(rd.bd.write_error, 0);
    CHECK_EQ(ext4_fclose(&big), EOK);
    CHECK(made > 0);
    CHECK(refused > 0);

    // Room again: everything works, and the volume is clean.
    CHECK_EQ(ext4_fremove(MP "big"), EOK);
    CHECK_EQ(ext4_dir_mk(MP "b"), EOK);
    put(MP "c", "c", 1);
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
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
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
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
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
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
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

// What lwext4 may still take (#1372): the budget's room, split into small blocks (up to their
// most since boot, or the floor) and big ones; all of it SRAM on a board without PSRAM, only the
// small part where the pool has room.
TEST(the_growth_is_the_budgets_room_split_by_kind)
{
    size_t small, big;
    ext4_mem_set_budget(0);
    ext4_mem_growth(&small, &big);
    CHECK_EQ(small, 0);                                     // no budget: nothing bounds it
    CHECK_EQ(big, 0);

    ramdisk_t rd;
    CHECK(ramdisk_open(&rd, 32 * MB));
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
    ext4_mem_set_budget(256 * 1024);
    mount_rw(&rd);
    char data[64 * 1024];
    memset(data, 'g', sizeof(data));
    put(MP "g", data, sizeof(data));

    ext4_mem_stats_t st;
    ext4_mem_stats(&st);
    CHECK(st.now > st.big_now);                             // some small blocks held now
    CHECK(st.small_high >= st.now - st.big_now);
    ext4_mem_growth(&small, &big);
    size_t high = st.small_high > EXT4_MEM_SMALL_FLOOR ? st.small_high : EXT4_MEM_SMALL_FLOOR;
    CHECK_EQ(small, high - (st.now - st.big_now));
    CHECK_EQ(small + big, 256 * 1024 - st.now);             // the room, all of it

    ramdisk_pool_free = 0;                                  // a Pico 2 W: all of it is SRAM's
    CHECK_EQ(ext4_mem_sram_growth(0), 256 * 1024 - st.now);
    ramdisk_pool_free = 8 * MB;                             // a Plus 2 W with pool room
    CHECK_EQ(ext4_mem_sram_growth(0), small);
    size_t blk = ext4_mem_big + EXT4_MEM_HEADER;            // whole blocks, after the slack
    ramdisk_pool_free = big / 2;                            // a pool short of half of it
    size_t held = (big / 2 - EXT4_MEM_POOL_SLACK) / blk * blk;
    CHECK_EQ(ext4_mem_sram_growth(0), small + (big - held));
    ramdisk_pool_free = big + EXT4_MEM_POOL_SLACK;          // room, but the caller takes some
    CHECK_EQ(ext4_mem_sram_growth(0), small + (big - big / blk * blk));     // but a part block
    held = (big - 4096) / blk * blk;
    CHECK_EQ(ext4_mem_sram_growth(4096), small + (big - held));
    ramdisk_pool_free = 0;

    // A reset of the peaks for a measurement keeps the high-water mark.
    size_t before = st.small_high;
    ext4_mem_reset_peak();
    ext4_mem_stats(&st);
    CHECK_EQ(st.small_high, before);

    // A budget nearly used: the small part takes what room there is, the big part none.
    ext4_mem_set_budget(st.now + 1000);
    ext4_mem_growth(&small, &big);
    CHECK_EQ(small, 1000);
    CHECK_EQ(big, 0);
    ext4_mem_set_budget(st.now > 100 ? st.now - 100 : 1);   // over it: none at all
    ext4_mem_growth(&small, &big);
    CHECK_EQ(small + big, 0);

    ext4_mem_set_budget(0);
    umount_rw();
    ramdisk_close(&rd);
}

// A big request that finds nothing held and no room in the heap asks for the clean cache. What that
// gives back is held again for the call, and the request must find it there.
static void *clean_block;

static void give_clean_block(void)
{
    ext4_user_free(clean_block);
    clean_block = NULL;
}

TEST(a_block_the_cache_gives_back_serves_the_request)
{
    size_t big = ext4_mem_big;
    ext4_mem_reserve_used = false;
    for (int used = 0; used < 2; used++) {                  // the reserve untouched, and used
        CHECK(ext4_mem_hold(big + big / 8));
        void *p[4];
        int n = 0;
        ramdisk_heap = ramdisk_heap_used + 1;               // the heap has nothing more to give
        while (n < 4 && (p[n] = ext4_user_malloc(big)) != NULL)
            n++;                                            // all that is held
        CHECK(n >= 1 && n < 4);
        ext4_mem_reserve_used = used;
        clean_block = p[--n];
        ext4_mem_reclaim = give_clean_block;
        void *q = ext4_user_malloc(big);
        CHECK(q != NULL);
        CHECK(clean_block == NULL);
        ext4_mem_reclaim = NULL;
        ramdisk_heap = 0;
        ext4_user_free(q);
        while (n)
            ext4_user_free(p[--n]);
        ext4_mem_hold_end();
        ext4_mem_reserve_used = false;
    }
}

// The same when a call asks for more to be held: what the cache gave back counts, and the heap isn't
// asked for it again.
TEST(a_block_the_cache_gives_back_counts_as_held)
{
    size_t big = ext4_mem_big;
    ext4_mem_reserve_used = false;
    CHECK(ext4_mem_hold(2 * big));
    void *p[4];
    int n = 0;
    ramdisk_heap = ramdisk_heap_used + 1;
    while (n < 4 && (p[n] = ext4_user_malloc(big)) != NULL)
        n++;
    CHECK(n >= 1 && n < 4);
    ext4_mem_reserve_used = false;
    clean_block = p[--n];
    ext4_mem_reclaim = give_clean_block;
    CHECK(ext4_mem_hold(1));                                // one block, no more than that
    CHECK(clean_block == NULL);
    ext4_mem_reclaim = NULL;
    void *q = ext4_user_malloc(big);
    CHECK(q != NULL);
    ramdisk_heap = 0;
    ext4_user_free(q);
    while (n)
        ext4_user_free(p[--n]);
    ext4_mem_hold_end();
    ext4_mem_reserve_used = false;
}

// The records' block (ext4_mem_records()): its slots go to requests of the records' size only, one
// past the last comes from the heap, and each counts as one from the heap would. The block is one
// allocation, given back once no slot is in use.
TEST(the_records_come_from_one_block)
{
    enum { SIZE = 88, COUNT = 40 };                         // more than one word of the map
    void *p[COUNT + 1];
    ext4_mem_stats_t st, st0;
    size_t heap0 = ramdisk_heap_used;
    ext4_mem_reset_peak();
    ext4_mem_stats(&st0);
    CHECK_EQ(st0.records, 0);
    ext4_mem_records(SIZE, COUNT);
    size_t block = ramdisk_heap_used - heap0;
    CHECK(block >= SIZE * COUNT && block <= SIZE * COUNT + 8);
    ext4_mem_stats(&st);
    CHECK_EQ(st.now, st0.now);                              // free slots aren't counted

    uint64_t allocs = ramdisk_allocs;
    for (int i = 0; i < COUNT; i++) {
        p[i] = ext4_user_calloc(1, SIZE);
        CHECK(p[i] != NULL && (uintptr_t)p[i] % 8 == 0);
        for (int b = 0; b < SIZE; b++)
            CHECK_EQ(((unsigned char *)p[i])[b], 0);
        memset(p[i], 0xA0 + i, SIZE);
    }
    CHECK_EQ(ramdisk_allocs, allocs);                       // none from the heap
    ext4_mem_stats(&st);
    CHECK_EQ(st.now - st0.now, COUNT * (SIZE + EXT4_MEM_HEADER));
    CHECK_EQ(st.blocks - st0.blocks, COUNT);
    CHECK_EQ(st.records, COUNT);
    CHECK_EQ(st.records_over, 0);
    void *other = ext4_user_malloc(SIZE - 8);               // another size: the heap
    CHECK(other != NULL);
    CHECK_EQ(ramdisk_allocs, allocs + 1);
    ext4_user_free(other);
    p[COUNT] = ext4_user_malloc(SIZE);                      // no slot left: the heap
    CHECK(p[COUNT] != NULL);
    CHECK_EQ(ramdisk_allocs, allocs + 2);
    ext4_mem_stats(&st);
    CHECK_EQ(st.records, COUNT);
    CHECK_EQ(st.records_over, 1);
    ramdisk_alloc_fail_at = ramdisk_allocs + 1;             // nor room there: refused
    CHECK(ext4_user_malloc(SIZE) == NULL);
    ramdisk_alloc_fail_at = 0;
    ramdisk_heap = ramdisk_heap_used + 1;                   // no room for good, but the cache gives
    clean_block = p[7];                                     // one back: its slot serves
    ext4_mem_reclaim = give_clean_block;
    void *slot = p[7];
    p[7] = ext4_user_malloc(SIZE);
    CHECK(p[7] == slot);
    memset(p[7], 0xA0 + 7, SIZE);
    ext4_mem_reclaim = NULL;
    ramdisk_heap = 0;
    ext4_mem_stats(&st);
    CHECK_EQ(st.records, COUNT);
    CHECK_EQ(st.records_over, 1);
    for (int i = 0; i < COUNT; i++)
        for (int b = 0; b < SIZE; b++)
            CHECK_EQ(((unsigned char *)p[i])[b], 0xA0 + i); // no two share a byte

    ext4_user_free(p[35]);                                  // one given back is the next one out
    void *again = ext4_user_malloc(SIZE);
    CHECK(again == p[35]);
    memset(again, 0x5A, SIZE);
    p[35] = ext4_user_realloc(again, 2 * SIZE);             // out of the block, its bytes kept
    CHECK(p[35] != NULL && ((unsigned char *)p[35])[SIZE - 1] == 0x5A);
    ext4_mem_stats(&st);
    CHECK_EQ(st.records, COUNT - 1);

    ext4_mem_records_end();                                 // in use: it stays,
    ext4_mem_records(SIZE, COUNT);                          // and serves the next mount
    CHECK_EQ(ramdisk_heap_used - heap0, block + (SIZE + 8) + (2 * SIZE + 8));
    for (int i = 0; i <= COUNT; i++)
        ext4_user_free(p[i]);
    ext4_mem_stats(&st);
    CHECK_EQ(st.now, st0.now);
    CHECK_EQ(st.blocks, st0.blocks);
    CHECK_EQ(st.records, 0);
    ext4_mem_records_end();
    CHECK_EQ(ramdisk_heap_used, heap0);

    ramdisk_alloc_fail_at = ramdisk_allocs + 1;             // no room for the block: none, and
    ext4_mem_records(SIZE, COUNT);                          // every record is the heap's
    ramdisk_alloc_fail_at = 0;
    CHECK_EQ(ramdisk_heap_used, heap0);
    p[0] = ext4_user_malloc(SIZE);
    CHECK(p[0] != NULL);
    ext4_user_free(p[0]);
    CHECK_EQ(ramdisk_heap_used, heap0);
}

// The board's per-block count against the PSRAM pool (#1372 review), in figures: whole blocks of
// ext4_mem_big plus the header, after the caller's share and the slack, only if a free run holds
// one block and the slack.
TEST(the_pool_takes_whole_blocks)
{
    size_t saved = ext4_mem_big;
    ext4_mem_big = 4096;
    const size_t B = 4096 + EXT4_MEM_HEADER, S = EXT4_MEM_POOL_SLACK;
    CHECK_EQ(ext4_mem_pool_short(0, 0, 0, 0), 0);                       // nothing to place
    CHECK_EQ(ext4_mem_pool_short(10 * B, 0, 0, 0), 10 * B);             // no pool
    CHECK_EQ(ext4_mem_pool_short(10 * B, 1 << 20, B + S - 1, 0), 10 * B);   // no run holds one
    CHECK_EQ(ext4_mem_pool_short(10 * B, 1 << 20, B + S, 0), 0);        // room for all
    CHECK_EQ(ext4_mem_pool_short(10 * B, 4 * B + S, 1 << 20, 0), 6 * B);    // four fit
    CHECK_EQ(ext4_mem_pool_short(10 * B, 4 * B + S - 1, 1 << 20, 0), 7 * B); // a part isn't one
    CHECK_EQ(ext4_mem_pool_short(10 * B, 4 * B + S, 1 << 20, B), 7 * B);    // the caller's first
    CHECK_EQ(ext4_mem_pool_short(10 * B, S, 1 << 20, 0), 10 * B);       // the slack only
    CHECK_EQ(ext4_mem_pool_short(10 * B, 1 << 20, 1 << 20, 2 << 20), 10 * B);   // over-taken
    CHECK_EQ(ext4_mem_pool_short(B / 2, 4 * B + S, 1 << 20, 0), 0);     // less than a block
    ext4_mem_big = saved;
}

TEST_MAIN(
    if (!ramdisk_have_e2fsck()) {
        fprintf(stderr, "e2fsck not found (e2fsprogs): these tests need it\n");
        return 1;
    }
    RUN(the_default_format_is_clean_and_of_its_shape);
    RUN(the_small_format_is_clean_and_of_its_shape);
    RUN(no_backup_descriptor_is_marked_uninitialised);
    RUN(another_inode_ratio_formats_clean_and_mounts_as_the_default);
    RUN(files_survive_a_remount_at_4k);
    RUN(files_survive_a_remount_at_1k);
    RUN(the_shape_check_refuses_what_sos_does_not_make);
    RUN(the_journal_block_map_is_checked_at_4k);
    RUN(the_journal_block_map_is_checked_at_1k);
    RUN(a_volume_from_linux_mkfs_defaults_is_refused);
    RUN(a_volume_from_linux_mkfs_with_sos_options_passes);
    RUN(new_inodes_take_the_hooks_time);
    RUN(an_inodes_nanoseconds_stay_in_its_own_room);
    RUN(the_hash_seed_is_the_callers);
    RUN(the_accessors);
    RUN(refusals_and_a_full_card_leave_it_writable);
    RUN(rename_replaces_and_displaces);
    RUN(the_mount_gives_back_all_it_allocates);
    RUN(the_budget_refuses);
    RUN(the_growth_is_the_budgets_room_split_by_kind);
    RUN(a_block_the_cache_gives_back_serves_the_request);
    RUN(a_block_the_cache_gives_back_counts_as_held);
    RUN(the_records_come_from_one_block);
    RUN(the_pool_takes_whole_blocks);
)
