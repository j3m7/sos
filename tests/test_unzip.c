// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/unzip.c and zip_parse.c: unzip -l and unzip as the shell runs them,
// over the file layer's backend in memory and again over ext4, with the real extract.c, gz.c and
// zlib. The archives: Python's and bsdtar's (tests/data/archives/zip/), and ones made here, whole
// or damaged in one field. The decisions of #1505 each have a test.

#include <zlib.h>

#include "files/gz.h"
#include "test.h"
#include "time/tzshow.h"
#include "unz_late.h"
#include "unzip_host.h"

#define T_FIXTURES 1772600767       // 2026-03-04 05:06:07 UTC (make-archive-fixtures.sh)
#define DOS_DATE   ((2026 - 1980) << 9 | 3 << 5 | 4)    // 2026-03-04
#define DOS_TIME   (5 << 11 | 6 << 5 | 8 / 2)           // 05:06:08
#define T_DOS      1772600768

// --- making archives ----------------------------------------------------------------------------

typedef struct {
    const char *name;
    size_t name_len;                // 0: strlen(name)
    const char *data;               // NULL: ""
    size_t len;                     // 0: strlen(data)
    int method;
    uint16_t flags;
    uint8_t host;                   // 0 DOS, 3 Unix
    uint16_t mode;                  // the Unix mode
    bool no_date;                   // DOS date 0
    const void *extra;
    size_t extra_len;
    // Damage: added to what the directory would say.
    uint32_t crc_add, size_add, packed_add, offset_add;
    int cut;                        // bytes the deflate stream loses
    size_t junk;                    // or has behind its end, counted as its own
} zspec_t;

static uint8_t zip[1 << 20];
static size_t zip_len;
static size_t zip_dir;              // where the directory starts
static size_t zip_end;              // and the end record

static void put(const void *p, size_t n) {
    if (n)
        memcpy(zip + zip_len, p, n);
    zip_len += n;
}

static void put16(uint32_t v) {
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    put(b, 2);
}

static void put32(uint32_t v) {
    put16(v & 0xffff);
    put16(v >> 16);
}

static void set16(size_t at, uint32_t v) {
    zip[at] = (uint8_t)v;
    zip[at + 1] = (uint8_t)(v >> 8);
}

static void set32(size_t at, uint32_t v) {
    set16(at, v & 0xffff);
    set16(at + 2, v >> 16);
}

static size_t deflated(const void *data, size_t len, uint8_t *to, size_t cap) {
    z_stream z = {.zalloc = gz_zalloc, .zfree = gz_zfree};     // zlib has none here (Z_SOLO)
    CHECK_EQ(deflateInit2(&z, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
    z.next_in = (Bytef *)(uintptr_t)data;
    z.avail_in = (uInt)len;
    z.next_out = to;
    z.avail_out = (uInt)cap;
    CHECK_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
    size_t n = cap - z.avail_out;
    deflateEnd(&z);
    return n;
}

static void put_end(size_t entries, const char *comment) {
    zip_end = zip_len;
    put32(0x06054b50);
    put16(0);
    put16(0);
    put16((uint32_t)entries);
    put16((uint32_t)entries);
    put32((uint32_t)(zip_end - zip_dir));
    put32((uint32_t)zip_dir);
    put16((uint32_t)strlen(comment));
    put(comment, strlen(comment));
}

static void make(const zspec_t *s, size_t n) {
    static uint32_t offset[70000];
    static uint8_t packed[1 << 19];
    zip_len = 0;
    for (size_t pass = 0; pass < 2; pass++) {
        if (pass)
            zip_dir = zip_len;
        for (size_t i = 0; i < n; i++) {
            const zspec_t *e = &s[i];
            const char *data = e->data ? e->data : "";
            size_t len = e->len ? e->len : strlen(data);
            size_t name_len = e->name_len ? e->name_len : strlen(e->name);
            size_t plen = len;
            const void *p = data;
            if (e->method == 8) {
                plen = deflated(data, len, packed, sizeof(packed)) - (size_t)e->cut;
                memset(packed + plen, 'J', e->junk);
                plen += e->junk;
                p = packed;
            }
            uint32_t crc = (uint32_t)crc32(0, (const Bytef *)data, (uInt)len);
            if (!pass)
                offset[i] = (uint32_t)zip_len;
            put32(pass ? 0x02014b50 : 0x04034b50);
            if (pass)
                put16(20u | (uint32_t)e->host << 8);
            put16(20);
            put16(e->flags);
            put16((uint32_t)e->method);
            put16(e->no_date ? 0 : DOS_TIME);
            put16(e->no_date ? 0 : DOS_DATE);
            put32(crc + e->crc_add);
            put32((uint32_t)plen + e->packed_add);
            put32((uint32_t)len + e->size_add);
            put16((uint32_t)name_len);
            put16(pass ? (uint32_t)e->extra_len : 0);
            if (pass) {
                put16(0);
                put16(0);
                put16(0);
                put32((uint32_t)e->mode << 16);
                put32(offset[i] + e->offset_add);
            }
            put(e->name, name_len);
            if (pass)
                put(e->extra, e->extra_len);
            else
                put(p, plen);
        }
    }
    put_end(n, "");
}

static void store(void) {
    CHECK_EQ(fs_mem_put("/a.zip", zip, zip_len), FS_OK);
}

// --- the card -----------------------------------------------------------------------------------

static void setup(void) {
    host_setup();
    tzshow_source(NULL);
    unsetenv("TZ");
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/out"), FS_OK);
}

static bool stat_of(const char *path, fs_stat_t *st) {
    return fs_stat(&FS_SYSTEM, path, st) == FS_OK;
}

static bool has(const char *path) {
    fs_stat_t st;
    return stat_of(path, &st);
}

static bool holds(const char *path, const void *data, size_t len) {
    static uint8_t buf[1 << 20];
    size_t n = 0;
    return has(path) && fs_mem_get(path, buf, sizeof(buf), &n) == FS_OK && n == len &&
           !memcmp(buf, data, len);
}

static bool text(const char *path, const char *want) {
    return holds(path, want, strlen(want));
}

static unsigned entries_in(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

static uint8_t *fixture(const char *name, size_t *len) {
    static uint8_t buf[1 << 20];
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: can't open\n", path);
        exit(1);
    }
    *len = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    return buf;
}

#define CHECK_HAS(want) do {                                                                \
        CHECK(strstr(out, (want)));                                                         \
        if (!strstr(out, (want)))                                                           \
            fprintf(stderr, "  output: \"%s\"\n  wanted in it: \"%s\"\n", out, (want));     \
    } while (0)
#define CHECK_NOT(text) CHECK(!strstr(out, (text)))

// The archive in `zip` is refused with `why`, by -l and by an extraction, with nothing made.
static void refused(const char *why) {
    char line[160];
    snprintf(line, sizeof(line), "unzip: %s\n", why);
    for (int k = 0; k < 2; k++) {
        setup();
        store();
        run(k ? "unzip /a.zip -d /out" : "unzip -l /a.zip");
        CHECK(!strcmp(out, line));
        if (strcmp(out, line))
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, line);
        CHECK_EQ(failed_calls, 1);
        CHECK_EQ(entries_in("/out"), 0);
        CHECK(released());
    }
}

static void extract(const zspec_t *s, size_t n) {
    setup();
    make(s, n);
    store();
    run("unzip /a.zip -d /out");
    CHECK(released());
}

// --- tests --------------------------------------------------------------------------------------

// A decoder that is gone ends the entry it had; the next gets a new one.
TEST(a_lost_decoder_ends_one_entry) {
    if (!unz_late_lose)
        return;                                 // only the stand-in can lose one
    static char data[20000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (char)(i * i >> 5);
    const zspec_t s[] = {{.name = "a", .data = data, .len = sizeof(data), .method = 8},
                         {.name = "b", .data = data, .len = sizeof(data), .method = 8},
                         {.name = "c", .data = "c"}};
    unz_late_lose(3);
    extract(s, 3);
    CHECK_HAS("unzip: a: the decoder was stopped\n");
    CHECK(!has("/out/a") && holds("/out/b", data, sizeof(data)) && text("/out/c", "c"));
    CHECK_EQ(entries_in("/out"), 2);
    CHECK_EQ(failed_calls, 1);
}

TEST(the_table_follows_the_rule) {
    const shell_cmd_t *const tables[] = {unzip_commands, NULL};
    CHECK(shell_tables_check(tables) == NULL);
}

TEST(archives_other_programs_made) {
    static const char *const files[] = {"zip/python.zip", "zip/bsdtar.zip", "zip/stream.zip"};
    for (size_t k = 0; k < sizeof(files) / sizeof(files[0]); k++) {
        size_t n;
        setup();
        uint8_t *d = fixture(files[k], &n);
        CHECK_EQ(fs_mem_put("/a.zip", d, n), FS_OK);
        run("unzip /a.zip -d /out");
        CHECK_HAS("3 files, ");
        CHECK_HAS(", 0 skipped: ");
        CHECK_NOT("stopped");
        CHECK_EQ(failed_calls, 0);
        d = fixture("text.txt", &n);
        CHECK(holds("/out/dir/lines.txt", d, 10000));
        d = fixture("random.bin", &n);
        CHECK(holds("/out/dir/random.bin", d, 3000));
        CHECK(holds("/out/dir/sub/empty", "", 0));
        fs_stat_t st;
        CHECK(stat_of("/out/dir/lines.txt", &st));
        CHECK(st.mtime.sec == T_FIXTURES || st.mtime.sec == T_FIXTURES + 1 || st.mtime.sec == T_FIXTURES - 1);
        CHECK(released());
        run("unzip -l /a.zip");
        CHECK_HAS("-        10000  2026-03-04 05:06");
        CHECK_HAS("  dir/lines.txt\n");
        CHECK_HAS("3 files, ");
        CHECK(released());
    }
}

TEST(stored_and_deflated_across_buffers) {
    static char big[300000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 7 + i / 251 + (i >> 11) * (i % 13));
    zspec_t s[] = {
        {.name = "s.bin", .data = big, .len = sizeof(big)},
        {.name = "d.bin", .data = big, .len = sizeof(big), .method = 8},
        {.name = "empty", .method = 8},
        {.name = "d4096", .data = big, .len = 4096, .method = 8},
        {.name = "s8192", .data = big, .len = 8192},
        {.name = "last", .data = "end\n", .method = 8},
    };
    extract(s, 6);
    CHECK(holds("/out/s.bin", big, sizeof(big)));
    CHECK(holds("/out/d.bin", big, sizeof(big)));
    CHECK(holds("/out/empty", "", 0));
    CHECK(holds("/out/d4096", big, 4096));
    CHECK(holds("/out/s8192", big, 8192));
    CHECK(text("/out/last", "end\n"));
    CHECK_HAS("6 files, 0 directories, 0 skipped: ");
    CHECK_HAS(" from ");
    CHECK_EQ(failed_calls, 0);
}

// Writes that begin where the file's size isn't whole 4 KB pieces: none, if every write but a
// file's last is a whole piece.
static unsigned ragged_writes;
static void whole_pieces(fs_mem_op_t op, fs_id_t id, uint64_t size) {
    (void)id;
    if (op == FS_MEM_WRITE && size % 4096)
        ragged_writes++;
}

// A deflated file's data goes to the card in whole 4 KB pieces and, at its end, what is left;
// what is left of a file whose CRC is wrong isn't written; and a failure of that last write
// stops the run as any other does.
TEST(deflated_data_is_written_in_whole_pieces) {
    static char big[300000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 7 + i / 251 + (i >> 11) * (i % 13));
    zspec_t s[] = {
        {.name = "d.bin", .data = big, .len = sizeof(big), .method = 8},
        {.name = "d4096", .data = big, .len = 4096, .method = 8},
        {.name = "d8192", .data = big, .len = 8192, .method = 8},
        {.name = "d5000", .data = big, .len = 5000, .method = 8},
        {.name = "small", .data = "end\n", .method = 8},
        {.name = "empty", .method = 8},
        {.name = "bad", .data = big, .len = 10000, .method = 8, .crc_add = 1},
    };
    setup();
    make(s, 7);
    store();
    ragged_writes = 0;
    fs_mem_watch(whole_pieces);
    unsigned before = fs_mem_calls(FS_MEM_WRITE);
    run("unzip /a.zip -d /out");
    fs_mem_watch(NULL);
    CHECK(released());
    CHECK_EQ(ragged_writes, 0);
    //                                           d.bin  d4096 d8192 d5000 small empty bad
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, 74u + 1 + 2 + 2 + 1 + 0 + 2);
    CHECK(holds("/out/d.bin", big, sizeof(big)));
    CHECK(holds("/out/d4096", big, 4096));
    CHECK(holds("/out/d8192", big, 8192));
    CHECK(holds("/out/d5000", big, 5000));
    CHECK(text("/out/small", "end\n"));
    CHECK(holds("/out/empty", "", 0));
    CHECK(!has("/out/bad"));
    CHECK_HAS("unzip: bad: CRC error: the data is corrupt");
    CHECK_HAS("6 files, 0 directories, 1 skipped");
    CHECK_EQ(entries_in("/out"), 6);

    // The last write of d5000, its 904 bytes, finds the card full.
    setup();
    make(s + 3, 1);
    store();
    fs_mem_fail(FS_MEM_WRITE, 2, FS_NOSPC);
    run("unzip /a.zip -d /out");
    fs_mem_fail(FS_MEM_WRITE, 0, FS_OK);
    CHECK(released());
    CHECK_HAS("card full");
    CHECK_EQ(entries_in("/out"), 0);
}

TEST(the_words) {
    zspec_t s = {.name = "f", .data = "new"};
    static const char *const bad[] = {
        "unzip", "unzip -l", "unzip -x /a.zip", "unzip /a.zip /b.zip", "unzip /a.zip -d",
        "unzip -l -o /a.zip", "unzip -l /a.zip -d /out"};
    for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        setup();
        make(&s, 1);
        store();
        run(bad[k]);
        CHECK_HAS("usage: unzip -l <archive>");
        CHECK_EQ(failed_calls, 1);
    }
    run("unzip -f /a.zip");
    CHECK(!strcmp(out, "unzip: use -o to overwrite\n"));
    run("unzip /none.zip");
    CHECK_HAS("unzip: /none.zip: ");
    CHECK_EQ(failed_calls, 1);
    CHECK(released());
    run("unzip /a.zip -d /none");
    CHECK(!strcmp(out, "unzip: /none: no such directory\n"));
    strcpy(sh.cwd, "/out");                 // without -d: the working directory
    run("unzip ../a.zip");
    CHECK(text("/out/f", "new"));
}

TEST(an_existing_file_needs_o) {
    zspec_t s = {.name = "f", .data = "new"};
    setup();
    make(&s, 1);
    store();
    CHECK_EQ(fs_mem_put("/out/f", "old", 3), FS_OK);
    run("unzip /a.zip -d /out");
    CHECK_HAS("unzip: f: exists (-o replaces it)\n");
    CHECK_HAS("0 files, 0 directories, 1 skipped");
    CHECK(text("/out/f", "old"));
    run("unzip -o /a.zip -d /out");
    CHECK_HAS("1 files, 0 directories, 0 skipped");
    CHECK(text("/out/f", "new"));
    CHECK_EQ(entries_in("/out"), 1);
}

TEST(unsafe_names) {
    zspec_t s[] = {
        {.name = "../up", .data = "x"},
        {.name = "/abs", .data = "abs"},
        {.name = "a\0b", .name_len = 3, .data = "x"},
        {.name = "win\\sub\\f", .data = "w"},
        {.name = "unix\\f", .data = "u", .host = 3, .mode = 0100644},
        {.name = "caf\xe9:?", .data = "latin"},
        {.name = "ok", .data = "ok"},
    };
    extract(s, 7);
    CHECK_HAS("unzip: ../up: unsafe path\n");
    CHECK_HAS("unzip: a: not a valid name\n");
    CHECK_HAS("unzip: removing leading / from names\n");
    CHECK_HAS("5 files, 2 directories, 2 skipped: ");
    CHECK(!has("/up") && !has("/abs"));
    CHECK(text("/out/abs", "abs"));
    CHECK(text("/out/win/sub/f", "w"));     // '\' from Windows is a '/'
    CHECK(text("/out/unix\\f", "u"));       // and from Unix, a character
    CHECK(text("/out/caf\xe9:?", "latin")); // not UTF-8: its bytes
    CHECK(text("/out/ok", "ok"));
    static char longest[70000];
    memset(longest, 'n', sizeof(longest));
    longest[60000] = '\0';
    zspec_t l[] = {{.name = longest, .data = "x"}, {.name = "after", .data = "y"}};
    extract(l, 2);
    CHECK_HAS("name too long");
    CHECK(text("/out/after", "y"));
}

TEST(what_is_skipped) {
    zspec_t s[] = {
        {.name = "link", .data = "/etc/passwd", .host = 3, .mode = 0120777},
        {.name = "secret", .data = "x", .flags = 1},
        {.name = "bz", .data = "x", .method = 12},
        {.name = "odd", .data = "x", .method = 77},
        {.name = "ok", .data = "ok"},
    };
    extract(s, 5);
    CHECK_EQ(failed_calls, 1);                  // encrypted and unknown methods aren't there
    CHECK_HAS("unzip: link: link skipped (SOS makes no links)\n");
    CHECK_HAS("unzip: secret: encrypted\n");
    CHECK_HAS("unzip: bz: bzip2 compression is not supported\n");
    CHECK_HAS("unzip: odd: its compression method is not supported\n");
    CHECK_EQ(entries_in("/out"), 1);
    run("unzip -l /a.zip");
    CHECK_HAS("  link  (link skipped (SOS makes no links))\n");
    CHECK_HAS("  secret  (encrypted)\n");
    CHECK_HAS("  ok\n");
}

// A link, and an existing file without -o: said, and the line succeeds.
TEST(a_skip_the_archive_or_the_user_chose_is_no_failure) {
    zspec_t s[] = {
        {.name = "link", .data = "/etc/passwd", .host = 3, .mode = 0120777},
        {.name = "ok", .data = "ok"},
    };
    extract(s, 2);
    CHECK_EQ(failed_calls, 0);
    run("unzip /a.zip -d /out");
    CHECK_HAS("exists (-o replaces it)");
    CHECK_EQ(failed_calls, 0);
}

TEST(modes) {
    zspec_t s[] = {
        {.name = "x", .data = "x", .host = 3, .mode = 0106755},     // set-uid and set-gid too
        {.name = "ro", .data = "x", .host = 3, .mode = 0100400},
        {.name = "plain", .data = "x"},
        {.name = "d/", .host = 3, .mode = 0040700},
        {.name = "e/"},
    };
    extract(s, 5);
    fs_stat_t st;
    CHECK(stat_of("/out/x", &st) && (st.mode & 07777) == 0755);
    CHECK(stat_of("/out/ro", &st) && (st.mode & 07777) == 0400);
    CHECK(stat_of("/out/plain", &st) && (st.mode & 07777) == 0644);
    CHECK(stat_of("/out/d", &st) && st.kind == FS_KIND_DIR && (st.mode & 07777) == 0700);
    CHECK(stat_of("/out/e", &st) && st.kind == FS_KIND_DIR && (st.mode & 07777) == 0755);
    CHECK_HAS("3 files, 2 directories, 0 skipped");
}

// A file has its mode from the close of its temporary on: no mode is set by a name, and the
// close reads the open file's owner, once for each file whose mode isn't the private one it was
// made with.
TEST(a_files_mode_comes_with_its_close) {
    zspec_t s[] = {
        {.name = "x", .data = "x", .host = 3, .mode = 0100755},
        {.name = "ro", .data = "x", .host = 3, .mode = 0100400},
        {.name = "own", .data = "x", .host = 3, .mode = 0100600},
        {.name = "plain", .data = "x"},
    };
    setup();
    make(s, 4);
    store();
    unsigned modes = fs_mem_calls(FS_MEM_SET_MODE), owners = fs_mem_calls(FS_MEM_FSTAT);
    run("unzip /a.zip -d /out");
    CHECK(released());
    CHECK_HAS("4 files, 0 directories, 0 skipped");
    CHECK_EQ(fs_mem_calls(FS_MEM_SET_MODE) - modes, 0);
    CHECK_EQ(fs_mem_calls(FS_MEM_FSTAT) - owners, 3);
    fs_stat_t st;
    CHECK(stat_of("/out/x", &st) && (st.mode & 07777) == 0755);
    CHECK(stat_of("/out/ro", &st) && (st.mode & 07777) == 0400);
    CHECK(stat_of("/out/own", &st) && (st.mode & 07777) == 0600);
    CHECK(stat_of("/out/plain", &st) && (st.mode & 07777) == 0644);
}

static const char *zone(void) {
    return "PST8PDT,M3.2.0,M11.1.0";
}

TEST(dates) {
    static const uint8_t ut[] = {'U', 'T', 5, 0, 1, 0xbf, 0xbd, 0xa7, 0x69};    // T_FIXTURES
    // 2026-03-04 05:06:07 UTC in 100 ns since 1601.
    uint64_t ft = (uint64_t)(T_FIXTURES + 11644473600ll) * 10000000u;
    uint8_t ntfs[36] = {0x0a, 0, 32, 0, 0, 0, 0, 0, 1, 0, 24, 0};
    memcpy(ntfs + 12, &ft, 8);
    zspec_t s[] = {
        {.name = "dos", .data = "x"},
        {.name = "ut", .data = "x", .extra = ut, .extra_len = sizeof(ut)},
        {.name = "ntfs", .data = "x", .extra = ntfs, .extra_len = sizeof(ntfs)},
        {.name = "none", .data = "x", .no_date = true},
    };
    extract(s, 4);
    fs_stat_t st;
    CHECK(stat_of("/out/dos", &st));
    CHECK_EQ(st.mtime.sec, T_DOS);              // no zone: UTC
    CHECK(stat_of("/out/ut", &st));
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    CHECK(stat_of("/out/ntfs", &st));
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    CHECK_HAS("unzip: an entry's date can't be read");
    run("unzip -l /a.zip");
    CHECK_HAS("(date unreadable)");

    setup();                                // the same in a zone: only the DOS date moves
    tzshow_source(zone);
    setenv("TZ", zone(), 1);               // a program's
    store();
    run("unzip /a.zip -d /out");
    CHECK(stat_of("/out/dos", &st));
    CHECK_EQ(st.mtime.sec, T_DOS + 8 * 3600);
    CHECK(stat_of("/out/ut", &st));
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    tzshow_source(NULL);
    unsetenv("TZ");
}

TEST(bad_data_is_deleted_and_the_rest_extracted) {
    static char data[20000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (char)(i * i >> 5);
    const struct {
        zspec_t s;
        const char *why;
    } cases[] = {
        {{.crc_add = 1}, "CRC error: the data is corrupt"},
        {{.crc_add = 1, .method = 8}, "CRC error: the data is corrupt"},
        {{.size_add = 1, .method = 8}, "damaged: its data and its size disagree"},
        {{.size_add = (uint32_t)-1, .method = 8}, "damaged: its data and its size disagree"},
        {{.size_add = 1}, "damaged: its data and its size disagree"},
        {{.cut = 5, .method = 8}, "damaged: its data ends early"},
        {{.junk = 1, .method = 8}, "damaged: its data and its size disagree"},
        {{.junk = 9000, .method = 8}, "damaged: its data and its size disagree"},
        {{.offset_add = 1}, "damaged: its data isn't where it should be"},
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        zspec_t s[] = {{.name = "a", .data = "a"}, cases[k].s, {.name = "b", .data = "b"}};
        s[1].name = "bad";
        s[1].data = data;
        s[1].len = sizeof(data);
        extract(s, 3);
        char line[128];
        snprintf(line, sizeof(line), "unzip: bad: %s\n", cases[k].why);
        CHECK_HAS(line);
        CHECK_HAS("2 files, 0 directories, 1 skipped: 2 bytes ");
        CHECK_NOT("stopped");
        CHECK_EQ(failed_calls, 1);
        CHECK(text("/out/a", "a") && text("/out/b", "b"));
        CHECK_EQ(entries_in("/out"), 2);
    }
    // A byte of the stream changed: whatever inflate says, or the CRC.
    zspec_t s[] = {{.name = "bad", .data = data, .len = sizeof(data), .method = 8},
                   {.name = "b", .data = "b"}};
    make(s, 2);
    for (size_t at = 40; at < zip_dir - 40; at += 997) {
        setup();
        zip[at] ^= 0x55;
        store();
        run("unzip /a.zip -d /out");
        zip[at] ^= 0x55;
        CHECK(!has("/out/bad"));
        CHECK(text("/out/b", "b"));
        CHECK_EQ(entries_in("/out"), 1);
        CHECK(released());
    }
}

#ifdef SOS_TAR_PROGRAM
// The next command of the line is told by this alone, whatever the status.
TEST(program_says_that_its_output_is_cut) {
    zspec_t s[] = {{.name = "a", .data = "aaaa"}};
    make(s, 1);
    zip_len--;
    refused("not a zip archive, or its end is missing");
    CHECK(tar_program_cut);
    make(s, 1);
    setup();
    store();
    run("unzip -l /a.zip");
    CHECK(!tar_program_cut);
}
#endif

TEST(a_damaged_archive_is_refused_before_anything_is_made) {
    zspec_t s[] = {{.name = "a", .data = "aaaa"}, {.name = "b", .data = "bbbb"}};
    make(s, 2);
    size_t whole = zip_len;
    for (size_t cut = 1; cut <= whole; cut++) {     // cut anywhere: its end is missing
        zip_len = whole - cut;
        if (cut < 23 || cut % 7 == 0)
            refused("not a zip archive, or its end is missing");
    }
    make(s, 2);
    s[1].offset_add = 100000;
    make(s, 2);
    refused("damaged: an entry lies outside the archive");
    s[1].offset_add = 0;
    s[1].packed_add = 1000;
    make(s, 2);
    refused("damaged: an entry lies outside the archive");
    s[1].packed_add = 0;
    make(s, 2);
    zip[zip_dir] = 'X';
    refused("damaged: its directory can't be read");
    make(s, 2);
    set16(zip_end + 8, 1);
    set16(zip_end + 10, 1);
    refused("damaged: its directory has more entries than it says");
    make(s, 2);
    set16(zip_end + 8, 3);
    set16(zip_end + 10, 3);
    refused("damaged: its directory can't be read");
    make(s, 2);
    set32(zip_end + 12, 0x7fffffff);
    refused("damaged: its directory isn't where it should be");
    make(s, 2);
    set16(zip_end + 4, 1);
    refused("archives split over several files are not supported");
}

TEST(entries_that_share_their_data_are_refused) {
    // Many entries for the same bytes: a zip bomb's way to be small.
    static char data[30000];
    static zspec_t s[50];
    static char names[50][8];
    for (int i = 0; i < 50; i++) {
        snprintf(names[i], sizeof(names[i]), "f%d", i);
        s[i] = (zspec_t){.name = names[i], .data = i ? "" : data, .len = i ? 0 : sizeof(data)};
    }
    make(s, 50);
    size_t at = zip_dir;
    uint32_t crc = (uint32_t)crc32(0, (const Bytef *)data, sizeof(data));
    for (int i = 0; i < 50; i++) {
        set32(at + 16, crc);
        set32(at + 20, sizeof(data));
        set32(at + 24, sizeof(data));
        set32(at + 42, 0);
        at += 46 + strlen(names[i]);
    }
    refused("damaged: its entries overlap");
}

TEST(zip64_only_when_needed) {
    static const uint8_t field[] = {1, 0, 8, 0, 0, 0, 0, 0, 1, 0, 0, 0};
    zspec_t s[] = {{.name = "a", .data = "aaaa", .extra = field, .extra_len = sizeof(field)}};
    // The records are there, and nothing needs them.
    make(s, 1);
    uint8_t rec[76] = {0};
    memcpy(rec, "PK\6\6", 4);
    memcpy(rec + 56, "PK\6\7", 4);
    memmove(zip + zip_end + 76, zip + zip_end, 22);
    memcpy(zip + zip_end, rec, 76);
    zip_len += 76;
    size_t end = zip_end + 76;
    setup();
    store();
    run("unzip /a.zip -d /out");
    CHECK(text("/out/a", "aaaa"));
    set16(end + 8, 0xffff);                 // the count needs them
    set16(end + 10, 0xffff);
    refused("Zip64 archives are not supported");
    s[0].size_add = UINT32_MAX - 4;         // a size does
    make(s, 1);
    refused("Zip64 archives are not supported");
}

TEST(a_comment_and_bytes_before_the_archive) {
    static char comment[65001];
    memset(comment, 'c', 65000);
    zspec_t s[] = {{.name = "a", .data = "aaaa"}, {.name = "b", .data = "bbbb", .method = 8}};
    make(s, 2);
    zip_len = zip_end;
    put_end(2, comment);
    setup();
    store();
    run("unzip /a.zip -d /out");
    CHECK(text("/out/a", "aaaa") && text("/out/b", "bbbb"));
    make(s, 2);                             // a program in front: the offsets don't count it
    memmove(zip + 5000, zip, zip_len);
    memset(zip, 'P', 5000);
    zip_len += 5000;
    setup();
    store();
    run("unzip /a.zip -d /out");
    CHECK(text("/out/a", "aaaa") && text("/out/b", "bbbb"));
    CHECK(released());
    make(NULL, 0);                          // no entries at all
    setup();
    store();
    run("unzip /a.zip -d /out");
    CHECK_HAS("0 files, 0 directories, 0 skipped");
    CHECK_EQ(failed_calls, 0);
}

TEST(many_entries_across_the_directorys_window) {
    static zspec_t s[900];
    static char names[900][40];
    for (int i = 0; i < 900; i++) {
        snprintf(names[i], sizeof(names[i]), "a-longer-name-for-the-entry-%d", i);
        s[i] = (zspec_t){.name = names[i], .data = names[i], .method = i % 2 ? 8 : 0};
    }
    setup();
    make(s, 900);
    store();
    run("unzip -l /a.zip");
    CHECK_HAS("900 files, 0 directories: ");
    CHECK_HAS("a-longer-name-for-the-entry-899\n");
    CHECK(released());
    s[0].name = "d/x";
    make(s, 200);
    store();
    run("unzip /a.zip -d /out");
    CHECK_HAS("200 files, 1 directories, 0 skipped");
    CHECK(text("/out/a-longer-name-for-the-entry-199", names[199]));
    CHECK(text("/out/d/x", names[0]));
}

TEST(stopped_and_short_of_room) {
    static char big[400000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 31 >> 3);
    zspec_t s[] = {{.name = "a", .data = "a"}, {.name = "big", .data = big, .len = sizeof(big)}};
    setup();
    make(s, 2);
    store();
    tick = 20000;                           // a step for each piece of work
    cancel_after = 20;
    run("unzip /a.zip -d /out");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(text("/out/a", "a"));
    CHECK_EQ(entries_in("/out"), 1);        // no .part
    CHECK(released());

    setup();
    store();
    tick = 20000;
    swap_after = 20;
    run("unzip /a.zip -d /out");
    CHECK_HAS("stopped: " FILES_CARD_CHANGED);
    CHECK(released());

    setup();
    heap_free_now = 40 * 1024;
    store();
    run("unzip /a.zip -d /out");
    CHECK_HAS("unzip: not enough memory: needs ");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(entries_in("/out"), 0);

    setup();
    store();
    CHECK(bigjob_try_begin("tar", NULL) == NULL);
    run("unzip /a.zip -d /out");
    CHECK_HAS("busy: tar is running in another shell\n");
    bigjob_end(NULL);
}

TEST(a_full_card_stops_the_run) {
    static char big[400000];
    zspec_t s[] = {{.name = "a", .data = "a"},
                   {.name = "big", .data = big, .len = sizeof(big), .method = 8}};
    setup();
    make(s, 2);
    store();
    uint64_t total = 0, room = 0;
    CHECK_EQ(fs_space(&total, &room), FS_OK);
    fs_mem_set_capacity((size_t)(total - room) + 200000);
    run("unzip /a.zip -d /out");
    CHECK_HAS("stopped: card full\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(text("/out/a", "a"));
    CHECK_EQ(entries_in("/out"), 1);
    CHECK(released());
}

TEST(an_older_archive_in_front_isnt_read) {
    // Two archives of one layout, end to end: the last one's directory, as other unzips.
    static uint8_t first[1000];
    zspec_t a = {.name = "f", .data = "FIRST-"}, b = {.name = "f", .data = "SECOND"};
    make(&a, 1);
    size_t n = zip_len;
    memcpy(first, zip, n);
    make(&b, 1);
    memmove(zip + n, zip, zip_len);
    memcpy(zip, first, n);
    zip_len += n;
    setup();
    store();
    run("unzip /a.zip -d /out");
    CHECK(text("/out/f", "SECOND"));
}

TEST(zip64_records_not_needed_behind_other_bytes) {
    zspec_t s = {.name = "a", .data = "aaaa"};
    uint8_t rec[76] = {0};
    memcpy(rec, "PK\6\6", 4);
    memcpy(rec + 56, "PK\6\7", 4);
    make(&s, 1);
    memmove(zip + zip_end + 76, zip + zip_end, 22);
    memcpy(zip + zip_end, rec, 76);
    zip_len += 76;
    memmove(zip + 999, zip, zip_len);
    memset(zip, 'P', 999);
    zip_len += 999;
    setup();
    store();
    run("unzip /a.zip -d /out");
    CHECK(text("/out/a", "aaaa"));
}

TEST(an_entry_with_no_name) {
    zspec_t s[] = {{.name = "", .data = "x"}, {.name = "\0x", .name_len = 2, .data = "x"},
                   {.name = "ok", .data = "ok"}};
    extract(s, 3);
    CHECK_HAS("unzip: (no name): empty name\n");
    CHECK_HAS("unzip: (no name): not a valid name\n");
    CHECK_HAS("1 files, 0 directories, 2 skipped");
    run("unzip -l /a.zip");
    CHECK_HAS("(empty name)\n");
}

TEST(bad_data_keeps_the_old_file) {
    zspec_t s = {.name = "f", .data = "new", .crc_add = 1};
    setup();
    make(&s, 1);
    store();
    CHECK_EQ(fs_mem_put("/out/f", "old", 3), FS_OK);
    run("unzip -o /a.zip -d /out");
    CHECK_HAS("unzip: f: CRC error");
    CHECK(text("/out/f", "old"));
    CHECK_EQ(entries_in("/out"), 1);
}

TEST(the_end_record_across_a_window) {
    static char comment[4200];
    zspec_t s = {.name = "a", .data = "aaaa"};
    for (size_t n = 4096 - 50; n < 4096 + 10; n++) {
        memset(comment, 'c', n);
        comment[n] = '\0';
        make(&s, 1);
        zip_len = zip_end;
        put_end(1, comment);
        setup();
        store();
        run("unzip /a.zip -d /out");
        CHECK(text("/out/a", "aaaa"));
    }
}

TEST(a_stop_or_a_read_error_anywhere) {
    static char data[60000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (char)(i * i >> 7);
    zspec_t s[] = {{.name = "s", .data = data, .len = sizeof(data)},
                   {.name = "d", .data = data, .len = sizeof(data), .method = 8}};
    make(s, 2);
    for (int list = 0; list < 2; list++) {
        const char *line = list ? "unzip -l /a.zip" : "unzip /a.zip -d /out";
        for (int k = 1;; k++) {             // stopped after each step in turn
            setup();
            store();
            tick = 20000;
            cancel_after = k;
            run(line);
            CHECK(released());
            if (!strstr(out, "Ctrl-C"))
                break;
            CHECK_EQ(failed_calls, 1);
            CHECK_EQ(entries_in("/out"), (unsigned)has("/out/s") + has("/out/d"));
        }
        for (unsigned k = 1;; k++) {        // and each read failing in turn
            setup();
            store();
            fs_mem_fail(FS_MEM_READ, k, FS_IO);
            run(line);
            fs_mem_fail(FS_MEM_READ, 0, FS_IO);
            CHECK(released());
            if (!failed_calls)
                break;
            CHECK_HAS(fs_strerror(FS_IO));
            CHECK(!has("/out/s") || holds("/out/s", data, sizeof(data)));
            CHECK_EQ(entries_in("/out"), (unsigned)has("/out/s") + has("/out/d"));
        }
    }
    setup();
}

// A name with many directories above it: one of them a piece of work, and a stop between any two.
TEST(deep_names_a_directory_at_a_time) {
    char name[96] = "";
    for (int i = 0; i < 30; i++)
        strcat(name, "d/");
    strcat(name, "f");
    zspec_t s[] = {{.name = name, .data = "deep"}, {.name = "after", .data = "after"}};
    make(s, 2);
    unsigned stops = 0;
    char part[128];
    snprintf(part, sizeof(part), "/out/%s.part", name);
    for (int k = 1;; k++) {
        setup();
        store();
        tick = 20000;
        cancel_after = k;
        run("unzip /a.zip -d /out");
        CHECK(released());
        if (!strstr(out, "Ctrl-C"))
            break;
        CHECK(!has("/out/after.part"));
        CHECK(!has(part));
        stops++;
    }
    CHECK(stops > 30);
    CHECK_HAS("2 files, 30 directories, 0 skipped: ");
    char path[128];
    snprintf(path, sizeof(path), "/out/%s", name);
    CHECK(text(path, "deep"));
    CHECK(text("/out/after", "after"));
}

// Over a file that is there, with -o: a stop between any two pieces of work leaves the old file
// or the new one, and no .part; the close failing, the open file's owner not read for its mode,
// or the rename failing leave the old one, and no .part.
TEST(a_stop_or_a_failure_while_replacing) {
    zspec_t s[] = {{.name = "f", .data = "new"}};
    make(s, 1);
    static const fs_mem_op_t ops[] = {FS_MEM_CLOSE, FS_MEM_FSTAT, FS_MEM_RENAME};
    unsigned was_old = 0, was_new = 0;
    for (int k = 1, last = 0; k < 40 && !last; k++) {
        setup();
        store();
        CHECK_EQ(fs_mem_put("/out/f", "older", 5), FS_OK);
        tick = 20000;
        cancel_after = k;
        run("unzip -o /a.zip -d /out");
        cancel_after = 0;
        last = !strstr(out, "Ctrl-C");
        CHECK(released());
        CHECK(text("/out/f", "older") || text("/out/f", "new"));
        text("/out/f", "new") ? was_new++ : was_old++;
        CHECK(!has("/out/f.part"));
        CHECK(k < 39);
    }
    CHECK(was_old > 3 && was_new > 0);
    for (size_t o = 0; o < sizeof(ops) / sizeof(ops[0]); o++) {
        setup();
        store();
        CHECK_EQ(fs_mem_put("/out/f", "older", 5), FS_OK);
        fs_mem_fail_from(ops[o], 1, FS_NOMEM);
        run("unzip -o /a.zip -d /out");
        fs_mem_fail(ops[o], 0, FS_OK);
        CHECK(released());
        CHECK(text("/out/f", "older"));
        CHECK(!has("/out/f.part"));
    }
}

// Paths past 255 bytes (#1427), into /out:
//   <200 a>/                   a directory
//   <200 a>/<200 b>/           a directory, at 406 bytes
//   <200 a>/<200 b>/<104 f>    a file at 511 bytes, the longest path the card takes
//   <200 a>/<200 b>/<104 e>/   a directory at 511
//   <200 a>/<200 b>/<105 x>    a file that would be at 512
typedef struct {
    char a[204], b[408], file[512], empty[512], over[512];
} deep_t;

static void deep_names(deep_t *d) {
    memset(d, 0, sizeof(*d));
    memset(d->a, 'a', 200);
    d->a[200] = '/';
    memcpy(d->b, d->a, 201);
    memset(d->b + 201, 'b', 200);
    d->b[401] = '/';
    memcpy(d->file, d->b, 402);
    memset(d->file + 402, 'f', 104);
    memcpy(d->empty, d->b, 402);
    memset(d->empty + 402, 'e', 104);
    d->empty[506] = '/';
    memcpy(d->over, d->b, 402);
    memset(d->over + 402, 'x', 105);
    CHECK_EQ(strlen("/out/") + strlen(d->file), 511);
    CHECK_EQ(strlen("/out/") + strlen(d->over), 512);
}

// "/out/<name>", a directory's without its '/', until the next call.
static const char *in_out(const char *name) {
    static char path[600];
    size_t len = (size_t)snprintf(path, sizeof(path), "/out/%s", name);
    if (path[len - 1] == '/')
        path[len - 1] = '\0';
    return path;
}

// An archive whose deepest file lands at exactly 511 bytes under the target is extracted whole,
// with its bytes, modes and dates; an entry that would land at 512 is refused by its name and the
// rest goes on. The file at 511 is in a directory too deep for a temporary beside it: it comes
// through the target directory, where nothing is left.
TEST(an_entry_at_511_bytes_is_extracted_and_one_at_512_refused) {
    static const uint8_t ut[] = {'U', 'T', 5, 0, 1, 0xbf, 0xbd, 0xa7, 0x69};    // T_FIXTURES
    static deep_t d;
    static char want[700];
    deep_names(&d);
    zspec_t s[] = {
        {.name = d.a, .host = 3, .mode = 0040750, .extra = ut, .extra_len = sizeof(ut)},
        {.name = d.b, .host = 3, .mode = 0040755, .extra = ut, .extra_len = sizeof(ut)},
        {.name = d.file, .data = "deep deep deep deep", .method = 8, .host = 3, .mode = 0100640,
         .extra = ut, .extra_len = sizeof(ut)},
        {.name = d.over, .data = "over"},
        {.name = d.empty, .host = 3, .mode = 0040700, .extra = ut, .extra_len = sizeof(ut)},
        {.name = "after", .data = "after"},
    };
    extract(s, 6);
    snprintf(want, sizeof(want), "unzip: %s: name too long\n", d.over);
    CHECK_HAS(want);
    CHECK_HAS("2 files, 3 directories, 1 skipped");
    fs_stat_t st;
    CHECK(text(in_out(d.file), "deep deep deep deep"));
    CHECK(stat_of(in_out(d.file), &st) && (st.mode & 07777) == 0640);
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    CHECK(stat_of(in_out(d.a), &st) && st.kind == FS_KIND_DIR && (st.mode & 07777) == 0750);
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    CHECK(stat_of(in_out(d.b), &st) && st.kind == FS_KIND_DIR && (st.mode & 07777) == 0755);
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    CHECK(stat_of(in_out(d.empty), &st) && st.kind == FS_KIND_DIR && (st.mode & 07777) == 0700);
    CHECK_EQ(st.mtime.sec, T_FIXTURES);
    CHECK(text("/out/after", "after"));
    CHECK(!has(in_out(d.over)));
    CHECK_EQ(entries_in("/out"), 2);                // the first directory and "after"
    CHECK_EQ(entries_in(in_out(d.b)), 2);           // the file and the directory at 511
    run("unzip -l /a.zip");                         // the listing has every name in full
    CHECK_HAS(d.file);
    CHECK_HAS(d.over);
}

// Where a deep file's temporary is: "<target>/unzip-<8 hex digits>.part", which one typed `rm`
// line takes (no quotes) when the target's path is up to 233 bytes. One byte more and the file is refused
// before anything is made for it; a file with room for a temporary beside it is extracted. The
// temporary is private while it is in the target directory, and the file has the archive's
// mode in its place.
TEST(a_deep_files_temporary_is_in_the_target_directory) {
    static char target[260], line[320], want[900], left[600];
    zspec_t s[] = {{.name = "dddddddddddddd/f", .data = "deep", .host = 3, .mode = 0100755},
                   {.name = "near", .data = "near"}};
    make(s, 2);
    for (size_t tlen = 233; tlen <= 234; tlen++) {
        setup();
        store();
        strcpy(target, "/");
        memset(target + 1, 't', tlen - 1);
        target[tlen] = '\0';
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, target), FS_OK);
        snprintf(line, sizeof(line), "unzip /a.zip -d %s", target);
        // The first run's temporaries are left behind, to see where they were.
        fs_mem_fail_from(FS_MEM_RENAME, 1, FS_NOMEM);
        fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_NOMEM);
        run(line);
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        fs_mem_fail(FS_MEM_REMOVE, 0, FS_OK);
        CHECK(released());
        snprintf(want, sizeof(want), "%s/dddddddddddddd", target);
        if (tlen == 234) {
            CHECK_HAS("unzip: dddddddddddddd/f: path too long: no room for its temporary "
                      "(extract into a directory with a shorter path)\n");
            CHECK(!has(want));                      // nothing made for a refused name
            CHECK_EQ(entries_in(target), 1);        // near's temporary, left as asked
            continue;
        }
        CHECK(has(want) && entries_in(want) == 0);
        fs_dir_t dir;
        fs_stat_t st;
        left[0] = '\0';
        CHECK_EQ(fs_opendir(&dir, &FS_SYSTEM, target), FS_OK);
        while (fs_readdir(&dir, &st) == FS_OK && st.name[0]) {
            if (strncmp(st.name, "unzip-", 6))
                continue;
            snprintf(left, sizeof(left), "%s/%s", target, st.name);
            CHECK_EQ(st.mode & 07777, 0600);
        }
        fs_closedir(&dir);
        CHECK_EQ(strlen(left), 253);                // "rm " and it: a typed line's 256 bytes
        CHECK(strlen(left) > 19 && !strcmp(left + strlen(left) - 5, ".part"));
        snprintf(want, sizeof(want), "unzip: dddddddddddddd/f: %s is left (remove it)\n", left);
        CHECK_HAS(want);
        CHECK(text(left, "deep"));
        CHECK_EQ(fs_remove(&FS_SYSTEM, left), FS_OK);
        // Again, with nothing failing: in place, and nothing in the target but what was there.
        snprintf(want, sizeof(want), "%s/near.part", target);
        CHECK_EQ(fs_remove(&FS_SYSTEM, want), FS_OK);
        run(line);
        CHECK(released());
        CHECK_HAS("2 files, 0 directories, 0 skipped");
        snprintf(want, sizeof(want), "%s/dddddddddddddd/f", target);
        CHECK(text(want, "deep"));
        CHECK(stat_of(want, &st));
        CHECK_EQ(st.mode & 07777, 0755);
        CHECK_EQ(entries_in(target), 2);
    }
}

static unsigned reads_clean;    // the reads of a whole run of the next test's archive

// A stopped run gives the first 16 directories that wait their date and mode in its last pass
// and leaves the others as they were made, with the time of extraction: private, or 0755 for
// one made on the way to a file in it ("w"). One whose entry's mode lacks a bit of that gets
// the entry's mode: 0500, and 0750 for "w" (#1748; tests/test_tar.c has the counts).
TEST(stopped_dates_sixteen_directories_and_leaves_the_rest_as_made) {
    enum { N = 20, W = 16 };                        // "w" comes after sixteen of them
    static char names[N][8];
    zspec_t s[N + 3];
    memset(s, 0, sizeof(s));
    for (int k = 0, at = 0; k < N; k++, at++) {
        if (k == W) {
            s[at++] = (zspec_t){.name = "w/f", .data = "x", .host = 3, .mode = 0100600};
            s[at++] = (zspec_t){.name = "w/", .host = 3, .mode = 0040750};
        }
        snprintf(names[k], sizeof(names[k]), "d%02d/", k);
        s[at] = (zspec_t){.name = names[k], .host = 3, .mode = k == 18 ? 0040500 : 0040750};
    }
    s[N + 2] = (zspec_t){.name = "f", .data = "x"};
    make(s, N + 3);
    setup();
    store();
    cancel_at = "/out/d19";
    tick = 20000;                                   // a piece of work a step
    unsigned times = fs_mem_calls(FS_MEM_SET_TIMES), modes = fs_mem_calls(FS_MEM_SET_MODE);
    failed_calls = 0;
    run("unzip /a.zip -d /out");
    CHECK_HAS("1 files, 21 directories, 0 skipped");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(fs_mem_calls(FS_MEM_SET_TIMES) - times, 16);
    CHECK_EQ(fs_mem_calls(FS_MEM_SET_MODE) - modes, 16 + 2);    // and d18's, w's
    fs_stat_t st;
    for (int k = 0; k < N; k++) {
        char path[16];
        snprintf(path, sizeof(path), "/out/d%02d", k);
        CHECK(stat_of(path, &st));
        CHECK_EQ(st.mtime.sec, k < 16 ? T_DOS : T_NOW);
        CHECK_EQ(st.mode & 07777, k < 16 ? 0750 : k == 18 ? 0500 : 0700);
    }
    CHECK(stat_of("/out/w", &st) && st.mtime.sec == T_NOW && (st.mode & 07777) == 0750);
    CHECK(!has("/out/f"));
    CHECK(released());
    // Stopped while it dates them after the last entry, when one is done: 16 more get theirs,
    // and it is a stop, said and failed. When a failed read ended the run before, that stays
    // the reason; and when the card changed just before the stop, the reason is the card's
    // change, and no directory is touched.
    enum { STOPPED, FAILED_FIRST, CARD_CHANGED, KINDS };
    for (int kind = 0; kind < KINDS; kind++) {
        int all = 0;
        unsigned reads = 0;
        for (int left = 0; left <= 19; left += 19) {    // 0: not stopped
            setup();
            store();
            tick = 20000;
            cancel_after = left ? all - left : 0;       // a pass for each
            if (kind == CARD_CHANGED)
                swap_after = cancel_after;
            if (kind == FAILED_FIRST)
                fs_mem_fail_from(FS_MEM_READ, reads_clean, FS_IO);  // the last file's data
            failed_calls = 0;
            run("unzip /a.zip -d /out");
            fs_mem_fail(FS_MEM_READ, 0, FS_OK);
            if (!left)
                all = steps;
            reads = fs_mem_calls(FS_MEM_READ);
        }
        if (kind == STOPPED)
            reads_clean = reads;
        CHECK_HAS(kind == FAILED_FIRST ? "1 files, 21 directories, 0 skipped" :
                                         "2 files, 21 directories, 0 skipped");
        CHECK_EQ(failed_calls, 1);
        if (kind != STOPPED)
            CHECK_NOT("Ctrl-C");
        CHECK_HAS(kind == STOPPED ? "stopped: Ctrl-C\n" :
                  kind == FAILED_FIRST ? "stopped: the card failed a read or write" :
                                         "stopped: " FILES_CARD_CHANGED "\n");
        bool done = kind != CARD_CHANGED;           // the stop's sixteen
        int dated = 0;
        for (int k = 0; k < N; k++) {
            char path[16];
            snprintf(path, sizeof(path), "/out/d%02d", k);
            CHECK(stat_of(path, &st));
            dated += st.mtime.sec == T_DOS;
            unsigned narrow = k == 18 && done ? 0500 : 0700;
            CHECK_EQ(st.mode & 07777, st.mtime.sec == T_DOS ? 0750 : narrow);
        }
        CHECK_EQ(dated, done ? 16 : 1);             // one before the stop, 15 and w's in it
        CHECK(stat_of("/out/w", &st));
        CHECK_EQ(st.mtime.sec, done ? T_DOS : T_NOW);
        CHECK_EQ(st.mode & 07777, done ? 0750 : 0755);
        CHECK(released());
    }
}

// A directory's name is given to something else during a run (before_step): once `other_when`
// is on the card, the directory `other_at` is moved away to "/away" and another directory, or
// a file, is under its name, with the owner 1002, the mode 0711 and the date T_OTHER.
#define T_OTHER 1600000000
static const char *other_when, *other_at;
static bool other_file;

static void put_other(void) {
    if (!other_when || !has(other_when))
        return;
    CHECK_EQ(fs_rename(&FS_SYSTEM, other_at, "/away", 0), FS_OK);
    fs_mem_set_time(T_OTHER);
    CHECK_EQ(other_file ? fs_mem_put(other_at, "other", 5) : fs_mkdir(&FS_SYSTEM, other_at), FS_OK);
    fs_mem_set_time(T_NOW);
    CHECK_EQ(fs_set_owner(&FS_ROOT, other_at, 1002, 1002), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, other_at, 0711), FS_OK);
    other_when = NULL;
}

// What is under the name is as put_other() left it, and the directory the run made, where it
// was moved to, as it was made: with the mode `made`.
static void check_other_made(const char *path, unsigned made) {
    fs_stat_t st;
    CHECK(stat_of(path, &st));
    CHECK_EQ(st.kind, other_file ? FS_KIND_FILE : FS_KIND_DIR);
    CHECK_EQ(st.mode & 07777, 0711);
    CHECK_EQ(st.uid, 1002);
    CHECK_EQ(st.mtime.sec, T_OTHER);
    CHECK(stat_of("/away", &st));
    CHECK_EQ(st.mode & 07777, made);
    CHECK_EQ(st.mtime.sec, T_NOW);
}

static void check_other(const char *path) {
    check_other_made(path, 0700);
}

// The end gives a directory its date and mode only if the name still leads to the directory
// the run made: what is under the name by then, another directory or a file, keeps its own, the
// log says it once, and the other directories are finished as always. At a stop too, for one
// of the first 16 that wait and for one past them whose mode the stop would set (tests/test_tar.c
// has the other cases and the counts).
TEST(finishes_only_the_directory_it_made) {
    static const char line[] = "unzip: a directory is no longer the one this run made: its date "
                               "and mode are left as they are";
    static const zspec_t few[] = {
        {.name = "a/", .host = 3, .mode = 0040750}, {.name = "b/", .host = 3, .mode = 0040750},
        {.name = "c/", .host = 3, .mode = 0040750}, {.name = "then/", .host = 3, .mode = 0040700},
        {.name = "f", .data = "x"},
    };
    fs_stat_t st;
    for (int file = 0; file < 2; file++) {
        make(few, sizeof(few) / sizeof(few[0]));
        setup();
        store();
        other_when = "/out/then";
        other_at = "/out/b";
        other_file = file;
        before_step = put_other;
        tick = 20000;                               // a piece of work a step
        failed_calls = 0;
        run("unzip /a.zip -d /out");
        CHECK_HAS("1 files, 4 directories, 0 skipped");
        CHECK_EQ(failed_calls, 0);
        check_other("/out/b");
        CHECK(stat_of("/out/a", &st) && st.mtime.sec == T_DOS && (st.mode & 07777) == 0750);
        CHECK(stat_of("/out/c", &st) && st.mtime.sec == T_DOS && (st.mode & 07777) == 0750);
        CHECK_EQ(log_lines, 2);                     // once, and the summary
        CHECK(!strcmp(log_first, line));
        CHECK(released());
    }
    enum { N = 20 };
    static char names[N][8];
    zspec_t s[N + 3];
    memset(s, 0, sizeof(s));
    for (int k = 0; k < N; k++) {
        snprintf(names[k], sizeof(names[k]), "d%02d/", k);
        s[k] = (zspec_t){.name = names[k], .host = 3, .mode = k == 18 ? 0040500 : 0040750};
    }
    s[N] = (zspec_t){.name = "then/", .host = 3, .mode = 0040700};
    s[N + 1] = (zspec_t){.name = "last/", .host = 3, .mode = 0040700};
    s[N + 2] = (zspec_t){.name = "f", .data = "x"};
    for (int which = 3; which <= 18; which += 15) {
        make(s, N + 3);
        setup();
        store();
        other_when = "/out/then";
        other_at = which == 3 ? "/out/d03" : "/out/d18";
        other_file = false;
        before_step = put_other;
        cancel_at = "/out/last";
        tick = 20000;
        unsigned times = fs_mem_calls(FS_MEM_SET_TIMES), modes = fs_mem_calls(FS_MEM_SET_MODE);
        run("unzip /a.zip -d /out");
        CHECK_HAS("stopped: Ctrl-C\n");
        CHECK_EQ(fs_mem_calls(FS_MEM_SET_TIMES) - times, which == 3 ? 15 : 16);
        // put_other()'s own is one; d18's mode is set only while it is the directory made.
        CHECK_EQ(fs_mem_calls(FS_MEM_SET_MODE) - modes - 1, which == 3 ? 15 + 1 : 16);
        check_other(other_at);
        for (int k = 0; k < N; k++) {
            char path[16];
            snprintf(path, sizeof(path), "/out/d%02d", k);
            if (k == which)
                continue;
            CHECK(stat_of(path, &st));
            CHECK_EQ(st.mtime.sec, k < 16 ? T_DOS : T_NOW);
            CHECK_EQ(st.mode & 07777, k < 16 ? 0750 : k == 18 ? 0500 : 0700);
        }
        CHECK_EQ(log_lines, 3);                     // that line, what the stop left, the summary
        CHECK(!strcmp(log_first, line));
        CHECK(released());
    }
}

// An archive often has no entries for its directories, or has them after the files: those
// directories are made on the way, and the run remembers each by its path with its identity.
// An entry that comes for one later is that directory's only while the name still leads to it:
// it gets the entry's date and mode at the end. With another directory under the name by then,
// that one keeps its date and mode and nothing is logged (tests/test_tar.c has the other cases).
TEST(takes_an_entry_for_a_directory_made_on_the_way_only_with_its_identity) {
    static const zspec_t z[] = {
        {.name = "w/f", .data = "x"}, {.name = "v/f", .data = "x"},
        {.name = "then/", .host = 3, .mode = 0040700},
        {.name = "w/", .host = 3, .mode = 0040750}, {.name = "v/", .host = 3, .mode = 0040750},
    };
    fs_stat_t st;
    make(z, sizeof(z) / sizeof(z[0]));
    setup();
    store();
    other_when = "/out/then";
    other_at = "/out/w";
    other_file = false;
    before_step = put_other;
    tick = 20000;                                   // a piece of work a step
    failed_calls = 0;
    run("unzip /a.zip -d /out");
    CHECK_HAS("2 files, 3 directories, 0 skipped");
    CHECK_EQ(failed_calls, 0);
    CHECK(!other_when);
    check_other_made("/out/w", 0755);
    CHECK(stat_of("/out/v", &st) && st.mtime.sec == T_DOS && (st.mode & 07777) == 0750);
    CHECK_EQ(log_lines, 1);                         // the summary
    CHECK(released());
}

// The rule of 'tar x' for a path too deep: 32 directories in all, the target's among them. The
// deepest entry allowed is extracted, one a level deeper is skipped by name, the rest of the
// archive is extracted, and the line fails. The listing says so of a name too deep for any
// target.
TEST(too_deep_is_skipped) {
    char at_most[100] = "", past[110], any[120], path[220];
    for (int i = 0; i < 31; i++)
        strcat(at_most, "d/");
    snprintf(past, sizeof(past), "d/%.70sf", at_most);
    snprintf(any, sizeof(any), "d/d/%.70sf", at_most);
    strcat(at_most, "f");
    zspec_t s[] = {{.name = past, .data = "deep"}, {.name = at_most, .data = "limit"},
                   {.name = any, .data = "deeper"}, {.name = "after", .data = "after"}};
    make(s, 4);
    setup();
    store();
    failed_calls = 0;
    run("unzip /a.zip -d /out");
    snprintf(path, sizeof(path), "unzip: %.110s: more than 32 directories deep\n", past);
    CHECK_HAS(path);
    snprintf(path, sizeof(path), "unzip: %.120s: more than 32 directories deep\n", any);
    CHECK_HAS(path);
    CHECK_EQ(failed_calls, 1);
    CHECK_HAS("2 files, 31 directories, 2 skipped: ");
    CHECK(text("/out/after", "after"));
    snprintf(path, sizeof(path), "/out/%.100s", at_most);
    CHECK(text(path, "limit"));
    snprintf(path, sizeof(path), "/out/%.110s", past);
    *strrchr(path, '/') = '\0';
    CHECK(!has(path));                              // the 33rd directory was not made
    run("unzip -l /a.zip");
    CHECK_HAS("/f  (more than 32 directories deep)\n");
    CHECK(released());
}

TEST(the_archive_itself_is_never_written) {
    zspec_t s[] = {{.name = "a.zip", .data = "x"}};
    setup();
    make(s, 1);
    store();
    run("unzip -o /a.zip");
    CHECK_HAS("unzip: a.zip: is the archive itself\n");
    CHECK(holds("/a.zip", zip, zip_len));
}

// The card changed while the directories are dated, all the entries being there: said, and failed.
TEST(a_card_changed_while_directories_are_dated_is_a_stop) {
    static char names[16][8];
    static zspec_t d[16];
    for (int left = 1; left <= 8; left += 7) {
        setup();
        for (unsigned k = 0; k < 16; k++) {
            snprintf(names[k], sizeof(names[k]), "d%u/", k);
            d[k] = (zspec_t){.name = names[k], .host = 3, .mode = 0040755};
        }
        make(d, 16);
        store();
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/two"), FS_OK);
        tick = 20000;
        int failed = failed_calls;
        run("unzip /a.zip -d /out");
        CHECK_EQ(failed_calls, failed);
        failed = failed_calls;
        swap_after = steps - left;
        run("unzip /a.zip -d /two");
        CHECK_HAS("16 directories");            // every entry was there
        CHECK_HAS("stopped: " FILES_CARD_CHANGED);
        CHECK(failed_calls > 0);
        CHECK(released());
    }
}

TEST_MAIN(
    RUN(a_card_changed_while_directories_are_dated_is_a_stop);
    RUN(the_table_follows_the_rule);
    RUN(archives_other_programs_made);
    RUN(stored_and_deflated_across_buffers);
    RUN(deflated_data_is_written_in_whole_pieces);
    RUN(the_words);
    RUN(an_existing_file_needs_o);
    RUN(unsafe_names);
    RUN(what_is_skipped);
    RUN(a_skip_the_archive_or_the_user_chose_is_no_failure);
    RUN(modes);
    RUN(a_files_mode_comes_with_its_close);
    RUN(dates);
    RUN(bad_data_is_deleted_and_the_rest_extracted);
    RUN(a_lost_decoder_ends_one_entry);
#ifdef SOS_TAR_PROGRAM
    RUN(program_says_that_its_output_is_cut);
#endif
    RUN(a_damaged_archive_is_refused_before_anything_is_made);
    RUN(entries_that_share_their_data_are_refused);
    RUN(zip64_only_when_needed);
    RUN(a_comment_and_bytes_before_the_archive);
    RUN(many_entries_across_the_directorys_window);
    RUN(stopped_and_short_of_room);
    RUN(a_full_card_stops_the_run);
    RUN(an_older_archive_in_front_isnt_read);
    RUN(zip64_records_not_needed_behind_other_bytes);
    RUN(an_entry_with_no_name);
    RUN(bad_data_keeps_the_old_file);
    RUN(the_end_record_across_a_window);
    RUN(a_stop_or_a_read_error_anywhere);
    RUN(the_archive_itself_is_never_written);
    RUN(deep_names_a_directory_at_a_time);
    RUN(a_stop_or_a_failure_while_replacing);
    RUN(stopped_dates_sixteen_directories_and_leaves_the_rest_as_made);
    RUN(finishes_only_the_directory_it_made);
    RUN(takes_an_entry_for_a_directory_made_on_the_way_only_with_its_identity);
    RUN(too_deep_is_skipped);
    RUN(an_entry_at_511_bytes_is_extracted_and_one_at_512_refused);
    RUN(a_deep_files_temporary_is_in_the_target_directory);
    fs_mem_reset();
)
