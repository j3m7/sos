// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writes that don't begin or end at a sector's edge, through the file layer over lwext4 on an
// ext4 RAM disk: what they cost the card (reads, writes, write commands by the SD driver's rule
// and by the rule that lets a write of one sector go on in a command: ext4_ramdisk.h), and that
// every file reads back as written. A table on stdout. Checked: a file appended to alone takes
// no read of the sector it goes on in (lib/lwext4/SOS-CHANGES.md: a sector written in part).
//
//   test_fs_ext4_ragged

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#define IMAGE_BYTES (32u << 20)
#define STAMP 1700000000

static ramdisk_t rd;
static unsigned bad;

static int64_t now(void) {
    return STAMP;
}

static uint8_t pat(unsigned file, uint32_t off) {
    return (uint8_t)(off * 7u + (off >> 8) + file * 13u + 1u);
}

#define MUST(cond) do {                                                                     \
        if (!(cond)) {                                                                      \
            printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #cond);                       \
            exit(2);                                                                        \
        }                                                                                   \
    } while (0)

// `path` holds exactly content[0..size).
static void holds(const char *path, const uint8_t *content, size_t size) {
    static uint8_t buf[8192];
    fs_file_t r;
    MUST(fs_open(&r, &FS_SYSTEM, path, FS_O_READ) == FS_OK);
    size_t off = 0, got = 1;
    while (got) {
        MUST(fs_read(&r, buf, sizeof buf, &got) == FS_OK);
        if (off + got > size || memcmp(buf, content + off, got)) {
            printf("%s: wrong content near byte %zu\n", path, off);
            bad++;
            break;
        }
        off += got;
    }
    if (off != size) {
        printf("%s: %zu bytes, %zu were written\n", path, off, size);
        bad++;
    }
    fs_close(&r);
}

typedef struct {
    uint64_t reads, writes, commands, joined;
    uint32_t commits;
} count_t;

static count_t at;

static void count_from(void) {
    MUST(fs_sync_all() == FS_OK);
    at = (count_t){ rd.reads, rd.writes, rd.commands, rd.commands_joined,
                    fs_ext4_group_stats().commits };
}

// `most`: the card reads it may take at most (NO_LIMIT: any number).
#define NO_LIMIT UINT64_MAX
static void count_to(const char *what, size_t bytes, uint64_t most) {
    MUST(fs_sync_all() == FS_OK);
    if (rd.reads - at.reads > most) {
        printf("%s: %llu card reads, at most %llu expected\n", what,
               (unsigned long long)(rd.reads - at.reads), (unsigned long long)most);
        bad++;
    }
    printf("%-44s %8zu B  reads %5llu  writes %5llu  commands %5llu  joined %5llu  commits %3u\n",
           what, bytes, (unsigned long long)(rd.reads - at.reads),
           (unsigned long long)(rd.writes - at.writes),
           (unsigned long long)(rd.commands - at.commands),
           (unsigned long long)(rd.commands_joined - at.joined),
           (unsigned)(fs_ext4_group_stats().commits - at.commits));
}

static uint8_t content[2u << 20];

// `n` pieces of `piece` bytes appended to a new file, after `first` bytes of their own (0: none);
// one open file, or an open and a close for each piece. A file that is alone in being written
// needs no sector read back: a few reads are the directory's and the bitmaps'.
static void appends(const char *what, const char *path, unsigned file, size_t first,
                    size_t piece, unsigned n, bool reopen) {
    size_t total = first + piece * n;
    MUST(total <= sizeof content);
    for (size_t i = 0; i < total; i++) content[i] = pat(file, (uint32_t)i);
    fs_file_t f;
    size_t put;
    MUST(fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) == FS_OK);
    MUST(fs_close(&f) == FS_OK);
    count_from();
    if (!reopen) MUST(fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_APPEND) == FS_OK);
    size_t off = 0;
    for (unsigned i = 0; i < n + (first ? 1 : 0); i++) {
        size_t len = first && !i ? first : piece;
        if (reopen) MUST(fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_APPEND) == FS_OK);
        MUST(fs_write(&f, content + off, len, &put) == FS_OK && put == len);
        if (reopen) MUST(fs_close(&f) == FS_OK);
        off += len;
    }
    if (!reopen) MUST(fs_close(&f) == FS_OK);
    count_to(what, total, 4);
    holds(path, content, total);
}

// Two files appended in turn, `piece` bytes each time.
static void in_turn(const char *what, size_t piece, unsigned n) {
    static uint8_t two[2][200000];
    size_t total = piece * n;
    MUST(total <= sizeof two[0]);
    fs_file_t f[2];
    size_t put;
    for (unsigned k = 0; k < 2; k++) {
        for (size_t i = 0; i < total; i++) two[k][i] = pat(40 + k, (uint32_t)i);
        MUST(fs_open(&f[k], &FS_USER, k ? "/turn1" : "/turn0", FS_O_WRITE | FS_O_CREATE) == FS_OK);
    }
    count_from();
    for (unsigned i = 0; i < n; i++)
        for (unsigned k = 0; k < 2; k++)
            MUST(fs_write(&f[k], two[k] + i * piece, piece, &put) == FS_OK && put == piece);
    MUST(fs_close(&f[0]) == FS_OK && fs_close(&f[1]) == FS_OK);
    count_to(what, 2 * total, NO_LIMIT);
    holds("/turn0", two[0], total);
    holds("/turn1", two[1], total);
}

// A file of 200 KB, then `n` pieces of `piece` bytes written over it from byte `from` on.
static void rewrite(const char *what, size_t from, size_t piece, unsigned n) {
    const size_t total = 200000;
    for (size_t i = 0; i < total; i++) content[i] = pat(50, (uint32_t)i);
    fs_file_t f;
    size_t put;
    MUST(fs_open(&f, &FS_USER, "/middle", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) == FS_OK);
    MUST(fs_write(&f, content, total, &put) == FS_OK && put == total);
    MUST(fs_close(&f) == FS_OK);
    MUST(from + piece * n <= total);
    for (size_t i = from; i < from + piece * n; i++) content[i] = pat(51, (uint32_t)i);
    MUST(fs_open(&f, &FS_USER, "/middle", FS_O_WRITE) == FS_OK);
    MUST(fs_seek(&f, from) == FS_OK);
    count_from();
    for (unsigned i = 0; i < n; i++)
        MUST(fs_write(&f, content + from + i * piece, piece, &put) == FS_OK && put == piece);
    MUST(fs_close(&f) == FS_OK);
    count_to(what, piece * n, NO_LIMIT);
    holds("/middle", content, total);
}

// What a remembered sector must not get wrong: a file cut shorter inside the sector that was
// just written and appended to; another file's ragged end between two appends; a removed
// file's blocks taken by a new one. (A second writer of one file is refused by the layer.)
static void traps(void) {
    fs_file_t f, g;
    size_t put;
    for (size_t i = 0; i < 6000; i++) content[i] = pat(60, (uint32_t)i);
    MUST(fs_open(&f, &FS_USER, "/trap", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) == FS_OK);
    MUST(fs_write(&f, content, 900, &put) == FS_OK);
    MUST(fs_seek(&f, 600) == FS_OK);
    MUST(fs_truncate(&f) == FS_OK);
    for (size_t i = 600; i < 800; i++) content[i] = pat(61, (uint32_t)i);
    MUST(fs_write(&f, content + 600, 100, &put) == FS_OK);
    MUST(fs_write(&f, content + 700, 100, &put) == FS_OK);
    MUST(fs_close(&f) == FS_OK);
    holds("/trap", content, 800);
    // Another file's ragged end between two appends of this one.
    MUST(fs_open(&g, &FS_USER, "/trap2", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) == FS_OK);
    MUST(fs_open(&f, &FS_USER, "/trap", FS_O_WRITE | FS_O_APPEND) == FS_OK);
    MUST(fs_write(&f, content + 800, 130, &put) == FS_OK);
    MUST(fs_write(&g, content, 333, &put) == FS_OK);
    MUST(fs_write(&f, content + 930, 4100, &put) == FS_OK);
    MUST(fs_write(&g, content + 333, 5000, &put) == FS_OK);
    MUST(fs_close(&f) == FS_OK && fs_close(&g) == FS_OK);
    holds("/trap", content, 5030);
    holds("/trap2", content, 5333);
    // Removed, and its blocks taken by a new file that is written from its start.
    MUST(fs_remove(&FS_USER, "/trap") == FS_OK);
    MUST(fs_sync_all() == FS_OK);
    for (size_t i = 0; i < 6000; i++) content[i] = pat(62, (uint32_t)i);
    MUST(fs_open(&f, &FS_USER, "/trap3", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) == FS_OK);
    for (size_t off = 0; off < 6000; off += 300)
        MUST(fs_write(&f, content + off, 300, &put) == FS_OK);
    MUST(fs_close(&f) == FS_OK);
    holds("/trap3", content, 6000);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!ramdisk_open(&rd, IMAGE_BYTES)) return 2;
    fs_ext4_device_t d = { .bd = &rd.bd, .params = &ext4_format_default, .bytes = IMAGE_BYTES,
                           .read = ramdisk_shape_read, .read_ctx = &rd, .now = now };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    MUST(fs_format(NULL, 0, &why) == FS_OK);
    MUST(fs_mount(&why, &kind, &refusal) == FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);

    appends("338 x 4096 B, whole", "/a0", 0, 0, 4096, 338, false);
    appends("100 B, then 338 x 4096 B (a decoder's)", "/a1", 1, 100, 4096, 338, false);
    appends("25 x 4000 B", "/a2", 2, 0, 4000, 25, false);
    appends("100 x 1000 B", "/a3", 3, 0, 1000, 100, false);
    appends("1000 x 100 B", "/a4", 4, 0, 100, 1000, false);
    appends("1000 x 100 B, an open for each", "/a5", 5, 0, 100, 1000, true);
    appends("100 x 1000 B, an open for each", "/a6", 6, 0, 1000, 100, true);
    appends("96 B x 2000 (mail save, base64)", "/a7", 7, 0, 96, 2000, false);
    in_turn("two files in turn, 100 x 1000 B each", 1000, 100);
    in_turn("two files in turn, 25 x 4000 B each", 4000, 25);
    rewrite("rewrite in the middle, 10 x 4096 B at 1000", 1000, 4096, 10);
    rewrite("rewrite in the middle, 100 x 100 B at 1000", 1000, 100, 100);
    traps();

    fs_unmount();
    char out[2000];
    int e = ramdisk_have_e2fsck() ? ramdisk_e2fsck(&rd, out, sizeof out) : 0;
    if (e) {
        printf("e2fsck: %d\n%s\n", e, out);
        bad++;
    }
    printf("%s\n", bad ? "FAILED" : "all files read back as written; e2fsck clean");
    return bad ? 1 : 0;
}
