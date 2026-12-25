// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_conn.c: one connection to the web server, over a transport and a
// clock of the test's, with the real file, path and request code behind it.

#include "test.h"

#include "httpd/httpd_conn.h"
#include "httpd_card.h"

#define MS 1000u
#define SEC 1000000u

// The transport: what the client has sent, and what it was sent.
static struct {
    httpd_io_state_t state;
    const char *in;
    size_t in_at, in_max;               // in_max: bytes given a read
    bool eof, discarded, finished, aborted;
    char out[8192];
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
                        .stats = &stats};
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
)
