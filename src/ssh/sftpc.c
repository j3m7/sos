// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An SFTP client (see sftpc.h). The protocol is draft-ietf-secsh-filexfer-02.

#include "ssh/sftpc.h"

#include <stdio.h>
#include <string.h>

enum {
    INIT = 1, VERSION = 2, OPEN = 3, CLOSE = 4, READ = 5, WRITE = 6, OPENDIR = 11, READDIR = 12,
    REMOVE = 13, MKDIR = 14, RMDIR = 15, REALPATH = 16, STAT = 17, RENAME = 18, STATUS = 101,
    HANDLE = 102, DATA = 103, NAME = 104, ATTRS = 105,
};
enum { ST_OK = 0, ST_EOF = 1, ST_NOFILE = 2, ST_DENIED = 3, ST_UNSUPPORTED = 8 };
enum { O_READ = 1, O_WRITE = 2, O_CREAT = 8, O_TRUNC = 16 };
enum { A_SIZE = 1, A_OWNER = 2, A_MODE = 4, A_TIME = 8 };
#define A_EXTENDED 0x80000000u

// What runs, and how far it is: OPENING until the handle is there, MOVING, then CLOSING.
enum { OP_NONE, OP_INIT, OP_SIMPLE, OP_REALPATH, OP_STAT, OP_LIST, OP_GET, OP_PUT };
enum { ONE, OPENING, MOVING, CLOSING };

#define NAMES_PACKET_MAX (256u * 1024)          // OpenSSH's own largest message

// --- requests --------------------------------------------------------------------------------------

static void put32(sftpc_t *s, uint32_t v) {
    uint8_t *p = s->out + s->out_len;
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    s->out_len += 4;
}

static void put64(sftpc_t *s, uint64_t v) {
    put32(s, (uint32_t)(v >> 32));
    put32(s, (uint32_t)v);
}

static void put_str(sftpc_t *s, const void *p, size_t n) {
    put32(s, (uint32_t)n);
    memcpy(s->out + s->out_len, p, n);
    s->out_len += n;
}

// The one request in `out`: started, and its length put in when it is complete.
static void begin(sftpc_t *s, uint8_t type) {
    s->out_len = s->out_at = 0;
    put32(s, 0);
    s->out[s->out_len++] = type;
    put32(s, s->next_id);
}

static void end(sftpc_t *s) {
    size_t n = s->out_len;
    s->out_len = 0;
    put32(s, (uint32_t)(n - 4));
    s->out_len = n;
    s->next_id++;
    s->outstanding++;
}

static bool flush(sftpc_t *s) {
    while (s->out_at < s->out_len) {
        size_t n = s->io.write(s->io.io, s->out + s->out_at, s->out_len - s->out_at);
        if (!n)
            return false;
        s->out_at += n;
    }
    s->out_len = s->out_at = 0;
    return true;
}

static void say(sftpc_t *s, const char *why) {
    if (!s->failed)
        snprintf(s->error, sizeof(s->error), "%s", why);
    s->failed = true;
}

static bool bad_path(sftpc_t *s, const char *path) {
    s->failed = false;
    s->error[0] = '\0';
    if (*path && strnlen(path, SFTPC_PATH_MAX + 1) <= SFTPC_PATH_MAX)
        return false;
    say(s, *path ? "path too long" : "no path");
    return true;
}

static void start(sftpc_t *s, uint8_t op, uint8_t stage) {
    s->op = op;
    s->stage = stage;
    s->eof = false;
    s->handle_len = 0;
    s->ask = s->at = s->moved = 0;
    s->block = SFTPC_BLOCK;
    s->entries = 0;
    s->cut = false;
    memset(&s->attrs, 0, sizeof(s->attrs));
}

void sftpc_init(sftpc_t *s, const sftpc_io_t *io) {
    memset(s, 0, sizeof(*s));
    s->io = *io;
    start(s, OP_INIT, ONE);
    put32(s, 5);
    s->out[s->out_len++] = INIT;
    put32(s, 3);
}

static bool simple(sftpc_t *s, uint8_t op, uint8_t type, const char *path) {
    if (bad_path(s, path))
        return false;
    start(s, op, ONE);
    begin(s, type);
    put_str(s, path, strlen(path));
    if (type == MKDIR)
        put32(s, 0);                            // no attributes: the server's own mode
    end(s);
    return true;
}

bool sftpc_realpath(sftpc_t *s, const char *path) { return simple(s, OP_REALPATH, REALPATH, path); }
bool sftpc_stat(sftpc_t *s, const char *path) { return simple(s, OP_STAT, STAT, path); }
bool sftpc_mkdir(sftpc_t *s, const char *path) { return simple(s, OP_SIMPLE, MKDIR, path); }
bool sftpc_rmdir(sftpc_t *s, const char *path) { return simple(s, OP_SIMPLE, RMDIR, path); }
bool sftpc_remove(sftpc_t *s, const char *path) { return simple(s, OP_SIMPLE, REMOVE, path); }

bool sftpc_rename(sftpc_t *s, const char *from, const char *to) {
    if (bad_path(s, from) || bad_path(s, to))
        return false;
    start(s, OP_SIMPLE, ONE);
    begin(s, RENAME);
    put_str(s, from, strlen(from));
    put_str(s, to, strlen(to));
    end(s);
    return true;
}

bool sftpc_list(sftpc_t *s, const char *path, sftpc_name_fn fn, void *arg) {
    if (!simple(s, OP_LIST, OPENDIR, path))
        return false;
    s->stage = OPENING;
    s->name = fn;
    s->arg = arg;
    return true;
}

static bool open_file(sftpc_t *s, uint8_t op, const char *path, uint32_t flags) {
    if (bad_path(s, path))
        return false;
    start(s, op, OPENING);
    begin(s, OPEN);
    put_str(s, path, strlen(path));
    put32(s, flags);
    put32(s, 0);
    end(s);
    return true;
}

bool sftpc_get(sftpc_t *s, const char *path, sftpc_sink_fn fn, void *arg) {
    s->sink = fn;
    s->arg = arg;
    return open_file(s, OP_GET, path, O_READ);
}

bool sftpc_put(sftpc_t *s, const char *path, sftpc_source_fn fn, void *arg) {
    s->source = fn;
    s->arg = arg;
    return open_file(s, OP_PUT, path, O_WRITE | O_CREAT | O_TRUNC);
}

// --- answers ---------------------------------------------------------------------------------------

typedef struct {
    const uint8_t *p;
    size_t n;
    bool bad;
} view_t;

static uint32_t get32(view_t *v) {
    if (v->n < 4) {
        v->bad = true;
        v->n = 0;
        return 0;
    }
    uint32_t x = (uint32_t)v->p[0] << 24 | (uint32_t)v->p[1] << 16 | (uint32_t)v->p[2] << 8 | v->p[3];
    v->p += 4;
    v->n -= 4;
    return x;
}

static const uint8_t *get_str(view_t *v, size_t *len) {
    *len = get32(v);
    if (*len > v->n) {
        v->bad = true;
        *len = v->n = 0;
    }
    const uint8_t *p = v->p;
    v->p += *len;
    v->n -= *len;
    return p;
}

static void get_attrs(view_t *v, sftpc_attrs_t *a) {
    memset(a, 0, sizeof(*a));
    uint32_t flags = get32(v);
    if (flags & A_SIZE) {
        uint64_t hi = get32(v);
        a->size = hi << 32 | get32(v);
        a->has_size = true;
    }
    if (flags & A_OWNER) {
        get32(v);
        get32(v);
    }
    if (flags & A_MODE) {
        a->mode = get32(v);
        a->has_mode = true;
    }
    if (flags & A_TIME) {
        get32(v);
        a->mtime = get32(v);
        a->has_time = true;
    }
    if (flags & A_EXTENDED) {
        uint32_t n = get32(v);
        while (n-- && !v->bad) {
            size_t len;
            get_str(v, &len);
            get_str(v, &len);
        }
    }
}

static bool dead(sftpc_t *s, const char *why) {
    s->failed = false;
    say(s, why);
    s->dead = true;
    return false;
}

// Text of a server's, in `out` with its end: cut, and a NUL in it ends it.
static void text(char *out, size_t cap, const uint8_t *p, size_t len) {
    if (len >= cap)
        len = cap - 1;
    memcpy(out, p, len);
    out[len] = '\0';
}

static void refused(sftpc_t *s, uint32_t code, view_t *v) {
    if (code == ST_NOFILE)
        say(s, "no such file or directory");
    else if (code == ST_DENIED)
        say(s, "permission denied");
    else if (code == ST_UNSUPPORTED)
        say(s, "the server doesn't do that");
    else {
        size_t len;
        const uint8_t *p = get_str(v, &len);
        char why[100];
        text(why, sizeof(why), p, v->bad ? 0 : len);
        for (char *q = why; *q; q++)            // it stays inside our line
            if ((unsigned char)*q < 0x20 || *q == 0x7f)
                *q = '?';
        char all[140];
        snprintf(all, sizeof(all), "refused by the server%s%s", why[0] ? ": " : "", why);
        say(s, all);
    }
}

// A complete answer, but for a listing's names. False: dead.
static bool answer(sftpc_t *s, uint8_t type, view_t *v) {
    if (s->op == OP_INIT) {
        if (type != VERSION || get32(v) < 3 || v->bad)
            return dead(s, "that isn't an SFTP server of version 3");
        s->op = OP_NONE;
        return true;
    }
    uint32_t id = get32(v);
    if (v->bad || !s->outstanding || id != s->oldest)
        return dead(s, "the server answers something that wasn't asked");
    uint32_t asked = s->asked[id % SFTPC_READS];
    s->oldest++;
    s->outstanding--;
    if (s->drop) {                              // READs past a short one
        s->drop--;
        return true;
    }
    uint32_t code = ST_OK;
    if (type == STATUS) {
        code = get32(v);
        if (v->bad)
            return dead(s, "a broken answer from the server");
    }
    if (s->stage == CLOSING || (s->op == OP_PUT && s->stage == MOVING)) {
        if (type != STATUS)
            return dead(s, "a wrong answer from the server");
        if (code != ST_OK)
            refused(s, code, v);                // a write's, or a close that says the file isn't whole
        return true;
    }
    if (s->stage == OPENING) {
        if (type == HANDLE) {
            const uint8_t *h = get_str(v, &s->handle_len);
            if (v->bad || !s->handle_len || s->handle_len > SFTPC_HANDLE_MAX) {
                s->handle_len = 0;
                return dead(s, "a broken answer from the server");
            }
            memcpy(s->handle, h, s->handle_len);
            s->stage = MOVING;
            return true;
        }
        if (type != STATUS || code == ST_OK)
            return dead(s, "a wrong answer from the server");
        refused(s, code, v);
        return true;
    }
    if (type == STATUS) {
        if (code == ST_EOF && s->stage == MOVING)
            s->eof = true;
        else if (code != ST_OK || s->op != OP_SIMPLE)
            refused(s, code == ST_OK ? 4 : code, v);
        return true;
    }
    if (type == DATA && s->op == OP_GET) {
        size_t len;
        const uint8_t *p = get_str(v, &len);
        if (v->bad || !len || len > asked)
            return dead(s, "a broken answer from the server");
        if (s->failed || s->eof)
            return true;                        // on their way before it ended
        const char *why = s->sink(s->arg, p, len);
        if (why) {
            say(s, why);
            return true;
        }
        s->at += len;
        s->moved += len;
        if (len < asked) {                      // ask again from here; the rest is out of place
            s->drop = s->outstanding;
            s->ask = s->at;
            if (len >= 512)
                s->block = (uint32_t)len;       // perhaps all it gives at once
        }
        return true;
    }
    if (type == ATTRS && s->op == OP_STAT) {
        get_attrs(v, &s->attrs);
        return v->bad ? dead(s, "a broken answer from the server") : true;
    }
    return dead(s, "a wrong answer from the server");
}

// One entry of a NAME answer from the front of `in`: its length, 0 if it isn't all there.
static size_t entry(sftpc_t *s) {
    view_t v = {s->in, s->have, false};
    size_t name_len, line_len;
    sftpc_attrs_t a;
    const uint8_t *name = get_str(&v, &name_len), *line = v.bad ? NULL : get_str(&v, &line_len);
    if (!v.bad)
        get_attrs(&v, &a);
    if (v.bad)
        return 0;
    char n[SFTPC_NAME_MAX + 1], l[SFTPC_LINE_MAX + 1];
    if (s->op == OP_REALPATH) {
        text(s->path, sizeof(s->path), name, name_len);
        if (!name_len || name_len > SFTPC_PATH_MAX || strlen(s->path) != name_len)
            say(s, "the server gives a path that can't be used");
    } else if (s->eof || s->failed) {
        // The rest of the last answer.
    } else if (s->entries == SFTPC_LIST_MAX) {
        s->eof = s->cut = true;
    } else if (s->entries++, name_len <= SFTPC_NAME_MAX) {
        text(n, sizeof(n), name, name_len);
        text(l, sizeof(l), line, line_len);
        if (!s->name(s->arg, n, l, &a))
            s->eof = true;
    }
    return (size_t)(v.p - s->in);
}

static void consume(sftpc_t *s, size_t n) {
    memmove(s->in, s->in + n, s->have - n);
    s->have -= n;
}

// Take in one answer, or a part of one (a listing: up to SFTPC_NAMES entries). False: nothing more
// now, or dead.
static bool take(sftpc_t *s) {
    size_t want = !s->in_packet ? 5 - s->have
                                : s->left < sizeof(s->in) - s->have ? s->left
                                                                    : sizeof(s->in) - s->have;
    size_t came = want ? s->io.read(s->io.io, s->in + s->have, want) : 0;
    if (want && !came && !s->in_names)          // (names may wait in the buffer)
        return false;
    s->have += came;
    s->received += came;
    if (s->in_packet)
        s->left -= came;
    if (!s->in_packet) {                        // the length and the type
        if (s->have < 5)
            return true;
        view_t v = {s->in, 4, false};
        uint32_t len = get32(&v);
        bool names = s->in[4] == NAME && ((s->op == OP_LIST && s->stage == MOVING) ||
                                          s->op == OP_REALPATH);
        if (len < 5 || len > (names ? NAMES_PACKET_MAX : sizeof(s->in)))
            return dead(s, "the server sends an answer of an impossible length");
        s->in_packet = true;
        s->left = len - 1;
        s->in[0] = s->in[4];
        s->have = 1;
        s->in_names = false;
        if (names && len < 9)
            return dead(s, "a broken answer from the server");
        return true;
    }
    if (s->in[0] == NAME && !s->in_names &&
        ((s->op == OP_LIST && s->stage == MOVING) || s->op == OP_REALPATH)) {
        if (s->have < 9)
            return true;
        view_t v = {s->in + 1, 8, false};
        uint32_t id = get32(&v);
        s->names = get32(&v);
        if (!s->outstanding || id != s->oldest)
            return dead(s, "the server answers something that wasn't asked");
        if (s->op == OP_REALPATH && s->names != 1)
            return dead(s, "a broken answer from the server");
        if (!s->names)
            s->eof = true;                      // meant as the listing's end
        s->oldest++;
        s->outstanding--;
        s->in_names = true;
        consume(s, 9);
    }
    if (s->in_names) {
        unsigned k = 0;
        for (size_t n; k < SFTPC_NAMES && s->names && (n = entry(s)) > 0; k++) {
            consume(s, n);
            s->names--;
        }
        if (s->names && !k && (!s->left || s->have == sizeof(s->in)))
            return dead(s, "a broken answer from the server");
        if (s->names)
            return k || came;
        if (s->left || s->have)
            return dead(s, "a broken answer from the server");
        s->in_packet = s->in_names = false;
        return true;
    }
    if (s->left)
        return true;
    view_t v = {s->in + 1, s->have - 1, false};
    uint8_t type = s->in[0];
    s->in_packet = false;
    s->have = 0;
    return answer(s, type, &v);
}

// --- driving it --------------------------------------------------------------------------------------

static void with_handle(sftpc_t *s, uint8_t type) {
    begin(s, type);
    put_str(s, s->handle, s->handle_len);
}

// The next request, if there is one to make now. False: none.
static bool ask(sftpc_t *s) {
    if (s->stage == ONE || s->stage == OPENING || s->stage == CLOSING)
        return false;
    if (s->eof || s->failed) {                  // everything on the way first, then the close
        if (s->outstanding)
            return false;
        with_handle(s, CLOSE);
        end(s);
        s->stage = CLOSING;
        return true;
    }
    if (s->op == OP_LIST) {
        if (s->outstanding)
            return false;
        with_handle(s, READDIR);
        end(s);
        return true;
    }
    if (s->op == OP_GET) {
        if (s->drop || s->outstanding >= SFTPC_READS)
            return false;
        s->asked[s->next_id % SFTPC_READS] = s->block;
        with_handle(s, READ);
        put64(s, s->ask);
        put32(s, s->block);
        end(s);
        s->ask += s->block;
        return true;
    }
    if (s->outstanding >= SFTPC_WRITES)
        return false;
    with_handle(s, WRITE);
    put64(s, s->ask);
    size_t at = s->out_len, got = 0;
    put32(s, 0);
    const char *why = s->source(s->arg, s->out + s->out_len, SFTPC_BLOCK, &got);
    if (why || !got || got > SFTPC_BLOCK) {
        s->out_len = s->out_at = 0;             // no such request
        if (why)
            say(s, why);
        else
            s->eof = true;
        return true;
    }
    s->out_len = at;
    put32(s, (uint32_t)got);
    s->out_len += got;
    end(s);
    s->ask += got;
    s->moved += got;
    return true;
}

sftpc_result_t sftpc_step(sftpc_t *s, unsigned packets) {
    while (!s->dead) {
        while (flush(s) && ask(s)) {
        }
        bool over = s->op == OP_NONE ||
                    (s->op != OP_INIT && !s->outstanding && !s->out_len && !s->in_packet &&
                     (s->stage == ONE || s->stage == CLOSING ||
                      (s->stage == OPENING && s->failed)));
        if (over) {
            s->op = OP_NONE;
            return s->failed ? SFTPC_REFUSED : SFTPC_DONE;
        }
        s->waiting = false;
        if (!packets)
            return SFTPC_BUSY;
        bool was = s->in_packet;
        if (!take(s) && !s->dead) {
            s->waiting = true;
            return SFTPC_BUSY;
        }
        if ((was && !s->in_packet) || s->in_names)
            packets--;
    }
    return SFTPC_DEAD;
}

const char *sftpc_error(const sftpc_t *s) {
    return s->error[0] ? s->error : "unknown error";
}
