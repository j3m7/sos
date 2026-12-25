// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fake_core0.h.

#include "files/openfiles_abi.h"
#include "fake_core0.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/core1.h"
#include "core/core1_statics.h"
#include "core/core1_tick.h"
#include "core/loopwake.h"
#include "hardware/sync.h"
#include "lua/lua_core1.h"
#include "lua/lua_fp.h"
#include "lua/lua_mem.h"
#include "pico/stdlib.h"
#include "script/script_bridge.h"
#include "script/script_hash.h"
#include "script/script_health.h"
#include "script/script_http_ask.h"
#include "script/script_info.h"
#include "script/script_opts.h"
#include "edit/taskscreen_abi.h"

#define REQUEST_US 5000u                    // a request's time: a tick comes every ten
#define EVENTS_MAX 3000u                    // more: the script doesn't end

// --- what core 0 and the runner have ------------------------------------------------------------

script_job_t script_job;
script_ans_t script_ans;
volatile uint32_t script_out_tail;
core1_task_t core1_task;
core1_pulse_t core1_pulse;

static uint64_t clock_us, tick_at;
static wrong_t wrong;
static unsigned events, wrong_at, wakes, pieces, reads, keys, answers;
static const char *broken;
static const char *const *lines;
static uint32_t line_sent;
// What the prompt had left at the wake that said the line is done.
static struct {
    bool woken;
    uint8_t incomplete;
    uint32_t names_len;
} line_done;

uint64_t time_us_64(void) { return clock_us; }

bool core1_owns(const void *p, size_t len) { (void)p, (void)len; return true; }
void core1_stop(void) { core1_task.stop = true; }
void script_host_cut(const char *why) { (void)why; }
void script_host_show(struct shell *sh) { (void)sh; }
void script_host_stop(struct shell *sh) { (void)sh; }
bool script_host_at_prompt(void) { return false; }
void fault_test(const char *how);
void fault_test(const char *how) { (void)how; abort(); }
void fault_test_canary(void);
void fault_test_canary(void) { abort(); }

// Lua's float conversions are the C library's here (lua_fp.c needs newlib).
size_t lua_fp_size(void) { return 64; }
void lua_fp_begin(void *mem) { memset(mem, 0, 64); }
void lua_fp_end(void) {}
void lua_fp_forget(void) {}
size_t lua_fp_peak(void) { return 0; }
double sos_lua_fp_strtod(const char *restrict s, char **restrict end) { return strtod(s, end); }

static void broke(const char *what) {
    if (!broken)
        broken = what;
}

const char *fake_core0_broken(void) { return broken; }

// --- the record ----------------------------------------------------------------------------------

static char *rec;
static size_t rec_len, rec_cap;
static bool out_open;                       // the last record is output, still growing

static void put(const char *s, size_t n) {
    if (rec_len + n + 1 > rec_cap) {
        rec_cap = (rec_len + n + 1) * 2;
        rec = realloc(rec, rec_cap);
        if (!rec)
            abort();
    }
    memcpy(rec + rec_len, s, n);
    rec_len += n;
    rec[rec_len] = '\0';
}

__attribute__((format(printf, 1, 2))) static void say(const char *fmt, ...) {
    char s[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    put(s, n < (int)sizeof(s) ? (size_t)n : sizeof(s) - 1);
}

// Bytes as text; more than `most` as their start, their number and their sum.
static void bytes_to(const void *p, size_t n, size_t most) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n && i < most; i++) {
        if (b[i] >= ' ' && b[i] < 127 && b[i] != '\\')
            put((const char *)b + i, 1);
        else
            say(b[i] == '\n' ? "\\n" : "\\%02x", b[i]);
    }
    if (n > most) {
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < n; i++)
            h = (h ^ b[i]) * 16777619u;
        say("... (%zu bytes, %08" PRIx32 ")", n, h);
    }
}

static void bytes(const void *p, size_t n) { bytes_to(p, n, 200); }

static void line(const char *what) {
    if (out_open)
        say("\n");
    out_open = false;
    say("%s", what);
}

const char *fake_core0_record(size_t *len) {
    *len = rec_len;
    return rec;
}

const char *fake_core0_wrong_name(wrong_t w) {
    static const char *const names[] = {"nothing", "fails", "not-found", "empty",
                                        "garbled", "stop", "stop-fails"};
    return names[w];
}

static void drain(void) {
    uint32_t used = script_out_head - script_out_tail;
    if (used > SCRIPT_OUT_SIZE) {
        broke("more output than the ring holds");
        used = SCRIPT_OUT_SIZE;
    }
    if (!used)
        return;
    char s[SCRIPT_OUT_SIZE];
    for (uint32_t i = 0; i < used; i++)
        s[i] = script_job.out[(script_out_tail + i) % SCRIPT_OUT_SIZE];
    line("output ");
    bytes_to(s, used, sizeof(s));
    out_open = true;
    script_out_tail += used;
}

// --- events ----------------------------------------------------------------------------------------

static bool event(void) {
    if (++events > EVENTS_MAX) {
        fprintf(stderr, "a script doesn't end\n%.2000s\n", rec);
        abort();
    }
    bool now = events == wrong_at;
    if (now && (wrong == WRONG_STOP || wrong == WRONG_STOP_FAILS)) {
        line("stop asked\n");
        core1_task.stop = true;
    }
    return now;
}

static void pass(uint64_t us) {
    clock_us += us;
    if (clock_us >= tick_at) {
        tick_at = clock_us + CORE1_TICK_US;
        lua_kind.tick();
    }
}

void core1_sleep(uint64_t until_us) {
    if (core1_pulse.waiting != CORE1_WAIT_SLEEP)
        broke("a sleep that isn't told as one");
    event();
    uint64_t left = until_us > clock_us ? until_us - clock_us : 0;
    line("sleep");
    say(" %" PRIu64 " us, beats %" PRIu32 "\n", left, core1_pulse.beats);
    pass(left < CORE1_TICK_US ? left : CORE1_TICK_US);
}

// --- the answers -----------------------------------------------------------------------------------

static void fails(const char *why) {
    script_ans.result = -1;
    snprintf(script_ans.error, sizeof(script_ans.error), "%s", why);
}

static void gives(size_t len, int64_t result) {
    script_ans.len = (uint32_t)len;
    script_ans.result = result;
}

static const struct {
    const char *path;
    const char *text;                       // or `size` bytes made up
    uint32_t size;
} card[] = {
    {"/s/args.lua", "print(arg[0], #arg, ...)\nprint(require('beside'))\nprint(pcall(require, 'gone'))\n", 0},
    {"/s/beside.lua", "return 'beside me'\n", 0},
    {"/s/run.lua", "#!/sys/bin/lua\nerror('at line 2')\n", 0},
    {"/s/bad.lua", "x = = 1\n", 0},
    {"/home/ann/lib/mine.lua", "return 'from my lib'\n", 0},
    {"/var/lua/lib/shared/init.lua", "return 'shared'\n", 0},
    {"/var/lua/lib/broken.lua", "return (\n", 0},
    {"/w/small", "one\ntwo\nthree", 0},
    {"/w/empty", "", 0},
    {"/w/big", NULL, 10000},
    {"/w/even", NULL, 2 * SCRIPT_REQ_DATA},
};

static uint8_t made(uint32_t at) { return at % 61 == 60 ? '\n' : (uint8_t)('a' + at * 7 % 26); }

static int file(const char *path) {
    for (unsigned i = 0; i < sizeof(card) / sizeof(card[0]); i++)
        if (!strcmp(card[i].path, path))
            return (int)i;
    return -1;
}

static uint32_t size_of(int f) { return card[f].text ? (uint32_t)strlen(card[f].text) : card[f].size; }

static void missing(void) {
    fails("no such file");
    script_ans.result = SCRIPT_REQ_NOT_FOUND;
}

static void serve_read(void) {
    int f = file(script_req.path);
    if (f < 0) {
        missing();
        return;
    }
    uint32_t size = size_of(f), at = script_req.offset, n = at < size ? size - at : 0;
    if (n > SCRIPT_REQ_DATA)
        n = SCRIPT_REQ_DATA;
    if (script_req.run && n > 16)
        n = 16;                             // so that a script comes in several pieces, each with its mark
    for (uint32_t i = 0; i < n; i++)
        script_job.data[i] = card[f].text ? (uint8_t)card[f].text[at + i] : made(at + i);
    // The mark says which piece it was given with, so that the record shows whose mark comes back.
    script_ans.mark = (script_file_mark_t){.ino = (uint32_t)f + 1, .gen = ++reads, .size = size,
                                        .mtime = 5, .owner = 1000, .mode = SCRIPT_MARK_MODE | 0755};
    gives(n, 0);
}

// Three pages of two entries and an empty one, wherever it is asked.
static void serve_list(void) {
    uint64_t page = script_req.place;
    size_t n = 0;
    if (page < 3) {
        for (unsigned i = 0; i < 2; i++) {
            uint32_t size = (uint32_t)page * 100 + i;
            memcpy(script_job.data + n, &size, 4);
            script_job.data[n + 4] = (uint8_t)(i == 1);
            n += 5;
            n += (size_t)sprintf((char *)script_job.data + n, "e%u-%u", (unsigned)page, i) + 1;
        }
    }
    script_ans.place = page + 1;
    script_ans.arg = 77;
    gives(n, page < 3 ? 2 : 0);
}

static void info_end(script_info_t *w) {
    size_t n = script_info_end(w);
    if (!n)
        broke("the fake core 0's table doesn't fit");
    gives(n, 0);
}

static void serve_info(void) {
    script_info_t w;
    script_info_begin(&w, script_job.data, SCRIPT_REQ_DATA);
    uint32_t from = script_req.arg;
    if (script_req.offset == LH_DMESG) {
        script_info_open(&w, "entries");
        for (unsigned i = 0; i < 2 && from < 5; i++, from++) {
            script_info_open(&w, "");
            script_info_int(&w, "seq", from);
            script_info_close(&w);
        }
        script_info_close(&w);
        script_info_int(&w, "cursor", from);
        script_info_bool(&w, "lost", from == 4);
        script_info_bool(&w, "more", from < 5);
    } else if (script_req.offset == LH_HEALTH) {
        script_info_str(&w, "worst", from ? "later" : "warn");
        script_info_open(&w, "checks");
        script_info_open(&w, "");
        script_info_int(&w, "n", from);
        script_info_close(&w);
        script_info_close(&w);
        script_info_bool(&w, "more", from < 2);
        script_info_int(&w, "next", from + 1);
    } else {
        script_info_int(&w, "table", script_req.offset);
        script_info_num(&w, "half", 0.5);
        script_info_str(&w, "text", "words");
    }
    info_end(&w);
}

static void serve_net(void) {
    script_info_t w;
    script_info_begin(&w, script_job.data, SCRIPT_REQ_DATA);
    if (script_req.type == LR_SCAN) {
        for (int i = 0; i < 2; i++) {
            script_info_open(&w, "");
            script_info_str(&w, "ssid", i ? "far" : "near");
            script_info_int(&w, "rssi", -40 - 30 * i);
            script_info_close(&w);
        }
    } else {
        script_info_str(&w, "address", "192.0.2.7");
        script_info_int(&w, "received", 3);
    }
    info_end(&w);
}

// The status is the number in the URL's path (else 200); "/none": no body, "/big": 9000 bytes.
static uint32_t body_left;
static bool http_open;
static char asked_url[64];

static void serve_http_request(void) {
    static union {
        script_http_ask_t ask;
        uint8_t room[sizeof(script_http_ask_t) + SCRIPT_REQ_DATA];
    } u;
    memcpy(u.ask.packed, script_job.data, SCRIPT_REQ_DATA);
    http_opts_t o;
    if (script_req.len > SCRIPT_REQ_DATA || !script_http_unpack(&u.ask, script_req.len, &o)) {
        broke("an HTTP request that doesn't unpack");
        fails("malformed");
        return;
    }
    say("  %s %s type %s timeout %" PRIu32 " redirects %u", o.method, o.url,
        o.content_type ? o.content_type : "-", o.timeout_ms, o.max_redirects);
    for (unsigned i = 0; o.headers && o.headers[i]; i++)
        say(" [%s]", o.headers[i]);
    say(" body ");
    bytes(o.body, o.body_len);
    say("\n");
    if (http_open)
        say("  (drops the request before)\n");
    http_open = true;
    snprintf(asked_url, sizeof(asked_url), "%s", o.url);
    const char *at = strrchr(o.url, '/');
    int status = at ? atoi(at + 1) : 0;
    body_left = strstr(o.url, "/none") ? 0 : strstr(o.url, "/big") ? 9000 : 20;
    snprintf(script_ans.path, sizeof(script_ans.path), "Reason %d", status);
    script_ans.arg = 1;
    size_t n = (size_t)sprintf((char *)script_job.data, "server:made up\nx-two:a\nx-two:b\n");
    gives(n, status ? status : 200);
}

static void serve_http_read(void) {
    if (!http_open) {
        fails("no request");
        return;
    }
    uint32_t n = body_left < 3000 ? body_left : 3000;
    body_left -= n;
    for (uint32_t i = 0; i < n; i++)
        script_job.data[i] = made(body_left + i);
    if (!n) {
        http_open = false;
        script_http_stats_t s = {.redirects = 1, .headers_ms = 20, .elapsed_ms = 90, .tls = true,
                                 .handshake_us = 40000, .longest_step_us = 900, .heap_peak = 30000,
                                 .cert = true, .cert_not_before = 5, .cert_not_after = 6,
                                 .cert_subject = "example.org", .cert_issuer = "Some CA"};
        memcpy(script_job.data, &s, sizeof(s));
        snprintf((char *)script_job.data + sizeof(s), sizeof(asked_url), "%s", asked_url);
    }
    gives(n, 0);
}

// Two pages of two messages; a move's answer.
static void serve_mail(bool empty) {
    script_info_t w;
    script_info_begin(&w, script_job.data, SCRIPT_REQ_DATA);
    if (script_req.type == LR_MAIL_LIST) {
        uint32_t after = script_req.offset;
        script_info_str(&w, "dir", "/var/mail/me/INBOX/cur");
        script_info_int(&w, "uidvalidity", 7);
        script_info_int(&w, "next", after < 2 && !empty ? 2 : 0);
        script_info_open(&w, "messages");
        for (uint32_t i = 1; i <= 2 && !empty; i++) {
            char name[16];
            snprintf(name, sizeof(name), "m%u", (unsigned)(after + i));
            script_info_open(&w, "");
            script_info_int(&w, "uid", after + i);
            script_info_str(&w, "name", name);
            script_info_close(&w);
        }
        script_info_close(&w);
    } else {
        script_info_int(&w, "moved", script_req.offset);
    }
    info_end(&w);
}

static void serve_screen(void) {
    uint8_t *d = script_job.data;
    int n = 0;
    if (script_req.offset == SOS_CALL_SCREEN_KEY) {
        static const uint32_t typed[] = {'x', 27, SOS_KEY_RESIZE};
        if (keys < sizeof(typed) / sizeof(typed[0]))
            memcpy(d + 4, &typed[keys++], 4), n = 1;
    }
    if (script_req.offset != SOS_CALL_SCREEN_DRAW)
        d[0] = 24, d[1] = 0, d[2] = 80, d[3] = 0;
    gives(0, n);
}

// A file the script keeps open: one at a time, and what is written goes nowhere.
static void serve_files(void) {
    static int f;
    static uint32_t at;
    uint8_t *d = script_job.data;
    const uint32_t *arg = script_req.call.arg;
    switch (script_req.call.number) {
    case SOS_CALL_OPEN:
        d[script_req.len < SCRIPT_REQ_DATA ? script_req.len : 0] = '\0';
        f = file((const char *)d);
        at = 0;
        if (f < 0 && !(arg[0] & SOS_O_CREAT)) {
            fails("no such file");
            script_ans.arg = SOS_ENOENT;
        } else {
            gives(0, SOS_FD_FIRST);
        }
        break;
    case SOS_CALL_READ: {
        uint32_t size = f < 0 ? 0 : size_of(f), n = at < size ? size - at : 0;
        n = n < arg[1] ? n : arg[1];
        for (uint32_t i = 0; i < n; i++)
            d[i] = card[f].text ? (uint8_t)card[f].text[at + i] : made(at + i);
        at += n;
        gives(n, n);
        script_ans.arg = f < 0 || at >= size;
        break;
    }
    case SOS_CALL_WRITE: gives(0, script_req.len); break;
    case SOS_CALL_STAT: {
        d[script_req.len < SCRIPT_REQ_DATA ? script_req.len : 0] = '\0';
        int of = file((const char *)d);
        if (of < 0) {
            fails("no such file");
            script_ans.arg = SOS_ENOENT;
            break;
        }
        sos_stat_t st = {.bytes = sizeof(st), .mode = SOS_S_IFREG | 0640, .size = size_of(of), .mtime = 1766500000,
                         .ino = 12, .uid = 1000, .gid = 1000};
        memcpy(d, &st, sizeof(st));
        gives(sizeof(st), sizeof(st));
        break;
    }
    case SOS_CALL_LSEEK: {
        int64_t to = (int64_t)(arg[2] | (uint64_t)arg[3] << 32) + (arg[1] == SOS_SEEK_CUR ? at : 0);
        at = (uint32_t)to;
        memcpy(d, &to, sizeof(to));
        gives(sizeof(to), 0);
        break;
    }
    default: break;
    }
}

static void serve(void) {
    uint8_t *d = script_job.data;
    gives(0, 0);
    switch (script_req.type) {
    case LR_TIME: gives(0, 1766600000); break;
    case LR_READ: serve_read(); break;
    case LR_LIST: serve_list(); break;
    case LR_STAT: {
        int f = file(script_req.path);
        bool dir = !strcmp(script_req.path, "/w");
        if (f < 0 && !dir) {
            missing();
            break;
        }
        script_stat_t st = {.size = dir ? 0 : size_of(f), .time = 1766500000, .dir = dir, .dated = !dir};
        memcpy(d, &st, sizeof(st));
        break;
    }
    case LR_SAME: gives(0, !strcmp(script_req.path, (const char *)d)); break;
    case LR_HASH:
        if (script_req.offset == SCRIPT_HASH_FINAL)
            memset(d, 0xa5, 20), gives(20, 0);
        else if (script_req.offset == SCRIPT_HASH_FILE)
            gives(0, ++pieces % 3 ? 5000 : 0);
        break;
    case LR_REBOOT: fails("up for less than 10 minutes"); break;
    case LR_WALL: gives(0, 2); break;
    case LR_RANDOM:
        for (uint32_t i = 0; i < script_req.offset && i < SCRIPT_REQ_DATA; i++)
            d[i] = made(i + 3);
        gives(script_req.offset, 0);
        break;
    case LR_SCAN: case LR_RESOLVE: case LR_PING: serve_net(); break;
    case LR_INFO: serve_info(); break;
    case LR_HTTP_REQUEST: serve_http_request(); break;
    case LR_HTTP_READ: serve_http_read(); break;
    case LR_HTTP_CLOSE: http_open = false; break;
    case LR_STDIN: {
        uint32_t n = ++pieces <= 3 ? 700 : 0;
        n = n < script_req.offset ? n : script_req.offset;
        for (uint32_t i = 0; i < n; i++)
            d[i] = made(i + pieces * 1000);
        gives(n, 0);
        break;
    }
    case LR_INPUT:
        if (++answers % 2)
            gives((size_t)sprintf((char *)d, "typed %u", answers), 1);
        break;
    case LR_SCREEN: serve_screen(); break;
    case LR_MAIL_LIST: case LR_MAIL_MOVE: serve_mail(false); break;
    case LR_FILES: serve_files(); break;
    default: break;                         // done, with nothing to say
    }
}

// --- a request, as core 0 gets it ------------------------------------------------------------------

static void mark(const script_file_mark_t *m) {
    if (m->ino || m->gen || m->size || m->mtime || m->owner || m->mode)
        say(" mark %" PRIu32 "/%" PRIu32 "/%" PRIu32 "/%" PRIu32 "/%" PRIu32 "/%" PRIx32, m->ino, m->gen,
            m->size, m->mtime, m->owner, m->mode);
}

// The fields its kind uses (script_bridge.h). The others hold what an earlier request left: core 0
// doesn't look at them, so a change there is no change.
static void show(void) {
    const char *text = (const char *)script_job.data;
    const char *p = script_req.path;
    if (!memchr(p, '\0', sizeof(script_req.path)))
        broke("a path with no end");
    line("");
    switch (script_req.type) {
    case LR_LOG: say("LOG %" PRIu32 " ", script_req.offset); bytes(text, strlen(text)); break;
    case LR_TIME: say("TIME"); break;
    case LR_READ:
        say("READ %.256s at %" PRIu32 "%s", p, script_req.offset, script_req.run ? " to run" : "");
        mark(&script_req.mark);
        break;
    case LR_WRITE:
        say("WRITE %.256s kind %" PRIu32 " ", p, script_req.offset);
        if (script_req.len > SCRIPT_REQ_DATA)
            broke("a write larger than the payload");
        else
            bytes(text, script_req.len);
        break;
    case LR_LIST:
        say("LIST %.256s place %" PRIu64 " id %" PRIu32, p, script_req.place, script_req.arg);
        break;
    case LR_DIR_CLOSE: say("DIR_CLOSE %.256s", p); break;
    case LR_REMOVE: say("REMOVE %.256s how %" PRIu32, p, script_req.offset); break;
    case LR_MKDIR: say("MKDIR %.256s", p); break;
    case LR_RENAME: say("RENAME %.256s to %.256s how %" PRIu32, p, text, script_req.offset); break;
    case LR_STAT: say("STAT %.256s", p); break;
    case LR_SAME: say("SAME %.256s and %.256s", p, text); break;
    case LR_HASH:
        say("HASH step %" PRIu32 " alg %" PRIx32 " ", script_req.offset, script_req.arg);
        if (script_req.offset == SCRIPT_HASH_FILE)
            say("%.256s", p);
        else if (script_req.len > SCRIPT_REQ_DATA)
            broke("a hash's piece larger than the payload");
        else
            bytes(text, script_req.len);
        break;
    case LR_REBOOT: say("REBOOT "); bytes(text, strlen(text)); break;
    case LR_WALL: say("WALL "); bytes(text, strlen(text)); break;
    case LR_TIMESYNC: say("TIMESYNC"); break;
    case LR_RANDOM: say("RANDOM %" PRIu32, script_req.offset); break;
    case LR_SCAN: say("SCAN"); break;
    case LR_RESOLVE: say("RESOLVE %.256s", p); break;
    case LR_PING: say("PING %.256s count %" PRIu32, p, script_req.offset); break;
    case LR_INFO: say("INFO %" PRIu32 " arg %" PRIu32, script_req.offset, script_req.arg); break;
    case LR_HTTP_REQUEST: say("HTTP_REQUEST"); break;
    case LR_HTTP_READ: say("HTTP_READ"); break;
    case LR_HTTP_CLOSE: say("HTTP_CLOSE"); break;
    case LR_STDIN: say("STDIN %" PRIu32, script_req.offset); break;
    case LR_INPUT: say("INPUT%s ", script_req.arg ? " here" : ""); bytes(text, strlen(text)); break;
    case LR_SCREEN:
        say("SCREEN %" PRIu32, script_req.offset);
        if (script_req.offset == SOS_CALL_SCREEN_KEY)
            say(" wait %" PRIu32, script_req.arg);
        if (script_req.offset == SOS_CALL_SCREEN_DRAW) {
            say(" ");
            bytes(text, script_req.len <= SCRIPT_REQ_DATA ? script_req.len : 0);
        }
        break;
    case LR_MAIL_LIST:
        say("MAIL_LIST %.256s uidvalidity %" PRIu32 " after %" PRIu32, p, script_req.arg, script_req.offset);
        break;
    case LR_MAIL_MOVE:
        say("MAIL_MOVE %.256s uidvalidity %" PRIu32 " messages %" PRIu32 " ", p, script_req.arg, script_req.offset);
        if (script_req.len > SCRIPT_REQ_DATA)
            broke("a move larger than the payload");
        else
            bytes(text, script_req.len);
        break;
    case LR_FILES:
        say("FILES %" PRIu32, script_req.call.number);
        for (unsigned i = 0; i < 4; i++)
            say(" %" PRId32, (int32_t)script_req.call.arg[i]);
        say(" ");
        if (script_req.len > SCRIPT_REQ_DATA)
            broke("a call larger than the payload");
        else
            bytes(text, script_req.len);
        break;
    default:
        say("request %d, which this test doesn't know", (int)script_req.type);
        broke("a request this test doesn't know");
    }
    say(" | beats %" PRIu32 " waits %" PRIu32 " wakes %u\n", core1_pulse.beats, core1_pulse.waits, wakes);
}

// What core 0 answers "interrupted" for as long as the stop is asked (script_host.c): what waits.
static bool refused_by_a_stop(void) {
    switch (script_req.type) {
    case LR_SCAN: case LR_RESOLVE: case LR_PING: case LR_HTTP_REQUEST: case LR_HTTP_READ: case LR_HTTP_CLOSE:
    case LR_STDIN: case LR_INPUT: case LR_SCREEN: case LR_MAIL_LIST: case LR_MAIL_MOVE:
        return core1_task.stop;
    default: return false;
    }
}

static void prompt_answer(void) {
    if (!line_done.woken)
        broke("a line is done and core 0 wasn't woken after it was said");
    else if (line_done.incomplete != script_left.repl_incomplete || line_done.names_len != script_left.repl_names_len)
        broke("a line's result was written after it was said to be done");
    line("line done");
    say(" more %u names ", script_left.repl_incomplete);
    if (script_job.repl_complete && script_left.repl_names_len <= SCRIPT_REQ_DATA)
        bytes(script_job.data, script_left.repl_names_len);
    say(" | beats %" PRIu32 " wakes %u\n", core1_pulse.beats, wakes);
}

void loop_wake(uint32_t classes) {
    if (classes != WAKE_CORE1)
        broke("core 1 wakes the loop as something else");
    wakes++;
    if (script_req.seq == script_ans.seq) { // output, or a line that is done
        if (line_sent && script_left.repl_done == line_sent) {
            line_done.woken = true;
            line_done.incomplete = script_left.repl_incomplete;
            line_done.names_len = script_left.repl_names_len;
        }
        return;
    }
    if (script_req.seq != script_ans.seq + 1)
        broke("a request before the last one's answer");
    if (core1_pulse.waiting != CORE1_WAIT_CORE0)
        broke("a request that isn't told as a wait");
    drain();
    bool now = event();
    show();
    script_ans.type = script_req.type;
    memcpy(script_ans.path, script_req.path, sizeof(script_req.path));
    script_ans.place = script_req.place;
    script_ans.arg = script_req.arg;
    script_ans.mark = script_req.mark;
    script_ans.error[0] = '\0';
    // At the event itself WRONG_STOP is the race: answered, and the stop asked just after.
    if (!now && refused_by_a_stop()) {
        http_open = false;
        say("  refused: the script is being stopped\n");
        gives(0, 0);
        fails("interrupted");
    } else if (!now || wrong == WRONG_STOP) {
        serve();
    } else {
        // Core 0 drops a web request that failed, and one whose script is stopped.
        if (script_req.type == LR_HTTP_REQUEST || script_req.type == LR_HTTP_READ)
            http_open = false;
        say("  goes wrong: %s\n", fake_core0_wrong_name(wrong));
        gives(0, 0);
        if (wrong == WRONG_FAILS)
            fails("the fake core 0 says no");
        else if (wrong == WRONG_NOT_FOUND)
            missing();
        else if (wrong == WRONG_STOP_FAILS)
            fails("interrupted");
        else if (wrong == WRONG_GARBLED && (script_req.type == LR_INFO || script_req.type == LR_SCAN ||
                                            script_req.type == LR_RESOLVE || script_req.type == LR_PING ||
                                            script_req.type == LR_MAIL_LIST || script_req.type == LR_MAIL_MOVE))
            memset(script_job.data, 0xee, 40), gives(40, 0);
        else if (wrong == WRONG_EMPTY && script_req.type == LR_MAIL_LIST)
            serve_mail(true);               // its table always has a list (script_mail.c)
        else
            memset(script_job.data, 0, SCRIPT_REQ_DATA);
    }
    pass(REQUEST_US);
    script_ans.seq = script_req.seq;
}

// Core 1 waits, and not for an answer: for room in the output, or for a line.
void fake_core0_waited_for(void) {
    if (core1_pulse.waiting == CORE1_WAIT_OUTPUT) {
        event();
        line("");
        say("output is full | beats %" PRIu32 " wakes %u\n", core1_pulse.beats, wakes);
        if (!core1_task.stop)
            drain();
        pass(REQUEST_US);
    } else if (core1_pulse.waiting == CORE1_WAIT_LINE) {
        drain();
        if (line_sent == script_left.repl_done && line_sent)
            prompt_answer();
        const char *s = *lines;
        if (!s) {
            script_job.repl_quit = true;
            return;
        }
        lines++;
        core1_task.stop = false;            // as core 0 does before each line
        script_job.repl_reset = s[0] == '\x03';
        script_job.repl_complete = s[0] == '\t';
        if (script_job.repl_reset || script_job.repl_complete)
            s++;
        snprintf(script_job.repl_line, sizeof(script_job.repl_line), "%s", s);
        line("line ");
        bytes(s, strlen(s));
        say("\n");
        line_sent = ++script_job.repl_seq;
        line_done.woken = false;
    } else {
        broke("core 1 waits for nothing it says");
        abort();
    }
}

// --- a run ------------------------------------------------------------------------------------------

unsigned fake_core0_run(const fake_job_t *job, wrong_t w, unsigned at) {
    core1_statics_clear(__core1_script_start, __core1_script_end);   // as script_host.c's start_job()
    core1_statics_clear(__core1_lua_start, __core1_lua_end);
    memset(&script_job, 0, sizeof(script_job));
    memset(&script_ans, 0, sizeof(script_ans));
    memset(&core1_pulse, 0, sizeof(core1_pulse));
    memset(&core1_task, 0, sizeof(core1_task));
    script_out_tail = 0;
    clock_us = 10000000;
    tick_at = clock_us + CORE1_TICK_US;
    wrong = w;
    wrong_at = at;
    events = wakes = pieces = reads = keys = answers = line_sent = 0;
    http_open = false;
    rec_len = 0;
    out_open = false;
    put("", 0);

    uint32_t limit = job->limit ? job->limit : 128 * 1024;
    core1_mem_want_t want = lua_mem_want(limit, false);
    core1_mem_t mem = {.tag = want.tag};
    mem.block_len = (want.block + CORE1_MEM_ALIGN - 1) / CORE1_MEM_ALIGN * CORE1_MEM_ALIGN;
    mem.arena_len = (want.arena + CORE1_MEM_ALIGN - 1) / CORE1_MEM_ALIGN * CORE1_MEM_ALIGN;
    mem.block = aligned_alloc(CORE1_MEM_ALIGN, mem.block_len);
    mem.arena = aligned_alloc(CORE1_MEM_ALIGN, mem.arena_len);
    if (!mem.block || !mem.arena)
        abort();
    memset(mem.block, 0x5a, mem.block_len);
    memset(mem.arena, 0x5a, mem.arena_len);

    script_job.mem = &mem;
    script_job.mem_limit = limit;
    script_job.data = lua_mem_req_data(&mem);
    script_job.out = lua_mem_out_buf(&mem);
    snprintf(script_job.cwd, sizeof(script_job.cwd), "/w");
    if (job->path)
        snprintf(script_job.path, sizeof(script_job.path), "%s", job->path);
    if (job->home)
        snprintf(script_job.home, sizeof(script_job.home), "%s", job->home);
    if (job->zone) {
        snprintf(script_job.tz_name, sizeof(script_job.tz_name), "Test/Zone");
        snprintf(script_job.tz_rule, sizeof(script_job.tz_rule), "%s", job->zone);
    }
    if (job->arg) {
        script_job.args = job->arg;         // one word: packed as itself and its NUL
        script_job.args_len = strlen(job->arg) + 1;
    }
    script_job.code = job->code;
    script_job.code_len = job->code ? strlen(job->code) : 0;
    script_job.repl = job->lines != NULL;
    lines = job->lines;

    say("runs \"%s\"\n", lua_kind.detail());
    core1_task.state = CORE1_RUNNING;
    lua_kind.entry(NULL);
    core1_task.state = CORE1_IDLE;

    drain();
    line("ended");
    size_t error_len = strnlen(script_left.error, sizeof(script_left.error));
    if (error_len == sizeof(script_left.error))
        broke("an error with no end");
    // Not the exact peak: Lua's tables with keys that go by address grow a step earlier or later.
    bool sane = script_left.mem_peak > limit / 16 && script_left.mem_peak <= limit;
    say(" ok %u, peak %s, %" PRIu32 " ms, waiting %u, beats %" PRIu32 " waits %" PRIu32
        " wakes %u%s, error ", script_left.ok, sane ? "sane" : "wrong", script_left.run_ms, core1_pulse.waiting,
        core1_pulse.beats, core1_pulse.waits, wakes, http_open ? ", a web request left open" : "");
    bytes_to(script_left.error, error_len, error_len);
    say("\n");
    free(mem.block);
    free(mem.arena);
    return events;
}
