// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See service_stubs.h.

#include "service_stubs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "chat/chat.h"
#include "core/fault.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"
#include "core/wdog.h"
#include "cron/cron.h"
#include "cron/cron_port.h"
#include "edit/fshost.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "hardware/sync.h"
#include "net/http.h"
#include "pico/stdlib.h"
#include "core/meter.h"
#include "script/script_health.h"
#include "script/script_host.h"
#include "script/script_net.h"
#include "script/script_run.h"
#include "time/timesync.h"

static uint64_t clock_us = 700000000;
uint64_t time_us_64(void) { return clock_us += 10; }
void stub_pass_us(uint64_t us) { clock_us += us; }

// Text a caller hands over is read to its end, so that a sanitizer sees one that has none.
__attribute__((format(printf, 1, 0))) static void read_all(const char *fmt, va_list ap) {
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, ap);
    // FAKE_CORE1_PAST_ERROR behind the error's filler. No strstr(): libFuzzer would learn the text.
    unsigned filler = 0;
    for (const char *p = line; *p; p++) {
        if (filler >= 64 && *p == 1 && p[1] == 2) {
            fprintf(stderr, "a script's error was read past its end\n");
            abort();
        }
        filler = *p == 'e' ? filler + 1 : 0;
    }
}

// --- the shell -------------------------------------------------------------------------------------

static const shell_io_t io = {.name = "ssh", .crlf = true};
shell_t stub_sh;
bool stub_piped_in, stub_piped_out;
int stub_room;
char shell_eof[] = "";

static struct {
    shell_job_fn fn;
    void *arg;
    unsigned started;                   // tells a step that started another job
} job;
static struct {
    shell_answer_fn fn;
    void *arg;
    shell_ask_complete_fn tab;
    char *hist;
    size_t hist_size;
} ask;

static struct { shell_job_fn fn; void *arg; } behind[3];
static unsigned nbehind;
void shell_run_job(shell_t *sh, shell_job_fn fn, void *arg) {
    (void)sh;
    if (job.fn && job.arg != arg && nbehind < 3) {      // another line's (`&`): it goes on once this one is over
        behind[nbehind].fn = job.fn;
        behind[nbehind++].arg = job.arg;
    }
    job.fn = fn;
    job.arg = arg;
    job.started++;
}
bool shell_job_is(const shell_t *sh, shell_job_fn fn, const void *arg) {
    (void)sh;
    for (unsigned i = 0; i < nbehind; i++)
        if (behind[i].fn == fn && behind[i].arg == arg)
            return true;
    return job.fn == fn && job.arg == arg;
}
bool stub_failed, stub_failed_whole;
unsigned stub_line;
const void *shell_job_owner(shell_t *sh) { return (const char *)&sh->job + stub_line; }
void shell_job_failed(shell_t *sh) { stub_failed = true; stub_failed_whole = sh->job.whole; }
bool shell_input_piped(const shell_t *sh) { (void)sh; return stub_piped_in; }
bool shell_output_piped(const shell_t *sh) { (void)sh; return stub_piped_out; }
void shell_hide_input(shell_t *sh) { (void)sh; }
void shell_show_input(shell_t *sh) { (void)sh; }
int shell_write_space(shell_t *sh) { (void)sh; return stub_room; }
int shell_ewrite_space(shell_t *sh) { (void)sh; return stub_room; }
void shell_ewrite(shell_t *sh, const char *buf, size_t len) { shell_write(sh, buf, len); }
void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    volatile char sum = 0;
    for (size_t i = 0; i < len; i++)
        sum ^= buf[i];
    (void)sum;
    fake_core1_turn();
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    read_all(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    read_all(fmt, ap);
    va_end(ap);
}
bool stub_http_root;
static unsigned reads;
int shell_read_in(shell_t *sh, void *buf, size_t len) {
    (void)sh;
    switch (reads++ % 4) {
    case 0:  return 0;
    case 1:  return SHELL_IN_END;
    case 2:  return SHELL_IN_FAILED;
    default: memset(buf, 'i', len); return (int)len;
    }
}

char stub_asked[SHELL_LINE_MAX + 1];
void shell_ask_eof(shell_t *sh, const char *prompt, shell_answer_fn answer, void *arg) {
    snprintf(stub_asked, sizeof(stub_asked), "%s", prompt);
    shell_eprintf(sh, "%s", prompt);
    memset(&ask, 0, sizeof(ask));
    ask.fn = answer;
    ask.arg = arg;
}
bool shell_has_terminal(shell_t *sh) { (void)sh; return true; }
void shell_ask_here(shell_t *sh) { (void)sh; }
void shell_ask_complete_chars(shell_t *sh, shell_ask_complete_fn complete, const char *chars) {
    (void)sh, (void)chars;
    ask.tab = complete;
}
void shell_ask_history(shell_t *sh, char *buf, size_t size) {
    (void)sh;
    ask.hist = buf;
    ask.hist_size = size;
}
bool shell_question_pending_by(const shell_t *sh, shell_answer_fn fn, const void *arg) {
    (void)sh;
    return ask.fn && ask.fn == fn && ask.arg == arg;
}
void *shell_question_arg(const shell_t *sh, shell_answer_fn fn) {
    (void)sh;
    return ask.fn == fn ? ask.arg : NULL;
}
void shell_question_drop_by(shell_t *sh, shell_answer_fn fn, const void *arg) {
    if (shell_question_pending_by(sh, fn, arg))
        memset(&ask, 0, sizeof(ask));
}

bool stub_shell_question(void) { return ask.fn; }
void stub_shell_answer(char *answer) {
    if (!ask.fn)
        return;
    shell_answer_fn fn = ask.fn;
    void *arg = ask.arg;
    if (ask.hist && ask.hist_size)
        ask.hist[ask.hist_size - 1] = 0;        // the caller's still
    memset(&ask, 0, sizeof(ask));
    fn(&stub_sh, answer, arg);
}
static void took(const char *value, const char *note, void *arg) {
    (void)note, (void)arg;
    shell_eprintf(&stub_sh, "%s", value);
}
void stub_shell_tab(void) {
    if (ask.fn && ask.tab)
        ask.tab(&stub_sh, took, NULL);
}

// --- the full screen: a host with one view -------------------------------------------------------

static struct {
    fshost_t *h;
    const fsview_ops_t *ops;            // NULL: not running
    void *self;
    screen_t *scr;
    bool closing;
    fshost_then_fn then;
    void *then_arg;
} fs;

fshost_t *fshost_new(void) {
    memset(&fs, 0, sizeof(fs));
    return fs.h = malloc(sizeof(fshost_t));
}
void fshost_discard(fshost_t *h) {
    free(h);
    fs.h = NULL;
}
void fshost_then(fshost_t *h, fshost_then_fn then, void *arg) {
    (void)h;
    fs.then = then;
    fs.then_arg = arg;
}
void fshost_run(fshost_t *h, shell_t *sh, const fsview_ops_t *ops, void *self, screen_t *scr,
                prompt_t *prompt) {
    (void)h, (void)sh, (void)prompt;
    fs.ops = ops;
    fs.self = self;
    fs.scr = scr;
    job.fn = NULL;
    job.started++;
}
void fshost_close(fshost_t *h, int result) {
    (void)h, (void)result;
    fs.closing = true;
}
void fshost_ask_size(fshost_t *h) { (void)h; }
void fshost_pass_full(fshost_t *h) { (void)h; }
void fshost_drop_input(fshost_t *h, uint32_t n, bool rest) { (void)h; (void)n; (void)rest; }
void fshost_wake_on(fshost_t *h, uint32_t classes) { (void)h; (void)classes; }
void fshost_say(fshost_t *h, bool failed, const char *fmt, ...) {
    (void)h, (void)failed;
    va_list ap;
    va_start(ap, fmt);
    read_all(fmt, ap);
    va_end(ap);
}

static void screen_end(bool cancel) {
    const fsview_ops_t *ops = fs.ops;
    fshost_then_fn then = fs.then;
    void *arg = fs.then_arg;
    ops->stop(fs.h, fs.self, cancel);
    ops->free(fs.self);
    free(fs.h);
    memset(&fs, 0, sizeof(fs));
    then(&stub_sh, arg, cancel);
}

static bool screen_step(void) {
    fs.ops->step(fs.h, fs.self);
    if (fs.closing) {
        screen_end(false);
    } else {
        char *row = malloc(SCREEN_ROW_BYTES_FOR(fs.scr->cols));
        for (int r = 1; r <= fs.scr->rows; r++)
            fs.scr->render(fs.scr->ctx, r, row);
        free(row);
    }
    return true;
}

void stub_screen_key(int key) {
    if (fs.ops && !fs.closing)
        fs.ops->key(fs.h, fs.self, key);
}
void stub_screen_size(int rows, int cols) {
    if (fs.ops && !fs.closing)
        fs.ops->resize(fs.self, rows, cols);
}

bool stub_shell_job(void) { return job.fn; }
bool stub_shell_step(void) {
    if (fs.ops)
        return screen_step();
    if (!job.fn && nbehind) {
        job.fn = behind[--nbehind].fn;
        job.arg = behind[nbehind].arg;
    }
    if (!job.fn)
        return false;
    unsigned was = job.started;
    if (!job.fn(&stub_sh, job.arg, false) && job.started == was)
        job.fn = NULL;
    return true;
}
void stub_shell_cancel(void) {
    if (fs.ops) {
        stub_screen_key(0x03);
        return;
    }
    if (!job.fn)
        return;
    shell_job_fn fn = job.fn;
    void *arg = job.arg;
    job.fn = NULL;
    fn(&stub_sh, arg, true);
}
void stub_shell_gone(void) {
    for (int i = 0; i < 4 && ask.fn; i++)
        stub_shell_answer(NULL);
    if (fs.ops)
        screen_end(true);
    if (job.fn)
        stub_shell_cancel();
    memset(&ask, 0, sizeof(ask));
    script_host_forget(&stub_sh);
}

// --- HTTP and the network ------------------------------------------------------------------------

struct http_req {
    http_resp_t resp;
    uint8_t *body;
    size_t body_len;
    size_t left;
    bool in;
};
uint8_t stub_http_step;
static int http_open;
static const http_req_t *https[SCRIPT_RUNS];     // one for each script at most
bool stub_http_connecting(void) {
    for (unsigned i = 0; i < SCRIPT_RUNS; i++)
        if (https[i] && !https[i]->in)
            return true;
    return false;
}

static void read_text(const char *s) {
    if (s)
        shell_eprintf(&stub_sh, "%s", s);
}
http_req_t *http_start(const http_opts_t *o, const char **err) {
    read_text(o->method);
    read_text(o->url);
    read_text(o->content_type);
    for (const char *const *h = o->headers; h && *h; h++)
        read_text(*h);
    if (o->body_len > HTTP_BODY_MAX) {
        *err = "the body is too large";
        return NULL;
    }
    http_req_t *r = calloc(1, sizeof(*r));
    r->body = malloc(o->body_len + 1);
    if (o->body_len)
        memcpy(r->body, o->body, o->body_len);
    r->left = 9000;
    r->resp.status = 200;
    snprintf(r->resp.reason, sizeof(r->resp.reason), "%0*d", (int)sizeof(r->resp.reason) - 1, 0);
    memset(r->resp.hdr, 'h', sizeof(r->resp.hdr));
    r->resp.hdr_len = stub_http_step & 1 ? HTTP_HEADERS_MAX : 0;
    http_open++;
    stub_http_starts++;
    stub_http_root = o->root;
    unsigned i = 0;
    while (i < SCRIPT_RUNS && https[i])
        i++;
    if (i == SCRIPT_RUNS) {
        fprintf(stderr, "more HTTP requests than scripts\n");
        abort();
    }
    https[i] = r;
    return r;
}
http_state_t http_poll(http_req_t *r) {
    fake_core1_turn();
    switch (stub_http_step % 4) {
    case 0:  return r->in ? HTTP_BODY : HTTP_CONNECTING;
    case 1:  return HTTP_FAILED;
    case 2:  r->in = true; return HTTP_BODY;
    default: r->in = true; return HTTP_DONE;
    }
}
int http_read(http_req_t *r, void *buf, size_t len) {
    size_t n = stub_http_step & 8 ? 0 : r->left < len ? r->left : len;
    memset(buf, 'b', n);
    r->left -= n;
    return (int)n;
}
void http_close(http_req_t *r) {
    if (!r)
        return;
    for (unsigned i = 0; i < SCRIPT_RUNS; i++)
        if (https[i] == r)
            https[i] = NULL;
    free(r->body);
    free(r);
    http_open--;
}
const http_resp_t *http_response(const http_req_t *r) { return &r->resp; }
const char *http_error(const http_req_t *r) { (void)r; return "the server closed the connection"; }
const tls_stats_t *http_tls_stats(const http_req_t *r) {
    static const tls_stats_t s = {.cert_known = true};
    (void)r;
    return stub_http_step & 16 ? &s : NULL;
}
uint32_t http_headers_ms(const http_req_t *r) { (void)r; return 1; }
uint32_t http_elapsed_ms(const http_req_t *r) { (void)r; return 2; }
unsigned http_redirects(const http_req_t *r) { (void)r; return 0; }
bool http_decoded(const http_req_t *r) { (void)r; return false; }
const char *http_url(const http_req_t *r) { (void)r; return "https://example.org/"; }

static bool net_busy[SCRIPT_RUNS];
static int net_type[SCRIPT_RUNS];
bool stub_net_waits;
unsigned stub_net_starts, stub_http_starts;
unsigned stub_net_busy(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < SCRIPT_RUNS; i++)
        n += net_busy[i];
    return n;
}
int stub_http_open(void) { return http_open; }
bool script_net_serve(unsigned who, int type, const char *host, uint32_t count, uint8_t *out, size_t cap,
                   size_t *len, const char **err) {
    (void)count;
    read_text(host);
    if (net_busy[who] && type != net_type[who]) {
        fprintf(stderr, "a network request goes on for another kind\n");
        abort();
    }
    if (!net_busy[who]) {
        net_busy[who] = true;
        net_type[who] = type;
        stub_net_starts++;
        return false;
    }
    if (stub_net_waits)
        return false;
    net_busy[who] = false;
    memset(out, 'n', cap);
    *len = cap;
    *err = stub_http_step & 1 ? "no such host" : NULL;
    return true;
}
void script_net_drop(unsigned who) { net_busy[who] = false; }

int stub_held(void) {
    return http_open + !!ask.fn + !!job.fn + !!fs.h + (int)stub_net_busy();
}

// --- the card ----------------------------------------------------------------------------------------

uint32_t stub_card;
bool sdcard_mount(shell_t *sh) { (void)sh; return stub_card; }
bool sdcard_mount_retry(void) { return stub_card; }
bool sdcard_last_mount_no_card(void) { return true; }
bool sdcard_mounted(void) { return stub_card; }
uint32_t sdcard_generation(void) { return stub_card; }
files_card_t files_card(void) { return stub_card; }
bool files_card_changed(files_card_t card) { return card != stub_card; }
bool stub_runner;
const char *stub_refuses;
bool cron_is_runner(const shell_t *sh) { (void)sh; return stub_runner; }
bool cron_refuses(const shell_t *sh, const char *path) {
    return cron_is_runner(sh) && shell_is_root(sh) && stub_refuses && !strcmp(path, stub_refuses);
}
const char *config_user_name(const sos_config_t *cfg, uint16_t uid) {
    (void)cfg;
    return uid == SHELL_UID_ROOT ? "root" : uid == 1000 ? "ann" : uid == 1001 ? "bob" : NULL;
}
// (Weak: test_boot_adopted.c has the real ones.)
__attribute__((weak)) const stage_gate_t *stage_gate_find(const char *name) {
    static const stage_gate_t lua = {"lua", "/sys/bin/lua", 0755};
    return strcmp(name, lua.name) ? NULL : &lua;
}
__attribute__((weak)) bool stage_gate_allows(const fs_cred_t *who, const stage_gate_t *g, fs_err_t *why) {
    (void)who, (void)g, (void)why;
    return true;
}
const fs_cred_t *files_cred_of(uint16_t uid) { (void)uid; return &FS_USER; }
static fs_cred_t users[4];
static bool user_gone[4];
void stub_user_deleted(uint16_t uid) {
    users[uid % 4] = FS_USER;
    user_gone[uid % 4] = true;
}
const fs_cred_t *files_cred(const shell_t *sh) { return sh && sh->io ? files_cred_own(shell_uid(sh)) : &FS_USER; }
char stub_change[256];
unsigned stub_changes;
void shell_log_change_as(const shell_t *sh, uint16_t uid, const char *fmt, ...) {
    int n = snprintf(stub_change, sizeof(stub_change), "%s %u: ", sh ? "shell" : "none", (unsigned)uid);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(stub_change + n, sizeof(stub_change) - (size_t)n, fmt, ap);
    va_end(ap);
    stub_changes++;
}
const fs_cred_t *files_cred_own(uint16_t uid) {
    if (uid == FS_USER.uid)
        return &FS_USER;
    if (uid == SHELL_UID_ROOT)
        return &FS_ROOT;
    fs_cred_t *c = &users[uid % 4];
    if (!user_gone[uid % 4]) {
        *c = FS_USER;
        c->uid = c->gid = uid;
    }
    return user_gone[uid % 4] ? NULL : c;
}
bool files_warn_untrusted(shell_t *sh, const char *cmd, const char *path) {
    shell_eprintf(sh, "%s %s", cmd, path);
    return false;
}
void files_home_dir(uint16_t uid, const char *name, char *out, size_t cap) {
    snprintf(out, cap, uid == SHELL_UID_ROOT ? "/root" : user_gone[uid % 4] ? "/" : "/home/%s", name);
}
const char *cron_port_user_log(const fs_cred_t *who, const char *home, const char *line) {
    (void)who;
    shell_eprintf(&stub_sh, "%s %s", home, line);
    return NULL;
}

// --- the rest ----------------------------------------------------------------------------------------

unsigned stub_logged;
char stub_log_end[400];
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    stub_logged++;
    va_list ap;
    char said[200];
    va_start(ap, fmt);
    vsnprintf(said, sizeof(said), fmt, ap);
    va_end(ap);
    const size_t n = strlen(said) + 1, have = strlen(stub_log_end);
    const size_t drop = have + n < sizeof(stub_log_end) ? 0 : have + n + 1 - sizeof(stub_log_end);
    memmove(stub_log_end, stub_log_end + drop, have - drop + 1);
    snprintf(stub_log_end + have - drop, sizeof(stub_log_end) - (have - drop), "%s\n", said);
    va_start(ap, fmt);
    read_all(fmt, ap);
    va_end(ap);
}
bool log_quota_take(log_quota_t *q, unsigned per_sec) {
    if (clock_us - q->window_us >= 1000000) {
        q->window_us = clock_us;
        q->count = 0;
    }
    if (q->count < per_sec) {
        q->count++;
        return true;
    }
    q->dropped++;
    return false;
}
unsigned log_quota_dropped(log_quota_t *q) {
    unsigned n = q->dropped;
    q->dropped = 0;
    return n;
}
int chat_wall_from(const char *name, const char *text) {
    shell_eprintf(&stub_sh, "%s: %s", name, text);
    return 1;
}
bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    memset(out, 0x5a, len);
    return true;
}
size_t script_health_fill(const struct script_run *asks, script_health_table_t which, uint32_t arg, uint8_t *buf, size_t cap) {
    (void)asks, (void)arg;
    memset(buf, (int)which, cap);
    return cap;
}
unsigned stub_syncs;
const char *timesync_request_nts_limited(void) { stub_syncs++; return NULL; }
static bool clock_set;
bool timesync_clock_set(void) { return clock_set = !clock_set; }     // both answers, in turn
const char *fault_last(void) { return NULL; }
bool wdog_caused_reset(void) { return false; }
void (*stub_reboot)(void);
const char *stub_no_restart;
const char *updrun_no_restart(void);
const char *updrun_no_restart(void) { return stub_no_restart; }
void wdog_reboot(void) {
    stub_reboot();
    abort();
}
static sos_config_t cfg;
const sos_config_t *settings(void) { return &cfg; }

void stub_reset(void) {
    clock_set = false;
    stub_syncs = stub_net_starts = stub_http_starts = 0;
    stub_net_waits = false;
    stub_asked[0] = '\0';
    memset(&stub_sh, 0, sizeof(stub_sh));
    stub_sh.io = &io;
    stub_sh.login_uid = 1000;
    snprintf(stub_sh.login_user, sizeof(stub_sh.login_user), "ann");
    snprintf(stub_sh.cwd, sizeof(stub_sh.cwd), "/");
    stub_piped_in = stub_piped_out = false;
    stub_line = nbehind = 0;
    stub_http_step = 0;
    reads = 0;
    stub_room = 512;
    stub_card = 1;
    stub_runner = false;
    memset(user_gone, 0, sizeof(user_gone));
    stub_changes = 0;
    stub_change[0] = '\0';
    stub_refuses = NULL;
}

meter_memory_t stub_used_most;
meter_id_t meter_enter(meter_id_t id, uint64_t now_us) { (void)id, (void)now_us; return 7; }
void meter_memory(meter_id_t id, const meter_memory_t *m) { if (id == 7) stub_used_most = *m; }
