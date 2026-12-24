// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd.h"

#include <string.h>

#include "pico/time.h"

#include "core/board.h"
#include "core/featstore.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "fs/fs.h"
#include "httpd/httpd_tcp.h"

#define CHUNK_SIZE (2 * 1460)           // 2 segments
_Static_assert(CHUNK_SIZE >= HTTPD_CHUNK_MIN, "httpd_conn.h: a chunk holds any response's head");

static bool running;
static httpd_conn_t conns[HTTPD_CONNS];
static struct {
    http_req_t *req;
    httpd_file_t *file;
} mem[HTTPD_CONNS];
static uint8_t *chunk;                  // while any connection is open
static unsigned first;                  // whose turn at the card it is
static httpd_stats_t stats;

static bool at_boot, known;             // as saved; the record was read, so at_boot is right

static void release(unsigned i) {
    heap_release(HEAP_HTTP, mem[i].req);
    heap_release(HEAP_HTTP, mem[i].file);
    mem[i].req = NULL;
    mem[i].file = NULL;
}

static unsigned open_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < HTTPD_CONNS; i++)
        n += conns[i].io != NULL;
    return n;
}

// `config reset`: what it served was theirs, and the setting is erased with the record.
static void owner_gone(void) {
    at_boot = false;
    known = true;
    httpd_stop();
}

static void hook(void) {
    static bool hooked;
    if (!hooked)
        settings_on_owner_gone(owner_gone);
    hooked = true;
}

const char *httpd_start(void) {
    if (running)
        return NULL;
    if (!board_radio_ok())
        return "the Wi-Fi chip isn't working";
    const char *why = httpd_tcp_open();
    if (why)
        return why;
    hook();
    memset(&stats, 0, sizeof(stats));
    running = true;
    return NULL;
}

void httpd_stop(void) {
    if (!running)
        return;
    running = false;
    httpd_tcp_close();
    for (unsigned i = 0; i < HTTPD_CONNS; i++) {
        if (conns[i].io)
            conns[i].io->abort(conns[i].arg);
        if (mem[i].file)
            httpd_file_close(mem[i].file);
        memset(&conns[i], 0, sizeof(conns[i]));
        release(i);
    }
    heap_release(HEAP_HTTP, chunk);
    chunk = NULL;
}

static void take_setting(const uint8_t *list, size_t len, void *arg) {
    (void)arg;
    size_t n;
    const uint8_t *v = featrec_get(list, len, FEATREC_HTTPD_ON, &n);
    at_boot = v && n == 1 && v[0] == 1;
}

static bool put_setting(uint8_t *list, size_t *len, size_t cap, void *arg) {
    static const uint8_t one = 1;
    return featrec_put(list, len, cap, FEATREC_HTTPD_ON, &one, *(const bool *)arg ? 1 : 0);
}

httpd_boot_t httpd_at_boot(void) {
    return !known ? HTTPD_BOOT_UNKNOWN : at_boot ? HTTPD_BOOT_ON : HTTPD_BOOT_OFF;
}

const char *httpd_set_at_boot(bool on) {
    if (known && on == at_boot)
        return NULL;                    // as saved: flash isn't written for nothing
    const char *why = featstore_change(put_setting, &on);
    if (!why) {
        at_boot = on;
        known = true;
    }
    return why;
}

void httpd_boot(void) {
    hook();
    bool lost;
    const char *why = featstore_read(take_setting, NULL, &lost);
    known = !why || lost;               // a lost record says nothing: off
    if (why) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "httpd: can't tell if it starts at boot: %s", why);
        return;
    }
    if (!at_boot)
        return;
    why = httpd_start();
    if (why)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "httpd: not started at boot: %s", why);
    else
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "httpd: started at boot, on port 80");
}

bool httpd_running(void) {
    return running;
}

// Give waiting connections the free places. Each needs memory that leaves the heap its reserve;
// without it the connection is answered with a 503.
static void take(uint64_t now) {
    for (unsigned i = 0; i < HTTPD_CONNS; i++) {
        if (conns[i].io)
            continue;
        void *io = httpd_tcp_take(now);
        if (!io)
            return;
        if (!chunk)
            chunk = heap_alloc_reserved_in(HEAP_HTTP, FS_HEAP_FILES, CHUNK_SIZE);
        if (chunk) {
            mem[i].req = heap_alloc_reserved(HEAP_HTTP, sizeof(http_req_t));
            mem[i].file = heap_alloc_reserved(HEAP_HTTP, sizeof(httpd_file_t));
        }
        if (!mem[i].req || !mem[i].file || !httpd_tcp_receive(io))
            release(i);
        httpd_conn_start(&conns[i], &httpd_tcp_io, io, mem[i].req, mem[i].file, now);
    }
}

// Without the chunk buffer every open connection is one that gets a 503 (take()), and that fits
// here. A frame of its own, so that only then does the stack hold it.
static __attribute__((noinline)) bool step_without(httpd_conn_t *c, httpd_env_t *env,
                                                   uint64_t now) {
    uint8_t small[320];
    env->chunk = small;
    env->chunk_size = sizeof(small);
    bool on = httpd_conn_step(c, env, now);
    env->chunk = NULL;
    return on;
}

void httpd_poll(void) {
    if (!running)
        return;
    uint64_t now = time_us_64();
    take(now);
    httpd_env_t env = {
        .hostname = settings()->hostname,
        .chunk = chunk,
        .chunk_size = CHUNK_SIZE,
        .stats = &stats,
        .card = true,                   // one use of the card in a pass: SSH and the console wait
        .due = UINT64_MAX,
    };
    env.crowded = httpd_tcp_waiting(now, &env.due) > 0;
    bool freed = false;
    unsigned from = first;
    for (unsigned k = 0; k < HTTPD_CONNS; k++) {
        unsigned i = (from + k) % HTTPD_CONNS;
        if (!conns[i].io)
            continue;
        bool had = env.card;
        bool on = chunk ? httpd_conn_step(&conns[i], &env, now)
                        : step_without(&conns[i], &env, now);
        if (had && !env.card)
            first = (i + 1) % HTTPD_CONNS;
        if (!on) {
            release(i);
            freed = true;
        }
    }
    if (freed && open_count() == 0) {
        heap_release(HEAP_HTTP, chunk);
        chunk = NULL;
    }
    if (env.again || (freed && env.crowded))
        loop_due_now();
    else if (env.due != UINT64_MAX)
        loop_due(env.due);
}

void httpd_status(httpd_status_t *out) {
    uint64_t due = UINT64_MAX;
    memset(out, 0, sizeof(*out));
    out->since = stats;
    out->turned_away = httpd_tcp_turned_away();
    if (!running)
        return;
    out->open = open_count();
    out->waiting = httpd_tcp_waiting(time_us_64(), &due);
}
