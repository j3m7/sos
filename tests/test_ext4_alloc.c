// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the ext4 library gives out, and from where (ext4_balloc.c, ext4_ialloc.c, ext4_fs.c), and
// where a format puts its backup superblocks (ext4_mkfs.c):
//   - the place a new block is looked for first is a hint: one past the volume's end is no error,
//     so a card whose last group is a whole one can be filled, and a file on it appended to;
//   - "never used" in a group's descriptor counts only on a volume with checksums there;
//   - a file never gets a reserved inode, the root's or the journal's, whatever the bitmap says;
//   - blocks another system gave a file past its size are given back with the file, or when it is
//     emptied;
//   - a file's blocks are never a superblock, a group's descriptors or outside the volume;
//   - a file's size is checked against what the format can count;
//   - on a volume of more than 6 GB every backup is in its group.

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <ext4.h>
#include <ext4_balloc.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_journal.h>
#include <ext4_super.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define MB (1024ull * 1024)
#define GROUP_BYTES (128 * MB)          // of 4 KB blocks

static ramdisk_t rd;
static char out[4096];
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

static uint32_t get32(uint64_t at) {
    const uint8_t *p = rd.image + at;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static const ext4_format_params_t *made_as = &ext4_format_default;
static void attach(void) {
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = made_as, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
}
static void mount_it(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);
}
static void start(uint64_t bytes) {
    CHECK(ramdisk_open(&rd, bytes));
    attach();
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_it();
}
static void sound(void) {
    if (!ramdisk_have_e2fsck())
        return;
    const int bad = ramdisk_e2fsck(&rd, out, sizeof(out));
    if (bad)
        printf("e2fsck: %d\n%.600s\n", bad, out);
    CHECK_EQ(bad, 0);
}

static fs_err_t write_file(const char *path, size_t len, uint8_t fill) {
    static uint8_t buf[64 << 10];
    memset(buf, fill, sizeof(buf));
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE);
    if (e != FS_OK)
        return e;
    for (size_t put; e == FS_OK && len; len -= put) {
        put = len < sizeof(buf) ? len : sizeof(buf);
        e = fs_write(&f, buf, put, &put);
    }
    const fs_err_t c = fs_close(&f);
    return e == FS_OK ? c : e;
}
static bool holds(const char *path, size_t len, uint8_t fill) {
    static uint8_t buf[64 << 10];
    fs_file_t f;
    if (fs_open(&f, &FS_USER, path, FS_O_READ) != FS_OK)
        return false;
    size_t at = 0, got;
    bool ok = true;
    while (ok && fs_read(&f, buf, sizeof(buf), &got) == FS_OK && got) {
        for (size_t i = 0; i < got; i++)
            ok = ok && buf[i] == fill;
        at += got;
    }
    fs_close(&f);
    return ok && at == len;
}

// One whole group; the same and a rest too small for a group, which the format leaves out; and a
// volume that ends inside a group.
TEST(a_card_is_filled_to_its_last_block) {
    static const struct { uint64_t bytes; unsigned rest; } cards[] = {
        { GROUP_BYTES, 0 }, { GROUP_BYTES + 64 * 1024, 0 }, { GROUP_BYTES + 16 * MB, 4096 },
    };
    static uint8_t buf[64 << 10];
    for (unsigned c = 0; c < sizeof(cards) / sizeof(cards[0]); c++) {
        start(cards[c].bytes);
        CHECK_EQ(ext4_sb_get_blocks_cnt(&ext4_mount_fs("/")->sb) % 32768, cards[c].rest);
        CHECK_EQ(write_file("/first", 1 << 20, 1), FS_OK);
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_ROOT, "/big", FS_O_WRITE | FS_O_CREATE), FS_OK);
        fs_err_t e;
        size_t put;
        do
            e = fs_write(&f, buf, sizeof(buf), &put);
        while (e == FS_OK);
        CHECK_EQ(e, FS_NOSPC);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        CHECK_EQ(fs_close(&f), FS_OK);
        // Room in front, and the file whose last block is the volume's goes on.
        CHECK_EQ(fs_remove(&FS_USER, "/first"), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(fs_open(&f, &FS_ROOT, "/big", FS_O_WRITE | FS_O_APPEND), FS_OK);
        CHECK_EQ(fs_write(&f, buf, 4096, &put), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        fs_unmount();
        sound();
        ramdisk_close(&rd);
    }
}

TEST(a_hint_outside_the_volume_is_no_error) {
    static const ext4_format_params_t *const params[] = { &ext4_format_default,
                                                          &ext4_format_small };
    for (unsigned p = 0; p < 2; p++) {
        CHECK(ramdisk_open(&rd, 64 * MB));
        static const uint8_t uuid[16] = { 1 };
        CHECK_EQ(ext4_format(&rd.bd, params[p], uuid, NULL), EOK);
        CHECK_EQ(ext4_device_register(&rd.bd, "x"), EOK);
        CHECK_EQ(ext4_mount("x", "/x/", false), EOK);
        CHECK_EQ(ext4_dir_mk("/x/d"), EOK);
        uint32_t ino;
        struct ext4_inode inode;
        struct ext4_inode_ref ref;
        CHECK_EQ(ext4_raw_inode_fill("/x/d", &ino, &inode), EOK);
        struct ext4_fs *fs = ext4_mount_fs("/x/");
        CHECK_EQ(ext4_fs_get_inode_ref(fs, ino, &ref), EOK);
        const uint64_t blocks = ext4_sb_get_blocks_cnt(&fs->sb);
        const uint64_t hints[] = { 0, blocks - 1, blocks, blocks + 1, 1u << 20, UINT32_MAX,
                                   1ull << 40 };
        for (unsigned i = 0; i < sizeof(hints) / sizeof(hints[0]); i++) {
            ext4_fsblk_t got = 0;
            CHECK_EQ(ext4_balloc_alloc_block(&ref, hints[i], &got), EOK);
            CHECK(got > 1 && got < blocks);
            CHECK_EQ(ext4_balloc_free_block(&ref, got), EOK);
            bool is_free = true;
            if (hints[i] == 0 || hints[i] >= blocks) {
                CHECK_EQ(ext4_balloc_try_alloc_block(&ref, hints[i], &is_free), EOK);
                CHECK(!is_free);
            }
        }
        CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        CHECK_EQ(ext4_umount("/x/"), EOK);
        CHECK_EQ(ext4_device_unregister("x"), EOK);
        sound();
        ramdisk_close(&rd);
    }
}

// The same through the file layer: 4 bytes far into a file with a hole before them, on a volume that
// is shorter than the place it would like for the file's start.
TEST(a_write_far_before_a_files_blocks) {
    if (!ramdisk_have_e2fsck() || system("debugfs -V >/dev/null 2>&1") != 0)
        return;
    static const char image[] = "ext4-alloc-hole.img", host[] = "ext4-alloc-hole.host";
    start(32 * MB);
    fs_unmount();
    FILE *f = fopen(host, "wb");
    CHECK(f && fseek(f, 16 << 20, SEEK_SET) == 0 && fwrite("tail", 1, 4, f) == 4);
    fclose(f);
    f = fopen(image, "wb");
    CHECK(f && fwrite(rd.image, 1, (size_t)rd.bytes, f) == rd.bytes);
    fclose(f);
    char cmd[200];
    snprintf(cmd, sizeof(cmd), "debugfs -w -R 'write %s u' %s >/dev/null 2>&1", host, image);
    CHECK_EQ(system(cmd), 0);
    f = fopen(image, "rb");
    CHECK(f && fread(rd.image, 1, (size_t)rd.bytes, f) == rd.bytes);
    fclose(f);
    unlink(image);
    unlink(host);
    mount_it();
    fs_file_t h;
    size_t n = 0;
    char back[5] = "";
    CHECK_EQ(fs_open(&h, &FS_ROOT, "/u", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&h, "head", 4, &n), FS_OK);
    CHECK_EQ(fs_seek(&h, 0), FS_OK);
    CHECK_EQ(fs_read(&h, back, 4, &n), FS_OK);
    CHECK(strcmp(back, "head") == 0);
    CHECK_EQ(fs_seek(&h, 16 << 20), FS_OK);
    CHECK_EQ(fs_read(&h, back, 4, &n), FS_OK);
    CHECK(strcmp(back, "tail") == 0);
    CHECK_EQ(fs_close(&h), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    sound();
    ramdisk_close(&rd);
}

// The flags of a group's descriptor: 1 its inodes were never used, 2 its blocks, 4 its inode table
// is made.
TEST(a_group_in_use_that_says_never_used) {
    static const uint8_t flags[] = { 1, 1 | 4, 2 | 4, 3, 3 | 4 };
    for (unsigned g = 0; g < 2; g++)
        for (unsigned i = 0; i < sizeof(flags); i++) {
            start(GROUP_BYTES + 16 * MB);
            CHECK_EQ(write_file("/a", 100000, 0xA1), FS_OK);
            CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
            CHECK_EQ(write_file("/d/b", 100000, 0xB2), FS_OK);
            fs_unmount();
            uint8_t *flag = rd.image + 4096 + 32 * g + 0x12;
            const uint8_t was = *flag;
            *flag = flags[i];

            mount_it();
            for (int more = 0; more < 4; more++) {
                char path[8];
                snprintf(path, sizeof(path), "/n%d", more);
                CHECK_EQ(write_file(path, 2 * MB, 0xEE), FS_OK);
            }
            CHECK(holds("/a", 100000, 0xA1));
            CHECK(holds("/d/b", 100000, 0xB2));
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            fs_unmount();
            CHECK_EQ(*flag, flags[i]);
            *flag = was;
            sound();
            ramdisk_close(&rd);
        }
}

// A volume whose descriptors have checksums, from Linux's mkfs: the unused groups say so, and
// they are made when they are first looked at. (SOS doesn't mount such a card; the library does.)
TEST(a_group_never_used_is_made_where_descriptors_have_checksums) {
    static const char image[] = "ext4-alloc-mkfs.img";
    const uint64_t bytes = 64 * MB;
    FILE *f = fopen(image, "wb");
    CHECK(f && ftruncate(fileno(f), (off_t)bytes) == 0);
    fclose(f);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "mkfs.ext4 -q -F -b 1024 -I 256 -O ^64bit,^flex_bg,^metadata_csum,"
             "^metadata_csum_seed,^orphan_file,^has_journal,^resize_inode,uninit_bg %s "
             ">/dev/null 2>&1", image);
    CHECK_EQ(system(cmd), 0);
    CHECK(ramdisk_open(&rd, bytes));
    f = fopen(image, "rb");
    CHECK(f && fread(rd.image, 1, (size_t)bytes, f) == bytes);
    fclose(f);
    unlink(image);

    const unsigned groups = 8;
    unsigned marked = 0;
    for (unsigned g = 0; g < groups; g++)
        marked += (rd.image[2048 + 32 * g + 0x12] & 3) != 0;
    CHECK(marked > 0);
    CHECK_EQ(ext4_device_register(&rd.bd, "x"), EOK);
    CHECK_EQ(ext4_mount("x", "/x/", false), EOK);
    for (unsigned g = 0; g < groups; g++) {
        struct ext4_block_group_ref ref;
        CHECK_EQ(ext4_fs_get_block_group_ref(ext4_mount_fs("/x/"), g, &ref), EOK);
        CHECK_EQ(ext4_fs_put_block_group_ref(&ref), EOK);
    }
    CHECK_EQ(ext4_umount("/x/"), EOK);
    CHECK_EQ(ext4_device_unregister("x"), EOK);
    for (unsigned g = 0; g < groups; g++)
        CHECK_EQ(rd.image[2048 + 32 * g + 0x12] & 3, 0);
    sound();
    ramdisk_close(&rd);
}

TEST(a_file_never_gets_a_reserved_inode) {
    for (unsigned ino = 1; ino <= 10; ino++) {
        start(64 * MB);
        CHECK_EQ(write_file("/a", 5000, 0xA1), FS_OK);
        fs_unmount();
        uint8_t *bitmap = rd.image + (uint64_t)get32(4096 + 4) * 4096;
        bitmap[(ino - 1) / 8] &= (uint8_t)~(1u << (ino - 1) % 8);
        mount_it();
        fs_stat_t st;
        CHECK_EQ(write_file("/new", 1, 1), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/new", &st), FS_OK);
        CHECK(st.id.ino >= 11);
        CHECK_EQ(fs_stat(&FS_USER, "/dir", &st), FS_OK);
        CHECK(st.id.ino >= 11);
        CHECK(holds("/a", 5000, 0xA1));
        fs_unmount();
        mount_it();                             // the root and the journal are what they were
        fs_unmount();
        bitmap[(ino - 1) / 8] |= (uint8_t)(1u << (ino - 1) % 8);
        sound();
        ramdisk_close(&rd);
    }
}

// A file with `past` preallocated blocks and `size` bytes, from e2fsprogs' debugfs; removed, emptied
// by an open, or cut to one byte.
TEST(blocks_past_the_size_come_back) {
    if (!ramdisk_have_e2fsck() || system("debugfs -V >/dev/null 2>&1") != 0)
        return;
    static const unsigned pasts[] = { 4, 128, 512, 1500 }, sizes[] = { 0, 10, 5000 };
    for (unsigned c = 0; c < 4 * 3 * 3; c++) {
        const unsigned past = pasts[c % 4], size = sizes[c / 4 % 3], how = c / 12;
        if (how == 2 && (!size || past > 200))
            continue;                           // nothing to cut, or refused: more than a step
        start(32 * MB);
        if (size)
            CHECK_EQ(write_file("/u", size, 'u'), FS_OK);
        else
            CHECK_EQ(write_file("/u", 0, 0), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        struct ext4_mount_stats before, after;
        CHECK_EQ(ext4_mount_point_stats("/", &before), EOK);
        fs_unmount();
        static const char image[] = "ext4-alloc-past.img";
        FILE *f = fopen(image, "wb");
        CHECK(f && fwrite(rd.image, 1, (size_t)rd.bytes, f) == rd.bytes);
        fclose(f);
        char cmd[200];
        const unsigned from = (size + 4095) / 4096;
        snprintf(cmd, sizeof(cmd), "debugfs -w -R 'fallocate /u %u %u' %s >/dev/null 2>&1", from,
                 from + past - 1, image);
        CHECK_EQ(system(cmd), 0);
        snprintf(cmd, sizeof(cmd), "debugfs -w -R 'set_inode_field /u size %u' %s >/dev/null 2>&1",
                 size, image);
        CHECK_EQ(system(cmd), 0);
        f = fopen(image, "rb");
        CHECK(f && fread(rd.image, 1, (size_t)rd.bytes, f) == rd.bytes);
        fclose(f);
        unlink(image);
        sound();

        mount_it();
        fs_file_t h;
        if (how == 0) {
            CHECK_EQ(fs_remove(&FS_ROOT, "/u"), FS_OK);
        } else if (how == 1) {
            CHECK_EQ(fs_open(&h, &FS_ROOT, "/u", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
            CHECK_EQ(fs_close(&h), FS_OK);
        } else {
            CHECK_EQ(fs_open(&h, &FS_ROOT, "/u", FS_O_WRITE), FS_OK);
            CHECK_EQ(fs_seek(&h, 1), FS_OK);
            CHECK_EQ(fs_truncate(&h), FS_OK);
            CHECK_EQ(fs_close(&h), FS_OK);
            CHECK(holds("/u", 1, 'u'));
        }
        bool more = true;
        for (int i = 0; more && i < 50; i++)
            CHECK_EQ(fs_background(&more), FS_OK);
        CHECK(!more);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(ext4_mount_point_stats("/", &after), EOK);
        if (how == 2)                           // the first block stays
            CHECK_EQ(after.free_blocks_count, before.free_blocks_count + from - 1);
        else                                    // the removal directory takes two or three
            CHECK(after.free_blocks_count + 3 >= before.free_blocks_count);
        fs_unmount();
        sound();
        ramdisk_close(&rd);
    }
}

// Backups are in groups 1 and the powers of 3, 5 and 7: here up to group 49, 6.1 GB into the
// volume. The image is a file with holes in the build directory.
TEST(every_backup_superblock_is_in_its_group) {
    if (sizeof(void *) < 8)
        return;
    static const char image[] = "ext4-alloc-big.img";
    static const unsigned with_copy[] = { 1, 3, 5, 7, 9, 25, 27, 49 };
    const uint64_t bytes = 50 * GROUP_BYTES;
    const int fd = open(image, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)bytes) == 0);
    unlink(image);
    uint8_t *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    if (map == MAP_FAILED)
        return;
    ramdisk_wrap(&rd, map, bytes);
    static const uint8_t uuid[16] = { 2 };
    CHECK_EQ(ext4_format(&rd.bd, &ext4_format_default, uuid, NULL), EOK);
    for (unsigned i = 0; i < sizeof(with_copy) / sizeof(with_copy[0]); i++) {
        const uint8_t *sb = map + with_copy[i] * GROUP_BYTES;
        CHECK_EQ(sb[0x38] | sb[0x39] << 8, 0xEF53);         // the magic number
        CHECK_EQ(sb[0x5A] | sb[0x5B] << 8, with_copy[i]);   // and whose copy it is
    }
    munmap(map, bytes);
    close(fd);
}

static void set_size(const char *path, uint64_t size) {
    fs_stat_t st;
    struct ext4_inode_ref ref;
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    ext4_inode_set_size(ref.inode, size);
    ref.dirty = true;
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
}

// A file of ten blocks whose size says 2^32 blocks or more is damaged: a write to it is refused, and
// nothing in it is changed.
static void too_large_to_count(const uint32_t B) {
    const uint64_t most = (uint64_t)UINT32_MAX * B;
    static const struct { uint64_t blocks, at; fs_err_t e; } cases[] = {
        { 1ull << 32, 6, FS_CORRUPT },
        { (1ull << 32) + 3, 6, FS_CORRUPT },
        { (1ull << 32) + 9, 9, FS_CORRUPT },
        { 1ull << 50, 2, FS_CORRUPT },
        { UINT32_MAX, 2, FS_OK },
    };
    uint8_t *buf = malloc(2 * B);
    memset(buf, 'n', 2 * B);
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++)
        for (size_t len = B; len <= 2 * B; len += B) {
            start(32 * MB);
            CHECK_EQ(write_file("/a", 10 * B, 'a'), FS_OK);
            set_size("/a", cases[c].blocks * B);
            fs_file_t f;
            size_t put = 1;
            CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ | FS_O_WRITE), FS_OK);
            CHECK_EQ(fs_seek(&f, cases[c].at * B), FS_OK);
            CHECK_EQ(fs_write(&f, buf + 2 * B - len, len, &put), cases[c].e);
            CHECK_EQ(put, cases[c].e == FS_OK ? len : 0);
            fs_close(&f);
            fs_unmount();
            mount_it();
            // Only what was written is another's now.
            static uint8_t got[10 * 4096];
            size_t n = 0;
            CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ), FS_OK);
            CHECK_EQ(fs_read(&f, got, 10 * B, &n), FS_OK);
            CHECK_EQ(n, 10 * B);
            const size_t from = cases[c].at * B, to = from + put;
            size_t wrong = 0;
            for (size_t i = 0; i < n; i++)
                wrong += got[i] != (i >= from && i < to ? 'n' : 'a');
            CHECK_EQ(wrong, 0);
            fs_close(&f);
            fs_unmount();
            ramdisk_close(&rd);
        }
    // A write at the end of the largest file there can be, and of one a byte larger.
    for (unsigned more = 0; more < 2; more++) {
        start(32 * MB);
        CHECK_EQ(write_file("/a", 10 * B, 'a'), FS_OK);
        set_size("/a", most + more);
        fs_file_t f;
        size_t put = 1;
        CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ | FS_O_WRITE), FS_OK);
        size_t got = 0;
        CHECK_EQ(fs_seek(&f, most - B), FS_OK);     // the last block that can be read
        CHECK_EQ(fs_read(&f, buf, B, &got), FS_OK);
        CHECK_EQ(got, B);
        CHECK_EQ(fs_seek(&f, most), FS_OK);
        got = 1;
        CHECK_EQ(fs_read(&f, buf, B, &got), more ? FS_CORRUPT : FS_OK);
        CHECK_EQ(got, 0);
        const fs_err_t e = fs_write(&f, buf, 2 * B, &put);
        CHECK(more ? e == FS_CORRUPT : e != FS_OK);
        CHECK_EQ(put, 0);
        fs_close(&f);
        fs_unmount();
        mount_it();
        CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ), FS_OK);
        fs_close(&f);
        fs_unmount();
        ramdisk_close(&rd);
    }
    // Such a file can be cut and removed, and nothing of it is left.
    for (unsigned cut = 0; cut < 2; cut++) {
        start(32 * MB);
        CHECK_EQ(write_file("/a", 10 * B, 'a'), FS_OK);
        set_size("/a", most + 5 * B);
        fs_file_t f;
        if (cut) {
            CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
            CHECK_EQ(fs_close(&f), FS_OK);
            CHECK(holds("/a", 0, 'a'));
        } else
            CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        fs_unmount();
        if (B != 2048)
            sound();
        else if (ramdisk_have_e2fsck())         // `sd check` takes no volume of 2 KB blocks
            CHECK_EQ(ramdisk_e2fsck(&rd, out, sizeof out), RAMDISK_CHECK_DISAGREES);
        ramdisk_close(&rd);
    }
    free(buf);
}
TEST(a_size_the_format_cannot_count) {
    static ext4_format_params_t of_2k;
    of_2k = ext4_format_small;
    of_2k.block_size = 2048;
    const ext4_format_params_t *const all[] = { &ext4_format_default, &ext4_format_small, &of_2k };
    for (unsigned i = 0; i < 3; i++) {
        made_as = all[i];
        too_large_to_count(made_as->block_size);
    }
    made_as = &ext4_format_default;
}

static const char *name_in_d(int i) {
    static char p[128];
    snprintf(p, sizeof p, "/d/a-rather-long-file-name-to-fill-the-directory-blocks-quickly-%05d", i);
    return p;
}

// A directory whose size is below its blocks: the block after the size is one it has, with names in
// it. A name that needs a new block is refused, and none that was there is lost.
TEST(a_directory_shorter_than_its_blocks) {
    enum { B = 4096, NAMES = 400 };
    for (int kind = 0; kind < 3; kind++) {      // a block less, two thirds, no index left
        start(32 * MB);
        CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
        const int names = kind == 2 ? 100 : NAMES;
        for (int i = 0; i < names; i++)
            CHECK_EQ(write_file(name_in_d(i), 0, 0), FS_OK);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
        struct ext4_fs *fs = ext4_mount_fs("/");
        struct ext4_inode_ref ref;
        CHECK_EQ(ext4_fs_get_inode_ref(fs, st.id.ino, &ref), EOK);
        const uint64_t was = ext4_inode_get_size(&fs->sb, ref.inode);
        CHECK(was >= 3 * B);
        ext4_inode_set_size(ref.inode, kind == 1 ? was / B * 2 / 3 * B : was - B);
        if (kind == 2)
            ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_INDEX);
        ref.dirty = true;
        CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        fs_unmount();
        mount_it();
        int found = 0, after = 0;
        for (int i = 0; i < names; i++)
            found += fs_stat(&FS_USER, name_in_d(i), &st) == FS_OK;
        CHECK(found > 0);
        fs_err_t e = FS_OK;
        for (int i = names; i < 2 * names && e == FS_OK; i++)
            e = write_file(name_in_d(i), 0, 0);
        CHECK_EQ(e, FS_CORRUPT);
        fs_unmount();
        mount_it();
        for (int i = 0; i < names; i++)
            after += fs_stat(&FS_USER, name_in_d(i), &st) == FS_OK;
        CHECK_EQ(after, found);
        fs_unmount();
        ramdisk_close(&rd);
    }
}

// A block-mapped file whose size is within a block of 2^64: its removal gives
// its block back.
TEST(a_size_that_rounds_past_the_end) {
    start(32 * MB);
    CHECK_EQ(write_file("/a", 100, 'a'), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    struct ext4_fs *fs = ext4_mount_fs("/");
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(fs, st.id.ino, &ref), EOK);
    ext4_fsblk_t at = 0;
    CHECK_EQ(ext4_fs_get_inode_dblk_idx(&ref, 0, &at, true), EOK);
    CHECK(at > 0 && at < 32768);
    ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_EXTENTS);
    memset(ref.inode->blocks, 0, sizeof ref.inode->blocks);
    ext4_inode_set_direct_block(ref.inode, 0, (uint32_t)at);
    ext4_inode_set_size(ref.inode, UINT64_MAX - 10);
    ref.dirty = true;
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    const fs_err_t e = fs_remove(&FS_USER, "/a");
    fs_unmount();
    const bool used = rd.image[get32(4096) * 4096ull + at / 8] >> at % 8 & 1;
    CHECK_EQ(e, FS_OK);
    CHECK(!used);
    ramdisk_close(&rd);
}

// A file whose map or extent names a block that can't be a file's: reading it, writing in it and
// removing it are refused, and the block is as it was.
TEST(a_files_block_is_never_a_structure) {
    enum { B = 4096, DIRECT, INDIRECT, DOUBLE, EXTENT, INDEX, KINDS };
    uint32_t bad[16] = { 1, 32768, 32769, 0x00FFFFFF };
    static uint8_t buf[B], got[B], was[B];
    memset(buf, 'n', B);
    start(260 * MB);
    CHECK_EQ(write_file("/a", 20 * B, 'a'), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    // Both groups' bitmaps, and the first and last block of their inode tables; the log's ends.
    struct ext4_fs *fs = ext4_mount_fs("/");
    CHECK(fs->plain_layout);
    size_t bads = 4;
    for (uint32_t g = 0; g < 2; g++) {
        const uint64_t d = B + g * 32;
        const uint32_t table = get32(d + 8);
        bad[bads++] = get32(d), bad[bads++] = get32(d + 4), bad[bads++] = table;
        bad[bads++] = table + ext4_get32(&fs->sb, inodes_per_group) * 256 / B - 1;
    }
    const struct jbd_run *log = fs->jbd_fs->runs;
    CHECK(fs->jbd_fs->run_count > 0);
    bad[bads++] = (uint32_t)log[0].fblock;
    bad[bads++] = (uint32_t)(log[fs->jbd_fs->run_count - 1].fblock +
                             log[fs->jbd_fs->run_count - 1].count - 1);
    bad[bads] = ext4_inode_get_indirect_block(&fs->jbd_fs->inode, 0);     // the log's map
    CHECK(bad[bads++] != 0);
    // Data at its start, and group 2's bitmap further on: only an extent is that long.
    const uint32_t crosses = 65536 - 10;
    bad[bads++] = crosses;
    CHECK_EQ(bads, sizeof bad / sizeof bad[0]);
    fs_unmount();
    uint8_t *clean = malloc(rd.bytes);
    memcpy(clean, rd.image, rd.bytes);
    for (int kind = DIRECT; kind < KINDS; kind++)
        for (size_t n = 0; n < bads; n++)
            for (int op = 0; op < 3; op++) {
                if (bad[n] == crosses && kind != EXTENT)
                    continue;
                memcpy(rd.image, clean, rd.bytes);
                mount_it();
                struct ext4_inode_ref ref;
                CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
                uint32_t *map = ref.inode->blocks;
                if (kind == EXTENT)
                    map[5] = bad[n];            // the first extent's start
                else if (kind == INDEX) {       // one entry, a level of extents below it
                    map[0] = 0xF30A | 1u << 16, map[1] = 4 | 1u << 16, map[2] = 0;
                    map[3] = 0, map[4] = bad[n], map[5] = 0;
                } else {
                    ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_EXTENTS);
                    memset(map, 0, 60);
                    map[kind == DIRECT ? 3 : kind == INDIRECT ? 12 : 13] = bad[n];
                }
                const uint32_t at = kind == INDIRECT ? 14 : kind == DOUBLE ? 12 + 1024 : 3;
                if (kind == DOUBLE)
                    ext4_inode_set_size(ref.inode, (12ull + 1024 + 8) * B);
                ref.dirty = true;
                CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
                const uint64_t where = (uint64_t)bad[n] * B;
                const bool inside = where + B <= rd.bytes;
                if (inside)
                    memcpy(was, rd.image + where, B);
                fs_file_t f;
                size_t did = 0;
                if (op == 2)
                    CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_CORRUPT);
                else {
                    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ | (op ? FS_O_WRITE : 0)), FS_OK);
                    CHECK_EQ(fs_seek(&f, (uint64_t)at * B), FS_OK);
                    CHECK_EQ(op ? fs_write(&f, buf, B, &did) : fs_read(&f, got, B, &did), FS_CORRUPT);
                    CHECK_EQ(did, 0);
                    fs_close(&f);
                }
                fs_unmount();
                if (inside && (n < bads - 4 || n >= bads - 2))    // the log writes in its own
                    CHECK(memcmp(was, rd.image + where, B) == 0);
                else if (inside)
                    CHECK(memcmp(buf, rd.image + where, B) != 0);
            }
    free(clean);
    ramdisk_close(&rd);
}

// A file whose attribute block is the log's, a bitmap or in the inode table: its removal is
// refused, and the block stays in use.
TEST(a_removal_frees_no_structures_block) {
    start(64 * MB);
    CHECK_EQ(write_file("/a", 20000, 'a'), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    struct ext4_fs *fs = ext4_mount_fs("/");
    const uint32_t bitmap = get32(4096);
    const uint32_t blocks[] = { (uint32_t)fs->jbd_fs->runs[0].fblock,
                                ext4_inode_get_indirect_block(&fs->jbd_fs->inode, 0),
                                bitmap, get32(4096 + 8) + 1 };
    fs_unmount();
    uint8_t *clean = malloc(rd.bytes);
    memcpy(clean, rd.image, rd.bytes);
    for (size_t i = 0; i < sizeof blocks / sizeof blocks[0]; i++) {
        CHECK(blocks[i] > 0 && blocks[i] < 32768);
        memcpy(rd.image, clean, rd.bytes);
        mount_it();
        fs = ext4_mount_fs("/");
        struct ext4_inode_ref ref;
        CHECK_EQ(ext4_fs_get_inode_ref(fs, st.id.ino, &ref), EOK);
        ext4_inode_set_file_acl(ref.inode, &fs->sb, blocks[i]);
        ref.dirty = true;
        CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_CORRUPT);
        fs_unmount();
        CHECK(rd.image[bitmap * 4096ull + blocks[i] / 8] >> blocks[i] % 8 & 1);
    }
    free(clean);
    ramdisk_close(&rd);
}

// 1 KB blocks begin at block 1: a volume whose last group is whole has no group after it. It fills to
// the end, stays writable and is sound.
TEST(a_whole_last_group_is_the_last) {
    static const uint32_t groups[] = { 1, 2, 3, 8, 33 };
    made_as = &ext4_format_small;
    for (size_t i = 0; i < sizeof groups / sizeof groups[0]; i++) {
        start((groups[i] * 8192ull + 1) * 1024);
        struct ext4_fs *fs = ext4_mount_fs("/");
        CHECK_EQ(ext4_block_group_cnt(&fs->sb), groups[i]);
        CHECK_EQ(ext4_blocks_in_group_cnt(&fs->sb, groups[i] - 1), 8192);
        CHECK(fs->plain_layout);
        CHECK_EQ(write_file("/a", 20000, 'a'), FS_OK);
        CHECK(holds("/a", 20000, 'a'));
        if (groups[i] <= 8) {
            CHECK_EQ(write_file("/full", 65 * MB, 'f'), FS_NOSPC);
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            CHECK_EQ(fs_remove(&FS_USER, "/full"), FS_OK);
        }
        fs_unmount();
        sound();
        ramdisk_close(&rd);
    }
    made_as = &ext4_format_default;
}

// A group whose descriptor has a bitmap or the inode table where it can't be: what needs the group
// is refused, what doesn't goes on, and the block named there is as it was.
TEST(a_group_with_its_structures_elsewhere_is_not_used) {
    enum { B = 4096 };
    static uint8_t was[B];
    start(260 * MB);
    CHECK_EQ(write_file("/a", 20 * B, 'a'), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    const uint32_t per_group = ext4_get32(&ext4_mount_fs("/")->sb, inodes_per_group);
    CHECK(st.id.ino <= per_group);              // in group 0
    fs_unmount();
    uint8_t *clean = malloc(rd.bytes);
    memcpy(clean, rd.image, rd.bytes);
    const uint32_t table1 = get32(B + 32 + 8);
    const uint32_t bad[] = { 0, 1, 20000, 32768, table1 + 1, 0x00FFFFFF };
    for (unsigned field = 0; field < 3; field++)
        for (size_t n = 0; n < sizeof bad / sizeof bad[0]; n++) {
            memcpy(rd.image, clean, rd.bytes);
            memcpy(rd.image + B + 32 + 4 * field, &bad[n], 4);
            mount_it();
            struct ext4_fs *fs = ext4_mount_fs("/");
            CHECK(!fs->plain_layout);
            const uint64_t where = (uint64_t)bad[n] * B;
            const bool inside = where + B <= rd.bytes;
            if (inside)
                memcpy(was, rd.image + where, B);
            struct ext4_block_group_ref group;
            // The table one block further is still in the group: its last block tells, not its first.
            const bool can_be = field == 2 && bad[n] == table1 + 1;
            CHECK_EQ(ext4_fs_get_block_group_ref(fs, 1, &group), can_be ? EOK : EIO);
            if (can_be)
                CHECK_EQ(ext4_fs_put_block_group_ref(&group), EOK);
            struct ext4_inode_ref ref;
            if (!can_be)
                CHECK_EQ(ext4_fs_get_inode_ref(fs, per_group + 1, &ref), EIO);
            CHECK(holds("/a", 20 * B, 'a'));
            fs_unmount();
            if (inside && bad[n] > 1)
                CHECK(memcmp(was, rd.image + where, B) == 0);
        }
    free(clean);
    ramdisk_close(&rd);
}

// A handle whose position is past the size the inode has now: the file ends there.
TEST(a_read_past_the_size) {
    start(32 * MB);
    CHECK_EQ(write_file("/a", 40000, 'a'), FS_OK);
    fs_file_t f;
    uint8_t buf[100];
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&f, 30000), FS_OK);
    static const uint64_t sizes[] = { 30000, 29999, 10 };
    for (unsigned i = 0; i < 3; i++) {
        set_size("/a", sizes[i]);
        size_t got = 1;
        CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_OK);
        CHECK_EQ(got, 0);
    }
    set_size("/a", 40000);
    size_t got = 0;
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_OK);
    CHECK_EQ(got, sizeof buf);
    fs_close(&f);
    fs_unmount();
    sound();
    ramdisk_close(&rd);
}

TEST_MAIN(
    static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB,
                                               FS_EXT4_GROUP_MS, FS_EXT4_GROUP_BLOCKS };
    fs_ext4_group_set(&group_off);
    RUN(a_card_is_filled_to_its_last_block);
    RUN(a_hint_outside_the_volume_is_no_error);
    RUN(a_write_far_before_a_files_blocks);
    RUN(a_group_in_use_that_says_never_used);
    RUN(a_group_never_used_is_made_where_descriptors_have_checksums);
    RUN(a_file_never_gets_a_reserved_inode);
    RUN(blocks_past_the_size_come_back);
    RUN(a_files_block_is_never_a_structure);
    RUN(a_removal_frees_no_structures_block);
    RUN(a_whole_last_group_is_the_last);
    RUN(a_group_with_its_structures_elsewhere_is_not_used);
    RUN(a_size_the_format_cannot_count);
    RUN(a_directory_shorter_than_its_blocks);
    RUN(a_size_that_rounds_past_the_end);
    RUN(a_read_past_the_size);
    RUN(every_backup_superblock_is_in_its_group);
)
