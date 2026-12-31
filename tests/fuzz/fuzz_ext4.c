// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// H2 (docs/design/ext4.md §9): a card's ext4 volume, damaged, through the shape check and,
// when that lets it through, lwext4: mount, recovery, a walk of the tree, reads, writes, a
// rename and removals, under a memory budget so that allocations fail too.
//
// The input changes one of four valid images, made once with lwext4 itself: 1 KB or 4 KB
// blocks, unmounted cleanly or cut in the middle of a workload (the journal holds transactions
// to replay). Input:
//   [image: u8]       bit 0: 4 KB blocks; bit 1: the cut image; bits 2-4: how many more names
//                     one file gets in the big directory, bits 5-7: how long they are (crowd())
//   then patches, each [offset: u32 LE, modulo the image's size][length: u8][length bytes],
//   XORed into the image (a short last patch takes what there is)
// The seeds in tests/fuzz/corpus/ext4/ point patches of zeros at the structures (superblock,
// group descriptors, inode table, directory blocks, the journal) for mutations to start from.
// The ones named "many" have the bits for more names set, "dir-node" has an index of its own shape.
// "holes", "unwritten" and "plain" are what debugfs makes of the images: a file with holes, with
// blocks not written yet (also past its end), and a directory without an index.
// "extent-on", "tree-on", "write-on" and "attributes-on" have a pointer of a file that is removed, or
// written into, on the block bitmap, the inode table or the journal; "group-elsewhere" has the group's
// bitmap in its inode table; "dir-size-short" and "size-near-end" have a size that can't be right.
// The result of each call is ignored: what counts is that nothing reads or writes out of
// bounds, no assert fires, nothing leaks and every call returns.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext4_bases.h"
#include "fs/ext4_shape.h"
#include "fuzz.h"

// Every name in the tree, files read, to a bounded depth and count.
static unsigned walked;

static void walk(const char *dir, int depth)
{
    ext4_dir d;
    if (depth > 6 || walked > 400 || ext4_dir_open(&d, dir) != EOK)
        return;
    const ext4_direntry *e;
    while ((e = ext4_dir_entry_next(&d)) && walked++ < 400) {
        if (e->name_length == 0 || (e->name[0] == '.' &&
            (e->name_length == 1 || (e->name_length == 2 && e->name[1] == '.'))))
            continue;
        char path[256];
        int n = snprintf(path, sizeof path, "%s%.*s", dir, (int)e->name_length,
                         (const char *)e->name);
        if (n < 0 || (size_t)n + 2 >= sizeof path)
            continue;
        if (e->inode_type == EXT4_DE_DIR) {
            path[n] = '/';
            path[n + 1] = '\0';
            walk(path, depth + 1);
        } else if (e->inode_type == EXT4_DE_REG_FILE) {
            ext4_file f;
            if (ext4_fopen(&f, path, "rb") == EOK) {
                uint8_t buf[2048];
                size_t got;
                for (int i = 0; i < 32 && ext4_fread(&f, buf, sizeof buf, &got) == EOK && got; i++)
                    ;
                ext4_fseek(&f, 100000, SEEK_SET);
                ext4_fread(&f, buf, 100, &got);
                ext4_fclose(&f);
            }
        }
    }
    ext4_dir_close(&d);
}

// A directory in hash order, as the file layer lists it.
static void list(const char *dir)
{
    uint32_t dir_ino = 0;
    struct ext4_inode inode;
    if (ext4_raw_inode_fill(dir, &dir_ino, &inode) != EOK)
        return;
    uint32_t major = 0, minor = 0, ino = 0;
    uint8_t type;
    char name[256];
    for (int i = 0; i < 400; i++) {
        int r = ext4_dir_entry_after(MP, dir_ino, i == 0, &major, &minor, &ino, &type, name);
        if (r == EAGAIN)                        // past many empty leaves: on from there
            continue;
        if (r != EOK)
            break;
    }
}

// One file gets many names in directory `dir` (the images have few inodes), so that blocks of its
// index are divided; then every second one is removed, some are made again, longer, and all are
// removed. `how`: the input's first byte.
static void crowd(const char *dir, uint8_t how)
{
    static const uint8_t counts[8] = {0, 4, 8, 16, 24, 32, 48, 64};
    static const uint8_t lengths[9] = {4, 8, 12, 19, 40, 100, 200, 250, 255};
    const unsigned n = counts[how >> 2 & 7], kind = how >> 5;
    char path[sizeof MP + 6 + 255];
    const size_t at = strlen(dir);

    if (n)
        put(MP "etc/crowd", 0, 0);
    for (unsigned step = 0; n && step < 4; step++) {
        for (unsigned i = 0; i < n; i++) {
            // 0: all made; 1: every second one removed; 2: a quarter made, longer; 3: all removed
            if ((step == 1 && !(i & 1)) || (step == 2 && (i & 3) != 1))
                continue;
            const bool longer = step == 2 || (step == 3 && (i & 3) == 1);
            const unsigned len = lengths[kind + longer];
            memcpy(path, dir, at);
            path[at] = '/';
            char *name = path + at + 1;
            memset(name, 'c', len);
            snprintf(name, 4, "%03u", i);
            name[3] = 'c';
            name[len] = '\0';
            if (step == 1 || step == 3)
                ext4_fremove(path);
            else
                ext4_flink(MP "etc/crowd", path);
        }
        if (step == 0 || step == 2)
            list(dir);
    }
}

// Writes into a file that is there: where the seeds "holes" and "unwritten" have holes and blocks
// not written yet, at both sides of them, and past its end.
static void fill(const char *path, uint32_t bs)
{
    static const uint32_t at[] = {7, 4, 10, 21, 19, 60, 41};
    uint8_t buf[4096];
    memset(buf, 0xa5, sizeof buf);
    ext4_file f;
    if (ext4_fopen(&f, path, "r+b") != EOK)
        return;
    for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
        size_t done;
        ext4_fseek(&f, (int64_t)at[i] * bs + (i & 1 ? 100 : 0), SEEK_SET);
        ext4_fwrite(&f, buf, i & 1 ? 200 : bs, &done);
    }
    ext4_ftruncate(&f, 8 * bs + 1);
    ext4_fclose(&f);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    setup();
    uint8_t which = fuzz_byte(&data, &size);
    base_t *b = &bases[which & 1];
    patch(b, (which & 2) != 0, data, size);

    ramdisk_t rd;
    ramdisk_wrap(&rd, work, b->bytes);
    ext4_shape_want_t want = ext4_format_want(b->p, b->bytes);
    char why[128];
    if (ext4_shape_check(&want, ramdisk_shape_read, &rd, why, sizeof why) != EXT4_SHAPE_OK)
        return 0;

    ext4_mem_set_budget(256 * 1024);
    ext4_mem_reset_peak();
    if (ext4_device_register(&rd.bd, "sd") != EOK)
        abort();
    if (ext4_mount("sd", MP, false) == EOK) {
        bool started = ext4_recover(MP) == EOK && ext4_journal_start(MP) == EOK;
        if (started) {
            walked = 0;
            walk(MP, 0);
            list(MP);
            list(MP "many");
            put(MP "many/new", 3000, 3);
            ext4_frename(MP "etc/deep/er/leaf", MP "many/moved");
            ext4_fremove(MP "frag-a");
            ext4_fremove(MP "many/a-rather-long-name-to-fill-blocks-001");
            ext4_dir_mk(MP "etc/made");
            ext4_dir_rm(MP "etc/deep");             // refused: not empty
            ext4_dir_rm(MP "etc/deep/er");          // empty once its leaf has moved
            ext4_dir_rm(MP "etc/deep");
            fill(MP "frag-b", b->p->block_size);
            crowd(MP "many", which);
            uint32_t ino;
            struct ext4_inode inode;
            if (ext4_raw_inode_fill(MP "plain", &ino, &inode) == EOK)
                crowd(MP "plain", which);          // the seeds "plain": a directory without an index
            if (which >> 2)
                ext4_dir_rm(MP "etc/made");
        }
        // As the backend does (lib/lwext4/SOS-CHANGES.md): after a failed recovery or journal
        // start, once the device refuses writes, or when the stop fails, the mount is let go
        // without writing.
        if (!started || rd.bd.write_error || ext4_journal_stop(MP) != EOK)
            ext4_umount_drop(MP);
        else
            ext4_umount(MP);
    }
    ext4_device_unregister("sd");
    ext4_mem_set_budget(0);

    // lwext4 gives back everything it took by the unmount, whatever the volume held.
    ext4_mem_stats_t st;
    ext4_mem_stats(&st);
    if (st.now != 0) {
        fprintf(stderr, "fuzz_ext4: %zu bytes in %u blocks still held after the unmount\n",
                st.now, (unsigned)st.blocks);
        abort();
    }
    return 0;
}
