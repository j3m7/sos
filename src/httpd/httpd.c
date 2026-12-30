// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd.h"

#include <string.h>

#include "pico/time.h"

#include "core/board.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "fs/fs.h"
#include "httpd/httpd_rules.h"
#include "httpd/httpd_tcp.h"

#define RULES_AGAIN_US 1000000u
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
static httpd_conf_t *rules;             // the rules file's; NULL: the defaults
static bool rules_wait;                 // they couldn't be read, for want of a card: try again
static uint64_t rules_again;            // no sooner than this, after a try that failed
static bool rules_said;                 // the log has why
static char rules_why[HTTPD_RULES_WHY_MAX];
static const char *why_not;             // httpd_why_not(): rules_why, or a text of its own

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

// `config reset`: what it served was theirs.
static void owner_gone(void) {
    httpd_stop();
}

static void hook(void) {
    static bool hooked;
    if (!hooked)
        settings_on_owner_gone(owner_gone);
    hooked = true;
}

const httpd_conf_t *httpd_rules(void) {
    return rules ? rules : &httpd_conf_defaults;
}

// NULL frees what was there.
static void set_rules(httpd_conf_t *conf) {
    heap_release(HEAP_HTTP, rules);
    rules = conf;
    rules_wait = rules_said = false;
    rules_again = 0;
    httpd_tcp_places(httpd_rules()->connections);
}

static httpd_rules_t read_rules(void) {
    httpd_conf_t *conf;
    httpd_rules_t got = httpd_rules_read(&conf, rules_why);
    if (got == HTTPD_RULES_READ || got == HTTPD_RULES_NONE)
        set_rules(conf);
    return got;
}

// Connections that are open take each step with the rules there are then.
const char *httpd_reload(void) {
    httpd_rules_t got = read_rules();
    return got == HTTPD_RULES_NO_CARD                             ? "there is no card"
           : got == HTTPD_RULES_BAD || got == HTTPD_RULES_LATER ? rules_why : NULL;
}

// `card`: the card may be used now. At boot it may not be there yet, and nothing waits for it.
static const char *try_start(bool card) {
    if (!board_radio_ok())
        return "the Wi-Fi chip isn't working";
    httpd_conf_t *conf = NULL;
    httpd_rules_t got = card ? httpd_rules_read(&conf, rules_why) : HTTPD_RULES_NO_CARD;
    if (got == HTTPD_RULES_BAD || got == HTTPD_RULES_LATER)
        return rules_why;
    const char *why = httpd_tcp_open();
    if (why) {
        heap_release(HEAP_HTTP, conf);
        return why;
    }
    set_rules(conf);
    rules_wait = got == HTTPD_RULES_NO_CARD;
    hook();
    memset(&stats, 0, sizeof(stats));
    running = true;
    return NULL;
}

static const char *start(bool card) {
    if (!running)
        why_not = try_start(card);
    return why_not;
}

const char *httpd_start(void) {
    return start(true);
}

const char *httpd_why_not(void) {
    return why_not;
}

// A card is there at last, and nothing was served before it: as at a start, a file that is wrong
// means no server. One that can't be read just now is tried again.
static void rules_at_last(uint64_t now) {
    if (!fs_card_id() || now < rules_again)
        return;
    httpd_rules_t got = read_rules();
    if (got == HTTPD_RULES_BAD) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "httpd: stopped: %s", rules_why);
        httpd_stop();
        why_not = rules_why;
    } else if (got == HTTPD_RULES_LATER || got == HTTPD_RULES_NO_CARD) {
        rules_again = now + RULES_AGAIN_US;     // the main loop comes by at least every 100 ms
        if (got == HTTPD_RULES_LATER && !rules_said) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "httpd: the defaults for now: %s", rules_why);
            rules_said = true;
        }
    }
}

void httpd_stop(void) {
    why_not = NULL;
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
    set_rules(NULL);
}

httpd_boot_t httpd_at_boot(void) {
    return settings_unread(SETREC_SYSTEM) ? HTTPD_BOOT_UNKNOWN
         : settings()->httpd_on           ? HTTPD_BOOT_ON : HTTPD_BOOT_OFF;
}

const char *httpd_set_at_boot(bool on) {
    // As saved: flash isn't written for nothing.
    if (httpd_at_boot() == (on ? HTTPD_BOOT_ON : HTTPD_BOOT_OFF))
        return NULL;
    return settings_set(httpd_on, on);
}

void httpd_boot(void) {
    hook();
    if (!settings()->httpd_on)
        return;
    const char *why = start(false);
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
    unsigned places = httpd_rules()->connections, open = open_count();
    for (unsigned i = 0; i < HTTPD_CONNS && open < places; i++) {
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
        open++;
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
    uint64_t now = time_us_64();
    if (running && rules_wait)
        rules_at_last(now);
    if (!running)
        return;
    take(now);
    httpd_env_t env = {
        .hostname = settings()->hostname,
        .conf = httpd_rules(),
        .chunk = chunk,
        .chunk_size = CHUNK_SIZE,
        .stats = &stats,
        .clock = time_us_64,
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
        } else if (!conns[i].req && mem[i].req) {
            heap_release(HEAP_HTTP, mem[i].req);    // the request's head, once it is answered
            mem[i].req = NULL;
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
    out->rules = rules ? HTTPD_FROM_FILE : rules_wait ? HTTPD_FROM_NOTHING_YET : HTTPD_FROM_DEFAULTS;
    out->waiting = httpd_tcp_waiting(time_us_64(), &due);
}
