// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_file.c: which files the web server serves (docs/design/httpd.md
// §5), and reading them without holding them (§6).

#include "test.h"

#include "httpd/httpd_file.h"
#include "httpd_card.h"
#include "httpd_heap.h"
#ifdef SOS_EXT4_TWIN_TEST
#include <ext4.h>
#endif

static httpd_file_t f;
static const httpd_conf_t *conf = &httpd_conf_defaults;
static bool gzip;                       // the client takes it, and the rules say so
static int calls;                       // of httpd_file_find(), for the last look-up

// One look-up, to its end: at most one name of the path is asked about a call.
static httpd_file_result_t find_all(const httpd_path_t *p, httpd_file_t *file) {
    httpd_file_result_t r;
    calls = 0;
    do {
        unsigned stats = fs_mem_calls(FS_MEM_STAT);
        r = httpd_file_find(p, conf, gzip, file);
        CHECK(fs_mem_calls(FS_MEM_STAT) - stats <= 1);
        CHECK(r == HTTPD_FILE_LIST || !file->list);
        CHECK(!file->list || !file->open);
        CHECK(++calls < 200);
    } while (r == HTTPD_FILE_MORE && calls < 200);
    CHECK_EQ(file->step, 0);
    return r;
}

static const char *type_of(const char *path) {
    return httpd_file_type(conf, path, strlen(path));
}

static httpd_file_result_t find(const char *target) {
    httpd_path_t p;
    CHECK_EQ(httpd_path_parse(target, &p), 0);
    httpd_file_result_t r = find_all(&p, &f);
    CHECK_EQ(f.open, r == HTTPD_FILE_OK);               // the file that is served, and nothing else
    CHECK_EQ(fs_mem_open_files(), r == HTTPD_FILE_OK);
    if (r == HTTPD_FILE_NONE)
        CHECK(f.why != NULL);
    return r;
}

// The change makes `target` a 404, and undoing it brings it back.
static void refused_with(const char *path, uint16_t uid, unsigned mode, uint16_t was_uid,
                         unsigned was, const char *target) {
    CHECK_EQ(find(target), HTTPD_FILE_OK);
    card_own(path, uid, mode);
    httpd_file_result_t r = find(target);
    if (r != HTTPD_FILE_NONE)
        fprintf(stderr, "%s as %u %o: %s gives %d\n", path, uid, mode, target, (int)r);
    CHECK_EQ(r, HTTPD_FILE_NONE);
    card_own(path, was_uid, was);
    CHECK_EQ(find(target), HTTPD_FILE_OK);
}

TEST(served) {
    card_new();
    CHECK_EQ(find("/~alice/vlm.json"), HTTPD_FILE_OK);
    CHECK(!strcmp(f.path, "/home/alice/public_html/vlm.json"));
    CHECK_EQ(f.size, 7);
    CHECK_EQ(f.who->uid, ALICE_UID);
    CHECK_EQ(find("/~alice/"), HTTPD_FILE_OK);
    CHECK(!strcmp(f.path, "/home/alice/public_html/index.html"));
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    CHECK_EQ(find("/"), HTTPD_FILE_OK);
    CHECK(!strcmp(f.path, "/var/www/index.html"));
    CHECK(f.who == &FS_USER);
    CHECK_EQ(find("/~alice"), HTTPD_FILE_DIR);
    CHECK_EQ(find("/~alice/plots"), HTTPD_FILE_DIR);
    CHECK_EQ(fs_mem_write_opens(), 0);
}

TEST(not_there) {
    card_new();
    static const char *const none[] = {
        "/~carol/", "/~root/", "/~nobody/", "/~bob/", "/~bob", "/~alice/missing", "/missing",
        "/~alice/plots/", "/~alice/vlm.json/", "/~alice/vlm.json/x", "/~alice/a%3Ab", "/~alicex/",
        "/~alice/secret", "/home/alice/secret", "/~alice/missing/x",
    };
    for (size_t i = 0; i < sizeof(none) / sizeof(*none); i++) {
        httpd_file_result_t r = find(none[i]);
        if (r != HTTPD_FILE_NONE)
            fprintf(stderr, "%s: %d\n", none[i], (int)r);
        CHECK_EQ(r, HTTPD_FILE_NONE);
    }
    card_no_record = true;
    CHECK_EQ(find("/~alice/"), HTTPD_FILE_NONE);
}

// Decisions 3, 10 and 13, on every part of the way.
TEST(owners_and_modes) {
    card_new();
    const char *t = "/~alice/plots/a.txt";
    static const struct { const char *path; unsigned mode; } way[] = {
        {"/home/alice", 0700}, {"/home/alice/public_html", 0755},
        {"/home/alice/public_html/plots", 0755}, {"/home/alice/public_html/plots/a.txt", 0644},
    };
    for (size_t i = 0; i < 4; i++) {
        refused_with(way[i].path, ALICE_UID, way[i].mode | 020, ALICE_UID, way[i].mode, t);
        refused_with(way[i].path, ALICE_UID, way[i].mode | 002, ALICE_UID, way[i].mode, t);
        refused_with(way[i].path, ALICE_UID, way[i].mode | 01002, ALICE_UID, way[i].mode, t);
        refused_with(way[i].path, BOB_UID, 0755, ALICE_UID, way[i].mode, t);
        refused_with(way[i].path, 0, 0755, ALICE_UID, way[i].mode, t);      // root's: a stray copy
    }
    refused_with("/home/alice/public_html/plots/a.txt", ALICE_UID, 0600, ALICE_UID, 0644, t);
    refused_with("/home/alice/public_html/plots/a.txt", ALICE_UID, 0640, ALICE_UID, 0644, t);
    refused_with("/home/alice/public_html/index.html", ALICE_UID, 0600, ALICE_UID, 0644, "/~alice/");
    // A directory that is refused isn't told of by a redirect either.
    card_own("/home/alice/public_html/plots", ALICE_UID, 0775);
    CHECK_EQ(find("/~alice/plots"), HTTPD_FILE_NONE);
    card_own("/home/alice", ALICE_UID, 0770);
    CHECK_EQ(find("/~alice"), HTTPD_FILE_NONE);
}

// `user del alice`, then `user add alice`: the name is back with another uid, and what the first one
// left behind isn't the second one's.
TEST(a_name_used_again) {
    card_new();
    CHECK_EQ(find("/~alice/"), HTTPD_FILE_OK);
    card_alice = BOB_UID;
    CHECK_EQ(find("/~alice/"), HTTPD_FILE_NONE);
    card_own("/home/alice", BOB_UID, 0700);
    card_own("/home/alice/public_html", BOB_UID, 0755);
    CHECK_EQ(find("/~alice/"), HTTPD_FILE_NONE);        // the page is still the first one's
}

#ifdef SOS_EXT4_TWIN_TEST
// SOS makes no links, but a card written elsewhere can have them: refused in the middle and at the
// end, though the owner is right and nobody else can write them.
TEST(links) {
    card_new();
    card_file("/home/alice/public_html/plots/index.html", "plots", ALICE_UID, 0644);
    static const struct { const char *to, *at, *ask; } link[] = {
        {"/home/alice/public_html/plots", "/home/alice/public_html/dir", "/~alice/dir/a.txt"},
        {"/home/alice/public_html/plots", "/home/alice/public_html/dir2", "/~alice/dir2/"},
        {"/home/alice/secret", "/home/alice/public_html/s.txt", "/~alice/s.txt"},
        {"vlm.json", "/home/alice/public_html/v.json", "/~alice/v.json"},
    };
    for (size_t i = 0; i < sizeof(link) / sizeof(*link); i++) {
        CHECK_EQ(ext4_fsymlink(link[i].to, link[i].at), 0);
        CHECK_EQ(ext4_owner_set(link[i].at, ALICE_UID, ALICE_UID), 0);
        CHECK_EQ(ext4_mode_set(link[i].at, 0755), 0);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_SYSTEM, link[i].at, &st), FS_OK);
        CHECK_EQ(st.kind, FS_KIND_LINK);
        CHECK_EQ(st.uid, ALICE_UID);
        CHECK_EQ(find(link[i].ask), HTTPD_FILE_NONE);
        CHECK(strstr(f.why, "isn't a") != NULL);
    }
}
#endif

TEST(the_systems_directory) {
    card_new();
    refused_with("/var/www/index.html", 0, 0600, 0, 0644, "/");         // decision 9
    refused_with("/var/www/index.html", 0, 0664, 0, 0644, "/");
    refused_with("/var/www/index.html", ALICE_UID, 0644, 0, 0644, "/");
    refused_with("/var/www", 0, 01777, 0, 0755, "/");
    refused_with("/var/www", 0, 0700, 0, 0755, "/");
}

// A path of many directories: a name a call, and nothing of the old card once it is another.
TEST(deep_paths) {
    card_new();
    char path[256] = "/home/alice/public_html", target[256] = "/~alice/";
    for (int i = 0; i < HTTPD_DEPTH_MAX; i++) {
        strcat(path, "/d");
        card_dir(path, ALICE_UID, 0755);
        strcat(target, "d/");
    }
    CHECK_EQ(find(target), HTTPD_FILE_NONE);            // no index.html there
    strcat(path, "/index.html");
    card_file(path, "deep", ALICE_UID, 0644);
    CHECK_EQ(find(target), HTTPD_FILE_OK);
    CHECK_EQ(calls, HTTPD_DEPTH_MAX + 3);               // home, public_html, and index.html
    CHECK(!strcmp(f.path, path));
    httpd_path_t p;
    CHECK_EQ(httpd_path_parse(target, &p), 0);
    for (int i = 0; i < 20; i++)
        CHECK_EQ(httpd_file_find(&p, conf, gzip, &f), HTTPD_FILE_MORE);
    fs_mem_card_change(true);
    CHECK_EQ(httpd_file_find(&p, conf, gzip, &f), HTTPD_FILE_DOWN);
    CHECK_EQ(find(target), HTTPD_FILE_OK);              // from the start again
}

// Past the most directories nothing is looked at; the same depth without a user too.
TEST(too_deep) {
    card_new();
    char target[256] = "/~alice/";
    for (int i = 0; i < HTTPD_DEPTH_MAX; i++)
        strcat(target, "d/");
    strcat(target, "f");
    find(target);
    CHECK(strcmp(f.why, "more than 32 directories deep"));      // looked for, and isn't there
    unsigned stats = fs_mem_calls(FS_MEM_STAT);
    strcat(target, "/");
    CHECK_EQ(find(target), HTTPD_FILE_NONE);
    CHECK(!strcmp(f.why, "more than 32 directories deep"));
    strcat(target, "f");
    CHECK_EQ(find(target), HTTPD_FILE_NONE);
    CHECK_EQ(find(target + 7), HTTPD_FILE_NONE);
    CHECK(!strcmp(f.why, "more than 32 directories deep"));
    CHECK_EQ(calls, 1);
    CHECK_EQ(fs_mem_calls(FS_MEM_STAT), stats);

    // A directory without its '/': the last one that is served is a redirect, the next is not.
    char path[256] = "/home/alice/public_html";
    strcpy(target, "/~alice");
    for (int i = 0; i <= HTTPD_DEPTH_MAX; i++) {
        strcat(path, "/d");
        card_dir(path, ALICE_UID, 0755);
        strcat(target, "/d");
        CHECK_EQ(find(target), i < HTTPD_DEPTH_MAX ? HTTPD_FILE_DIR : HTTPD_FILE_NONE);
    }
    CHECK(!strcmp(f.why, "more than 32 directories deep"));
}

TEST(busy_and_down) {
    card_new();
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, "/home/alice/public_html/vlm.json", FS_O_WRITE), FS_OK);
    httpd_path_t p;
    httpd_path_parse("/~alice/vlm.json", &p);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_BUSY);
    fs_close(&w);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_OK);
    fs_mem_fail(FS_MEM_OPEN, 1, FS_NOMEM);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_DOWN);
    fs_mem_fail(FS_MEM_STAT, 2, FS_NOMEM);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_DOWN);
    fs_mem_fail(FS_MEM_STAT, 1, FS_IO);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_NONE);
    fs_set_card_owners(FS_OWNERS_OTHER);                // a card that isn't adopted
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_NONE);
    fs_set_card_owners(FS_OWNERS_OURS);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_OK);
    fs_unmount();
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_DOWN);
}

static httpd_file_result_t read_at(uint64_t at, size_t n, const char *want) {
    char buf[32];
    size_t got = 99;
    httpd_file_result_t r = httpd_file_read(&f, at, buf, n, &got);
    CHECK_EQ(f.open, r == HTTPD_FILE_OK && at + got < f.size);  // until its last byte or a failure
    if (r == HTTPD_FILE_OK) {
        CHECK_EQ(got, strlen(want));
        CHECK_MEM(buf, want, strlen(want));
    } else {
        CHECK_EQ(got, 0);
    }
    return r;
}

// The handle that found() opened is the one the file is read from: one open, and one more for a
// ".gz" copy. What happens to the name before the first read is seen as before.
TEST(a_file_is_opened_once) {
    const char *path = "/home/alice/public_html/plots/a.txt";
    card_new();
    card_file(path, "plot a", ALICE_UID, 0644);
    for (int k = 0; k < 3; k++) {               // gzip off; on, with no copy; on, with one
        if (k == 2)
            card_file("/home/alice/public_html/plots/a.txt.gz", "zz", ALICE_UID, 0644);
        gzip = k > 0;
        unsigned opens = fs_mem_calls(FS_MEM_OPEN);
        CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
        CHECK_EQ(read_at(0, 4, k == 2 ? "zz" : "plot"), HTTPD_FILE_OK);
        CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) - opens, k == 2 ? 2 : 1);
        httpd_file_close(&f);
    }
    gzip = false;
    // Removed, then replaced, between the look-up and the first read.
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    CHECK_EQ(fs_remove(&card_creds[0], path), FS_OK);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
    card_file(path, "plot a", ALICE_UID, 0644);
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    card_file("/home/alice/public_html/plots/new", "plot b", ALICE_UID, 0644);
    CHECK_EQ(fs_rename(&card_creds[0], "/home/alice/public_html/plots/new", path,
                       FS_RENAME_REPLACE), FS_OK);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
    CHECK_EQ(fs_mem_open_files(), 0);
}

TEST(reading) {
    const char *path = "/home/alice/public_html/plots/a.txt";
    card_new();
    fs_mem_set_time(1000);
    card_file(path, "plot a", ALICE_UID, 0644);
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    CHECK_EQ(read_at(0, 4, "plot"), HTTPD_FILE_OK);
    CHECK_EQ(read_at(4, 32, " a"), HTTPD_FILE_OK);
    CHECK_EQ(read_at(6, 32, ""), HTTPD_FILE_OK);
    CHECK_EQ(read_at(0, 4, "plot"), HTTPD_FILE_OK);
    CHECK_EQ(fs_mem_open_files(), 1);
    // Renamed between two chunks, it is read on.
    CHECK_EQ(fs_rename(&card_creds[0], path, "/home/alice/moved", 0), FS_OK);
    CHECK_EQ(read_at(4, 32, " a"), HTTPD_FILE_OK);
    CHECK_EQ(fs_rename(&card_creds[0], "/home/alice/moved", path, 0), FS_OK);
    // Between two chunks it can be replaced, as a solver does; then it isn't the same file.
    card_file("/home/alice/public_html/plots/new", "plot b", ALICE_UID, 0644);
    CHECK_EQ(fs_rename(&card_creds[0], "/home/alice/public_html/plots/new", path,
                       FS_RENAME_REPLACE), FS_OK);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
    // Taken by a writer while it is open: busy, then the same file again, or not.
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    CHECK_EQ(read_at(0, 4, "plot"), HTTPD_FILE_OK);
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &card_creds[0], path, FS_O_WRITE), FS_OK);
    CHECK_EQ(read_at(4, 1, ""), HTTPD_FILE_BUSY);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(read_at(4, 1, " "), HTTPD_FILE_OK);
    fs_mem_set_time(1001);
    size_t put;
    CHECK_EQ(fs_open(&w, &card_creds[0], path, FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&w, "PLOT", 4, &put), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(read_at(5, 1, ""), HTTPD_FILE_CHANGED);
    // Closed early, by a client that goes.
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    CHECK_EQ(read_at(0, 4, "PLOT"), HTTPD_FILE_OK);
    httpd_file_close(&f);
    httpd_file_close(&f);
    CHECK_EQ(fs_mem_open_files(), 0);
    // Changed in place: another time, and removed. The open handle reads on past a new time, so
    // it is let go of, as when someone takes the file, and the file is opened by its name again.
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    httpd_file_close(&f);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, path, fs_time_s(2000)), FS_OK);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);           // within the same second
    httpd_file_close(&f);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, path, (fs_time_t){ .sec = 2000, .nsec = 1000 }), FS_OK);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
    CHECK_EQ(find("/~alice/plots/a.txt"), HTTPD_FILE_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
    // The same card mounted again is another mount.
    CHECK_EQ(find("/~alice/vlm.json"), HTTPD_FILE_OK);
    fs_mem_card_change(true);
    CHECK_EQ(read_at(0, 4, ""), HTTPD_FILE_CHANGED);
}

TEST(long_paths) {
    card_new();
    char t[HTTPD_PATH_MAX + 16] = "/~alice/";
    memset(t + 8, 'x', HTTPD_PATH_MAX);
    t[8 + HTTPD_PATH_MAX] = '\0';
    CHECK_EQ(find(t), HTTPD_FILE_NONE);
    card_dir(f.path, ALICE_UID, 0755);                  // it kept the whole path
    CHECK_EQ(find(t), HTTPD_FILE_DIR);
    strcat(t, "/");
    CHECK_EQ(find(t), HTTPD_FILE_NONE);
    card_file(f.path, "long", ALICE_UID, 0644);         // its index.html
    CHECK_EQ(find(t), HTTPD_FILE_OK);
}

TEST(types) {
    CHECK(!strcmp(type_of("/a/b.html"), "text/html; charset=utf-8"));
    CHECK(!strcmp(type_of("/a/b.JSON"), "application/json"));
    CHECK(!strcmp(type_of("/a/plotly.min.js"), "text/javascript; charset=utf-8"));
    CHECK(!strcmp(type_of("/a.html/b"), "application/octet-stream"));
    CHECK(!strcmp(type_of("/a/b.htmlx"), "application/octet-stream"));
    CHECK(!strcmp(type_of("/a/b.ht"), "application/octet-stream"));
    CHECK(!strcmp(type_of("/a/b."), "application/octet-stream"));
}

TEST(another_userdir) {
    static httpd_conf_t c;
    unsigned line;
    card_new();
    CHECK(!httpd_conf_parse("userdir www", 11, &c, &line));
    conf = &c;
    CHECK_EQ(find("/~alice/vlm.json"), HTTPD_FILE_NONE);
    card_dir("/home/alice/www", ALICE_UID, 0755);
    card_file("/home/alice/www/a.txt", "w", ALICE_UID, 0644);
    CHECK_EQ(find("/~alice/a.txt"), HTTPD_FILE_OK);
    CHECK(!strcmp(f.path, "/home/alice/www/a.txt"));
    card_own("/home/alice/www", ALICE_UID, 0775);       // the same rules hold for it
    CHECK_EQ(find("/~alice/a.txt"), HTTPD_FILE_NONE);
    CHECK_EQ(find("/"), HTTPD_FILE_OK);                 // and /var/www is where it was
    conf = &httpd_conf_defaults;
}

// The ".gz" copy, or the file itself when the copy may not be served.
static bool plain_served(void) {
    return find("/~alice/vlm.json") == HTTPD_FILE_OK && !f.gz && f.size == 7 &&
           !strcmp(f.path, "/home/alice/public_html/vlm.json");
}
TEST(gz_copies) {
#define GZ "/home/alice/public_html/vlm.json.gz"
    card_new();
    gzip = true;
    CHECK(plain_served() && !f.why);
    fs_mem_set_time(1000);                              // made later than the file
    card_file(GZ, "packed", ALICE_UID, 0644);
    CHECK_EQ(find("/~alice/vlm.json"), HTTPD_FILE_OK);
    CHECK(f.gz && f.size == 6 && !strcmp(f.path, GZ) && !f.why);
    CHECK_EQ(httpd_file_plain(&f), strlen(GZ) - 3);
    char b[8];
    size_t got;
    CHECK_EQ(httpd_file_read(&f, 0, b, sizeof(b), &got), HTTPD_FILE_OK);
    CHECK(got == 6 && !memcmp(b, "packed", 6));
    httpd_file_close(&f);
    gzip = false;
    CHECK(plain_served());
    gzip = true;
    // Every rule holds for the copy, and refusing it doesn't take the file away.
    card_own(GZ, ALICE_UID, 0664);
    CHECK(plain_served() && f.why);
    card_own(GZ, ALICE_UID, 0600);
    CHECK(plain_served() && f.why);
    card_own(GZ, BOB_UID, 0644);
    CHECK(plain_served() && f.why);
    // What is read after such a look is the file.
    CHECK_EQ(httpd_file_read(&f, 0, b, sizeof(b), &got), HTTPD_FILE_OK);
    CHECK(got == 7 && !memcmp(b, "{\"a\":1}", 7));
    httpd_file_close(&f);
    card_own(GZ, ALICE_UID, 0644);
    fs_file_t w;                                        // someone writes it
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, GZ, FS_O_WRITE), FS_OK);
    httpd_path_t p;
    CHECK_EQ(httpd_path_parse("/~alice/vlm.json", &p), 0);
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_OK);
    CHECK(!f.gz && f.why);
    CHECK_EQ(httpd_file_read(&f, 0, b, sizeof(b), &got), HTTPD_FILE_OK);
    CHECK(got == 7 && !memcmp(b, "{\"a\":1}", 7));       // the file, by all that was kept of it
    httpd_file_close(&f);
    CHECK_EQ(fs_close(&w), FS_OK);
    // No memory at the look at the copy: said as it is, not as a plain file.
    CHECK_EQ(httpd_path_parse("/~alice/vlm.json", &p), 0);
    for (int i = 0; i < 3; i++)
        CHECK_EQ(httpd_file_find(&p, conf, gzip, &f), HTTPD_FILE_MORE);
    CHECK(strstr(f.path, ".gz") != NULL);
    fs_mem_fail(FS_MEM_STAT, 1, FS_NOMEM);
    CHECK_EQ(httpd_file_find(&p, conf, gzip, &f), HTTPD_FILE_DOWN);
    fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
    // Another copy put in its place while it is sent.
    CHECK_EQ(find_all(&p, &f), HTTPD_FILE_OK);
    CHECK_EQ(httpd_file_read(&f, 0, b, 3, &got), HTTPD_FILE_OK);
    card_file("/home/alice/new", "PACKED", ALICE_UID, 0644);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/home/alice/new", GZ, FS_RENAME_REPLACE), FS_OK);
    CHECK_EQ(httpd_file_read(&f, 3, b, 3, &got), HTTPD_FILE_CHANGED);
    CHECK(!f.open);
    // The copy alone publishes nothing, and neither does it for a file that is taken off the web.
    card_own("/home/alice/public_html/vlm.json", ALICE_UID, 0600);
    CHECK_EQ(find("/~alice/vlm.json"), HTTPD_FILE_NONE);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/home/alice/public_html/vlm.json"), FS_OK);
    CHECK_EQ(find("/~alice/vlm.json"), HTTPD_FILE_NONE);
    CHECK_EQ(find("/~alice/vlm.json.gz"), HTTPD_FILE_OK);       // asked for by its name
    CHECK(!f.gz);
    CHECK_EQ(fs_remove(&FS_SYSTEM, GZ), FS_OK);
    card_file("/home/alice/public_html/vlm.json", "{\"a\":1}", ALICE_UID, 0644);
    card_dir(GZ, ALICE_UID, 0755);
    CHECK(plain_served() && f.why);
    // A directory's page, and the system's.
    card_file("/home/alice/public_html/index.html.gz", "ix", ALICE_UID, 0644);
    card_file("/var/www/index.html.gz", "sys", 0, 0644);
    CHECK_EQ(find("/~alice/"), HTTPD_FILE_OK);
    CHECK(f.gz && f.size == 2);
    CHECK_EQ(find("/"), HTTPD_FILE_OK);
    CHECK(f.gz && f.size == 3);
    card_own("/var/www/index.html.gz", ALICE_UID, 0644);
    CHECK_EQ(find("/"), HTTPD_FILE_OK);
    CHECK(!f.gz && f.size == 6);
    // The card goes before the copy is looked at.
    CHECK_EQ(httpd_path_parse("/", &p), 0);
    for (int i = 0; i < 2; i++)
        CHECK_EQ(httpd_file_find(&p, conf, gzip, &f), HTTPD_FILE_MORE);
    CHECK(strstr(f.path, ".gz") != NULL);
    fs_unmount();
    CHECK_EQ(httpd_file_find(&p, conf, gzip, &f), HTTPD_FILE_DOWN);
    gzip = false;
}

TEST_MAIN(
    RUN(a_file_is_opened_once);
    RUN(served);
    RUN(not_there);
    RUN(owners_and_modes);
    RUN(a_name_used_again);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(links);
#endif
    RUN(the_systems_directory);
    RUN(deep_paths);
    RUN(too_deep);
    RUN(busy_and_down);
    RUN(reading);
    RUN(long_paths);
    RUN(types);
    RUN(another_userdir);
    RUN(gz_copies);
)
