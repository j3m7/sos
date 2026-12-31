// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd check`'s reading and judging (src/files/fscheck.c, docs/design/card-jobs.md §8.1) over a
// volume of SOS's shape in memory, made and filled through the file layer, then damaged one
// structure at a time. Each damage must be found, in the words expected, and e2fsck -fn must find
// something too: the light check reports a subset of what e2fsck does. Then the same with random
// damage. That a sound volume passes is also asked of every image of every other ext4 test
// (ramdisk_e2fsck()).
//
//   test_fscheck --random <seeds> [<from>]     random damage alone, for longer runs by hand

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ext4_ramdisk.h"
#include "files/fscheck.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"

#include "test.h"

#define BYTES (144u << 20)              // two block groups: 128 MB and 16 MB
#define BLOCK 4096u
#define SEVERAL 1500u                   // a fragmented file's extents: a tree of depth 2

static ramdisk_t rd;
static uint8_t *img;
static char said[4096], judged[4096];

// --- the volume --------------------------------------------------------------------------------

static fs_time_t now(void) {
    return fs_time_s(1700000000);
}

static void die(const char *what) {
    fprintf(stderr, "test_fscheck: %s\n", what);
    exit(1);
}

static void mount(void) {
    fs_ext4_device_t d = {
        .bd = &rd.bd, .params = &ext4_format_default, .bytes = BYTES,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now,
    };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
}

static void mounted(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_mount(&why, &kind, &refusal) != FS_MOUNTED)
        die("no mount");
    fs_set_card_owners(FS_OWNERS_OURS);
}

static uint32_t ino_of(const char *path) {
    fs_stat_t st;
    if (fs_stat(&FS_USER, path, &st) != FS_OK)
        die(path);
    return st.id.ino;
}

static void put(const char *path, uint32_t size) {
    static uint8_t bytes[65536];
    memset(bytes, 'x', sizeof bytes);
    fs_file_t f;
    if (fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE) != FS_OK)
        die(path);
    for (uint32_t at = 0; at < size;) {
        size_t n = size - at < sizeof bytes ? size - at : sizeof bytes, done;
        if (fs_write(&f, bytes, n, &done) != FS_OK || done != n)
            die(path);
        at += (uint32_t)n;
    }
    fs_close(&f);
}

static uint32_t plain, dir, sub, indexed, deep, fragged, holed, spare, late;

static void make(void) {
    if (!ramdisk_open(&rd, BYTES))
        die("no memory");
    img = rd.image;
    mount();
    fs_why_t why = { 0 };
    if (fs_format(NULL, 0, &why) != FS_OK)
        die("no format");
    mounted();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d/sub"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/idx"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/deep"), FS_OK);
    put("/plain", 50000);
    put("/empty", 0);
    put("/d/one", 1);
    put("/d/two", 4096);
    put("/d/gone", 9000);
    CHECK_EQ(fs_remove(&FS_USER, "/d/gone"), FS_OK);
    char p[256], name[241];
    for (unsigned i = 0; i < 300; i++) {        // an index of one level
        snprintf(p, sizeof p, "/idx/a-name-of-some-length-%u", i);
        put(p, 0);
    }
    memset(name, 'n', 240);
    name[240] = '\0';
    for (unsigned i = 0; i < 7500; i++) {       // and one of two
        snprintf(p, sizeof p, "/deep/%05u%s", i, name);
        put(p, 0);
    }
    fs_file_t a, b;                             // two files written in turns
    size_t n;
    static uint8_t block[BLOCK];
    CHECK_EQ(fs_open(&a, &FS_USER, "/frag-a", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&b, &FS_USER, "/frag-b", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (unsigned i = 0; i < SEVERAL; i++) {
        fs_write(&a, block, BLOCK, &n);
        fs_write(&b, block, BLOCK, &n);
    }
    fs_close(&a);
    fs_close(&b);
    CHECK_EQ(fs_open(&a, &FS_USER, "/holed", FS_O_WRITE | FS_O_CREATE), FS_OK);
    fs_write(&a, block, 10, &n);
    CHECK_EQ(fs_seek(&a, 500000), FS_OK);
    fs_write(&a, block, 10, &n);
    fs_close(&a);
    CHECK_EQ(fs_mkdir(&FS_USER, "/late"), FS_OK);   // its inode is far from the first ones
    plain = ino_of("/plain");
    dir = ino_of("/d");
    sub = ino_of("/d/sub");
    indexed = ino_of("/idx");
    deep = ino_of("/deep");
    fragged = ino_of("/frag-a");
    holed = ino_of("/holed");
    spare = ino_of("/d/one");
    late = ino_of("/late");
    fs_unmount();
}

// --- finding a structure -----------------------------------------------------------------------

static uint32_t r32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t r16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint8_t *sb(uint32_t at) {
    return img + 1024 + at;
}

static uint8_t *desc(uint32_t g) {
    return img + BLOCK + g * 32;
}

static uint8_t *blk(uint64_t b) {
    if (b >= BYTES / BLOCK)
        die("a block outside");
    return img + b * BLOCK;
}

static uint8_t *ino(uint32_t n) {
    uint32_t per = r32(sb(0x28));
    return blk(r32(desc((n - 1) / per) + 8)) + (uint64_t)((n - 1) % per) * 256;
}

// The physical block of an inode's logical one, by its extent tree, or by the block map that
// lwext4's format gives the root directory and the journal.
static uint32_t phys(uint32_t n, uint32_t lblk) {
    if (!(r32(ino(n) + 0x20) & 0x80000))
        return lblk < 12 ? r32(ino(n) + 0x28 + 4 * lblk) : UINT32_MAX;
    const uint8_t *h = ino(n) + 0x28;
    for (;;) {
        unsigned i = r16(h + 2);
        while (i > 1 && r32(h + 12 * i) > lblk)
            i--;
        const uint8_t *e = h + 12 * i;
        if (r16(h + 6) == 0)
            return r32(e + 8) + lblk - r32(e);
        h = blk(r32(e + 4));
    }
}

static uint8_t *dirblk(uint32_t n, uint32_t lblk) {
    return blk(phys(n, lblk));
}

// --- the damage, undone after each case --------------------------------------------------------

static struct { uint8_t *at; uint8_t was; } undo[8192];
static unsigned nundo;

static void w8(uint8_t *p, unsigned v) {
    if (nundo == sizeof undo / sizeof undo[0])
        die("too much damage");
    undo[nundo].at = p;
    undo[nundo++].was = *p;
    *p = (uint8_t)v;
}

static void w16(uint8_t *p, unsigned v) {
    w8(p, v);
    w8(p + 1, v >> 8);
}

static void w32(uint8_t *p, uint32_t v) {
    w16(p, v & 0xFFFF);
    w16(p + 2, v >> 16);
}

static void mend(void) {
    while (nundo) {
        nundo--;
        *undo[nundo].at = undo[nundo].was;
    }
}

static void bit(uint8_t *bm, uint32_t i, bool on) {
    w8(bm + i / 8, on ? bm[i / 8] | 1u << i % 8 : bm[i / 8] & ~(1u << i % 8));
}

#define EXT(n) (ino(n) + 0x28)          // the root of an inode's extent tree
#define CASE(name) static void name(void)

CASE(d_free_blocks) { w16(desc(0) + 0x0C, r16(desc(0) + 0x0C) + 1u); }
CASE(d_free_inodes) { w16(desc(1) + 0x0E, r16(desc(1) + 0x0E) - 1u); }
CASE(d_used_dirs) { w16(desc(0) + 0x10, r16(desc(0) + 0x10) + 1u); }
CASE(d_bitmap_outside) { w32(desc(1), 5); }
CASE(d_table_over_bitmap) { w32(desc(1) + 8, r32(desc(1))); }
CASE(d_same_bitmaps) { w32(desc(1) + 4, r32(desc(1))); }
CASE(bb_structure_free) { bit(blk(r32(desc(0))), r32(desc(0) + 8) + 3, false); }
CASE(bb_block_used) { bit(blk(r32(desc(1))), 4000, true); }
CASE(bb_file_free) {                    // the count agrees: only the file's own claim tells
    bit(blk(r32(desc(0))), phys(plain, 3), false);
    w16(desc(0) + 0x0C, r16(desc(0) + 0x0C) + 1u);
}
CASE(d_inodes_unused) { w8(desc(0) + 0x12, 1); }
CASE(d_blocks_unused) { w8(desc(0) + 0x12, 2); }
// Seen only by the full check.
CASE(f_shared) { w32(EXT(plain) + 12 + 8, phys(holed, 0)); }
CASE(f_lost) {                          // the counts agree
    bit(blk(r32(desc(1))), 4000, true);
    w16(desc(1) + 0x0C, r16(desc(1) + 0x0C) - 1u);
}
CASE(f_shared_itself) {                 // its last data block is its own tree's
    uint8_t *n = blk(r32(EXT(fragged) + 12 + 4));
    if (r16(n + 6))
        n = blk(r32(n + 12 + 4));
    w32(n + 12 + 8, r32(EXT(fragged) + 12 + 4));
}
CASE(f_links) { w16(ino(plain) + 0x1A, 3); }
CASE(f_dir_links) { w16(ino(dir) + 0x1A, 9); }
static uint8_t *entry_of(uint32_t in, uint32_t of) {
    for (uint32_t b = 0; b < r32(ino(in) + 4) / BLOCK; b++)
        for (uint32_t at = b ? 0 : 24; at < BLOCK;) {
            uint8_t *e = dirblk(in, b) + at;
            if (r32(e) == of)
                return e;
            uint32_t rec = r16(e + 4);
            if (rec < 12)
                break;
            at += rec;
        }
    die("no such entry");
    return NULL;
}
CASE(f_unnamed) { w32(entry_of(2, plain), 0); }
CASE(f_dir_unnamed) { w32(entry_of(2, dir), 0); }
CASE(f_dir_twice) {
    uint8_t *e = entry_of(2, plain);
    w32(e, dir);
    w8(e + 7, 2);
}
CASE(f_dotdot) { w32(dirblk(sub, 0) + 12, indexed); }
CASE(f_loop) {                          // /d is named only by its own /d/sub, whose parent it is
    w32(entry_of(2, dir), 0);
    uint8_t *leaf = dirblk(sub, 1);     // empty but for one unused entry over the block
    w32(leaf, dir);
    w8(leaf + 6, 1);
    w8(leaf + 7, 2);
    w8(leaf + 8, 'x');
    w32(dirblk(dir, 0) + 12, sub);
}
CASE(bb_padding) { bit(blk(r32(desc(1))), 32767, false); }
CASE(ib_padding) { bit(blk(r32(desc(0) + 4)), 32767, false); }
CASE(ib_unused_set) { bit(blk(r32(desc(1) + 4)), 8000, true); }
CASE(ib_used_free) { bit(blk(r32(desc(0) + 4)), spare - 1, false); }
CASE(i_mode) { w16(ino(plain), 0x7000 | 0644); }
CASE(i_mode_zero) { w16(ino(plain), 0); }
CASE(i_no_links) { w16(ino(plain) + 0x1A, 0); }
CASE(i_acl) { w32(ino(plain) + 0x68, 9000); }
CASE(i_blocks) { w32(ino(plain) + 0x1C, r32(ino(plain) + 0x1C) + 8); }
CASE(i_short) { w32(ino(plain) + 4, 4096); }
static void size_of(uint32_t i, uint64_t size) {
    w32(ino(i) + 4, (uint32_t)size);
    w32(ino(i) + 0x6C, (uint32_t)(size >> 32));
}
// A file of one block, by a block map and not an extent.
static void mapped(void) {
    const uint32_t first = r32(EXT(spare) + 12 + 8);
    w32(ino(spare) + 0x20, r32(ino(spare) + 0x20) & ~0x80000u);
    for (unsigned i = 0; i < 15; i++)
        w32(EXT(spare) + 4 * i, i ? 0 : first);
}
#define MAPPED_MOST ((12 + 1024ull + (1ull << 20) + (1ull << 30)) * 4096)
CASE(i_size) { size_of(plain, 1ull << 44); }
CASE(i_size_mapped) { mapped(); size_of(spare, MAPPED_MOST + 4096); }
CASE(i_root_file) { w16(ino(2), 0100644); }
CASE(i_kind_with_blocks) { w16(ino(plain), 0x1000 | 0644); }
CASE(e_magic) { w16(EXT(plain), 0x1234); }
CASE(e_entries) { w16(EXT(plain) + 2, 9); }
CASE(e_max) { w16(EXT(plain) + 4, 40); }
CASE(e_depth) { w16(EXT(plain) + 6, 9); }
CASE(e_len_zero) { w16(EXT(plain) + 12 + 4, 0); }
CASE(e_outside) { w32(EXT(plain) + 12 + 8, 36860); }
CASE(e_far_outside) { w16(EXT(plain) + 12 + 6, 1); }
CASE(e_block_zero) { w32(EXT(plain) + 12 + 8, 0); }
CASE(e_over_table) { w32(EXT(plain) + 12 + 8, r32(desc(0) + 8) + 1); }
CASE(e_over_gdt) { w32(EXT(plain) + 12 + 8, 1); }
CASE(t_child_magic) { w16(blk(r32(EXT(fragged) + 12 + 4)), 0); }
CASE(t_child_depth) { uint8_t *n = blk(r32(EXT(fragged) + 12 + 4)); w16(n + 6, r16(n + 6) + 1u); }
CASE(t_child_outside) { w32(EXT(fragged) + 12 + 4, 0x00FFFFFF); }
CASE(t_order) {
    uint8_t *n = blk(r32(EXT(fragged) + 12 + 4));
    if (r16(n + 6))
        n = blk(r32(n + 12 + 4));
    w32(n + 12 * 3, r32(n + 12 * 2));
}
CASE(t_same_child) {
    uint8_t *n = blk(r32(EXT(fragged) + 12 + 4));
    w32(n + 12 * 2 + 4, r32(n + 12 + 4));
}
CASE(dir_size) { w32(ino(dir) + 4, 5000); }
CASE(dir_size_more) { w32(ino(dir) + 4, r32(ino(dir) + 4) + 4096); }
CASE(dir_size_less) { w32(ino(indexed) + 4, 4096); }
CASE(dir_dot_inode) { w32(dirblk(dir, 0), plain); }
CASE(dir_dot_name) { w8(dirblk(dir, 0) + 8, 'x'); }
CASE(dir_dotdot_name) { w8(dirblk(dir, 0) + 12 + 9, 'x'); }
CASE(dir_root_dotdot) { w32(dirblk(2, 0) + 12, dir); }
CASE(dir_dx_root) { w8(dirblk(indexed, 0) + 0x1D, 9); }
CASE(dir_dx_hash) { w8(dirblk(indexed, 0) + 0x1C, 77); }
CASE(dir_dx_limit) { w16(dirblk(indexed, 0) + 0x20, 100); }
CASE(dir_dx_count) { w16(dirblk(indexed, 0) + 0x22, 0); }
CASE(dir_dx_names_outside) { w32(dirblk(indexed, 0) + 0x24, 60000); }
CASE(dir_dx_order) { w32(dirblk(indexed, 0) + 0x28, 0xFFFFFFFE); }
CASE(dir_dx_node_limit) { w16(dirblk(deep, r32(dirblk(deep, 0) + 0x24)) + 8, 100); }
CASE(dir_dx_node_fake) { w32(dirblk(deep, r32(dirblk(deep, 0) + 0x24)), plain); }

// A name in a block of the index where a look-up doesn't go: its letters changed, two leaves
// changed places, and a leaf that the index doesn't name, with the one before it named twice.
CASE(dir_name_hash) {
    uint8_t *e = dirblk(indexed, 1);
    for (unsigned i = 0; i < 4; i++)            // of four changes one at least leaves the range
        w8(e + 8 + i, 'Q'), e += r16(e + 4);
}
CASE(dir_leaves_swapped) {
    uint8_t *en = dirblk(indexed, 0) + 0x20;
    uint32_t first = r32(en + 4);
    w32(en + 4, r32(en + 12));
    w32(en + 12, first);
}
CASE(dir_leaf_unnamed) {
    uint8_t *en = dirblk(indexed, 0) + 0x20;
    w32(en + 12, r32(en + 4));
}

// The first entry of /d/sub's parent after the index's root: in /d's first leaf.
static uint8_t *leaf(void) {
    return dirblk(dir, 1);
}

CASE(de_rec_len) { w16(leaf() + 4, 7); }
CASE(de_rec_len_far) { w16(leaf() + 4, 5000); }
CASE(de_rec_len_odd) { w16(leaf() + 4, r16(leaf() + 4) + 2u); }
CASE(de_name_len) { w8(leaf() + 6, 255); }
CASE(de_no_name) { w8(leaf() + 6, 0); }
CASE(de_slash) { w8(leaf() + 8, '/'); }
CASE(de_type) { w8(leaf() + 7, 1); }
CASE(de_inode_outside) { w32(leaf(), 0x00FFFFFF); }
CASE(de_inode_reserved) { w32(leaf(), 5); }
CASE(de_inode_free) { w32(leaf(), 16000); }
CASE(de_no_type) { w8(entry_of(2, dir) + 7, 0); }
CASE(ib_journal_free) { bit(blk(r32(desc(0) + 4)), 7, false); }
CASE(ib_root_free) { bit(blk(r32(desc(0) + 4)), 1, false); }
CASE(de_second_dot) { w8(leaf() + 6, 1); w8(leaf() + 8, '.'); }

// The damage e2fsck passes over: a tree node's depth, which it takes from the parent where the kernel
// and lwext4 refuse the file (ext4_ext_check()); and a group in use whose descriptor says its blocks
// never were, whose bitmap lwext4 makes new, empty, at its next use (ext4_fs_init_block_bitmap()).
#define WRONG_DEPTH "a node of the wrong depth"
// And an entry of type 0, "unknown", for anything but a file, which lwext4 takes it for.
#define NO_TYPE "SOS takes it for a file"
#define NEVER_USED "its blocks were never used"
static bool e2fsck_misses(const char *text) {
    while (*text) {                             // every line of it: no other report hides behind one
        const char *end = strchr(text, '\n');
        size_t len = end ? (size_t)(end - text) : strlen(text);
        char line[256];
        snprintf(line, sizeof line, "%.*s", (int)len, text);
        if (!strstr(line, WRONG_DEPTH) && !strstr(line, NEVER_USED) &&
            !strstr(line, NO_TYPE))
            return false;
        text += len + (end != NULL);
    }
    return true;
}

static const struct {
    const char *name;
    void (*damage)(void);
    const char *expect;
} cases[] = {
#define C(n, e) {#n, n, e}
    C(d_free_blocks, "blocks free in its bitmap"),
    C(d_free_inodes, "inodes free in its bitmap"),
    C(d_used_dirs, "directories, "),
    C(d_bitmap_outside, "in a wrong place"),
    C(d_table_over_bitmap, "in a wrong place"),
    C(d_same_bitmaps, "in a wrong place"),
    C(bb_structure_free, "shows its own structures free"),
    C(bb_block_used, "blocks free in its bitmap"),
    C(bb_file_free, "is free by the bitmap"),
    C(d_inodes_unused, "its inodes were never used"),
    C(d_blocks_unused, NEVER_USED),
    C(bb_padding, "blocks past the volume's end free"),
    C(ib_padding, "inodes past its last one free"),
    C(ib_unused_set, "no kind of file"),
    C(ib_used_free, "which is free"),
    C(i_mode, "no kind of file"),
    C(i_mode_zero, "no kind of file"),
    C(i_no_links, "with no links"),
    C(i_acl, "extended attributes"),
    C(i_blocks, "sectors in its blocks"),
    C(i_short, "with data up to block"),
    C(i_size, "more than a file can have"),
    C(i_size_mapped, "more than a file can have"),
    C(i_root_file, "is not a directory"),
    C(i_kind_with_blocks, "its kind of file has none"),
    C(e_magic, "no header"),
    C(e_entries, "too many entries"),
    C(e_max, "too many entries"),
    C(e_depth, "too deep"),
    C(e_len_zero, "a wrong length"),
    C(e_outside, "outside the volume"),
    C(e_far_outside, "outside the volume"),
    C(e_block_zero, "outside the volume"),
    C(e_over_table, "over a group's own structures"),
    C(e_over_gdt, "over a group's own structures"),
    C(t_child_magic, "no header"),
    C(t_child_depth, WRONG_DEPTH),
    C(t_child_outside, "outside the volume"),
    C(t_order, "out of order"),
    C(t_same_child, "out of order"),
    C(dir_size, "a size of 5000 bytes"),
    C(dir_size_more, "it has no block"),
    C(dir_size_less, "more blocks than its size"),
    C(dir_dot_inode, "its '.' names inode"),
    C(dir_dot_name, "doesn't start with '.' and '..'"),
    C(dir_dotdot_name, "doesn't start with '.' and '..'"),
    C(dir_root_dotdot, "the root directory's '..'"),
    C(dir_dx_root, "its index's root is damaged"),
    C(dir_dx_hash, "its index's root is damaged"),
    C(dir_dx_limit, "entries of 100"),
    C(dir_dx_count, "has 0 entries"),
    C(dir_dx_names_outside, "names block 60000"),
    C(dir_dx_order, "out of order"),
    C(dir_name_hash, "aren't found"),
    C(dir_leaves_swapped, "aren't found"),
    C(dir_leaf_unnamed, "aren't found"),
    C(dir_dx_node_limit, "entries of 100"),
    C(dir_dx_node_fake, "is damaged"),
    C(de_rec_len, "is damaged at byte"),
    C(de_rec_len_far, "is damaged at byte"),
    C(de_rec_len_odd, "is damaged at byte"),
    C(de_name_len, "is damaged at byte"),
    C(de_no_name, "an entry with no name"),
    C(de_slash, "has a '/' or a zero"),
    C(de_type, "has type 1"),
    C(de_no_type, NO_TYPE),
    C(ib_journal_free, "the journal (inode 8) is free"),
    C(ib_root_free, "the root directory (inode 2) is free"),
    C(de_inode_outside, "which no file can have"),
    C(de_inode_reserved, "which no file can have"),
    C(de_inode_free, "which is free"),
    C(de_second_dot, "a second '.'"),
};

TEST(sound) {
    CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), 0);
    CHECK_EQ(ramdisk_e2fsck(&rd, judged, sizeof judged), 0);
    // The volume holds what the cases below damage.
    CHECK_EQ(r16(EXT(fragged) + 6), 2);         // an extent tree of depth 2
    CHECK_EQ(dirblk(indexed, 0)[0x1E], 0);      // an index of one level, and of two
    CHECK_EQ(dirblk(deep, 0)[0x1E], 1);
    CHECK(!(r32(ino(8) + 0x20) & 0x80000));     // the journal by a block map
}

// The largest size a file can have, all of it but its first blocks a hole.
TEST(a_file_of_the_largest_size) {
    for (int map = 0; map < 2; map++) {
        if (map)
            mapped();
        size_of(spare, map ? MAPPED_MOST : (1ull << 44) - 4096);
        CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), 0);
        CHECK_EQ(ramdisk_e2fsck(&rd, judged, sizeof judged), 0);
        mend();
    }
}

static const struct {
    const char *name;
    void (*damage)(void);
    const char *expect;
} full_cases[] = {
    C(f_shared, "are held already, the first by inode"),
    C(f_shared_itself, "are held already, the first by inode"),
    C(f_lost, "that nothing holds"),
    C(f_links, "a link count of 3, and 1 names found"),
    C(f_dir_links, "a link count of 9, and 3 names found"),
    C(f_unnamed, "in use, and no directory names it"),
    C(f_dir_unnamed, "it is cut off from the root"),
    C(f_dir_twice, "both name it"),
    C(f_dotdot, "its '..' is directory"),
    C(f_loop, "in a loop cut off from the root"),
};

// What the full check adds: the light one passes over each, and e2fsck doesn't.
TEST(damaged_across) {
    for (unsigned i = 0; i < sizeof full_cases / sizeof full_cases[0]; i++) {
        test_checks++;
        full_cases[i].damage();
        ramdisk_check_light = true;
        int light = ramdisk_check(&rd, false, said, sizeof said);
        ramdisk_check_light = false;
        int n = ramdisk_check(&rd, false, said, sizeof said);
        int e = ramdisk_e2fsck(&rd, judged, sizeof judged);
        mend();
        if (light != 0 || n <= 0 || !strstr(said, full_cases[i].expect) || e == 0 ||
            e == RAMDISK_CHECK_DISAGREES) {
            test_failures++;
            fprintf(stderr, "%s: light %d, full %d, wanted '%s':\n%se2fsck: %d\n",
                    full_cases[i].name, light, n, full_cases[i].expect, said, e);
        }
    }
    CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), 0);
}

TEST(damaged) {
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        test_checks++;
        cases[i].damage();
        int n = ramdisk_check(&rd, false, said, sizeof said);
        int e = ramdisk_e2fsck(&rd, judged, sizeof judged);
        mend();
        if (n <= 0 || !strstr(said, cases[i].expect) || e == 0 ||
            (e == RAMDISK_CHECK_DISAGREES && !e2fsck_misses(said))) {
            test_failures++;
            fprintf(stderr, "%s: %d problems, wanted '%s':\n%se2fsck: %d\n", cases[i].name, n,
                    cases[i].expect, said, e);
        }
    }
    CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), 0);
}

// --- the refusals, the flags and the ends ------------------------------------------------------

TEST(refused) {
    w32(sb(0x60), r32(sb(0x60)) | 4);           // needs recovery
    CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), -1);
    CHECK(strstr(said, "changes to replay") != NULL);
    CHECK_EQ(ramdisk_check(&rd, true, said, sizeof said), 0);
    mend();
    w16(sb(0x38), 0);
    CHECK_EQ(ramdisk_check(&rd, true, said, sizeof said), -1);
    CHECK(strstr(said, "not an ext4 volume") != NULL);
    mend();
}

typedef struct {
    unsigned reads, stop_at, gone_at, lines;
    uint64_t fail_from, fail_to;                // sectors that don't read
} card_t;

static bool card_read(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    card_t *k = ctx;
    k->reads++;
    if (lba + n > BYTES / 512 || (k->gone_at && k->reads >= k->gone_at))
        return false;
    if (lba < k->fail_to && lba + n > k->fail_from)
        return false;
    memcpy(buf, img + lba * 512, (size_t)n * 512);
    return true;
}

static bool card_stop(void *ctx) {
    card_t *k = ctx;
    return k->stop_at && k->reads >= k->stop_at;
}

static void card_line(void *ctx, const char *text) {
    ((card_t *)ctx)->lines++;
    snprintf(said, sizeof said, "%s", text);
}

static fscheck_t chk;
static fscheck_buf_t buf;

static fscheck_result_t check_card(card_t *k) {
    memset(&chk, 0, sizeof chk);
    chk = (fscheck_t){ .read = card_read, .stop = card_stop, .line = card_line, .ctx = k,
                         .buf = &buf, .volume_sectors = BYTES / 512 };
    return fscheck_run(&chk);
}

TEST(counts_and_reads) {
    card_t k = { 0 };
    CHECK_EQ(check_card(&k), FSCHECK_DONE);
    CHECK_EQ(chk.problems, 0);
    CHECK_EQ(chk.groups, 2);
    CHECK_EQ(chk.directories, 7);               // root, lost+found, d, sub, idx, deep, late
    CHECK(!chk.error_flag && !chk.unclean);
    // The reserved inodes other than the root's and the journal's are in use and not checked.
    CHECK_EQ(chk.inodes_used, chk.inodes_expected - 8);
    // A stop anywhere ends it at once, with nothing said.
    for (unsigned at = 1; at < k.reads; at += k.reads / 23 + 1) {
        card_t s = { .stop_at = at };
        CHECK_EQ(check_card(&s), FSCHECK_STOPPED);
        CHECK_EQ(s.reads, at);
        CHECK_EQ(s.lines, 0);
    }
}

// e2fsck doesn't take the superblock's free counts for a fault (Linux leaves them behind after a
// crash): nor does the check, whose progress alone uses one.
TEST(stale_totals) {
    w32(sb(0x0C), r32(sb(0x0C)) + 7);
    w32(sb(0x10), 0xFFFFFFFF);
    CHECK_EQ(ramdisk_e2fsck(&rd, judged, sizeof judged), 0);
    CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), 0);
    mend();
}

TEST(error_flag) {
    w16(sb(0x3A), r16(sb(0x3A)) | 2);
    card_t k = { 0 };
    CHECK_EQ(check_card(&k), FSCHECK_DONE);
    CHECK(chk.error_flag && chk.problems == 0);
    mend();
}

TEST(unreadable) {
    // One block that doesn't read is a problem, and the rest is checked.
    uint64_t at = (uint64_t)phys(dir, 1) * 8;
    card_t k = { .fail_from = at, .fail_to = at + 8 };
    CHECK_EQ(check_card(&k), FSCHECK_DONE);
    CHECK_EQ(chk.problems, 1);
    CHECK(strstr(said, "can't be read") != NULL);
    CHECK_EQ(chk.directories, 7);
    // Blocks that many inodes need: each is said once, not read again, and doesn't pass for a card
    // that stopped answering; and no count is judged that one of them goes into (a directory's).
    const uint32_t files = r32(desc(0) + 8) + (indexed + 20) / 16;
    const uint32_t dirs = (uint32_t)((ino(late) - img) / BLOCK);
    CHECK(dirs != r32(desc(0) + 8));            // the journal's inode is there: refused without it
    const uint32_t shared[] = { r32(desc(0)), r32(desc(0) + 4), files, dirs };
    for (unsigned i = 0; i < 4; i++) {
        card_t one = { .fail_from = shared[i] * 8ull, .fail_to = shared[i] * 8ull + 8 };
        CHECK_EQ(check_card(&one), FSCHECK_DONE);
        CHECK_EQ(chk.problems, 1);
        CHECK(i == 1 || chk.inodes_used > 7000);    // 1: the inode bitmap, so not that group's
    }
    // A card that has stopped answering ends it soon.
    card_t gone = { .gone_at = 200 };
    CHECK_EQ(check_card(&gone), FSCHECK_UNREADABLE);
    CHECK_EQ(gone.reads, 200 + FSCHECK_GIVE_UP - 1);
    // Not even the start.
    card_t none = { .fail_to = BYTES / 512 };
    CHECK_EQ(check_card(&none), FSCHECK_REFUSED);
}

// The full check in the room it asks for, in less (the light one then), and where damage hides part
// of the volume: what needs that part isn't judged.
TEST(room_and_doubt) {
    card_t k = { 0 };
    static uint32_t room[1u << 18];
    CHECK_EQ(check_card(&k), FSCHECK_DONE);
    CHECK(!chk.full);
    size_t need = fscheck_tables_bytes(&chk);
    CHECK(need > 0 && need < sizeof room);
    CHECK_EQ(k.lines, 0);
    chk.tables = room;
    chk.tables_len = need;
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK(chk.full && chk.unsure == 0 && chk.problems == 0);
    chk.tables_len = 4096;
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK(!chk.full && chk.problems == 0);
    chk.tables_len = need;

    e_magic();                                  // a file's blocks unseen: not called lost
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK_EQ(chk.problems, 1);
    CHECK_EQ(chk.unsure, FSCHECK_UNSURE_BLOCKS);
    mend();
    w16(dirblk(deep, 3) + 4, 7);                // a directory's names unseen: their files not
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);  // called nameless
    CHECK_EQ(chk.problems, 1);
    CHECK_EQ(chk.unsure, FSCHECK_UNSURE_NAMES);
    mend();
    w32(ino(1) + 0x1C, 8);                      // e2fsck -c's list of bad blocks, not followed
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK_EQ(chk.problems, 0);
    CHECK_EQ(chk.unsure, FSCHECK_UNSURE_BLOCKS);
    mend();
    // An inode in use that its bitmap has free is passed over: nothing it holds or names is blamed.
    const uint32_t cleared[] = { plain, dir, 2 };
    for (unsigned i = 0; i < 3; i++) {
        bit(blk(r32(desc(0) + 4)), cleared[i] - 1, false);
        w16(desc(0) + 0x0E, r16(desc(0) + 0x0E) + 1u);
        w16(desc(0) + 0x10, r16(desc(0) + 0x10) - (i ? 1u : 0u));
        CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
        CHECK(chk.problems >= 1 && chk.problems <= 2);      // /d is also /d/sub's ".."
        CHECK_EQ(chk.unsure, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
        mend();
    }
    bit(blk(r32(desc(0) + 4)), 7, false);       // the journal
    w16(desc(0) + 0x0E, r16(desc(0) + 0x0E) + 1u);
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK_EQ(chk.problems, 1);
    CHECK_EQ(chk.unsure, FSCHECK_UNSURE_BLOCKS);
    mend();
    w8(entry_of(2, plain) + 7, 0);              // a file's entry of type 0 is sound
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK_EQ(chk.problems, 0);
    mend();
    // No room for all the directories: nothing guessed, and the rest is judged.
    size_t slots = chk.dir_slots;
    chk.tables_len = need - (slots - 4) * sizeof(fscheck_dir_t);
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK(chk.full && chk.dir_slots == 4);
    CHECK_EQ(chk.unsure, FSCHECK_UNSURE_NAMES);
    CHECK_EQ(chk.problems, 0);
    chk.tables_len = need;
    // Stopped, wherever that is: a shared block found by then is said.
    f_shared();
    k.reads = 0;
    CHECK_EQ(fscheck_run(&chk), FSCHECK_DONE);
    CHECK(chk.nshared == 1 && chk.problems >= 1);
    unsigned all = k.reads;
    for (unsigned at = 10; at < all; at += 7) {
        k.reads = 0;
        k.stop_at = at;
        CHECK_EQ(fscheck_run(&chk), FSCHECK_STOPPED);
        CHECK(chk.problems >= chk.nshared);
    }
    mend();
}

TEST(many_problems) {
    uint8_t *leaves = blk(r32(desc(0) + 8));
    for (uint32_t n = spare; n < spare + 200; n++)
        w16(leaves + (n - 1) * 256 + 0x1A, 0);
    card_t k = { 0 };
    CHECK_EQ(check_card(&k), FSCHECK_DONE);
    CHECK_EQ(k.lines, FSCHECK_LINES_MAX);
    CHECK(chk.problems >= 150 && chk.listed == FSCHECK_LINES_MAX);
    mend();
}

// --- what a computer leaves on a card -----------------------------------------------------------

TEST(from_a_computer) {
    static const char script[] =
        "symlink /short plain\n"
        "symlink /long /a/target/longer/than/the/sixty/bytes/an/inode/holds/of/itself/and/more\n"
        "mknod pipe p\nmknod tty c 4 64\nmknod disk b 8 0\n"
        "ln /plain /d/again\nsif /plain links_count 2\nmkdir /made\n";
    char path[] = "/tmp/sos-fscheck-XXXXXX", cmds[] = "/tmp/sos-fscheck-XXXXXX", cmd[256];
    int fd = mkstemp(path), cfd = mkstemp(cmds);
    if (fd < 0 || cfd < 0)
        die("no temporary file");
    bool ok = write(fd, img, BYTES) == (ssize_t)BYTES &&
              write(cfd, script, sizeof script - 1) == (ssize_t)(sizeof script - 1);
    snprintf(cmd, sizeof cmd, "debugfs -w -f %s %s >/dev/null 2>&1", cmds, path);
    CHECK(ok && system(cmd) == 0);
    ramdisk_t other;
    if (!ramdisk_open(&other, BYTES))
        die("no memory");
    CHECK_EQ(pread(fd, other.image, BYTES, 0), (ssize_t)BYTES);
    CHECK(memcmp(other.image, img, BYTES) != 0);
    int e = ramdisk_e2fsck(&other, judged, sizeof judged);
    if (e)
        fprintf(stderr, "e2fsck: %d\n%s\n", e, judged);
    CHECK_EQ(e, 0);
    int n = ramdisk_check(&other, false, said, sizeof said);
    if (n)
        fprintf(stderr, "%s", said);
    CHECK_EQ(n, 0);
    ramdisk_close(&other);
    close(fd);
    close(cfd);
    unlink(path);
    unlink(cmds);
}

// Names beyond ASCII on a card whose superblock says their bytes count as unsigned: the index was made
// with that hash, and the check asks for the same. With the flag turned round, names are lost.
TEST(names_beyond_ascii) {
    ramdisk_t keep = rd;
    if (!ramdisk_open(&rd, BYTES))
        die("no memory");
    mount();
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    uint8_t *flags = rd.image + 1024 + 0x160;
    CHECK_EQ(flags[0] & 3, 1);
    flags[0] ^= 3;
    mounted();
    CHECK_EQ(fs_mkdir(&FS_USER, "/names"), FS_OK);
    char p[128];
    for (unsigned i = 0; i < 300; i++) {
        snprintf(p, sizeof p, "/names/\xc3\xa9t\xc3\xa9-\xe5\xa4\x8f-\xd0\xbb\xd0\xb5\xd1\x82\xd0\xbe-%u", i);
        put(p, 0);
    }
    fs_unmount();
    CHECK_EQ(ramdisk_check(&rd, false, said, sizeof said), 0);
    CHECK_EQ(ramdisk_e2fsck(&rd, judged, sizeof judged), 0);
    flags[0] ^= 3;
    CHECK(ramdisk_check(&rd, false, said, sizeof said) > 0);
    CHECK(strstr(said, "aren't found") != NULL);
    CHECK(ramdisk_e2fsck(&rd, judged, sizeof judged) != 0);
    ramdisk_close(&rd);
    rd = keep;
}

// --- random damage ------------------------------------------------------------------------------

static uint32_t rnd_state;

static uint32_t rnd(uint32_t n) {
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return (uint32_t)((uint64_t)(rnd_state >> 8) * n >> 24);
}

// A place in one of the structures, in use.
static uint8_t *somewhere(void) {
    static uint32_t *const of[] = { &plain, &dir, &sub, &indexed, &deep, &fragged, &holed };
    uint32_t n = *of[rnd(7)], dirs[] = { 2, dir, sub, indexed, deep };
    uint32_t d = dirs[rnd(5)];
    switch (rnd(8)) {
    case 0: return sb(rnd(256));
    case 1: return desc(rnd(2)) + rnd(32);
    case 2: return blk(r32(desc(rnd(2)) + 4 * rnd(2))) + rnd(4096);
    case 3: return ino(rnd(2) ? n : 2 + 6 * rnd(2)) + rnd(128);
    case 4: return EXT(n) + rnd(60);
    case 5: return blk(r32(EXT(fragged) + 12 + 4)) + rnd(200);
    case 6: return dirblk(d, 0) + rnd(64);
    default: return dirblk(d, rnd(r32(ino(d) + 4) / BLOCK)) + rnd(rnd(2) ? 64 : 4096);
    }
}

// The light check mustn't report what e2fsck doesn't. (e2fsck reports more: that is counted.)
static void random_damage(unsigned from, unsigned seeds) {
    unsigned found = 0, only_e2fsck = 0, refused_n = 0;
    for (unsigned s = from; s < from + seeds; s++) {
        rnd_state = s * 2654435761u + 1;
        uint8_t *at[3];
        unsigned n = 1 + rnd(3);
        for (unsigned i = 0; i < n; i++)        // all found before any is damaged
            at[i] = somewhere();
        for (unsigned i = 0; i < n; i++)
            w8(at[i], rnd(3) ? rnd(256) : *at[i] ^ 1u << rnd(8));
        int p = ramdisk_check(&rd, false, said, sizeof said);
        int e = ramdisk_e2fsck(&rd, judged, sizeof judged);
        mend();
        test_checks++;
        if ((e == RAMDISK_CHECK_DISAGREES && !e2fsck_misses(said)) || e < 0) {
            test_failures++;
            fprintf(stderr, "random damage, seed %u: %s\n", s, judged);
        }
        found += p > 0;
        refused_n += p < 0;
        only_e2fsck += p == 0 && e != 0;
    }
    printf("random damage: %u seeds, %u found, %u refused, %u seen by e2fsck only\n", seeds, found,
           refused_n, only_e2fsck);
}

TEST(random_places) {
    random_damage(1, 30);
}

TEST(random_places_more) {
    random_damage(31, 30);
}

int main(int argc, char **argv) {
    if (!ramdisk_have_e2fsck())
        die("e2fsck not found (e2fsprogs)");
    make();
    if (argc > 2 && !strcmp(argv[1], "--random")) {
        random_damage(argc > 3 ? (unsigned)atoi(argv[3]) : 1, (unsigned)atoi(argv[2]));
        return test_failures != 0;
    }
    int bad = test_args(argc, argv);
    if (bad)
        return bad;
    RUN(sound);
    RUN(a_file_of_the_largest_size);
    RUN(damaged);
    RUN(damaged_across);
    RUN(refused);
    RUN(counts_and_reads);
    RUN(stale_totals);
    RUN(error_flag);
    RUN(unreadable);
    RUN(room_and_doubt);
    RUN(many_problems);
    RUN(from_a_computer);
    RUN(names_beyond_ascii);
    RUN(random_places);
    RUN(random_places_more);
    bad = test_unknown_names();
    ramdisk_close(&rd);
    printf("%d checks, %d failures\n", test_checks, test_failures);
    return test_failures != 0 || bad;
}
