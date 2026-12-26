// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_conn.c: one connection to the web server, over a transport and a
// clock of the test's, with the real file, path and request code behind it.

#include "test.h"

#include "httpd/httpd_conn.h"
#include "httpd_card.h"
#include "httpd_heap.h"

#define MS 1000u
#define SEC 1000000u

// The transport: what the client has sent, and what it was sent.
static struct {
    httpd_io_state_t state;
    const char *in;
    size_t in_at, in_max;               // in_max: bytes given a read
    bool eof, discarded, finished, aborted;
    char out[400000];
    size_t out_len, room, acked;        // room: bytes write() still takes
    bool ack_all;                       // everything is acknowledged at once
    int finish_fails;
    size_t part;                        // room() gives this much when there isn't room for all
    bool write_fails;                   // though room() is true: lwIP is out of memory
} io;

static httpd_io_state_t io_poll(void *a) { (void)a; return io.state; }
static int io_read(void *a, uint8_t *buf, size_t n) {
    (void)a;
    CHECK(!io.discarded);
    size_t left = strlen(io.in) - io.in_at;
    if (!left)
        return io.eof ? -1 : 0;
    if (n > left)
        n = left;
    if (n > io.in_max)
        n = io.in_max;
    memcpy(buf, io.in + io.in_at, n);
    io.in_at += n;
    return (int)n;
}
static void io_discard(void *a) { (void)a; io.discarded = true; }
static size_t io_room(void *a, size_t n) {
    (void)a;
    return n <= io.room ? n : io.part && io.part <= io.room ? io.part : 0;
}
static bool io_write(void *a, const uint8_t *buf, size_t n) {
    (void)a;
    CHECK(!io.finished && !io.aborted);
    if (n > io.room || io.write_fails)
        return false;
    CHECK(io.out_len + n < sizeof(io.out));
    memcpy(io.out + io.out_len, buf, n);
    io.out_len += n;
    io.room -= n;
    if (io.ack_all)
        io.acked = io.out_len;
    return true;
}
static bool io_drained(void *a) { (void)a; return io.acked == io.out_len; }
static uint32_t io_acked(void *a) { (void)a; return (uint32_t)io.acked; }
static bool io_finish(void *a) {
    (void)a;
    if (io.finish_fails && io.finish_fails--)
        return false;
    io.finished = true;
    return true;
}
static void io_abort(void *a) { (void)a; io.aborted = true; }
static const httpd_io_t IO = {io_poll, io_read, io_discard, io_room, io_write, io_drained, io_acked,
                              io_finish, io_abort};

static httpd_conn_t c;
static http_req_t req;
static httpd_file_t file;
static httpd_stats_t stats;
static uint8_t chunk[HTTPD_CHUNK_MIN];
static httpd_env_t env;
static uint64_t now;
static httpd_conf_t rules;

// The clock within a pass: it stands still, but for what the card is said to take for a name.
static uint64_t name_us;
static uint64_t test_clock(void) {
    return now + fs_mem_calls(FS_MEM_READDIR) * name_us;
}

static void start(const char *in) {
    card_new();
    memset(&io, 0, sizeof(io));
    memset(&stats, 0, sizeof(stats));
    io.state = HTTPD_IO_READY;
    io.in = in;
    io.in_max = 7;
    io.room = sizeof(io.out);
    io.ack_all = true;
    now = 5 * SEC;
    env = (httpd_env_t){.hostname = "sos", .conf = &rules, .chunk = chunk, .chunk_size = sizeof(chunk),
                        .stats = &stats, .clock = test_clock};
    httpd_conn_start(&c, &IO, NULL, &req, &file, now);
}

// One pass of the loop.
static bool one_pass(void) {
    env.card = true;
    env.again = false;
    env.due = UINT64_MAX;
    memset(chunk, 0xA5, sizeof(chunk));                 // nothing may live in it between steps
    bool on = httpd_conn_step(&c, &env, now);
    CHECK(fs_mem_open_files() <= on);                   // the file it sends, and none once over
    CHECK(on == (c.io != NULL));
    if (on)
        CHECK(env.again || env.due > now);              // never a connection nobody comes back to
    return on;
}

// One pass, `us` later, and those that the look-up of a file takes after it, a name each: false
// when the connection is over.
static int looks;                       // of those, the last time
static bool pass(uint64_t us) {
    now += us;
    bool on = one_pass();
    for (looks = 0; on && file.step && looks < 200; looks++) {
        CHECK(env.again && !io.out_len);
        on = one_pass();
    }
    return on;
}

static void run(void) {
    for (int i = 0; i < 50 && !io.finished && pass(MS); i++)
        ;
    io.out[io.out_len] = '\0';
}

static const char *body(void) {
    const char *b = strstr(io.out, "\r\n\r\n");
    return b ? b + 4 : "(no head)";
}

// A GET with the right Host: the whole answer is in io.out after it.
static void get(const char *target) {
    static char s[2100];
    snprintf(s, sizeof(s), "GET %s HTTP/1.1\r\nHost: sos\r\n\r\n", target);
    start(s);
    run();
}

static bool starts(const char *with) {
    if (strncmp(io.out, with, strlen(with))) {
        fprintf(stderr, "got: %.60s\n", io.out);
        return false;
    }
    return true;
}

// The client closes: the connection ends quietly.
static void ends_well(void) {
    CHECK(io.finished && !io.aborted);
    CHECK(pass(MS));
    io.state = HTTPD_IO_CLOSED;
    CHECK(!pass(MS));
    CHECK_EQ(stats.cut, 0);
}

TEST(a_file) {
    get("/~alice/vlm.json");
    CHECK(!strcmp(io.out, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 7\r\n"
                          "Connection: close\r\nX-Content-Type-Options: nosniff\r\n"
                          "Cache-Control: no-cache\r\n\r\n{\"a\":1}"));
    CHECK_EQ(stats.ok, 1);
    CHECK_EQ(stats.bytes, 7);
    ends_well();
    get("/~alice/?f=vlm.json");
    CHECK(starts("HTTP/1.1 200 OK\r\nContent-Type: text/html"));
    CHECK(!strstr(io.out, "Cache-Control"));
    CHECK(!strcmp(body(), "alice's"));
    ends_well();
}

static void with_rules(const char *text) {
    unsigned line;
    CHECK(!httpd_conf_parse(text, strlen(text), &rules, &line));
}

TEST(rules_file) {
    with_rules("type .json text/x-mine\nheader *.json X-A: 1\nheader index* Cache-Control: max-age=60\n"
               "host sos.lan\n");
    get("/~alice/vlm.json");
    CHECK(!strcmp(io.out, "HTTP/1.1 200 OK\r\nContent-Type: text/x-mine\r\nContent-Length: 7\r\n"
                          "Connection: close\r\nX-Content-Type-Options: nosniff\r\n"
                          "Cache-Control: no-cache\r\nX-A: 1\r\n\r\n{\"a\":1}"));   // by its name
    get("/~alice/");
    CHECK(strstr(io.out, "Cache-Control: max-age=60\r\n") != NULL);
    get("/~alice/no.json");                             // a file's headers, not a refusal's
    CHECK(starts("HTTP/1.1 404 ") && !strstr(io.out, "X-A"));
    start("GET /~alice/vlm.json HTTP/1.1\r\nHost: SOS.lan:80\r\n\r\n");
    run();
    CHECK(starts("HTTP/1.1 200 "));
    // A rule's Cache-Control takes the built-in one's place.
    with_rules("header *.json cache-control: max-age=5\n");
    get("/~alice/vlm.json");
    CHECK(strstr(io.out, "cache-control: max-age=5\r\n") && !strstr(io.out, "no-cache"));
    // The longest rules there can be still make a head that fits.
    char text[HTTPD_CONF_TEXT_MAX + 20];
    memset(text, 'v', sizeof(text));
    memcpy(text, "header * X: ", 12);
    text[12 + HTTPD_CONF_TEXT_MAX - 5] = '\0';
    with_rules(text);
    get("/~alice/vlm.json");
    CHECK(starts("HTTP/1.1 200 ") && !strcmp(body(), "{\"a\":1}"));
    rules = httpd_conf_defaults;
}

static void ask(const char *method, const char *accept) {
    static char s[300];
    snprintf(s, sizeof(s), "%s /~alice/vlm.json HTTP/1.1\r\nHost: sos\r\n%s\r\n", method, accept);
    start(s);
    card_file("/home/alice/public_html/vlm.json.gz", "gz", ALICE_UID, 0644);
    run();
}

TEST(gzip_copies) {
    with_rules("gzip on\nheader *.json X-A: 1\nheader *.gz X-No: 1\n");
    ask("GET", "Accept-Encoding: gzip, deflate\r\n");
    CHECK(!strcmp(io.out, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\n"
                          "Connection: close\r\nX-Content-Type-Options: nosniff\r\n"
                          "Cache-Control: no-cache\r\nVary: Accept-Encoding\r\n"
                          "Content-Encoding: gzip\r\nX-A: 1\r\n\r\ngz"));
    ends_well();
    ask("HEAD", "Accept-Encoding: gzip\r\n");
    CHECK(strstr(io.out, "Content-Length: 2\r\n") && strstr(io.out, "Content-Encoding: gzip\r\n"));
    CHECK(!strcmp(body(), ""));
    ask("GET", "");
    CHECK(strstr(io.out, "Vary: Accept-Encoding\r\n") && !strstr(io.out, "Content-Encoding"));
    CHECK(!strcmp(body(), "{\"a\":1}"));
    ask("GET", "Accept-Encoding: gzip;q=0\r\n");
    CHECK(!strcmp(body(), "{\"a\":1}"));
    rules = httpd_conf_defaults;                        // off, as it is without a file
    ask("GET", "Accept-Encoding: gzip\r\n");
    CHECK(!strcmp(body(), "{\"a\":1}") && !strstr(io.out, "Vary"));
}

// --- directory listings (§6.1) ---------------------------------------------------------------------

#define PLOTS "/home/alice/public_html/plots"

static void many(int n);

static void listing_get(const char *method, const char *target) {
    static char s[2100];
    snprintf(s, sizeof(s), "%s %s HTTP/1.1\r\nHost: sos\r\n\r\n", method, target);
    start(s);
}

static void run_long(void) {
    for (int i = 0; i < 3000 && !io.finished && pass(MS); i++)
        ;
    io.out[io.out_len] = '\0';
}

TEST(listing_off) {
    get("/~alice/plots/");
    static char was[600];
    strcpy(was, io.out);
    CHECK(starts("HTTP/1.1 404 "));
    get("/~alice/missing");
    CHECK(!strcmp(io.out, was));
    with_rules("listings off\n");
    get("/~alice/plots/");
    CHECK(!strcmp(io.out, was));
    CHECK_EQ(fs_mem_calls(FS_MEM_OPENDIR), 0);
    rules = httpd_conf_defaults;
}

TEST(a_listing) {
    with_rules("listings on\nheader * X-A: 1\n");
    listing_get("GET", "/~alice/plots/?x");
    card_dir(PLOTS "/more", ALICE_UID, 0700);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, PLOTS "/a.txt", fs_time_s(1000000000)), FS_OK);
    run();
    CHECK(starts("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Connection: close\r\nX-Content-Type-Options: nosniff\r\n"
                 "Cache-Control: no-cache\r\n\r\n<!DOCTYPE html>"));
    CHECK(strstr(body(), "<h1>/~alice/plots/</h1>") && strstr(body(), "href=\"../\""));
    CHECK(strstr(body(), "<a href=\"./a.txt\">a.txt</a></td><td>6</td><td>2001-09-09 01:46 UTC</td>"));
    CHECK(strstr(body(), "<a href=\"./more/\">more/</a></td><td></td>") != NULL);
    CHECK(!strcmp(io.out + io.out_len - 8, "</html>\n"));
    CHECK(!strstr(io.out, "<script"));
    CHECK_EQ(stats.ok, 1);
    CHECK_EQ(stats.bytes, strlen(body()));
    CHECK_EQ(heap_blocks, 0);                           // as soon as it is made
    ends_well();
    static char head[600];
    snprintf(head, sizeof(head), "%.*s", (int)(body() - io.out), io.out);
    listing_get("HEAD", "/~alice/plots/");
    run();
    CHECK(!strcmp(io.out, head));
    CHECK_EQ(heap_blocks, 0);
    ends_well();
    get("/~alice/plots");                               // the redirect as ever
    CHECK(starts("HTTP/1.1 301 "));
    get("/~alice/");                                    // and the page there is
    CHECK(!strcmp(body(), "alice's"));
    rules = httpd_conf_defaults;
}

// Every link in the page is given something, and what is given nothing isn't in it.
static int follow_all(const char *base) {
    static char page[60000];
    CHECK(io.out_len < sizeof(page));
    strcpy(page, body());
    int n = 0;
    for (char *s = page; (s = strstr(s, "href=\"./")) != NULL; n++) {
        s += 8;
        char target[1200];
        snprintf(target, sizeof(target), "%s%.*s", base, (int)strcspn(s, "\""), s);
        size_t len = strlen(target);
        if (target[len - 1] == '/')
            target[len - 1] = '\0';                     // as a directory without its page: a 301
        httpd_path_t p;
        static httpd_file_t f;
        f.step = 0;
        CHECK_EQ(httpd_path_parse(target, &p), 0);
        httpd_file_result_t r;
        while ((r = httpd_file_find(&p, &rules, false, &f)) == HTTPD_FILE_MORE)
            ;
        if (r != HTTPD_FILE_OK && r != HTTPD_FILE_DIR)
            fprintf(stderr, "listed and not served: %s (%s)\n", target, f.why);
        CHECK(r == HTTPD_FILE_OK || r == HTTPD_FILE_DIR);
        httpd_file_close(&f);
    }
    return n;
}

TEST(listed_is_served) {
    with_rules("listings on\n");
    listing_get("GET", "/~alice/plots/");
    static const char *const good[] = {"<i>&\"'.txt", "a b?c#d%25", "javascript:x", "~bob", "caf\xC3\xA9",
                                       "\xFF", "a.txt.gz"};
    for (size_t i = 0; i < sizeof(good) / sizeof(*good); i++) {
        char path[300];
        snprintf(path, sizeof(path), PLOTS "/%s", good[i]);
        card_file(path, "x", ALICE_UID, 0644);
    }
    card_file(PLOTS "/.hidden", "x", ALICE_UID, 0644);
    card_file(PLOTS "/NO-private", "x", ALICE_UID, 0600);
    card_file(PLOTS "/NO-bobs", "x", BOB_UID, 0644);
    card_file(PLOTS "/NO-group", "x", ALICE_UID, 0664);
    card_file(PLOTS "/NO-others", "x", ALICE_UID, 0646);
    card_dir(PLOTS "/NO-roots", 0, 0755);
    card_dir(PLOTS "/NO-open", ALICE_UID, 0777);
    card_file(PLOTS "/NO-unreadable", "x", ALICE_UID, 0044);
    card_file(PLOTS "/NO-\x01", "x", ALICE_UID, 0644);
    card_file(PLOTS "/NO-\x7F", "x", ALICE_UID, 0644);
    card_dir(PLOTS "/closed", ALICE_UID, 0711);
    run();
    CHECK(starts("HTTP/1.1 200 "));
    CHECK(!strstr(body(), "NO-") && !strstr(body(), "hidden") && !strstr(body(), "<i>"));
    CHECK_EQ(follow_all("/~alice/plots/"), 9);          // those, a.txt and closed
    // At the top of /var/www a name with a '~' would be a user's.
    listing_get("GET", "/");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/www/index.html"), FS_OK);
    card_file("/var/www/~alice", "x", 0, 0644);
    card_file("/var/www/b~", "x", 0, 0644);
    card_file("/var/www/NO", "x", ALICE_UID, 0644);
    run();
    CHECK(starts("HTTP/1.1 200 "));
    CHECK(!strstr(body(), "../"));
    CHECK_EQ(follow_all("/"), 1);
    // Paths at the limits: the longest that is served, and the deepest.
    char target[600] = "/~alice/", path[600] = "/home/alice/public_html", name[260];
    listing_get("GET", target);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/home/alice/public_html/index.html"), FS_OK);
    memset(name, 'd', 100);
    name[100] = '\0';
    for (int i = 0; i < 2; i++) {
        strcat(strcat(path, "/"), name);
        strcat(strcat(target, name), "/");
        card_dir(path, ALICE_UID, 0755);
    }
    size_t at = strlen(path);
    for (int n = 52; n <= 55; n++) {                    // 201 before the name's own '/'
        memset(name, 'f', (size_t)n);
        name[n] = '\0';
        path[at] = '\0';
        strcat(strcat(path, "/"), name);
        card_file(path, "x", ALICE_UID, 0644);
    }
    io.in = NULL;
    static char s[900];
    snprintf(s, sizeof(s), "GET %s HTTP/1.1\r\nHost: sos\r\n\r\n", target);
    io.in = s;
    run();
    CHECK(starts("HTTP/1.1 200 "));
    CHECK_EQ(follow_all(target), 2);                    // 254 and 255 bytes
    strcpy(target, "/~alice/");
    strcpy(path, "/home/alice/public_html");
    listing_get("GET", target);
    for (int i = 0; i < HTTPD_DEPTH_MAX; i++) {
        strcat(path, "/d");
        strcat(target, "d/");
        card_dir(path, ALICE_UID, 0755);
    }
    at = strlen(path);
    strcat(path, "/NO");
    card_dir(path, ALICE_UID, 0755);
    strcpy(path + at, "/f");
    card_file(path, "x", ALICE_UID, 0644);
    snprintf(s, sizeof(s), "GET %s HTTP/1.1\r\nHost: sos\r\n\r\n", target);
    io.in = s;
    run();
    CHECK(starts("HTTP/1.1 200 ") && !strstr(body(), "NO"));
    CHECK_EQ(follow_all(target), 1);
    rules = httpd_conf_defaults;
}

// An index.html that is there and isn't served, and a directory others can't read: the one 404.
TEST(where_no_list_goes) {
    get("/~alice/missing");
    static char was[600];
    strcpy(was, io.out);
    with_rules("listings on\n");
    for (int k = 0; k < 6; k++) {
        listing_get("GET", "/~alice/plots/");
        if (k == 0)
            card_file(PLOTS "/index.html", "x", ALICE_UID, 0600);
        else if (k == 1)
            card_file(PLOTS "/index.html", "x", BOB_UID, 0644);
        else if (k == 2)
            card_file(PLOTS "/index.html", "x", ALICE_UID, 0666);
        else if (k == 3)
            card_dir(PLOTS "/index.html", ALICE_UID, 0755);
        else if (k == 4)
            card_own(PLOTS, ALICE_UID, 0711);
        else
            card_own(PLOTS, ALICE_UID, 0775);
        run();
        CHECK(!strcmp(io.out, was));
        CHECK_EQ(fs_mem_calls(FS_MEM_OPENDIR), 0);
    }
    listing_get("GET", "/~alice/plots/a.txt");
    card_own(PLOTS, ALICE_UID, 0711);                   // its files are served as before
    run();
    CHECK(!strcmp(body(), "plot a"));
    get("/~alice/plots/none/");
    CHECK(!strcmp(io.out, was));
    get("/~bob/");
    CHECK(!strcmp(io.out, was));
    rules = httpd_conf_defaults;
}

// The owner puts another directory in its place, or closes it, after index.html was looked for.
TEST(another_directory_meanwhile) {
    static httpd_file_t f;
    httpd_path_t p;
    with_rules("listings on\n");
    CHECK_EQ(httpd_path_parse("/~alice/plots/", &p), 0);
    for (int k = 0; k < 4; k++) {
        card_new();
        card_dir("/home/alice/private", ALICE_UID, 0700);
        f.step = 0;
        while (f.step == 0 || !strstr(f.path, "plots/index.html"))
            CHECK_EQ(httpd_file_find(&p, &rules, false, &f), HTTPD_FILE_MORE);
        CHECK_EQ(httpd_file_find(&p, &rules, false, &f), HTTPD_FILE_MORE);      // there is none
        if (k == 1) {
            CHECK_EQ(fs_rename(&FS_SYSTEM, PLOTS, "/home/alice/was", 0), FS_OK);
            CHECK_EQ(fs_rename(&FS_SYSTEM, "/home/alice/private", PLOTS, 0), FS_OK);
        } else if (k == 2) {
            card_own(PLOTS, ALICE_UID, 0700);
        } else if (k == 3) {
            card_own(PLOTS, ALICE_UID, 0777);
        }
        CHECK_EQ(httpd_file_find(&p, &rules, false, &f), k ? HTTPD_FILE_NONE : HTTPD_FILE_LIST);
        httpd_file_close(&f);
        CHECK_EQ(heap_blocks, 0);
    }
    // index.html that can't be asked about isn't one that isn't there.
    listing_get("GET", "/~alice/plots/");
    for (int i = 0; i < 20 && !strstr(file.path, "plots/index.html"); i++)
        CHECK(one_pass());
    fs_mem_fail(FS_MEM_STAT, 1, FS_IO);
    run();
    fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
    CHECK(starts("HTTP/1.1 404 "));
    listing_get("GET", "/");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/www/index.html"), FS_OK);
    card_own("/var/www", 0, 0744);                      // "nobody" may not look in it
    run();
    CHECK(starts("HTTP/1.1 404 "));
    // The rules go while a list is sent: it ends as it began, and the next is a 404.
    listing_get("GET", "/~alice/plots/");
    many(60);
    while (io.out_len < 600)
        CHECK(pass(MS));
    rules = httpd_conf_defaults;
    run_long();
    CHECK(!strcmp(io.out + io.out_len - 8, "</html>\n"));
    ends_well();
    get("/~alice/plots/");
    CHECK(starts("HTTP/1.1 404 "));
}

static void many(int n) {
    char path[100];
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof(path), PLOTS "/f%04d", i);
        CHECK_EQ(fs_mem_put(path, "x", 1), FS_OK);
        if (i % 2)
            card_own(path, ALICE_UID, 0644);            // the others are root's: read, not shown
    }
}

static int rows(void) {
    int n = 0;
    for (const char *s = body(); (s = strstr(s, "<tr>")) != NULL; s++)
        n++;
    return n;
}

// A few names a pass and one use of the card, up to the limit on what is read.
TEST(a_long_listing) {
    with_rules("listings on\n");
#ifdef SOS_EXT4_TWIN_TEST
    const int files = 99;                               // a thousand take it seconds
#else
    const int files = HTTPD_LIST_MAX - 1;               // and a.txt
#endif
    listing_get("GET", "/~alice/plots/");
    many(files);
    unsigned most = 0;
    for (int i = 0; i < 3000 && !io.finished; i++) {
        unsigned was = fs_mem_calls(FS_MEM_READDIR);
        CHECK(pass(MS));
        unsigned n = fs_mem_calls(FS_MEM_READDIR) - was;
        most = n > most ? n : most;
        CHECK(!n || !env.card);
    }
    CHECK_EQ(most, HTTPD_LIST_STEP);
    io.out[io.out_len] = '\0';
    CHECK_EQ(rows(), files / 2 + 1);
    CHECK(!strstr(body(), "There is more"));
    ends_well();
#ifndef SOS_EXT4_TWIN_TEST
    listing_get("GET", "/~alice/plots/");
    many(HTTPD_LIST_MAX);
    run_long();
    CHECK(rows() >= HTTPD_LIST_MAX / 2 && rows() <= HTTPD_LIST_MAX / 2 + 1);
    CHECK(strstr(body(), "only the first 1000 names were read") != NULL);
    ends_well();
#endif
    // The card is another's in this pass: nothing is read.
    listing_get("GET", "/~alice/plots/");
    many(40);
    while (!io.out_len)
        CHECK(pass(MS));
    unsigned was = fs_mem_calls(FS_MEM_READDIR);
    env.card = env.again = false;
    CHECK(httpd_conn_step(&c, &env, now));
    CHECK(env.again && fs_mem_calls(FS_MEM_READDIR) == was);
    run_long();
    CHECK_EQ(rows(), 21);
    rules = httpd_conf_defaults;
}

// Names that each take a read of the card or more: the pass ends once 5 ms have gone by.
TEST(a_slow_card) {
    static const struct {
        uint64_t us;
        unsigned most;
    } t[] = {{1000, 4}, {HTTPD_LIST_US / 2, 2}, {3000, 2}, {HTTPD_LIST_US, 1}, {20000, 1}};
    with_rules("listings on\n");
    for (size_t i = 0; i < sizeof(t) / sizeof(*t); i++) {
        listing_get("GET", "/~alice/plots/");
        many(40);
        name_us = t[i].us;
        unsigned most = 0;
        for (int k = 0; k < 300 && !io.finished; k++) {
            unsigned was = fs_mem_calls(FS_MEM_READDIR);
            CHECK(pass(MS));
            unsigned n = fs_mem_calls(FS_MEM_READDIR) - was;
            most = n > most ? n : most;
        }
        CHECK_EQ(most, t[i].most);
        io.out[io.out_len] = '\0';
        CHECK_EQ(rows(), 21);
        ends_well();
    }
    name_us = 0;
    rules = httpd_conf_defaults;
}

TEST(changed_while_listed) {
    with_rules("listings on\n");
    // Files come and go: the listing ends well, and nobody's remove was refused.
    listing_get("GET", "/~alice/plots/");
    many(100);
    while (io.out_len < 600)
        CHECK(pass(MS));
    CHECK_EQ(fs_remove(&card_creds[0], PLOTS "/f0099"), FS_OK);
    card_file(PLOTS "/later", "x", ALICE_UID, 0644);
    run_long();
    CHECK(!strcmp(io.out + io.out_len - 8, "</html>\n"));
    ends_well();
    // The directory itself goes, the card goes, or a read fails: a reset, never a shorter page.
    for (int k = 0; k < 3; k++) {
        listing_get("GET", "/~alice/plots/");
        many(60);
        while (io.out_len < 600)
            CHECK(pass(MS));
        if (k == 0) {
            char path[100];
            for (int i = 0; i < 60; i++) {
                snprintf(path, sizeof(path), PLOTS "/f%04d", i);
                CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
            }
            CHECK_EQ(fs_remove(&FS_SYSTEM, PLOTS "/a.txt"), FS_OK);
            CHECK_EQ(fs_remove(&FS_SYSTEM, PLOTS), FS_OK);
        } else if (k == 1) {
            fs_unmount();
        } else {
            fs_mem_fail(FS_MEM_READDIR, 1, FS_IO);
        }
        run_long();
        fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
        CHECK(io.aborted && !io.finished && !strstr(io.out, "</html>"));
        CHECK_EQ(stats.cut, 1);
        CHECK_EQ(heap_blocks, 0);
    }
    rules = httpd_conf_defaults;
}

TEST(listing_without_means) {
    with_rules("listings on\n");
    listing_get("GET", "/~alice/plots/");
    heap_none = true;
    run();
    heap_none = false;
    CHECK(starts("HTTP/1.1 503 "));
    ends_well();
    listing_get("GET", "/~alice/plots/");
    fs_mem_fail(FS_MEM_OPENDIR, 1, FS_IO);
    run();
    fs_mem_fail(FS_MEM_OPENDIR, 0, FS_OK);
    CHECK(starts("HTTP/1.1 404 "));
    CHECK_EQ(heap_blocks, 0);
    // Every handle an ordinary user may have is taken: tried for a second, as a busy file is.
    static fs_dir_t d[FS_HANDLES];
    listing_get("GET", "/~alice/plots/");
    int n = 0;
    while (n < FS_HANDLES && fs_opendir(&d[n], &card_creds[0], "/home/alice") == FS_OK)
        n++;
    CHECK(n > 0 && n < FS_HANDLES);
    for (int i = 0; i < 300 && !io.finished; i++)
        CHECK(pass(20 * MS));
    CHECK(starts("HTTP/1.1 503 "));
    CHECK_EQ(heap_blocks, 0);
    for (int i = 0; i < n; i++)
        fs_closedir(&d[i]);
    rules = httpd_conf_defaults;
}

TEST(slow_readers_of_a_list) {
    with_rules("listings on\n");
    listing_get("GET", "/~alice/plots/");
    many(100);
    io.ack_all = false;
    io.room = 2000;                                     // and it takes no more
    while (io.out_len < 1000)
        CHECK(pass(MS));
    for (int i = 0; i < 14; i++)
        CHECK(pass(SEC));
    CHECK(!pass(2 * SEC));
    CHECK(io.aborted);
    CHECK_EQ(heap_blocks, 0);
    // A little at a time: the whole has its limit too, longer by what was sent.
    listing_get("GET", "/~alice/plots/");
    many(100);
    while (!io.out_len)
        CHECK(pass(MS));                                // the head
    io.part = 100;
    uint64_t began = now;
    bool on = true;
    while (on && now - began < 200 * SEC) {
        io.room = 100;
        on = pass(SEC);
    }
    CHECK(!on && io.aborted);
    CHECK(now - began >= HTTPD_TOTAL_US && now - began < HTTPD_TOTAL_US + 5 * SEC);
    CHECK_EQ(heap_blocks, 0);
#ifndef SOS_EXT4_TWIN_TEST
    // 1,000 bytes a second: the limit moves on by one for each 8 KB, some 3 s in all.
    listing_get("GET", "/~alice/plots/");
    many(HTTPD_LIST_MAX);
    while (!io.out_len)
        CHECK(pass(MS));
    io.part = 100;
    began = now;
    for (on = true; on && !io.finished;) {
        io.room = 100;
        on = pass(100 * MS);
    }
    CHECK(now - began > HTTPD_TOTAL_US + 2 * SEC);
    CHECK(now - began < HTTPD_TOTAL_US + 10 * SEC);
#endif
    rules = httpd_conf_defaults;
}

TEST(head_requests) {
    start("HEAD /~alice/vlm.json HTTP/1.0\r\n\r\n");
    run();
    CHECK(starts("HTTP/1.1 200 OK\r\n"));
    CHECK(strstr(io.out, "Content-Length: 7\r\n") != NULL);
    CHECK(!strcmp(body(), ""));
    ends_well();
    start("HEAD /missing HTTP/1.0\r\n\r\n");
    run();
    CHECK(starts("HTTP/1.1 404 "));
    CHECK(!strcmp(body(), ""));
    start("HEAD /a b HTTP/1.0\r\n\r\n");
    run();
    CHECK(starts("HTTP/1.1 400 "));
    CHECK(!strcmp(body(), ""));
}

TEST(redirects) {
    get("/~alice/plots?x=1");
    CHECK(starts("HTTP/1.1 301 "));
    CHECK(strstr(io.out, "\r\nLocation: /~alice/plots/?x=1\r\n") != NULL);
    CHECK_EQ(stats.redirected, 1);
    ends_well();
    static char t[2000] = "/~alice?";
    memset(t + 8, 'q', sizeof(t) - 9);
    get(t);                                             // longer than a chunk
    CHECK(starts("HTTP/1.1 414 "));
    ends_well();
}

// Every reason for a 404 gives the same bytes.
TEST(one_404) {
    static char first[512];
    get("/~carol/");
    CHECK(starts("HTTP/1.1 404 Not Found\r\n"));
    strcpy(first, io.out);
    static const char *const same[] = {"/~alice/x", "/~bob/", "/~bob", "/~root/", "/x", "/../x",
                                       "/~alice/plots/", "/~alice/a%3Ab"};
    for (size_t i = 0; i < sizeof(same) / sizeof(*same); i++) {
        get(same[i]);
        CHECK(!strcmp(io.out, first));
    }
    CHECK_EQ(stats.refused, 1);
}

TEST(refusals) {
    start("GET / HTTP/1.1\r\nHost: evil.example\r\n\r\n");
    run();
    CHECK(starts("HTTP/1.1 421 "));
    CHECK(!strcmp(body(), "421 Misdirected Request: use the board's address, or sos\n"));
    CHECK(!strstr(io.out, "evil"));
    ends_well();
    start("POST / HTTP/1.1\r\nHost: sos\r\nContent-Length: 3\r\n\r\nabc");
    run();
    CHECK(starts("HTTP/1.1 405 "));
    CHECK(strstr(io.out, "\r\nAllow: GET, HEAD\r\n") != NULL);
    CHECK(io.discarded);                                // the body is read by nobody
    get("/%zz");
    CHECK(starts("HTTP/1.1 400 "));
    start("GET / HTTP/2.0\r\n\r\n");
    run();
    CHECK(starts("HTTP/1.1 505 "));
}

TEST(no_card_or_memory) {
    get("/~alice/vlm.json");
    start("GET / HTTP/1.0\r\n\r\n");
    fs_unmount();
    run();
    CHECK(starts("HTTP/1.1 503 "));
    CHECK(strstr(io.out, "\r\nRetry-After: 1\r\n") != NULL);
    CHECK_EQ(stats.unavailable, 1);
    ends_well();
    for (int which = 0; which < 2; which++) {
        start("GET / HTTP/1.0\r\n\r\n");
        httpd_conn_start(&c, &IO, NULL, which ? &req : NULL, which ? NULL : &file, now);
        run();
        CHECK(starts("HTTP/1.1 503 "));
        ends_well();
    }
}

// A file larger than a chunk, each in a pass of its own, and only with the card free.
TEST(in_chunks) {
    static char big[4001];
    for (size_t i = 0; i < 4000; i++)
        big[i] = (char)('a' + i % 26);
    start("GET /~alice/big.txt HTTP/1.0\r\n\r\n");
    card_file("/home/alice/public_html/big.txt", big, ALICE_UID, 0644);
    int passes = 0;
    while (!io.finished && passes < 50) {
        CHECK(pass(MS));
        passes++;
    }
    io.out[io.out_len] = '\0';
    CHECK(!strcmp(body(), big));
    CHECK_EQ(stats.bytes, 4000);
    CHECK_EQ(passes, 4);                                // found, then 3 chunks
    ends_well();
    // The card taken by another connection: nothing read, and asked again at once.
    start("GET /~alice/vlm.json HTTP/1.0\r\n\r\n");
    env.card = false;
    env.again = false;
    env.due = UINT64_MAX;
    CHECK(httpd_conn_step(&c, &env, now));
    CHECK(env.again);
    CHECK_EQ(io.out_len, 0);
}

TEST(an_empty_file) {
    start("GET /~alice/empty HTTP/1.0\r\n\r\n");
    card_file("/home/alice/public_html/empty", "", ALICE_UID, 0644);
    run();
    CHECK(strstr(io.out, "Content-Length: 0\r\n") != NULL);
    CHECK(!strcmp(body(), ""));
    ends_well();
}

// The file replaced while it is sent: a client must not take the two halves for one file.
TEST(changed_on_the_way) {
    static char big[4001];
    memset(big, 'x', 4000);
    start("GET /~alice/big.txt HTTP/1.0\r\n\r\n");
    card_file("/home/alice/public_html/big.txt", big, ALICE_UID, 0644);
    card_file("/home/alice/public_html/new", big, ALICE_UID, 0644);
    CHECK(pass(MS) && pass(MS));
    CHECK_EQ(stats.bytes, HTTPD_CHUNK_MIN);
    CHECK_EQ(fs_rename(&card_creds[0], "/home/alice/public_html/new",
                       "/home/alice/public_html/big.txt", FS_RENAME_REPLACE), FS_OK);
    CHECK(!pass(MS));
    CHECK(io.aborted && !io.finished);
    CHECK_EQ(stats.cut, 1);
}

TEST(busy_files) {
    fs_file_t w;
    const char *path = "/home/alice/public_html/vlm.json";
    start("GET /~alice/vlm.json HTTP/1.0\r\n\r\n");     // written, then done with
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, path, FS_O_WRITE), FS_OK);
    CHECK(pass(0));
    CHECK_EQ(looks, 2);                                 // after the home: public_html, the file
    CHECK_EQ(env.due, now + HTTPD_AGAIN_US);
    CHECK_EQ(io.out_len, 0);
    fs_close(&w);
    run();
    CHECK(starts("HTTP/1.1 200 "));
    start("GET /~alice/vlm.json HTTP/1.0\r\n\r\n");     // written for too long
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, path, FS_O_WRITE), FS_OK);
    for (int i = 0; i < 3; i++) {
        CHECK(pass(0));
        now += HTTPD_BUSY_US / 2;
    }
    fs_close(&w);
    run();
    CHECK(starts("HTTP/1.1 503 "));
    ends_well();
}

TEST(slow_heads) {
    start("GET / HT");
    CHECK(pass(MS));
    CHECK_EQ(env.due, now + HTTPD_HEAD_US);             // from its first step
    CHECK(pass(9 * SEC));
    CHECK_EQ(io.out_len, 0);
    CHECK(pass(SEC));
    CHECK(starts("HTTP/1.1 408 "));
    start("GET / HT");                                  // it gives up instead
    io.eof = true;
    CHECK(!pass(MS));
    CHECK(io.aborted);
    start("GET / HTTP/1.0\r\n\r\n");                    // it has only finished sending
    io.eof = true;
    run();
    CHECK(starts("HTTP/1.1 200 "));
    ends_well();
}

TEST(idle_ones_give_way) {
    start("");
    env.crowded = true;
    CHECK(pass(MS));
    CHECK_EQ(env.due, now + HTTPD_IDLE_US);
    CHECK(!pass(SEC));
    CHECK(io.aborted);
    CHECK_EQ(stats.cut, 0);                             // nothing was asked: nothing was cut
    start("G");                                         // one that has begun to ask doesn't
    env.crowded = true;
    CHECK(pass(MS));
    CHECK(pass(5 * SEC));
    start("");                                          // nor does one nobody waits for
    CHECK(pass(5 * SEC));
}

TEST(clients_that_take_nothing) {
    start("GET / HTTP/1.0\r\n\r\n");
    io.ack_all = false;
    CHECK(pass(MS) && pass(MS));                        // found, then sent
    CHECK(io.finished);
    CHECK(pass(14 * SEC));
    CHECK(!pass(2 * SEC));
    CHECK(io.aborted);
    CHECK_EQ(stats.cut, 1);
    // One byte every 10 s keeps it from stalling, not from running out of time.
    start("GET / HTTP/1.0\r\n\r\n");
    io.ack_all = false;
    CHECK(pass(MS));
    int n = 0;
    while (n < 10 && (io.acked++, pass(10 * SEC)))
        n++;
    CHECK_EQ(n, 2);
    CHECK(io.aborted);
    // No room for the head at all, though nothing is waiting to be acknowledged.
    start("GET / HTTP/1.0\r\n\r\n");
    io.room = 0;
    CHECK(pass(MS));
    CHECK_EQ(env.due, now + HTTPD_AGAIN_US);
    CHECK(pass(20 * SEC));
    CHECK(!pass(11 * SEC));
}

TEST(room_comes_back) {
    start("GET /~alice/vlm.json HTTP/1.0\r\n\r\n");
    io.room = 0;
    CHECK(pass(MS) && pass(MS));
    CHECK_EQ(io.out_len, 0);
    io.room = 200;                                      // the head (about 170 bytes), not more
    CHECK(pass(MS));
    io.room = 0;
    CHECK(pass(MS));
    CHECK(env.card);                                    // the card isn't read for nothing
    io.room = 100;
    io.finish_fails = 2;
    run();
    CHECK(!strcmp(body(), "{\"a\":1}"));                // no byte twice, none lost
    ends_well();
}

// room() is true and write() fails, again and again: the stall's limit ends it, though nothing is
// waiting to be acknowledged. Waiting for room isn't the client's fault and has only the total.
TEST(writes_that_never_work) {
    start("GET / HTTP/1.0\r\n\r\n");
    io.write_fails = true;
    CHECK(pass(MS));
    CHECK(pass(14 * SEC));
    CHECK(!pass(2 * SEC));
    CHECK(io.aborted);
    start("GET / HTTP/1.0\r\n\r\n");                    // it works again in time
    io.write_fails = true;
    CHECK(pass(MS));
    CHECK(pass(10 * SEC));
    io.write_fails = false;
    run();
    CHECK(!strcmp(body(), "system"));
    ends_well();
}

// Less room than a chunk: what fits is sent, and the rest after it.
TEST(parts_of_a_chunk) {
    start("GET /~alice/vlm.json HTTP/1.0\r\n\r\n");
    CHECK(pass(MS));                                    // its head
    io.part = io.room = 3;
    CHECK(pass(MS));
    CHECK_EQ(stats.bytes, 3);
    io.room = 3;
    CHECK(pass(MS));
    io.room = 3;
    run();
    CHECK(!strcmp(body(), "{\"a\":1}"));
    ends_well();
}

// A write failed once, then others had the room for long: not this client's stall.
TEST(no_room_after_a_failure) {
    start("GET / HTTP/1.0\r\n\r\n");
    io.write_fails = true;
    CHECK(pass(MS));
    io.write_fails = false;
    io.room = 0;
    CHECK(pass(MS));
    CHECK(pass(20 * SEC));
    io.room = 1000;
    run();
    CHECK(!strcmp(body(), "system"));
}

// A large file has a second more for each 8 KB.
TEST(large_files_have_longer) {
    static char big[40961];
    memset(big, 'x', 40960);
    start("GET /~alice/big.txt HTTP/1.0\r\n\r\n");
    card_file("/home/alice/public_html/big.txt", big, ALICE_UID, 0644);
    CHECK(pass(MS));
    io.room = 0;
    CHECK(pass(34 * SEC));
    CHECK(!pass(2 * SEC));                              // 30 s and 5
    CHECK(io.aborted);
}

// Someone writes the file between two chunks: waited for up to a second, then given up.
TEST(busy_between_chunks) {
    static char big[4001];
    const char *path = "/home/alice/public_html/big.txt";
    for (int quick = 0; quick < 2; quick++) {
        memset(big, 'x', 4000);
        start("GET /~alice/big.txt HTTP/1.0\r\n\r\n");
        card_file(path, big, ALICE_UID, 0644);
        CHECK(pass(MS) && pass(MS));
        fs_file_t w;
        CHECK_EQ(fs_open(&w, &FS_SYSTEM, path, FS_O_WRITE), FS_OK);
        bool on = true;
        for (int i = 0; i < 3 && on; i++) {
            env.card = true;
            env.due = UINT64_MAX;
            on = httpd_conn_step(&c, &env, now);
            CHECK(!on || env.due <= now + HTTPD_AGAIN_US);
            now += quick ? 100 * MS : HTTPD_BUSY_US / 2;
        }
        fs_close(&w);
        CHECK_EQ(on, quick == 1);
        if (!on) {
            CHECK(io.aborted);
            continue;
        }
        run();                                          // opened to write, not written: the same file
        CHECK(!strcmp(body(), big));
        ends_well();
    }
}

TEST(clients_that_never_close) {
    get("/~alice/vlm.json");
    CHECK(pass(MS));
    CHECK(pass(4 * SEC));
    CHECK(!pass(2 * SEC));
    CHECK(io.aborted);
    CHECK_EQ(stats.cut, 0);                             // it had everything
    // The 5 s start when it has everything, not before.
    start("GET / HTTP/1.0\r\n\r\n");
    io.ack_all = false;
    CHECK(pass(MS));
    CHECK(pass(10 * SEC));
    io.acked = io.out_len;
    CHECK(pass(MS));
    CHECK(pass(4 * SEC));
    CHECK(!pass(2 * SEC));
}

TEST(lost_and_opening) {
    start("GET / HTTP/1.0\r\n\r\n");
    io.state = HTTPD_IO_FAILED;
    CHECK(!pass(MS));
    CHECK_EQ(stats.cut, 0);                             // nothing had been read
    start("GET / HT");
    CHECK(pass(MS));
    io.state = HTTPD_IO_FAILED;
    CHECK(!pass(MS));
    CHECK_EQ(stats.cut, 1);
    start("GET / HTTP/1.0\r\n\r\n");                    // a handshake, as TLS will have
    io.state = HTTPD_IO_OPENING;
    CHECK(pass(MS));
    CHECK_EQ(io.in_at, 0);
    io.state = HTTPD_IO_READY;
    run();
    CHECK(starts("HTTP/1.1 200 "));
    start("GET / HTTP/1.0\r\n\r\n");
    io.state = HTTPD_IO_OPENING;
    CHECK(!pass(HTTPD_HEAD_US));
    CHECK(io.aborted);
}

TEST_MAIN(
    rules = httpd_conf_defaults;
    RUN(a_file);
    RUN(head_requests);
    RUN(redirects);
    RUN(one_404);
    RUN(refusals);
    RUN(no_card_or_memory);
    RUN(in_chunks);
    RUN(an_empty_file);
    RUN(changed_on_the_way);
    RUN(busy_files);
    RUN(slow_heads);
    RUN(idle_ones_give_way);
    RUN(clients_that_take_nothing);
    RUN(room_comes_back);
    RUN(writes_that_never_work);
    RUN(parts_of_a_chunk);
    RUN(no_room_after_a_failure);
    RUN(large_files_have_longer);
    RUN(busy_between_chunks);
    RUN(clients_that_never_close);
    RUN(lost_and_opening);
    RUN(rules_file);
    RUN(gzip_copies);
    RUN(listing_off);
    RUN(a_listing);
    RUN(listed_is_served);
    RUN(where_no_list_goes);
    RUN(another_directory_meanwhile);
    RUN(a_long_listing);
    RUN(a_slow_card);
    RUN(changed_while_listed);
    RUN(listing_without_means);
    RUN(slow_readers_of_a_list);
)
