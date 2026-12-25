// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SFTP client's protocol (src/ssh/sftpc.c) against anything a server can answer.
//
// Input: [operation][piece][answers]: the answers after the version, given in pieces of at most
// `piece` bytes. abort() if a callback is given more than fits, if an operation that ends has no
// reason to give, or if anything more is read once the connection is dead.
//
// An operation of 6 and up is a download from a server that keeps to the protocol, each of its
// answers as short as the input says: [operation][piece][size, 3 bytes][lengths]. abort() unless
// the file arrives whole and in order.

#include <stdlib.h>
#include <string.h>

#include "ssh/sftpc.h"

#include "fuzz.h"

static const uint8_t *in;
static size_t left, piece;
static bool version;

static size_t give(void *io, void *buf, size_t len) {
    static const uint8_t hello[] = {0, 0, 0, 5, 2, 0, 0, 0, 3};
    static size_t at;
    (void)io;
    if (version) {
        size_t n = len < sizeof(hello) - at ? len : sizeof(hello) - at;
        memcpy(buf, hello + at, n);
        at += n;
        if (at == sizeof(hello)) {
            at = 0;
            version = false;
        }
        return n;
    }
    if (len > piece)
        len = piece;
    if (len > left)
        len = left;
    memcpy(buf, in, len);
    in += len;
    left -= len;
    return len;
}

static size_t take(void *io, const void *buf, size_t len) {
    static volatile uint8_t see;
    (void)io;
    if (len > SFTPC_OUT)
        abort();
    for (size_t i = 0; i < len; i++)
        see = ((const uint8_t *)buf)[i];
    (void)see;
    return len > 1000 ? 1000 : len;
}

static bool name(void *arg, const char *n, const char *line, const sftpc_attrs_t *a) {
    (void)a;
    if (strlen(n) > SFTPC_NAME_MAX || strlen(line) > 1000)
        abort();
    return ++*(unsigned *)arg < 50;
}
static const char *sink(void *arg, const uint8_t *data, size_t len) {
    static volatile uint8_t see;
    if (!len || len > SFTPC_BLOCK)
        abort();
    see = data[len - 1];
    (void)see;
    return (*(unsigned *)arg += (unsigned)len) > 60000 ? "full" : NULL;
}
static const char *source(void *arg, uint8_t *data, size_t len, size_t *got) {
    unsigned *n = arg;
    *got = *n > 60000 ? 0 : len;
    memset(data, 'x', *got);
    *n += (unsigned)*got;
    return NULL;
}

// --- the server that keeps to it ---

static uint8_t asks[SFTPC_OUT], says[SFTPC_READS * (SFTPC_BLOCK + 32)];
static size_t asks_len, says_len, says_at;
static uint32_t file_size, got_size;

static uint8_t byte_at(uint32_t i) { return (uint8_t)(i * 7 + (i >> 8) * 3); }
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void say32(uint32_t v) {
    for (int s = 24; s >= 0; s -= 8)
        says[says_len++] = (uint8_t)(v >> s);
}

static void reply(const uint8_t *p) {           // a request, from its type on
    memmove(says, says + says_at, says_len - says_at);
    says_len -= says_at;
    says_at = 0;
    if (says_len + SFTPC_BLOCK + 32 > sizeof(says))
        abort();
    uint32_t id = get32(p + 1);
    if (p[0] == 5) {                            // READ: a handle of one byte, offset, length
        uint32_t at = get32(p + 14), n = get32(p + 18);
        if (get32(p + 5) != 1 || p[9] != 'h' || get32(p + 10) || !n || n > SFTPC_BLOCK)
            abort();
        if (at < file_size) {
            if (n > file_size - at)
                n = file_size - at;
            if (left) {
                uint32_t most = *in++ * 17u + 1;
                left--;
                n = n < most ? n : most;
            }
            say32(9 + n);
            says[says_len++] = 103;
            say32(id);
            say32(n);
            for (uint32_t i = 0; i < n; i++)
                says[says_len++] = byte_at(at + i);
            return;
        }
    } else if (p[0] == 3) {                     // OPEN
        say32(10);
        says[says_len++] = 102;
        say32(id);
        say32(1);
        says[says_len++] = 'h';
        return;
    } else if (p[0] != 4 && p[0] != 1)
        abort();
    if (p[0] == 1) {                            // the version
        say32(5);
        says[says_len++] = 2;
        say32(3);
        return;
    }
    say32(9);
    says[says_len++] = 101;
    say32(id);
    say32(p[0] == 5);                           // the file's end; closed
}
static size_t good_write(void *io, const void *buf, size_t len) {
    (void)io;
    if (len > piece)
        len = piece;
    if (asks_len + len > sizeof(asks))
        abort();
    memcpy(asks + asks_len, buf, len);
    asks_len += len;
    while (asks_len >= 4 && asks_len >= 4 + get32(asks)) {
        size_t n = 4 + get32(asks);
        reply(asks + 4);
        asks_len -= n;
        memmove(asks, asks + n, asks_len);
    }
    return len;
}
static size_t good_read(void *io, void *buf, size_t len) {
    (void)io;
    if (len > says_len - says_at)
        len = says_len - says_at;
    if (len > piece)
        len = piece;
    memcpy(buf, says + says_at, len);
    says_at += len;
    return len;
}
static const char *good_sink(void *arg, const uint8_t *data, size_t len) {
    (void)arg;
    for (size_t i = 0; i < len; i++)
        if (got_size == file_size || data[i] != byte_at(got_size++))
            abort();
    return NULL;
}

static void download(sftpc_t *s) {
    static const sftpc_io_t io = {good_read, good_write, NULL};
    file_size = got_size = 0;
    for (int i = 0; i < 3 && left; i++, left--)
        file_size = file_size << 8 | *in++;
    file_size %= 20000;
    asks_len = says_len = says_at = 0;
    sftpc_init(s, &io);
    sftpc_result_t r;
    while ((r = sftpc_step(s, 4)) == SFTPC_BUSY) {
    }
    if (r != SFTPC_DONE || !sftpc_get(s, "f", good_sink, NULL))
        abort();
    while ((r = sftpc_step(s, 4)) == SFTPC_BUSY) {
    }
    if (r != SFTPC_DONE || got_size != file_size || s->moved != file_size)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static sftpc_t s;
    static const sftpc_io_t io = {give, take, NULL};
    uint8_t op = fuzz_byte(&data, &size);
    piece = fuzz_byte(&data, &size) + 1u;
    in = data;
    left = size;
    if (op % 8 >= 6) {
        download(&s);
        return 0;
    }
    version = true;
    sftpc_init(&s, &io);
    if (sftpc_step(&s, 4) != SFTPC_DONE)
        abort();
    for (int round = 0; round < 4; round++) {           // some operations, one after another
        unsigned count = 0;
        bool ok = false;
        switch ((op + round) % 6) {
        case 0: ok = sftpc_get(&s, "f", sink, &count); break;
        case 1: ok = sftpc_list(&s, "d", name, &count); break;
        case 2: ok = sftpc_put(&s, "f", source, &count); break;
        case 3: ok = sftpc_stat(&s, "f"); break;
        case 4: ok = sftpc_realpath(&s, "."); break;
        case 5: ok = sftpc_rename(&s, "a", "b"); break;
        }
        if (!ok)
            abort();
        sftpc_result_t r;
        size_t before;
        do {
            before = left;
            r = sftpc_step(&s, 3);
        } while (r == SFTPC_BUSY && left != before);
        if (r == SFTPC_BUSY)
            break;                                      // it waits for more
        if (r != SFTPC_DONE && !sftpc_error(&s)[0])
            abort();
        if (r == SFTPC_DEAD) {
            before = left;
            if (sftpc_step(&s, 3) != SFTPC_DEAD || left != before)
                abort();
            break;
        }
        if (strlen(s.path) > SFTPC_PATH_MAX)
            abort();
    }
    return 0;
}
