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
//   [image: u8]       bit 0: 4 KB blocks; bit 1: the cut image
//   then patches, each [offset: u32 LE, modulo the image's size][length: u8][length bytes],
//   XORed into the image (a short last patch takes what there is)
// The seeds in tests/fuzz/corpus/ext4/ point patches of zeros at the structures (superblock,
// group descriptors, inode table, directory blocks, the journal) for mutations to start from.
// The result of each call is ignored: what counts is that nothing reads or writes out of
// bounds, no assert fires, nothing leaks and every call returns.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/ext4_shape.h"
#include "fuzz.h"

#define MP "/mp/"

// Small volumes, so that each run copies little: few inodes, the least journal lwext4 makes.
static const ext4_format_params_t fuzz_1k = {
    .block_size = 1024, .journal_blocks = 1024, .bytes_per_inode = 16384, .min_inodes = 128,
};
static const ext4_format_params_t fuzz_4k = {
    .block_size = 4096, .journal_blocks = 1024, .bytes_per_inode = 16384, .min_inodes = 128,
};

typedef struct {
    const ext4_format_params_t *p;
    uint64_t bytes;
    uint8_t *clean, *cut;
} base_t;

static base_t bases[2] = {
    {&fuzz_1k, 4u << 20, NULL, NULL},
    {&fuzz_4k, 8u << 20, NULL, NULL},
};
static uint8_t *work;

static void put(const char *path, size_t len, unsigned seed)
{
    ext4_file f;
    if (ext4_fopen(&f, path, "wb") != EOK)
        return;
    uint8_t buf[1024];
    for (size_t at = 0; at < len;) {
        size_t n = len - at < sizeof buf ? len - at : sizeof buf;
        for (size_t i = 0; i < n; i++)
            buf[i] = (uint8_t)(seed * 31 + at + i);
        size_t done;
        ext4_fwrite(&f, buf, n, &done);
        at += n;
    }
    ext4_fclose(&f);
}

// What the images hold: a directory big enough for an index, files of one block and of many,
// two files written in turns so that their extents interleave (an extent tree with an index),
// a symlink-free tree three deep.
static void populate(bool cut_midway, uint8_t *snapshot, const ramdisk_t *rd)
{
    char path[96];
    ext4_dir_mk(MP "etc");
    ext4_dir_mk(MP "etc/deep");
    ext4_dir_mk(MP "etc/deep/er");
    put(MP "etc/deep/er/leaf", 3000, 1);
    put(MP "etc/small", 10, 2);
    ext4_dir_mk(MP "many");
    for (unsigned i = 0; i < 120; i++) {
        snprintf(path, sizeof path, MP "many/a-rather-long-name-to-fill-blocks-%03u", i);
        put(path, i % 7, i);
    }
    ext4_file a, b;
    if (ext4_fopen(&a, MP "frag-a", "wb") == EOK) {
        if (ext4_fopen(&b, MP "frag-b", "wb") == EOK) {
            uint8_t buf[1024];
            memset(buf, 0x5a, sizeof buf);
            for (unsigned i = 0; i < 40; i++) {
                size_t done;
                ext4_fwrite(&a, buf, sizeof buf, &done);
                ext4_fwrite(&b, buf, sizeof buf, &done);
                ext4_cache_flush(MP);
            }
            ext4_fclose(&b);
        }
        ext4_fclose(&a);
    }
    for (unsigned i = 0; i < 120; i += 3) {
        snprintf(path, sizeof path, MP "many/a-rather-long-name-to-fill-blocks-%03u", i);
        ext4_fremove(path);
    }
    if (cut_midway) {
        // The card as a power cut leaves it here: committed transactions in the journal, not
        // yet written to their places.
        put(MP "etc/last", 5000, 9);
        ext4_frename(MP "etc/small", MP "etc/renamed");
        memcpy(snapshot, rd->image, (size_t)rd->bytes);
    }
}

static bool make(base_t *b, bool cut_midway, uint8_t **out)
{
    static const uint8_t uuid[16] = {0x53, 0x4f, 0x53, 0xf0};
    ramdisk_t rd;
    if (!ramdisk_open(&rd, b->bytes) || ext4_format(&rd.bd, b->p, uuid, NULL) != EOK)
        return false;
    *out = malloc((size_t)b->bytes);
    if (!*out)
        return false;
    bool ok = ext4_device_register(&rd.bd, "sd") == EOK && ext4_mount("sd", MP, false) == EOK &&
        ext4_recover(MP) == EOK && ext4_journal_start(MP) == EOK;
    if (ok) {
        populate(cut_midway, *out, &rd);
        ext4_journal_stop(MP);
        ext4_umount(MP);
    }
    ext4_device_unregister("sd");
    if (ok && !cut_midway)
        memcpy(*out, rd.image, (size_t)b->bytes);
    ramdisk_close(&rd);
    return ok;
}

static void setup(void)
{
    if (work)
        return;
    for (int i = 0; i < 2; i++) {
        if (!make(&bases[i], false, &bases[i].clean) || !make(&bases[i], true, &bases[i].cut)) {
            fprintf(stderr, "fuzz_ext4: the base images failed\n");
            abort();
        }
    }
    // The cut images must need recovery (the needs-recovery flag, superblock offset 0x60), and
    // the clean ones mustn't: else half the fuzzing would miss the journal's replay.
    for (int i = 0; i < 2; i++) {
        if (!(bases[i].cut[1024 + 0x60] & 0x04) || (bases[i].clean[1024 + 0x60] & 0x04)) {
            fprintf(stderr, "fuzz_ext4: the %s base images aren't as meant\n", i ? "4 KB" : "1 KB");
            abort();
        }
    }
    work = malloc((size_t)bases[1].bytes);
    if (!work)
        abort();
    // FUZZ_EXT4_DUMP=<dir>: the base images to files there, for finding offsets for seeds
    // (debugfs reads them).
    const char *dump = getenv("FUZZ_EXT4_DUMP");
    for (int i = 0; dump && i < 4; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/base-%s-%s.img", dump, i & 1 ? "4k" : "1k",
                 i & 2 ? "cut" : "clean");
        FILE *f = fopen(path, "wb");
        const base_t *b = &bases[i & 1];
        if (!f || fwrite(i & 2 ? b->cut : b->clean, 1, (size_t)b->bytes, f) != b->bytes)
            abort();
        fclose(f);
    }
}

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

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    setup();
    uint8_t which = fuzz_byte(&data, &size);
    base_t *b = &bases[which & 1];
    memcpy(work, which & 2 ? b->cut : b->clean, (size_t)b->bytes);
    while (size >= 5) {
        uint64_t off = le32(data) % b->bytes;
        size_t len = data[4];
        data += 5;
        size -= 5;
        if (len > size)
            len = size;
        if (len > b->bytes - off)
            len = (size_t)(b->bytes - off);
        for (size_t i = 0; i < len; i++)
            work[off + i] ^= data[i];
        data += len;
        size -= len;
    }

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
            put(MP "many/new", 3000, 3);
            ext4_frename(MP "etc/deep/er/leaf", MP "many/moved");
            ext4_fremove(MP "frag-a");
            ext4_fremove(MP "many/a-rather-long-name-to-fill-blocks-001");
            ext4_dir_mk(MP "etc/made");
            ext4_dir_rm(MP "etc/deep");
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
