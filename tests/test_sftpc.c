// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sftpc.c, the SFTP client's protocol: against OpenSSH's sftp-server over a socket pair
// (skipped without one), and against scripted answers for what that never sends.

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ssh/sftpc.h"
#include "test.h"

static sftpc_t s;

// --- against sftp-server -----------------------------------------------------------------------------

static int fd = -1;
static pid_t server;
static size_t write_max;
static char dir[256];

static size_t sock_read(void *io, void *buf, size_t len) {
    (void)io;
    ssize_t n = recv(fd, buf, len, MSG_DONTWAIT);
    return n > 0 ? (size_t)n : 0;
}
static size_t sock_write(void *io, const void *buf, size_t len) {
    static unsigned turn;
    (void)io;
    if (write_max && len > write_max)
        len = write_max;
    if (write_max && turn++ % 2)
        return 0;
    ssize_t n = send(fd, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
    return n > 0 ? (size_t)n : 0;
}
static const sftpc_io_t sock = {sock_read, sock_write, NULL};

static sftpc_result_t run(void) {
    sftpc_result_t r;
    for (int idle = 0; (r = sftpc_step(&s, 8)) == SFTPC_BUSY && idle < 200000; idle++)
        usleep(20);
    CHECK(r != SFTPC_BUSY);
    return r;
}

static bool connect_server(void) {
    static const char *const paths[] = {"/usr/lib/ssh/sftp-server", "/usr/lib/openssh/sftp-server",
                                        "/usr/libexec/openssh/sftp-server",
                                        "/usr/libexec/sftp-server"};
    const char *path = NULL;
    for (unsigned i = 0; i < 4 && !path; i++)
        if (!access(paths[i], X_OK))
            path = paths[i];
    if (!path)
        return false;
    const char *tmp = getenv("TMPDIR");
    snprintf(dir, sizeof(dir), "%.200s/sftpc-XXXXXX", tmp ? tmp : "/tmp");
    CHECK(mkdtemp(dir) != NULL);
    int fds[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    server = fork();
    if (!server) {
        dup2(fds[0], 0);
        dup2(fds[0], 1);
        close(fds[1]);
        execl(path, path, "-d", dir, (char *)NULL);
        _exit(127);
    }
    close(fds[0]);
    fd = fds[1];
    sftpc_init(&s, &sock);
    CHECK_EQ(run(), SFTPC_DONE);
    return true;
}

static void disconnect_server(void) {
    close(fd);
    int st;
    waitpid(server, &st, 0);
    CHECK_EQ(rmdir(dir), 0);
}

static uint32_t sum;
static size_t total, fail_at, source_left;

static const char *sink(void *arg, const uint8_t *data, size_t len) {
    (void)arg;
    if (fail_at && total + len > fail_at)
        return "the card is full";
    for (size_t i = 0; i < len; i++)
        sum = sum * 31 + data[i];
    total += len;
    return NULL;
}
static uint8_t pattern(size_t i) { return (uint8_t)(i * 7 + (i >> 9)); }
static const char *source(void *arg, uint8_t *data, size_t len, size_t *got) {
    static const size_t odd[] = {4096, 1, 3000, 4095};
    static unsigned turn;
    (void)arg;
    if (fail_at && total >= fail_at)
        return "the card failed";
    if (len > odd[turn % 4])
        len = odd[turn % 4];
    turn++;
    if (len > source_left)
        len = source_left;
    for (size_t i = 0; i < len; i++)
        data[i] = pattern(total + i);
    total += len;
    source_left -= len;
    *got = len;
    return NULL;
}

static unsigned names, dirs;
static uint64_t seen_size;
static bool each(void *arg, const char *name, const char *line, const sftpc_attrs_t *a) {
    unsigned most = *(unsigned *)arg;
    CHECK(strlen(name) > 100 ? strlen(line) == SFTPC_LINE_MAX : strstr(line, name) != NULL);
    if (SFTPC_IS_DIR(a))
        dirs++;
    if (!strcmp(name, "a file"))
        seen_size = a->size;
    return ++names < most;
}

static void files_come_and_go_whole(void) {
    static const size_t sizes[] = {0, 1, 4096, 4097, 16384, 1000003};
    for (unsigned i = 0; i < 6; i++) {
        write_max = i == 3 ? 5 : 0;
        total = fail_at = 0;
        source_left = sizes[i];
        CHECK(sftpc_put(&s, "a file", source, NULL));
        CHECK_EQ(run(), SFTPC_DONE);
        CHECK_EQ(s.moved, sizes[i]);
        CHECK(sftpc_stat(&s, "a file"));
        CHECK_EQ(run(), SFTPC_DONE);
        CHECK(s.attrs.has_size && s.attrs.size == sizes[i] && !SFTPC_IS_DIR(&s.attrs));
        uint32_t want = 0;
        for (size_t k = 0; k < sizes[i]; k++)
            want = want * 31 + pattern(k);
        total = sum = 0;
        CHECK(sftpc_get(&s, "a file", sink, NULL));
        CHECK_EQ(run(), SFTPC_DONE);
        CHECK_EQ(total, sizes[i]);
        CHECK_EQ(sum, want);
    }
    write_max = 0;
    // The caller's end stops it, and the connection goes on.
    fail_at = 50000;
    total = 0;
    CHECK(sftpc_get(&s, "a file", sink, NULL));
    CHECK_EQ(run(), SFTPC_REFUSED);
    CHECK(!strcmp(sftpc_error(&s), "the card is full"));
    total = 0;
    source_left = 90000;
    CHECK(sftpc_put(&s, "b", source, NULL));
    CHECK_EQ(run(), SFTPC_REFUSED);
    CHECK(!strcmp(sftpc_error(&s), "the card failed"));
    fail_at = 0;
    CHECK(sftpc_remove(&s, "b"));
    CHECK_EQ(run(), SFTPC_DONE);
}

static void directories_and_names(void) {
    CHECK(sftpc_mkdir(&s, "d"));
    CHECK_EQ(run(), SFTPC_DONE);
    unsigned most = 10000;
    names = dirs = 0;
    CHECK(sftpc_list(&s, ".", each, &most));
    CHECK_EQ(run(), SFTPC_DONE);
    CHECK_EQ(names, 4);                     // . .. d and the file
    CHECK_EQ(dirs, 3);
    CHECK_EQ(seen_size, 1000003);
    CHECK(sftpc_rename(&s, "a file", "d/x"));
    CHECK_EQ(run(), SFTPC_DONE);
    CHECK(sftpc_rmdir(&s, "d"));
    CHECK_EQ(run(), SFTPC_REFUSED);
    CHECK(strstr(sftpc_error(&s), "refused by the server"));
    CHECK(sftpc_remove(&s, "d/x"));
    CHECK_EQ(run(), SFTPC_DONE);
    // More names than one answer holds, and than the buffer.
    char path[512];
    for (int i = 0; i < 300; i++) {
        snprintf(path, sizeof(path), "%s/d/%0200d", dir, i);
        int f = open(path, O_CREAT | O_WRONLY, 0600);
        CHECK(f >= 0);
        close(f);
    }
    names = 0;
    CHECK(sftpc_list(&s, "d", each, &most));
    CHECK_EQ(run(), SFTPC_DONE);
    CHECK_EQ(names, 302);
    names = 0;
    most = 7;
    CHECK(sftpc_list(&s, "d", each, &most));
    CHECK_EQ(run(), SFTPC_DONE);
    CHECK_EQ(names, 7);
    for (int i = 0; i < 300; i++) {
        snprintf(path, sizeof(path), "%s/d/%0200d", dir, i);
        unlink(path);
    }
    CHECK(sftpc_rmdir(&s, "d"));
    CHECK_EQ(run(), SFTPC_DONE);
    CHECK(sftpc_realpath(&s, "."));
    CHECK_EQ(run(), SFTPC_DONE);
    CHECK(!strcmp(s.path, dir));
    CHECK(sftpc_get(&s, "none", sink, NULL));
    CHECK_EQ(run(), SFTPC_REFUSED);
    CHECK(!strcmp(sftpc_error(&s), "no such file or directory"));
    CHECK(sftpc_list(&s, "none", each, &most));
    CHECK_EQ(run(), SFTPC_REFUSED);
    CHECK(sftpc_stat(&s, "none"));
    CHECK_EQ(run(), SFTPC_REFUSED);
    if (geteuid()) {
        CHECK(sftpc_put(&s, "/etc/none", source, NULL));
        CHECK_EQ(run(), SFTPC_REFUSED);
        CHECK(!strcmp(sftpc_error(&s), "permission denied"));
    }
}

// --- against a script ----------------------------------------------------------------------------------

static uint8_t said[800000], heard[70000];
static size_t said_len, said_at, heard_len;

static size_t script_read(void *io, void *buf, size_t len) {
    (void)io;
    if (len > said_len - said_at)
        len = said_len - said_at;
    memcpy(buf, said + said_at, len);
    said_at += len;
    return len;
}
static size_t script_write(void *io, const void *buf, size_t len) {
    (void)io;
    CHECK(heard_len + len <= sizeof(heard));
    memcpy(heard + heard_len, buf, len);
    heard_len += len;
    return len;
}
static const sftpc_io_t script = {script_read, script_write, NULL};

static void put32(uint32_t v) {
    said[said_len++] = (uint8_t)(v >> 24);
    said[said_len++] = (uint8_t)(v >> 16);
    said[said_len++] = (uint8_t)(v >> 8);
    said[said_len++] = (uint8_t)v;
}
static size_t packet(uint8_t type, uint32_t id) {
    size_t at = said_len;
    put32(0);
    said[said_len++] = type;
    put32(id);
    return at;
}
static void done(size_t at) {
    size_t n = said_len;
    said_len = at;
    put32((uint32_t)(n - at) - 4);
    said_len = n;
}
static void status(uint32_t id, uint32_t code) {
    size_t at = packet(101, id);
    put32(code);
    done(at);
}
static void data(uint32_t id, size_t len, uint8_t fill) {
    size_t at = packet(103, id);
    put32((uint32_t)len);
    memset(said + said_len, fill, len);
    said_len += len;
    done(at);
}
static void handle(uint32_t id, size_t len) {
    size_t at = packet(102, id);
    put32((uint32_t)len);
    memset(said + said_len, 'h', len);
    said_len += len;
    done(at);
}
static void hello(void) {
    said_len = said_at = heard_len = 0;
    size_t at = packet(2, 3);
    done(at);
    sftpc_init(&s, &script);
    CHECK_EQ(sftpc_step(&s, 8), SFTPC_DONE);
    total = fail_at = 0;
    sum = 0;
}

TEST(a_short_read_is_asked_for_again) {
    hello();
    handle(0, 4);
    data(1, 4096, 1);
    data(2, 1000, 2);                       // 3096 of it missing: 3 to 5 are out of place
    data(3, 4096, 9);
    data(4, 4096, 9);
    data(5, 4096, 9);
    for (uint32_t id = 6; id < 10; id++)
        data(id, 1000, 3);
    data(10, 10, 4);
    for (uint32_t id = 11; id < 18; id++)
        status(id, 1);                      // past the end, then the end
    status(18, 0);
    CHECK(sftpc_get(&s, "x", sink, NULL));
    CHECK_EQ(sftpc_step(&s, 100), SFTPC_DONE);
    CHECK_EQ(total, 4096 + 1000 + 4000 + 10);
}

TEST(a_failing_close_is_a_failure) {
    hello();
    handle(0, 4);
    status(1, 0);
    status(2, 4);
    source_left = 100;
    CHECK(sftpc_put(&s, "x", source, NULL));
    CHECK_EQ(sftpc_step(&s, 100), SFTPC_REFUSED);
    hello();                                // a write refused: the rest is waited for, then closed
    handle(0, 4);
    status(1, 0);
    status(2, 3);
    for (uint32_t id = 3; id < 12; id++)
        status(id, 0);
    source_left = 100000;
    CHECK(sftpc_put(&s, "x", source, NULL));
    CHECK_EQ(sftpc_step(&s, 100), SFTPC_REFUSED);
    CHECK(!strcmp(sftpc_error(&s), "permission denied"));
    CHECK(source_left > 0);
}

TEST(what_wasnt_asked_or_doesnt_fit_ends_it) {
    for (int i = 0; i < 12; i++) {
        hello();
        size_t at;
        switch (i) {
        case 0: status(7, 0); break;                            // an id never used
        case 1: put32(3); put32(0); break;                      // too short to be one
        case 2: put32(0x7fffffff); put32(0x65000000); break;    // too long
        case 3: handle(0, 257); break;
        case 4: handle(0, 0); break;
        case 5: status(0, 0); break;                            // no handle, but fine
        case 6: handle(0, 4); data(2, 10, 0); break;            // out of order
        case 7: handle(0, 4); at = packet(103, 1); put32(5000); done(at); break;    // longer than it is
        case 8: handle(0, 4); data(1, 4097, 0); break;          // more than asked
        case 9: handle(0, 4); data(1, 0, 0); break;             // nothing, for ever
        case 10: handle(0, 4); handle(1, 4); break;
        case 11: at = packet(101, 0); done(at); break;          // a status without its code
        }
        CHECK(sftpc_get(&s, "x", sink, NULL));
        CHECK_EQ(sftpc_step(&s, 100), SFTPC_DEAD);
        CHECK(sftpc_error(&s)[0]);
        CHECK_EQ(sftpc_step(&s, 100), SFTPC_DEAD);
    }
    said_len = said_at = 0;
    size_t at = packet(2, 2);
    done(at);
    sftpc_init(&s, &script);
    CHECK_EQ(sftpc_step(&s, 8), SFTPC_DEAD);                    // version 2
}

static bool any(void *arg, const char *name, const char *line, const sftpc_attrs_t *a) {
    (void)arg; (void)line; (void)a;
    CHECK(strlen(name) <= SFTPC_NAME_MAX);
    names++;
    return true;
}

TEST(a_listing_is_taken_entry_by_entry) {
    unsigned want[] = {2, 0, 0, 1};
    for (int i = 0; i < 4; i++) {
        hello();
        names = 0;
        handle(0, 4);
        size_t at = packet(104, 1);
        size_t name = i == 1 ? 5000 : i == 3 ? 300 : 3;     // larger than the buffer; than a name
        put32(i == 2 ? 100 : 2);                            // more promised than there are
        for (int k = 0; k < 2; k++) {
            size_t n = k ? 3 : name;
            put32((uint32_t)n);
            memset(said + said_len, 'n', n);
            said_len += n;
            put32(0);
            put32(0);
        }
        done(at);
        status(2, 1);
        status(3, 0);
        CHECK(sftpc_list(&s, "x", any, NULL));
        CHECK_EQ(sftpc_step(&s, 100), i == 0 || i == 3 ? SFTPC_DONE : SFTPC_DEAD);
        if (i != 2)
            CHECK_EQ(names, want[i]);
    }
}

// Entries no one is shown count too: a server could send them for ever.
TEST(a_listing_ends) {
    hello();
    names = 0;
    handle(0, 4);
    for (uint32_t id = 1; id < 4; id++) {                   // 2,100 names too long to be used
        size_t at = packet(104, id);
        put32(700);
        for (int k = 0; k < 700; k++) {
            put32(256);
            memset(said + said_len, 'n', 256);
            said_len += 256;
            put32(0);
            put32(0);
        }
        done(at);
    }
    CHECK(sftpc_list(&s, "x", any, NULL));
    status(4, 1);                                           // asked for already
    status(5, 0);
    CHECK_EQ(sftpc_step(&s, 10000), SFTPC_DONE);
    CHECK(s.cut);
    CHECK_EQ(names, 0);
    CHECK_EQ(s.entries, SFTPC_LIST_MAX);
}

TEST(a_servers_text_stays_on_its_line) {
    hello();
    size_t at = packet(101, 0);
    static const char why[] = "no\r\nsent x: 5 bytes\x1b[2J\x7f";
    put32(4);
    put32(sizeof(why) - 1);
    memcpy(said + said_len, why, sizeof(why) - 1);
    said_len += sizeof(why) - 1;
    put32(0);
    done(at);
    CHECK(sftpc_remove(&s, "x"));
    CHECK_EQ(sftpc_step(&s, 8), SFTPC_REFUSED);
    CHECK(!strcmp(sftpc_error(&s), "refused by the server: no??sent x: 5 bytes?[2J?"));
}

TEST(a_path_too_long_starts_nothing) {
    hello();
    char path[SFTPC_PATH_MAX + 2];
    memset(path, 'p', sizeof(path));
    path[SFTPC_PATH_MAX + 1] = '\0';
    heard_len = 0;
    CHECK(!sftpc_stat(&s, path) && !sftpc_stat(&s, "") && !sftpc_rename(&s, "x", path));
    CHECK_EQ(sftpc_step(&s, 8), SFTPC_REFUSED);
    path[SFTPC_PATH_MAX] = '\0';
    CHECK(sftpc_rename(&s, path, path));
    CHECK_EQ(sftpc_step(&s, 8), SFTPC_BUSY);
    CHECK_EQ(heard_len, 4 + 1 + 4 + 2 * (4 + SFTPC_PATH_MAX));
}

TEST(a_real_server) {
    if (!connect_server()) {
        printf("no sftp-server: that part isn't tested\n");
        return;
    }
    files_come_and_go_whole();
    directories_and_names();
    disconnect_server();
}

TEST_MAIN(
    RUN(a_short_read_is_asked_for_again);
    RUN(a_failing_close_is_a_failure);
    RUN(what_wasnt_asked_or_doesnt_fit_ends_it);
    RUN(a_listing_is_taken_entry_by_entry);
    RUN(a_listing_ends);
    RUN(a_servers_text_stays_on_its_line);
    RUN(a_path_too_long_starts_nothing);
    RUN(a_real_server);
)
