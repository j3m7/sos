// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The valid ext4 images the ext4 fuzzers damage (fuzz_ext4.c, fuzz_fscheck.c), made once with
// lwext4 itself, and the patches of an input laid over one. The same seeds serve both.

#ifndef SOS_FUZZ_EXT4_BASES_H
#define SOS_FUZZ_EXT4_BASES_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"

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
            fprintf(stderr, "ext4_bases: the base images failed\n");
            abort();
        }
    }
    // The cut images must need recovery (the needs-recovery flag, superblock offset 0x60), and
    // the clean ones mustn't: else half the fuzzing would miss the journal's replay.
    for (int i = 0; i < 2; i++) {
        if (!(bases[i].cut[1024 + 0x60] & 0x04) || (bases[i].clean[1024 + 0x60] & 0x04)) {
            fprintf(stderr, "ext4_bases: the %s base images aren't as meant\n", i ? "4 KB" : "1 KB");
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

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// The base into `work`, with the input's patches over it: each [offset: u32 LE, modulo the
// image's size][length: u8][length bytes], XORed (a short last patch takes what there is).
static void patch(const base_t *b, bool cut, const uint8_t *data, size_t size)
{
    memcpy(work, cut ? b->cut : b->clean, (size_t)b->bytes);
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
}

#endif
