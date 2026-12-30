// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_conn.h"

#include <stdio.h>
#include <string.h>

#include "httpd/httpd_host.h"
#include "httpd/httpd_path.h"

enum {
    S_OPEN,                             // the transport's handshake
    S_HEAD,                             // reading the request
    S_FIND,                             // looking for the file
    S_ANSWER,                           // the response's head to send, a refusal's body with it
    S_BODY,                             // the file's bytes
    S_LIST,                             // or the page that lists a directory
    S_FINISH,                           // all written: end our side
    S_LINGER,                           // the client's turn to close
};

static void due(httpd_env_t *env, uint64_t at) {
    if (at < env->due)
        env->due = at;
}

static const char *reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 301: return "Moved Permanently";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 414: return "URI Too Long";
    case 421: return "Misdirected Request";
    case 431: return "Request Header Fields Too Large";
    case 505: return "HTTP Version Not Supported";
    default: return "Service Unavailable";
    }
}

void httpd_conn_start(httpd_conn_t *c, const httpd_io_t *io, void *arg, http_req_t *req,
                      httpd_file_t *file, uint64_t now) {
    memset(c, 0, sizeof(*c));
    c->io = io;
    c->arg = arg;
    c->since = now;
    c->req = req;
    c->file = file;
    c->state = S_OPEN;
    if (req)
        http_req_init(req);
    if (file) {
        file->open = false;
        file->list = NULL;
        file->step = 0;
    }
}

static bool over(httpd_conn_t *c, httpd_env_t *env, bool cut) {
    // A browser that closes a connection it never used isn't one cut short.
    if (cut && (c->state > S_HEAD || (c->req && c->req->len)))
        env->stats->cut++;
    if (c->file)
        httpd_file_close(c->file);
    memset(c, 0, sizeof(*c));
    return false;
}

static bool cut(httpd_conn_t *c, httpd_env_t *env) {
    c->io->abort(c->arg);
    return over(c, env, true);
}

static void answer(httpd_conn_t *c, httpd_env_t *env, int status, uint64_t now) {
    c->io->discard(c->arg);
    c->status = (uint16_t)status;
    c->state = S_ANSWER;
    c->since = now;                     // the stall's clock from here on
    c->acked = c->io->acked(c->arg);
    c->total_at = now + HTTPD_TOTAL_US;
    if (status == 200 && !c->file->list)
        c->total_at += c->file->size / HTTPD_RATE * 1000000u;
    env->stats->requests++;
    if (status < 300)
        env->stats->ok++;
    else if (status < 400)
        env->stats->redirected++;
    else if (status < 500)
        env->stats->refused++;
    else
        env->stats->unavailable++;
}

// The request's head, as far as it has come. False: nothing more can be done now.
static bool read_head(httpd_conn_t *c, httpd_env_t *env, uint64_t now, bool *gone) {
    if (!c->req || !c->file) {
        answer(c, env, 503, now);
        return true;
    }
    int n = c->io->read(c->arg, env->chunk, env->chunk_size);
    if (n < 0) {                        // closed before it had asked anything
        *gone = true;
        return false;
    }
    http_req_feed(c->req, env->chunk, (size_t)n);
    c->head = c->req->head;
    if (c->req->state == HTTP_REQ_REFUSED) {
        answer(c, env, c->req->status, now);
        return true;
    }
    if (c->req->state == HTTP_REQ_DONE) {
        c->io->discard(c->arg);
        c->state = S_FIND;
        return true;
    }
    if (now - c->since >= HTTPD_HEAD_US) {
        answer(c, env, 408, now);
        return true;
    }
    // Browsers open connections ahead of need: one that has asked nothing gives way.
    if (env->crowded && c->req->len == 0) {
        if (now - c->since >= HTTPD_IDLE_US) {
            *gone = true;
            return false;
        }
        due(env, c->since + HTTPD_IDLE_US);
    }
    due(env, c->since + HTTPD_HEAD_US);
    return n > 0;
}

// The use of the card this pass: false when another connection has had it.
static bool take_card(httpd_env_t *env) {
    if (!env->card) {
        env->again = true;
        return false;
    }
    env->card = false;
    return true;
}

// A file that is busy: true once it has been for too long.
static bool busy_too_long(httpd_conn_t *c, httpd_env_t *env, uint64_t now) {
    if (!c->trying) {
        c->trying = true;
        c->busy_since = now;
    }
    if (now - c->busy_since >= HTTPD_BUSY_US)
        return true;
    due(env, now + HTTPD_AGAIN_US);
    return false;
}

// The httpd_path_t (about 290 bytes) is this frame's alone.
static __attribute__((noinline)) bool find(httpd_conn_t *c, httpd_env_t *env, uint64_t now) {
    httpd_path_t p;
    int status = httpd_host_ok(c->req->host, env->hostname, env->conf)
                     ? httpd_path_parse(c->req->target, &p) : 421;
    if (!status) {
        if (!take_card(env))
            return false;
        switch (httpd_file_find(&p, env->conf, env->conf->gzip && c->req->gzip, c->file)) {
        case HTTPD_FILE_MORE:           // the next name of the path in the next pass
            env->again = true;
            return false;
        case HTTPD_FILE_OK:
        case HTTPD_FILE_LIST:
            status = 200;
            break;
        case HTTPD_FILE_DIR:
            status = 301;
            break;
        case HTTPD_FILE_BUSY:
            if (!busy_too_long(c, env, now))
                return false;
            status = 503;
            break;
        case HTTPD_FILE_DOWN:
            status = 503;
            break;
        default:
            status = 404;
            break;
        }
    }
    c->trying = false;
    answer(c, env, status, now);
    return true;
}

// A file's head: the server's own lines, under 256 bytes with a built-in type, and the rules'. A
// rule's type and headers share their text.
_Static_assert(HTTPD_CHUNK_MIN >= 512 + HTTPD_CONF_HEAD_MAX, "a file's head fits in the chunk");

// The response's head, and the body of one that isn't a file, in env->chunk: its length, or 0 if
// it doesn't fit (a redirect to a very long URL).
static __attribute__((noinline)) size_t build(const httpd_conn_t *c, httpd_env_t *env) {
    char *out = (char *)env->chunk;
    size_t cap = env->chunk_size, n;
    char body[128] = "";
    if (c->status == 421)
        snprintf(body, sizeof(body), "421 %s: use the board's address, or %s\n", reason(421),
                 env->hostname);
    else if (c->status != 200)
        snprintf(body, sizeof(body), "%u %s\n", c->status, reason(c->status));
    const bool list = c->status == 200 && c->file->list, file = c->status == 200 && !list;
    const size_t plain = file ? httpd_file_plain(c->file) : 0;
    const char *type = file ? httpd_file_type(env->conf, c->file->path, plain)
                       : list ? "text/html; charset=utf-8" : "text/plain; charset=utf-8";
    // A list's length isn't known yet: it ends with the connection.
    char length[48] = "";
    if (!list)
        snprintf(length, sizeof(length), "Content-Length: %llu\r\n",
                 file ? (unsigned long long)c->file->size : (unsigned long long)strlen(body));
    int w = snprintf(out, cap,
                     "HTTP/1.1 %u %s\r\nContent-Type: %s\r\n%s"
                     "Connection: close\r\nX-Content-Type-Options: nosniff\r\n%s%s%s%s%s",
                     c->status, reason(c->status), type, length,
                     list || (file && httpd_file_is_json(c->file->path, plain) &&
                              !httpd_conf_has_header(env->conf, c->file->path, plain, "cache-control"))
                         ? "Cache-Control: no-cache\r\n" : "",
                     file && env->conf->gzip ? "Vary: Accept-Encoding\r\n" : "",
                     file && c->file->gz ? "Content-Encoding: gzip\r\n" : "",
                     c->status == 405 ? "Allow: GET, HEAD\r\n" : "",
                     c->status == 503 ? "Retry-After: 1\r\n" : "");
    if (w < 0 || (size_t)w >= cap)
        return 0;
    n = (size_t)w;
    if (file)
        n += httpd_conf_headers(env->conf, c->file->path, plain, out + n, cap - n);
    if (c->status == 301) {
        static const char name[] = "Location: ";
        httpd_path_t p;
        if (n + sizeof(name) + 2 >= cap || httpd_path_parse(c->req->target, &p))
            return 0;
        memcpy(out + n, name, sizeof(name) - 1);
        n += sizeof(name) - 1;
        size_t k = httpd_path_location(&p, out + n, cap - n - 2);
        if (!k)
            return 0;
        n += k;
        memcpy(out + n, "\r\n", 2);
        n += 2;
    }
    size_t b = c->head ? 0 : strlen(body);
    if (n + 2 + b > cap)
        return 0;
    memcpy(out + n, "\r\n", 2);
    memcpy(out + n + 2, body, b);
    return n + 2 + b;
}

// Write n bytes, once room() has said it can be.
static bool put(httpd_conn_t *c, httpd_env_t *env, const void *from, size_t n, uint64_t now) {
    c->failing = !c->io->write(c->arg, from, n);
    if (c->failing)
        due(env, now + HTTPD_AGAIN_US);
    return !c->failing;
}

static bool send_head(httpd_conn_t *c, httpd_env_t *env, uint64_t now) {
    size_t n = build(c, env);
    if (!n) {                           // only a 301 can be too long; it was counted as one
        c->status = 414;
        n = build(c, env);
    }
    if (!c->io->room(c->arg, n)) {
        c->failing = false;
        due(env, now + HTTPD_AGAIN_US);
        return false;
    }
    if (!put(c, env, env->chunk, n, now))
        return false;
    c->req = NULL;                      // not read again: its owner takes the memory back
    if (c->status != 200 || c->head)
        c->state = S_FINISH;
    else
        c->state = c->file->list ? S_LIST : c->file->size ? S_BODY : S_FINISH;
    if (c->state == S_FINISH && c->file)
        httpd_file_close(c->file);      // a list was opened for a HEAD too
    return true;
}

// The next chunk of the file. False: nothing more now, or *gone.
static bool send_body(httpd_conn_t *c, httpd_env_t *env, uint64_t now, bool *gone) {
    uint64_t left = c->file->size - c->at;
    size_t want = left < env->chunk_size ? (size_t)left : env->chunk_size, got = 0;
    want = c->io->room(c->arg, want);   // before the card is read for nothing
    if (!want) {
        c->failing = false;
        c->trying = false;              // the file's second starts when it is asked for again
        due(env, now + HTTPD_AGAIN_US);
        return false;
    }
    if (!take_card(env))
        return false;
    httpd_file_result_t r = httpd_file_read(c->file, c->at, env->chunk, want, &got);
    if (r == HTTPD_FILE_BUSY) {
        *gone = busy_too_long(c, env, now);
        return false;
    }
    if (r != HTTPD_FILE_OK || got == 0) {
        *gone = true;
        return false;
    }
    c->trying = false;
    if (!put(c, env, env->chunk, got, now))
        return false;
    c->at += got;
    env->stats->bytes += got;
    if (c->at == c->file->size)
        c->state = S_FINISH;
    else
        env->again = true;              // the next chunk is another pass's
    return c->state == S_FINISH;
}

// The next piece of a directory's page: sent once it fills a segment or is the last, or made. False as
// for send_body().
static bool send_list(httpd_conn_t *c, httpd_env_t *env, uint64_t now, bool *gone) {
    httpd_list_t *l = c->file->list;
    if (l->len < HTTPD_LIST_SEND && !l->ended) {
        if (!take_card(env))
            return false;
        *gone = httpd_list_read(l, env->clock) != FS_OK;    // a reset, so that the browser sees it is cut
        env->again = true;
        return !*gone;
    }
    size_t n = c->io->room(c->arg, l->len);
    if (!n) {
        c->failing = false;
        due(env, now + HTTPD_AGAIN_US);
        return false;
    }
    if (!put(c, env, l->buf, n, now))
        return false;
    httpd_list_sent(l, n);
    env->stats->bytes += n;
    c->total_at += (uint64_t)n * 1000000u / HTTPD_RATE;
    if (l->ended && !l->len) {
        httpd_file_close(c->file);
        c->state = S_FINISH;
    }
    return true;
}

// The limits on sending: false once one has run out. The stall's clock runs while the client owes
// an acknowledgement or lwIP takes nothing, not while other connections have the room.
static bool in_time(httpd_conn_t *c, httpd_env_t *env, uint64_t now) {
    uint32_t acked = c->io->acked(c->arg);
    if (acked != c->acked || (c->io->drained(c->arg) && !c->failing)) {
        c->acked = acked;
        c->since = now;
    }
    if (now - c->since >= HTTPD_STALL_US || now >= c->total_at)
        return false;
    due(env, c->since + HTTPD_STALL_US);
    due(env, c->total_at);
    return true;
}

bool httpd_conn_step(httpd_conn_t *c, httpd_env_t *env, uint64_t now) {
    httpd_io_state_t io = c->io->poll(c->arg);
    if (io == HTTPD_IO_FAILED || io == HTTPD_IO_CLOSED) {
        bool early = io == HTTPD_IO_FAILED && c->state != S_LINGER;
        c->io->abort(c->arg);           // the transport's own memory
        return over(c, env, early);
    }
    if (c->state == S_OPEN) {
        if (io == HTTPD_IO_OPENING) {
            if (now - c->since >= HTTPD_HEAD_US)
                return cut(c, env);
            due(env, c->since + HTTPD_HEAD_US);
            return true;
        }
        c->state = S_HEAD;
        c->since = now;
    }
    bool more = true, gone = false;
    while (more && !gone) {
        if (c->state >= S_ANSWER && c->state < S_LINGER && !in_time(c, env, now))
            return cut(c, env);
        switch (c->state) {
        case S_HEAD:
            more = read_head(c, env, now, &gone);
            break;
        case S_FIND:
            more = find(c, env, now);
            break;
        case S_ANSWER:
            more = send_head(c, env, now);
            break;
        case S_BODY:
            more = send_body(c, env, now, &gone);
            break;
        case S_LIST:
            more = send_list(c, env, now, &gone);
            break;
        case S_FINISH:
            more = c->io->finish(c->arg);
            if (more)
                c->state = S_LINGER;
            else
                due(env, now + HTTPD_AGAIN_US);
            break;
        default:                        // S_LINGER
            if (!c->io->drained(c->arg)) {
                if (!in_time(c, env, now))
                    return cut(c, env);
                c->trying = false;
            } else {
                if (!c->trying) {       // the client's time starts when it has everything
                    c->trying = true;
                    c->since = now;
                }
                if (now - c->since >= HTTPD_LINGER_US) {
                    c->io->abort(c->arg);
                    return over(c, env, false);
                }
                due(env, c->since + HTTPD_LINGER_US);
            }
            more = false;
            break;
        }
    }
    return gone ? cut(c, env) : true;
}
