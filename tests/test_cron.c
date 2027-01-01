// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/cron/cron.c (docs/design/cron.md): the table and its file, `cron add`'s
// checks, the tick, one task at a time, the runner's output in the log and its rate limit, the
// time limit, `cron stop` from SSH, `cron off` persisting, the crash marker, and scripts run as
// tasks (#685's check on the runner's non-admin shell). The board is cron_port.h's fakes below.
// Built twice: as on a Pico 2 W (no PSRAM pool) and, as test_cron_psram, over a pool
// (core/psheap.c over a buffer, docs/design/psram.md §7 phase 3), where the runner is HEAP_BULK's.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#ifdef SOS_CRON_PSRAM
#include "core/psheap.h"
#endif
#include "cron/cron.h"
#include "script/script_rights.h"
#include "cron/cron_port.h"
#include "cron/cron_sched.h"
#include "files/path.h"
#include "script_fake_fs.h"
#include "shell/complete.h"
#include "shell/login.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "test.h"
#include "time/timeconv.h"
#include "core/settings.h"
#include "stub_hostname.h"

// The settings can be saved (shell_dispatch() asks).
const char *settings_may_save(void) { return NULL; }

// --- the log -----------------------------------------------------------------------------------

static char logged[16384];
static size_t logged_len;
static int log_lines;

void log_vmsg(int priority, const char *fmt, va_list ap) {
    (void)priority;
    char line[LOG_LINE_MAX + 1];
    vsnprintf(line, sizeof(line), fmt, ap);
    log_lines++;
    int n = snprintf(logged + logged_len, sizeof(logged) - logged_len, "%s\n", line);
    if (n > 0 && (size_t)n < sizeof(logged) - logged_len)
        logged_len += (size_t)n;
}

void log_msg(int priority, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vmsg(priority, fmt, ap);
    va_end(ap);
}

static uint64_t now_us;

uint64_t shell_now_us(void) {
    return now_us;
}

bool log_quota_take(log_quota_t *q, unsigned per_sec) {
    if (now_us - q->window_us >= 1000000u) {
        q->window_us = now_us;
        q->count = 0;
    }
    if (q->count >= per_sec) {
        q->dropped++;
        return false;
    }
    q->count++;
    return true;
}

unsigned log_quota_dropped(log_quota_t *q) {
    unsigned n = q->dropped;
    q->dropped = 0;
    return n;
}

// What a user's task wrote to their cron.log: "<uid> <home>: <line>\n" for each line, and why not.
static char ulog[8192];
static const char *ulog_why;

static void log_clear(void) {
    ulog[0] = 0;
    logged[0] = 0;
    logged_len = 0;
    log_lines = 0;
}

static bool in_log(const char *s) {
    if (strstr(logged, s))
        return true;
    fprintf(stderr, "not in the log: '%s'\nthe log:\n%s", s, logged);
    return false;
}

// In the cron.log of a user's home, "<uid> <home>: <line>" (the output of their tasks, §8.1).
static bool in_ulog(const char *s) {
    if (strstr(ulog, s))
        return true;
    fprintf(stderr, "not in the user's cron.log: '%s'\nit:\n%s", s, ulog);
    return false;
}

// --- the board (cron_port.h) -------------------------------------------------------------------

static bool clock_ok = true;
static int64_t now_t;
static int32_t zone_offset;
static uint32_t card = 1;
// The card's files: cron.tab, .part and .old.
static const char *const fs_names[] = {"/var/conf/cron.tab", "/var/conf/cron.tab.part",
                                       "/var/conf/cron.tab.old"};
static struct {
    char data[8192];
    int len;                        // CRON_FILE_NONE: no file
} fs[3] = {{.len = CRON_FILE_NONE}, {.len = CRON_FILE_NONE}, {.len = CRON_FILE_NONE}};
#define tab_file (fs[0].data)
#define tab_len (fs[0].len)
static int fs_ops_left = -1;        // >= 0: the board loses power after that many more changes
static int32_t zone_id;
static const char *tab_write_fails;
static int tab_writes;
static bool off, off_save_fails;
static uint32_t marker;
static const char *crash;

bool cron_port_clock_checked(void) {
    return clock_ok;
}
int64_t cron_port_now(void) {
    return now_t;
}
static uint64_t next_minute_us;
uint64_t cron_port_next_minute_us(void) {
    return next_minute_us;
}
static int64_t dst_at;               // non-zero: dst_step more from then on (a DST change)
static int32_t dst_step = 3600;
int32_t cron_port_offset(int64_t t) {
    return zone_offset + (dst_at && t >= dst_at ? dst_step : 0);
}
void cron_port_show(int64_t t, char *buf, unsigned len) {
    timeconv_cal_t c;
    timeconv_to_cal(t + cron_port_offset(t), &c);
    snprintf(buf, len, "%04d-%02d-%02d %02d:%02d %s", c.year, c.month, c.day, c.hour, c.min,
             zone_offset ? "CET" : "UTC");
}
uint32_t cron_port_card(void) {
    return card;
}
static uint32_t mounts_to;          // cron_port_mount() mounts this card; 0: none is in
static bool mount_fails;            // one is in, and can't be mounted
static int mount_tries;
cron_mount_t cron_port_mount(void) {
    mount_tries++;
    CHECK_EQ(card, 0);
    if (mount_fails)
        return CRON_MOUNT_FAILED;
    card = mounts_to;
    return card ? CRON_MOUNTED : CRON_MOUNT_NONE;
}
static bool not_adopted;            // the card isn't adopted: no entry starts
bool cron_port_card_adopted(void) {
    return !not_adopted;
}
uint32_t cron_port_zone(void) {
    return (uint32_t)zone_id;
}
static int fs_file(const char *path) {
    for (int i = 0; i < 3; i++)
        if (!strcmp(path, fs_names[i]))
            return i;
    fprintf(stderr, "unexpected file %s\n", path);
    abort();
}
// A change the card makes, or (the power gone) doesn't.
static bool fs_op(void) {
    if (fs_ops_left == 0)
        return false;
    if (fs_ops_left > 0)
        fs_ops_left--;
    return true;
}
// What cron_port_may_run() says of a path (the runner's open "to run"): NULL, or why not, for the
// path in run_refused_path (any path when that is NULL and run_refused_why is set).
static const char *run_refused_path;
static const char *run_refused_why;
static int probes;
static uint16_t probe_uid = 9999;       // whose credential the last probe was for
// Who may be an entry's user (§8.1), their credentials and homes: root, alice 1000 and bob 1001.
// no_cred_uid: a user the credential table has no record for. removed_uid: a user taken away.
static const fs_cred_t root_cred = {.uid = 0, .gid = 0, .flags = FS_CRED_ROOT};
static fs_cred_t creds[4] = {{.uid = 1000, .gid = 1000}, {.uid = 1001, .gid = 1001},
                             {.uid = 1002, .gid = 1002}, {.uid = 1003, .gid = 1003}};
static const char *const user_names[4] = {"alice", "bob", "carol", "dave"};
static int no_cred_uid = -1, removed_uid = -1;
static const char *untrusted_path, *untrusted_path2, *untrusted_why;
static char untrusted_asked[64];
static const char *untrusted_at = "";
bool cron_port_user(uint16_t uid, char *name, size_t size) {
    const char *n = uid == 0 ? "root" : uid >= 1000 && uid < 1004 ? user_names[uid - 1000] : NULL;
    if (!n || (int)uid == removed_uid)
        return false;
    snprintf(name, size, "%s", n);
    return true;
}
int cron_port_uid(const char *name) {
    if (!strcmp(name, "root"))
        return 0;
    for (int i = 0; i < 4; i++)
        if (!strcmp(name, user_names[i]))
            return 1000 + i;
    return -1;
}
const fs_cred_t *cron_port_cred(uint16_t uid) {
    if (uid == 0)
        return &root_cred;
    if ((int)uid == no_cred_uid)
        return NULL;
    static const fs_cred_t nobody = {.uid = SHELL_UID_NOBODY, .gid = SHELL_UID_NOBODY};
    if (uid == SHELL_UID_NOBODY)
        return &nobody;
    return uid >= 1000 && uid < 1004 ? &creds[uid - 1000] : NULL;
}
static int no_home_uid = -1;
void cron_port_home(uint16_t uid, const char *name, char *out, size_t cap) {
    if (uid == no_home_uid) {
        snprintf(out, cap, "/");
        return;
    }
    snprintf(out, cap, "%s%s", uid ? "/home/" : "/root", uid ? name : "");
}
const char *cron_port_untrusted(uint16_t uid, const char *path, char *at, size_t at_size) {
    if (at)
        snprintf(at, at_size, "%s", untrusted_at);
    snprintf(untrusted_asked, sizeof(untrusted_asked), "%u %s", (unsigned)uid, path);
    return (untrusted_path && !strcmp(untrusted_path, path)) ||
                   (untrusted_path2 && !strcmp(untrusted_path2, path))
               ? untrusted_why
               : NULL;
}
const char *cron_port_user_log(const fs_cred_t *who, const char *home, const char *line) {
    if (ulog_why)
        return ulog_why;
    size_t n = strlen(ulog);
    snprintf(ulog + n, sizeof(ulog) - n, "%u %s: %s\n", (unsigned)who->uid, home, line);
    return NULL;
}
static bool irc_gone;               // it was removed again
byname_kind_t shell_byname(shell_t *sh, const char *word, int nwords, char *path, size_t psize, script_opts_t *opts, char *msg, size_t msize) {
    (void)sh, (void)nwords, (void)opts, (void)msg, (void)msize;
    if (strcmp(word, "/var/bin/irc") || irc_gone)
        return BYNAME_NOT;
    snprintf(path, psize, "%s", word);
    return BYNAME_NATIVE;
}
static bool tar_there;              // the package tar is installed
static const char *own_bin;         // a name that alice has in her own bin
// irc and plot-2 are programs in /var/bin; plot is a script there.
bool cron_port_installed(const fs_cred_t *who, uint16_t uid, const char *name) {
    (void)who;
    return (!strcmp(name, "irc") || !strcmp(name, "plot-2") || (tar_there && !strcmp(name, "tar"))) && !(uid == 1000 && own_bin && !strcmp(own_bin, name));
}
const char *cron_port_may_run(const fs_cred_t *who, const char *path) {
    probes++;
    probe_uid = who->uid;
    if (!run_refused_why || (run_refused_path && strcmp(path, run_refused_path)))
        return NULL;
    return run_refused_why;
}
static const char *read_fails;      // cron_port_read() fails with this (a card error)
static uint64_t read_takes_us;      // after this long
static int reads;
int cron_port_read(const char *path, char *buf, size_t size, const char **why) {
    reads++;
    if (read_fails) {
        now_us += read_takes_us;
        *why = read_fails;
        return -1;
    }
    int f = fs_file(path);
    if (fs[f].len == CRON_FILE_NONE)
        return CRON_FILE_NONE;
    if ((size_t)fs[f].len > size) {
        *why = "too long";
        return -1;
    }
    memcpy(buf, fs[f].data, (size_t)fs[f].len);
    return fs[f].len;
}
const char *cron_port_write(const char *path, const char *buf, size_t len) {
    if (tab_write_fails)
        return tab_write_fails;
    int f = fs_file(path);
    if (fs_ops_left == 0) {         // cut short: half of it
        memcpy(fs[f].data, buf, len / 2);
        fs[f].len = (int)(len / 2);
        return "the power went";
    }
    fs_op();
    tab_writes++;
    memcpy(fs[f].data, buf, len);
    fs[f].data[len] = 0;
    fs[f].len = (int)len;
    return NULL;
}
int cron_port_rename(const char *from, const char *to) {
    int a = fs_file(from), b = fs_file(to);
    if (fs[a].len == CRON_FILE_NONE)
        return CRON_FILE_NONE;
    if (fs[b].len != CRON_FILE_NONE || !fs_op())
        return -1;                  // there already
    fs[b] = fs[a];
    fs[a].len = CRON_FILE_NONE;
    return 0;
}
int cron_port_unlink(const char *path) {
    int f = fs_file(path);
    if (fs[f].len == CRON_FILE_NONE)
        return CRON_FILE_NONE;
    if (!fs_op())
        return -1;
    fs[f].len = CRON_FILE_NONE;
    return 0;
}
bool cron_port_off(void) {
    return off;
}
const char *cron_port_set_off(bool o) {
    if (off_save_fails)
        return "on trial";
    off = o;
    return NULL;
}
uint32_t cron_port_marker(void) {
    return marker;
}
void cron_port_set_marker(uint32_t v) {
    marker = v;
}

// heap_alloc() wrapped (-Wl,--wrap=heap_alloc): allocations of allocs_fail_from bytes up to
// (not including) allocs_fail_below fail, as on a board with just enough free heap for the
// table's read buffer and maybe some small blocks (#889); allocs_fail_below 0: none fails.
static size_t allocs_fail_from, allocs_fail_below;
void *__real_heap_alloc(heap_tag_t tag, size_t n);
void *__wrap_heap_alloc(heap_tag_t tag, size_t n);
void *__wrap_heap_alloc(heap_tag_t tag, size_t n) {
    if (n >= allocs_fail_from && n < allocs_fail_below)
        return NULL;
    return __real_heap_alloc(tag, n);
}

// SRAM's free bytes as the board's heap would say them (core/heap.c's, weak in heaptag.c):
// plenty, unless a test puts SRAM short of its reserve.
static size_t fake_free = SIZE_MAX;
size_t heap_free(void) {
    return fake_free;
}

#ifdef SOS_CRON_PSRAM
#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// Take all the pool will give, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool(void) {
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    CHECK_EQ(psheap_largest_free(), 0);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}
#endif

// Only SRAM for the runner, as on a Pico 2 W: the pool, if any, is filled until fresh().
static void sram_only(void) {
#ifdef SOS_CRON_PSRAM
    fill_pool();
#endif
}

// The marker cron.c sets while entry n runs its line `what` (the magic, 8 bits of the line's
// FNV-1a hash, n): what a crash leaves in the register.
static uint32_t marker_for(unsigned n, const char *what) {
    uint32_t h = 2166136261u;
    for (const char *c = what; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    return 0xC7A50000u | ((h ^ h >> 8 ^ h >> 16 ^ h >> 24) & 0xffu) << 8 | n;
}
const char *cron_port_crash(void) {
    return crash;
}
const char *cron_port_session(const shell_t *s) {
    return s->io->console ? "console" : "ssh test";
}
// What cron add says to a line that isn't a Lua task (#1137's options in it).
#define GIVE_PATH "cron: give the path (lua <file>, sh <file>, native <file>, or /var/bin/<program>)"
#define LUA_USE "cron: a Lua task is 'lua [-p | -s] [-m <size>] [-f] <file>'"

// Lua tasks: what was started, its state, stops asked for.
static const char *boot_why, *boot_todo = "";
const char *cron_port_boot_refused(char *todo, size_t size) {
    snprintf(todo, size, "%s", boot_todo);
    return boot_why;
}
static unsigned boot_notes;
void cron_port_boot_note(void) { boot_notes++; }
static bool no_lua;
bool cron_port_has_lua(void) { return !no_lua; }
static const char *lua_refuse;
static char lua_path[64], lua_tag[16];
static int lua_state = CRON_LUA_RUNNING, lua_stops;
static uint32_t lua_handle;
static script_opts_t script_opts;                 // the last start's -p and -m

static uint16_t lua_uid = 9999;             // the last start's user
static char lua_user[16];
const char *cron_port_lua_start(const char *path, const char *tag, const script_opts_t *opts,
                                uint16_t uid, const char *name, uint32_t *handle) {
    if (lua_refuse)
        return lua_refuse;
    lua_uid = uid;
    snprintf(lua_user, sizeof(lua_user), "%s", name);
    script_opts = *opts;
    snprintf(lua_path, sizeof(lua_path), "%s", path);
    snprintf(lua_tag, sizeof(lua_tag), "%s", tag);
    lua_state = CRON_LUA_RUNNING;
    *handle = ++lua_handle;
    return NULL;
}
int cron_port_lua_state(uint32_t handle) {
    return handle == lua_handle ? lua_state : CRON_LUA_FAILED;
}
void cron_port_lua_stop(uint32_t handle) {
    if (handle == lua_handle)
        lua_stops++;
}

static cron_core1_t core1_is;
static int native_runs;
cron_core1_t cron_port_core1(void) { return core1_is; }

static int shells_gone;
void cron_port_shell_gone(shell_t *s) {
    (void)s;
    shells_gone++;
}

// --- the shell around it -----------------------------------------------------------------------

typedef struct {
    const char *in;
    size_t in_len, in_pos;
    char out[8192];
    size_t out_len;
} chan_t;

static int chan_read(void *ctx, char *buf, int len) {
    chan_t *c = ctx;
    size_t n = c->in_len - c->in_pos;
    if (n > (size_t)len)
        n = (size_t)len;
    memcpy(buf, c->in + c->in_pos, n);
    c->in_pos += n;
    return (int)n;
}

static void chan_write(void *ctx, const char *buf, int len) {
    chan_t *c = ctx;
    if (c->out_len + (size_t)len >= sizeof(c->out))
        c->out_len = 0;
    memcpy(c->out + c->out_len, buf, (size_t)len);
    c->out_len += (size_t)len;
    c->out[c->out_len] = 0;
}

static int chan_none(void *ctx) {
    (void)ctx;
    return -1;
}

static const shell_io_t io_console = {.name = "console", .read = chan_read, .write = chan_write,
                                      .console = true, .columns = chan_none};
static const shell_io_t io_ssh = {.name = "ssh", .read = chan_read, .write = chan_write,
                                  .columns = chan_none};

static chan_t con_chan, ssh_chan;
static shell_t con, ssh;

// The fake commands' state.
static int slow_steps;
static char slow_reason[64];

static bool slow_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        snprintf(slow_reason, sizeof(slow_reason), "%s", shell_stop_reason(s));
        shell_printf(s, "slow: stopped (%s)\n", shell_stop_reason(s));
        return false;
    }
    slow_steps++;
    return true;
}

// "room <n>": waits for n bytes of output room before each of its three lines, as cp, mv, mkdir
// and rm wait before each name.
static int room_need, room_lines;

static bool room_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    if (!shell_job_room(s, room_need))
        return true;
    shell_printf(s, "room line %d\n", ++room_lines);
    return room_lines < 3;
}

// "long <n> <size>": n messages of size bytes ("aaa...end<i>" and a newline), each after a wait for
// room as cp's; between two, 20 dashes with no newline, so the next starts in a line begun.
static int long_n, long_size, long_said;

static bool long_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    if (!shell_job_room(s, 768))
        return true;
    char text[600];
    memset(text, 'a', sizeof(text));
    snprintf(text + long_size - 6, 7, "end%02u\n", (unsigned)++long_said % 100u);
    shell_write(s, text, (size_t)long_size);
    if (long_said < long_n)
        shell_write(s, "--------------------", 20);
    return long_said < long_n;
}

static void ask_answer(shell_t *s, char *answer, void *arg) {
    (void)s;
    (void)answer;
    (void)arg;
}

static const shell_cmd_t *const *tables(void);

// As script_fs.c's.
static bool card_resolve(shell_t *s, const char *name, char *path, size_t size) {
    return ff_fs.resolve(s, name, path, size) && !cron_refuses(s, path);
}
static script_fs_t card_fs;

bool shell_execute(shell_t *s, int argc, char **argv) {
    if (!strcmp(argv[0], "cron")) {
        cron_commands[0].runv(s, argc, argv);
        return true;
    }
    if (!strcmp(argv[0], "sh")) {
        card_fs = ff_fs;
        card_fs.resolve = card_resolve;
        script_command(s, argc, argv, &card_fs);
        return true;
    }
    if (!strcmp(argv[0], "native")) {
        if (cron_refuses(s, argv[argc > 3 ? 3 : 1])) {     // as run_host.c's
            shell_job_failed(s);
            return true;
        }
        native_runs++;
        return true;
    }
    if (!strcmp(argv[0], "say")) {
        for (int i = 1; i < argc; i++)
            shell_printf(s, "%s%s", i > 1 ? " " : "", argv[i]);
        shell_printf(s, "\n");
        return true;
    }
    if (!strcmp(argv[0], "poweroff")) {        // as shell.c's run_poweroff() asks first
        if (cron_restart_allowed(s, "poweroff"))
            shell_printf(s, "powering off...\n");
        return true;
    }
    if (!strcmp(argv[0], "luacheck")) {        // what script_host.c asks of the shell that starts a script
        shell_printf(s, "stop(1000)=%d stop(1001)=%d stop(nobody)=%d stop(root)=%d as=%u\n", script_may_control(s, 1000),
                     script_may_control(s, 1001), script_may_control(s, SHELL_UID_NOBODY),
                     script_may_control(s, SHELL_UID_ROOT), (unsigned)program_uid(s));
        return true;
    }
    if (!strcmp(argv[0], "reboot")) {          // as shell.c's run_reboot() decides (#769)
        if (!cron_restart_allowed(s, "reboot"))
            return true;
        unsigned up_s;
        if (cron_reboot_refused(s, &up_s)) {
            shell_eprintf(s, "reboot: refused: up %u s\n", up_s);
            shell_job_failed(s);
        } else {
            shell_printf(s, "rebooting...\n");
        }
        return true;
    }
    if (!strcmp(argv[0], "fails")) {
        shell_eprintf(s, "fails: no\n");
        shell_job_failed(s);
        return true;
    }
    if (!strcmp(argv[0], "slow")) {
        shell_run_job(s, slow_step, NULL);
        return true;
    }
    if (!strcmp(argv[0], "ask")) {
        shell_ask(s, "sure? ", false, ask_answer, NULL);
        return true;
    }
    if (!strcmp(argv[0], "room")) {
        room_need = atoi(argv[1]);
        room_lines = 0;
        shell_run_job(s, room_step, NULL);
        return true;
    }
    if (!strcmp(argv[0], "long")) {
        long_n = atoi(argv[1]);
        long_size = atoi(argv[2]);
        long_said = 0;
        shell_run_job(s, long_step, NULL);
        return true;
    }
    if (!strcmp(argv[0], "flood")) {
        for (int i = 0; i < 50; i++)
            shell_printf(s, "line %d\n", i);
        return true;
    }
    if (!strcmp(argv[0], "whoru")) {            // who a task's line runs as, and from where
        shell_printf(s, "uid=%u user=%s cwd=%s\n", (unsigned)s->login_uid, s->login_user, s->cwd);
        return true;
    }
    if (!strcmp(argv[0], "logchg")) {           // a change to the board, as the record names it
        shell_log_change(s, "board changed");
        return true;
    }
    if (!strcmp(argv[0], "pwdx")) {
        shell_printf(s, "cwd %s admin %d\n", s->cwd, s->io->console);
        return true;
    }
    if (!strcmp(argv[0], "admincmd") || !strcmp(argv[0], "screen")) {
        shell_printf(s, "%s ran\n", argv[0]);
        return true;
    }
    return false;
}

static const shell_word_t adm_words[] = {{"reset", NULL, SHELL_CONSOLE}, {"show", NULL, 0},
                                         {NULL, NULL, 0}};
#define H(name) {name, NULL, NULL, NULL, SHELL_HIDDEN}
static const shell_cmd_t t_cmds[] = {
    H("sh"), H("say"), H("native"), H("reboot"), H("poweroff"), H("luacheck"), H("fails"), H("slow"), H("ask"), H("flood"), H("room"), H("long"), H("cd"), H("pwdx"), H("whoru"), H("logchg"),
    {"admincmd", NULL, NULL, NULL, SHELL_ROOT | SHELL_HIDDEN},
    {"conf", NULL, NULL, adm_words, SHELL_HIDDEN},
    {"screen", NULL, NULL, NULL, SHELL_SCREEN | SHELL_HIDDEN}, {0}};
static const shell_cmd_t *const t_tables[] = {t_cmds, cron_commands, NULL};

static const shell_cmd_t *const *tables(void) {
    return t_tables;
}

const shell_cmd_t *const *shell_command_tables(const shell_t *s) {
    (void)s;
    return t_tables;
}

const shell_cmd_t *const *shell_all_tables(void) {
    return tables();
}

// Not used by these tests: the pager, the console's lock, Tab's directory listing.
void shell_page(shell_t *s, const char *name, char *text, size_t len) {
    (void)name;
    shell_write(s, text, len);
}
bool shell_page_growing(shell_t *s, const char *name, char *text, size_t len) {
    (void)s;
    (void)name;
    (void)text;
    (void)len;
    return false;
}
bool login_gate(shell_t *s, const char *cmd) {
    (void)s;
    (void)cmd;
    return false;
}
complete_dir_t shell_list_dir(shell_t *s, const char *dir, complete_entry_fn fn, void *arg) {
    (void)s;
    (void)dir;
    (void)fn;
    (void)arg;
    return COMPLETE_DIR_NONE;
}

// What a line typed on a shell printed.
static const char *type(shell_t *s, chan_t *c, const char *line) {
    static char text[SHELL_LINE_MAX + 2];
    snprintf(text, sizeof(text), "%s\r", line);
    c->in = text;
    c->in_len = strlen(text);
    c->in_pos = 0;
    c->out_len = 0;
    c->out[0] = 0;
    for (int i = 0; i < 20 && (c->in_pos < c->in_len || s->job.fn); i++)
        shell_poll(s);
    return c->out;
}

static bool says(shell_t *s, chan_t *c, const char *line, const char *expect) {
    const char *out = type(s, c, line);
    if (strstr(out, expect))
        return true;
    fprintf(stderr, "'%s' said:\n%s\nnot: '%s'\n", line, out, expect);
    return false;
}

static int64_t at(int y, int mo, int d, int h, int mi) {
    timeconv_cal_t cal = {.year = y, .month = mo, .day = d, .hour = h, .min = mi};
    int64_t t = 0;
    CHECK(timeconv_from_cal(&cal, &t));
    return t;
}

static void fresh(void) {
    cron_reset();
#ifdef SOS_CRON_PSRAM
    drain();
#endif
    fake_free = SIZE_MAX;
    ff_reset();
    log_clear();
    clock_ok = true;
    now_t = at(2026, 12, 3, 10, 0) + 5;
    now_us = 1000000000u;
    zone_offset = 0;
    card = 1;
    not_adopted = false;
    for (int i = 0; i < 3; i++)
        fs[i].len = CRON_FILE_NONE;
    fs_ops_left = -1;
    zone_id = 0;
    dst_at = 0;
    dst_step = 3600;
    tab_write_fails = NULL;
    read_fails = NULL;
    run_refused_path = run_refused_why = NULL;
    probes = 0;
    probe_uid = 9999;
    no_cred_uid = removed_uid = -1;
    untrusted_path = untrusted_path2 = untrusted_why = NULL;
    untrusted_asked[0] = 0;
    untrusted_at = "";
    ulog[0] = 0;
    ulog_why = NULL;
    lua_uid = 9999;
    core1_is = CRON_CORE1_FREE;
    lua_user[0] = 0;
    tab_writes = 0;
    off = off_save_fails = false;
    marker = 0;
    crash = NULL;
    allocs_fail_from = allocs_fail_below = 0;
    slow_steps = 0;
    lua_refuse = NULL;
    lua_path[0] = lua_tag[0] = 0;
    lua_stops = 0;
    slow_reason[0] = 0;
    shells_gone = 0;
    memset(&con_chan, 0, sizeof(con_chan));
    memset(&ssh_chan, 0, sizeof(ssh_chan));
    shell_init(&con, &io_console, &con_chan);
    shell_init(&ssh, &io_ssh, &ssh_chan);
    shell_set_user(&ssh, SHELL_UID_ROOT, "root");       // root over SSH; tests set another user
    cron_poll();                    // loads the (empty) table, first tick
}

// The clock moves on by `secs`, cron polled each second (and each pass steps its task).
static void pass(int secs) {
    for (int i = 0; i < secs; i++) {
        now_t++;
        now_us += 1000000u;
        cron_poll();
    }
}

// `cron run n` on the console: queued, then started by the next poll (at the same second).
static bool run_now(unsigned n) {
    char line[16], want[32];
    snprintf(line, sizeof(line), "cron run %u", n);
    snprintf(want, sizeof(want), "cron: entry %u queued", n);
    bool ok = says(&con, &con_chan, line, want);
    cron_poll();
    return ok;
}

// --- tests -------------------------------------------------------------------------------------

// A word with a backslash is stored quoted, so the line splits back into the words typed (#774):
// `say a\\b c\\` is the words a\b and c\, not "ab" and a backslash that joins the next word.
TEST(a_backslash_is_kept) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add at boot -- say a\\\\b c\\\\ d", "cron: entry 1 added"));
    CHECK(!strcmp(tab_file, "1 at boot on say 'a\\b' 'c\\' d\n"));
    char line[64] = "say 'a\\b' 'c\\' d";
    words_t w;
    CHECK(!words_split(line, &w));
    CHECK(w.n == 4 && !strcmp(w.v[1], "a\\b") && !strcmp(w.v[2], "c\\") && !strcmp(w.v[3], "d"));
}

TEST(add_list_and_file) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 15m -- say hello",
               "cron: entry 1 added: next run 2026-12-03 10:15 UTC"));
    CHECK(says(&con, &con_chan, "cron add at 03:15 mon,thu limit=20 -- 'say a | grep a'",
               "cron: entry 2 added: next run 2026-12-07 03:15 UTC"));
    CHECK(says(&con, &con_chan, "cron add at boot -- say two words 'a b'",
               "cron: entry 3 added: next run at the next boot"));
    CHECK(!strcmp(tab_file, "1 every 15m on say hello\n"
                            "2 at 03:15 mon,thu limit=20 on say a | grep a\n"
                            "3 at boot on say two words 'a b'\n"));
    const char *out = type(&con, &con_chan, "cron");
    CHECK(strstr(out, "1 every 15m on say hello\n    next: 2026-12-03 10:15 UTC\n"));
    CHECK(strstr(out, "3 at boot on say two words 'a b'\n    next: at the next boot\n"));
    CHECK(says(&ssh, &ssh_chan, "cron", "2 at 03:15 mon,thu limit=20 on say a | grep a"));

    // The smallest free number; del, disable, enable.
    CHECK(says(&con, &con_chan, "cron del 2", "cron: entry 2 deleted"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say x", "cron: entry 2 added"));
    CHECK(says(&con, &con_chan, "cron disable 2", "cron: entry 2 disabled"));
    CHECK(strstr(tab_file, "2 every 1h off say x\n"));
    CHECK(says(&con, &con_chan, "cron disable 2", "cron: entry 2 is already disabled"));
    CHECK(says(&con, &con_chan, "cron enable 2", "cron: entry 2 enabled"));
    CHECK(says(&con, &con_chan, "cron del 9", "cron: no entry 9"));
    CHECK(says(&con, &con_chan, "cron del x", "cron: no entry x"));

    // Read back from the file, as at boot or with another card.
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = (int)strlen(tab_file);
    log_clear();
    cron_poll();
    CHECK(in_log("cron: 3 entries loaded"));
    CHECK(says(&con, &con_chan, "cron", "2 every 1h on say x"));

    // A file that can't be written changes nothing.
    tab_write_fails = "the card is read-only";
    CHECK(says(&con, &con_chan, "cron del 1",
               "cron: /var/conf/cron.tab not written: the card is read-only"));
    CHECK(says(&con, &con_chan, "cron", "1 every 15m on say hello"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- say y", "not written"));
    CHECK(!strstr(type(&con, &con_chan, "cron"), "say y"));
    CHECK(says(&con, &con_chan, "cron disable 1", "not written"));
    CHECK(says(&con, &con_chan, "cron", "1 every 15m on say hello"));
    cron_reset();
}

TEST(add_checks) {
    fresh();
    struct {
        const char *line, *said;
    } refused[] = {
        {"cron add every 1m -- conf reset", "cron: conf reset: only on the serial console"},
        {"cron add every 1m -- screen", "cron: screen runs only at the prompt: not in a script"},
        {"cron add every 1m -- 'say a | more'", "cron: more needs the screen"},
        {"cron add every 1m -- 'say a &'", "cron: & runs a line in the background only"},
        // A name or a word with a '/' is a script by its name, which a schedule doesn't take
        // (run-by-name.md §5): the path, as `lua <file>` or `sh <file>`. No lookup: no card needed.
        {"cron add every 1m -- nosuch", GIVE_PATH},
        {"cron add every 1m -- plot", GIVE_PATH},
        {"cron add every 1m -- 'plot 1 2'", GIVE_PATH},
        {"cron add every 1m -- ./plot", GIVE_PATH},
        {"cron add every 1m -- /var/bin/plot", GIVE_PATH},
        {"cron add every 1m -- 'say a | plot'", GIVE_PATH},
        {"cron add every 1m -- 'say a | ./plot x'", GIVE_PATH},
        {"cron add every 1m -- 'say a | grep a | /var/bin/plot'", GIVE_PATH},
        // Nor is any other word that is no command.
        {"cron add every 1m -- -x", GIVE_PATH},
        {"cron add every 1m -- .hidden", GIVE_PATH},
        {"cron add every 1m -- \"say 'open\"", "cron: "},
        {"cron add every 1m -- lua -e 'print(1)'", LUA_USE ", nothing else"},
        {"cron add every 1m -- lua", LUA_USE ", nothing else"},
        // No arguments for a cron script (#1135): the line is `lua [-p | -s] [-m <size>] [-f] <file>` alone.
        {"cron add every 1m -- lua /var/conf/x.lua 10",
         LUA_USE ", nothing else"},
        {"cron add every 1m -- 'lua /var/conf/x.lua | grep a'", LUA_USE},
        // The options as `lua` takes them (#1137): a bad size, one twice, a file before them.
        {"cron add every 1m -- lua -m 9M /var/conf/x.lua",
         "cron: -m: the size must be from 16K to 8M"},
        {"cron add every 1m -- lua -m lots /var/conf/x.lua", "cron: -m: not a size"},
        {"cron add every 1m -- lua -p -p /var/conf/x.lua", "cron: -p given twice"},
        {"cron add every 1m -- lua -m 1M", LUA_USE},
        {"cron add every 1m -- lua -p", LUA_USE},
        {"cron add every 1m -- lua /var/conf/x.lua -p", LUA_USE},
        {"cron add every 1m -- lua -p -e 'print(1)'", LUA_USE},
        {"cron add every 1m -- lua -b /var/conf/x.lua", LUA_USE},
        {"cron add every 1m -- 'say x | lua /var/conf/x.lua'", LUA_USE},
        {"cron add every 1m -- 'say x | lua -e dofile(1)'", LUA_USE},
        {"cron add every 1m -- 'say x | grep lua | lua'", LUA_USE},
        {"cron add every 1m -- sh", "cron: sh needs a file"},
        {"cron add weekly -- say a", "cron: unknown schedule 'weekly'"},
        {"cron add every 0m -- say a", "cron: every 0m: minutes 1-1440"},
        {"cron add every 1m limit=0 -- say a", "cron: limit=0: minutes 1-1440"},
        {"cron add every 1m say a", "usage: cron add "},
        {"cron add every 1m --", "usage: cron add "},
        {"cron add -- say a", "usage: cron add "},
        {"cron add at 03:15 xyz -- say a", "cron: 'xyz': not part of a schedule"},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
        CHECK(says(&con, &con_chan, refused[i].line, refused[i].said));
    CHECK_EQ(tab_writes, 0);
    CHECK(says(&con, &con_chan, "cron", "cron: no entries"));
    // The console's own shell keeps its rights after a refused add.
    CHECK(con.io == &io_console && con.io->console);
    CHECK(says(&con, &con_chan, "cron add every 1m -- sh /var/conf/ok.sh", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- conf show", "entry 2 added"));

    // A user over SSH: their own entries only; the scheduler's switch and the lines that need
    // root are root's. Entries 1 and 2 are root's: for alice they aren't there.
    shell_set_user(&ssh, 1000, "alice");
    CHECK(says(&ssh, &ssh_chan, "cron add every 1m -- admincmd", "cron: admincmd: needs root"));
    CHECK(says(&ssh, &ssh_chan, "cron off", "needs root: log in as root"));
    CHECK(says(&ssh, &ssh_chan, "cron on", "needs root: log in as root"));
    CHECK(says(&ssh, &ssh_chan, "cron del 1", "cron: no entry 1"));
    CHECK(says(&ssh, &ssh_chan, "cron run 1", "cron: no entry 1"));
    CHECK(says(&ssh, &ssh_chan, "cron status", "cron: on"));
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: no task is running"));
    shell_set_user(&ssh, SHELL_UID_ROOT, "root");

    // The table holds 16.
    for (int i = 3; i <= CRON_MAX; i++)
        CHECK(says(&con, &con_chan, "cron add every 1h -- say a", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say a", "cron: the table is full (16 entries)"));
    cron_reset();
}

// Root over SSH edits the table as the console does (users.md §8.1), and a task it adds runs as
// root (§8.1), over SSH rather than on the console: a line that needs root is fine, one that needs
// the console is refused for it as for any root shell over SSH.
TEST(root_over_ssh_edits_the_table) {
    fresh();
    shell_set_user(&ssh, SHELL_UID_ROOT, "root");
    CHECK(says(&ssh, &ssh_chan, "cron add every 1m -- sh /var/conf/ok.sh", "entry 1 added"));
    CHECK(says(&ssh, &ssh_chan, "cron add every 1m -- admincmd", "entry 2 added"));
    CHECK(says(&ssh, &ssh_chan, "cron add every 1m -- conf reset",
               "cron: conf reset: only on the serial console"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- sh /var/conf/ok2.sh", "entry 3 added"));
    CHECK(in_log("cron: entry 1 added: every 1m 'sh /var/conf/ok.sh', by root\n"));   // its user
    CHECK(in_log("cron: entry 3 added: every 1m 'sh /var/conf/ok2.sh', by root on the console\n"));
    CHECK(says(&ssh, &ssh_chan, "cron disable 1", "disabled"));
    CHECK(in_log("cron: entry 1 disabled, by root\n"));
    CHECK(says(&ssh, &ssh_chan, "cron enable 1", "enabled"));
    CHECK(in_log("cron: entry 1 enabled, by root\n"));
    CHECK(says(&ssh, &ssh_chan, "cron del 1", "deleted"));
    CHECK(in_log("cron: entry 1 deleted: every 1m 'sh /var/conf/ok.sh', by root\n"));
    CHECK(says(&ssh, &ssh_chan, "cron del 2", "deleted"));
    CHECK(says(&ssh, &ssh_chan, "cron del 3", "deleted"));
    CHECK(says(&ssh, &ssh_chan, "cron", "cron: no entries"));
    shell_set_user(&ssh, 1000, "alice");                // an ordinary user adds their own
    CHECK(says(&ssh, &ssh_chan, "cron add every 1m -- say a", "entry 1 added"));
    CHECK(says(&ssh, &ssh_chan, "cron add -u bob every 1m -- say a", "add -u is root's"));
    cron_reset();
}

TEST(a_due_entry_runs_with_its_output_in_the_log) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- pwdx", "added"));
    log_clear();
    pass(55);                                           // to 10:01:00
    CHECK(in_log("cron: entry 1 'pwdx' started"));
    CHECK(in_log("cron 1: cwd /root admin 0"));
    CHECK(in_log("cron: entry 1 'pwdx' ended: ok after 0 s"));
    CHECK(!cron_task_running());
    CHECK_EQ(shells_gone, 1);
    CHECK_EQ(marker, 0);
    CHECK(shell_nth(2) == NULL);                        // con, ssh: the runner has left the list
    CHECK(says(&con, &con_chan, "cron", "next: 2026-12-03 10:02 UTC; last: 2026-12-03 10:01 UTC, ok after 0 s"));
    log_clear();
    pass(60);
    CHECK(in_log("cron: entry 1 'pwdx' started"));
    cron_reset();
}

// `sd adopt` switches every entry off, root's too, in the file; an entry already off stays off, and
// a table that can't be written is left as it was.
TEST(sd_adopt_switches_every_entry_off) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 15m -- say hello", "added"));
    CHECK(says(&con, &con_chan, "cron add at boot -- say two", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say three", "added"));
    CHECK(says(&con, &con_chan, "cron disable 3", "disabled"));
    not_adopted = true;
    unsigned n_off = 99, n_gone = 99;
    tab_write_fails = "the card is read-only";
    CHECK(!strcmp(cron_switch_all_off(&n_off, &n_gone), "the card is read-only"));
    CHECK_EQ(n_off, 0);
    CHECK(strstr(tab_file, "1 every 15m on say hello\n"));          // as it was
    CHECK(says(&con, &con_chan, "cron", "1 every 15m on say hello"));
    tab_write_fails = NULL;
    CHECK(cron_switch_all_off(&n_off, &n_gone) == NULL);
    CHECK_EQ(n_off, 2);
    CHECK(!strcmp(tab_file, "1 every 15m off say hello\n"
                            "2 at boot off say two\n"
                            "3 every 1h off say three\n"));
    CHECK(says(&con, &con_chan, "cron", "1 every 15m off say hello"));
    CHECK(in_log("cron: sd adopt switched off 2 entries"));
    // Nothing on: nothing written.
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    tab_write_fails = "must not be written";
    CHECK(cron_switch_all_off(&n_off, &n_gone) == NULL);
    CHECK_EQ(n_off, 0);
    CHECK(!memcmp(kept, tab_file, sizeof(kept)));
    tab_write_fails = NULL;
    not_adopted = false;
    cron_reset();
}

// What cron refuses fails the line; what it does, or had done already, doesn't.
TEST(a_refusal_fails_the_line) {
    static const struct { const char *line; bool fails; } l[] = {
        {"cron", false}, {"cron status", false}, {"cron stop", false}, {"cron nosuch", true}, {"cron on x", true},
        {"cron add", true}, {"cron add every 1x -- say a", true}, {"cron add -u nobody every 1m -- say a", true},
        {"cron add every 1d -- say a", false}, {"cron del", true}, {"cron del 9", true}, {"cron run 9", true},
        {"cron enable 1", false}, {"cron disable 1", false}, {"cron run 1", false}, {"cron run 1", true},
        {"cron del 1", false}, {"cron del 1", true},
    };
    fresh();
    for (size_t i = 0; i < sizeof(l) / sizeof(l[0]); i++) {
        type(&con, &con_chan, l[i].line);
        if (con.job.failed != l[i].fails)
            fprintf(stderr, "%s: failed is %d\n", l[i].line, con.job.failed);
        CHECK_EQ(con.job.failed, l[i].fails);
    }
    read_fails = "card error";
    card = 3;
    cron_poll();
    type(&con, &con_chan, "cron");
    CHECK(con.job.failed);
    read_fails = NULL;
    cron_reset();
}

// Nothing runs from a card that isn't adopted (permissions.md §6): a due entry, `cron run`, `at
// boot`; said once for the card. Adopted again, the next tick runs it.
TEST(nothing_runs_from_a_card_that_isnt_adopted) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- pwdx", "added"));
    not_adopted = true;
    log_clear();
    pass(55);                                           // to 10:01:00: due
    CHECK(!in_log("started"));
    CHECK(in_log("cron: no entry runs from this card: it isn't adopted ('sd info')"));
    CHECK(!cron_task_running());
    log_clear();
    CHECK(run_now(1));
    CHECK(!in_log("started"));
    CHECK(!in_log("isn't adopted"));                    // said once for this card
    CHECK(!cron_task_running());
    not_adopted = false;
    pass(60);
    CHECK(in_log("cron: entry 1 'pwdx' started"));
    cron_reset();
}

TEST(one_task_at_a_time) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron add every 2m -- say two", "added"));
    log_clear();
    pass(55);                                           // 10:01: entry 1 starts
    CHECK(cron_task_running());
    CHECK_EQ(marker, marker_for(1, "slow"));
    CHECK(shell_nth(2) != NULL);                        // the runner is in rm -r's list
    pass(60);                                           // 10:02: both due
    CHECK(in_log("cron: entry 1 skipped: it is still running"));     // itself: skipped
    CHECK(!strstr(logged, "entry 2 skipped"));                         // another: waits (§8.1)
    CHECK(says(&ssh, &ssh_chan, "cron status", "waiting for its turn: entry 2\n"));
    CHECK(slow_steps >= 59);
    CHECK(says(&ssh, &ssh_chan, "cron status", "running: entry 1 'slow' for 1 min 0 s, 9 min 0 s left"));
    CHECK(says(&con, &con_chan, "cron run 2", "cron: entry 1 is running: one task at a time"));
    // cron stop from an SSH session: the job hears why.
    log_clear();
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: entry 1 stopped"));
    CHECK(!strcmp(slow_reason, "cron stop from ssh test"));
    CHECK(in_log("cron 1: slow: stopped (cron stop from ssh test)"));
    CHECK(in_log("cron: entry 1 'slow' ended: stopped (cron stop from ssh test) after 60 s"));
    CHECK(!cron_task_running());
    CHECK_EQ(marker, 0);
    // A task whose line is `cron stop` doesn't free its own runner.
    CHECK(says(&con, &con_chan, "cron add every 1h -- cron stop", "added"));
    log_clear();
    CHECK(run_now(3));
    CHECK(in_log("cron 3: cron: a task can't stop itself"));
    CHECK(in_log("cron: entry 3 'cron stop' ended: failed"));
    CHECK(!cron_task_running());
    cron_reset();
}

// `cron run` checks and queues; the main loop's next cron_poll() starts the task, so its command
// doesn't run under the typed line (or a script's).
TEST(cron_run_queues_the_task_for_the_next_poll) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- slow", "added"));
    log_clear();
    CHECK(says(&con, &con_chan, "cron run 1",
               "cron: entry 1 queued: it starts in a moment (the log says when, and has its "
               "output)"));
    CHECK(!cron_task_running());
    CHECK(!in_log("started"));
    CHECK(says(&ssh, &ssh_chan, "cron status", "queued by cron run: entry 1"));
    CHECK(says(&con, &con_chan, "cron run 2", "cron: entry 1 is queued to run: one task at a time"));
    CHECK(says(&con, &con_chan, "cron run 1", "cron: entry 1 is queued to run: one task at a time"));
    cron_poll();
    CHECK(cron_task_running());
    CHECK(in_log("cron: entry 1 'slow' started"));
    CHECK(!strstr(type(&ssh, &ssh_chan, "cron status"), "queued by cron run"));
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: entry 1 stopped"));

    // cron stop drops a run that hasn't started; so does deleting its entry.
    CHECK(says(&con, &con_chan, "cron run 2", "queued"));
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: entry 2 won't run: it hadn't started"));
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: no task is running"));
    CHECK(says(&con, &con_chan, "cron run 2", "queued"));
    CHECK(says(&con, &con_chan, "cron del 2", "cron: entry 2 deleted"));
    log_clear();
    pass(1);
    CHECK(!cron_task_running());
    CHECK(!in_log("started"));

    // Queued while off and disabled, it still runs: as it did when it started at once.
    CHECK(says(&con, &con_chan, "cron disable 1", "disabled"));
    CHECK(says(&con, &con_chan, "cron off", "cron: off"));
    CHECK(run_now(1));
    CHECK(cron_task_running());
    CHECK(says(&ssh, &ssh_chan, "cron stop", "stopped"));
    CHECK(says(&con, &con_chan, "cron on", "cron: on"));
    cron_reset();
}

TEST(the_time_limit_stops_a_task) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h limit=2 -- slow", "added"));
    CHECK(run_now(1));
    log_clear();
    pass(119);
    CHECK(cron_task_running());
    pass(1);
    CHECK(!cron_task_running());
    CHECK(!strcmp(slow_reason, "the time limit (2 min)"));
    CHECK(in_log("cron 1: slow: stopped (the time limit (2 min))"));
    CHECK(in_log("cron: entry 1 'slow' ended: stopped (the time limit (2 min)) after 120 s"));
    CHECK(says(&con, &con_chan, "cron", "stopped after 2 min 0 s"));
    cron_reset();
}

// A task's reboot is refused in the first CRON_REBOOT_MIN_S after boot and the run ends failed;
// later it goes ahead. The console's own reboot never is. `cron add` says so for `at boot` (#769).
TEST(a_reboot_from_a_task_soon_after_boot_is_refused) {
    fresh();
    now_us = 30 * 1000000ull;                   // up 30 s
    CHECK(!strstr(type(&con, &con_chan, "cron add every 1h -- reboot"), "note:"));
    CHECK(says(&con, &con_chan, "cron add at boot -- reboot",
               "cron: note: a scheduled task may reboot only after 600 s up, so this entry's "
               "reboot will be refused at each boot"));
    CHECK(!strstr(type(&con, &con_chan, "cron add at boot -- say fine"), "note:"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: reboot: refused: up 30 s"));
    CHECK(in_log("cron: entry 1 'reboot' ended: failed"));
    CHECK(says(&con, &con_chan, "reboot", "rebooting..."));     // the console: not cron's runner
    now_us = (uint64_t)CRON_REBOOT_MIN_S * 1000000u;            // up 10 min: allowed
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: rebooting..."));
    CHECK(!strstr(logged, "refused"));
    cron_reset();
}

// permissions.md §10, step 1: `reboot` and `poweroff` are root's, on the console or over SSH, and
// an ordinary user is refused; cron's runner (which has no user) may still use them until each
// entry has an owner of its own (step 8).
TEST(reboot_and_poweroff_are_roots_and_so_is_a_root_entrys_runner) {
    fresh();
    now_us = (uint64_t)CRON_REBOOT_MIN_S * 1000000u;
    shell_set_user(&ssh, SHELL_UID_ROOT, "root");
    for (int k = 0; k < 2; k++) {
        const char *cmd = k ? "poweroff" : "reboot", *done = k ? "powering off..." : "rebooting...";
        shell_set_user(&ssh, SHELL_UID_ROOT, "root");
        CHECK(says(&con, &con_chan, cmd, done));                // the console (root)
        CHECK(says(&ssh, &ssh_chan, cmd, done));                // root over SSH
        shell_set_user(&ssh, 1000, "alice");
        const char *out = type(&ssh, &ssh_chan, cmd);           // an ordinary user
        CHECK(strstr(out, cmd) && strstr(out, "needs root"));
        CHECK(!strstr(out, done));
        char add[48];
        snprintf(add, sizeof(add), "cron add every 1h -- %s", cmd);
        CHECK(says(&con, &con_chan, add, "added"));
        log_clear();
        CHECK(run_now(1));                                      // a root entry's runner is root
        char want[32];
        snprintf(want, sizeof(want), "cron 1: %s", done);
        CHECK(in_log(want));
        CHECK(!strstr(logged, "needs root"));
        CHECK(says(&con, &con_chan, "cron del 1", "deleted"));
    }
    cron_reset();
}

// Who may stop a running script and see its path (script_rights.c): who started it and root, and nobody but root what root
// started, by hand or in its schedule or at the boot. And whose rights it has (`as`): its starter's, root's too; "nobody"'s
// without a shell or a channel. A `lua` line in an `sh` script is its shell's.
TEST(a_scripts_starter_and_root_control_it_and_it_has_its_starters_rights) {
    fresh();
    shell_t unbound = {0};                                      // a shell on no channel: no one's
    shell_set_user(&unbound, 1000, "alice");
    CHECK_EQ(program_uid(NULL), SHELL_UID_NOBODY);
    CHECK_EQ(program_uid(&unbound), SHELL_UID_NOBODY);
    shell_set_user(&unbound, SHELL_UID_ROOT, "root");
    CHECK_EQ(program_uid(&unbound), SHELL_UID_NOBODY);
    CHECK(!script_may_control(NULL, 1000) && !script_may_control(NULL, SHELL_UID_ROOT));
    CHECK(says(&con, &con_chan, "luacheck", "stop(1000)=1 stop(1001)=1 stop(nobody)=1 stop(root)=1 as=0"));
    shell_set_user(&ssh, 1000, "alice");
    CHECK(says(&ssh, &ssh_chan, "luacheck",                     // a user: her own, no one else's
               "stop(1000)=1 stop(1001)=0 stop(nobody)=0 stop(root)=0 as=1000\n"));
    ssh.job.elevated = SHELL_ELEVATED;                          // her `sudo`
    CHECK(program_uid(&ssh) == SHELL_UID_ROOT && script_may_control(&ssh, SHELL_UID_ROOT));
    ssh.job.elevated = 0;
    ff_put("/s.sh", "luacheck\n");                             // a `lua` line in her `sh` script
    CHECK(says(&ssh, &ssh_chan, "sh /s.sh", "stop(1000)=1 stop(1001)=0 stop(nobody)=0 stop(root)=0 as=1000\n"));
    shell_set_user(&ssh, 1001, "bob");
    CHECK(says(&ssh, &ssh_chan, "luacheck", "stop(1000)=0 stop(1001)=1 stop(nobody)=0 stop(root)=0 as=1001\n"));
    shell_set_user(&ssh, SHELL_UID_ROOT, "root");               // root's over SSH, and in root's `sh` script
    CHECK(says(&ssh, &ssh_chan, "luacheck", "stop(root)=1 as=0\n"));
    CHECK(says(&ssh, &ssh_chan, "sh /s.sh", "stop(root)=1 as=0\n"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- luacheck", "added"));
    log_clear();
    CHECK(run_now(1));                                          // a `lua` line of root's runner
    CHECK(in_log("cron 1: stop(1000)=1 stop(1001)=1 stop(nobody)=1 stop(root)=1 as=0"));
    CHECK(says(&con, &con_chan, "cron add -u alice every 1h -- luacheck", "added"));
    ulog[0] = '\0';
    CHECK(run_now(2));                                          // and of a user's
    CHECK(strstr(ulog, "stop(root)=0 as=1000\n") != NULL);
    cron_reset();
}

TEST(failures_questions_and_the_screen) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- fails", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- ask", "added"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: fails: no"));
    CHECK(in_log("cron: entry 1 'fails' ended: failed after 0 s"));
    CHECK(run_now(2));
    CHECK(in_log("cron: entry 2 'ask' ended: failed (it asks a question) after 0 s"));
    CHECK(!cron_task_running());
    cron_reset();
}

TEST(a_script_task) {
    fresh();
    ff_put("/var/conf/s.sh", "say one\npwdx\nconf reset\nsay never\n");
    ff_put("/var/conf/ok.sh", "say one\nslow\n");
    CHECK(says(&con, &con_chan, "cron add every 1h -- sh /var/conf/s.sh", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h limit=1 -- sh /var/conf/ok.sh", "added"));
    log_clear();
    // The script's check runs on the runner's own shell, root's here but not the console: a line
    // that needs the console refuses it.
    CHECK(run_now(1));
    pass(3);
    CHECK(in_log("cron 1: sh: /var/conf/s.sh:3: conf reset: only on the serial console; nothing ran"));
    CHECK(!strstr(logged, "cron 1: one"));
    CHECK(in_log("cron: entry 1 'sh /var/conf/s.sh' ended: failed"));
    // A script stopped by the limit says at which line.
    log_clear();
    CHECK(run_now(2));
    pass(60);
    CHECK(in_log("cron 2: one"));
    CHECK(in_log("cron 2: slow: stopped (the time limit (1 min))"));
    CHECK(in_log("cron 2: sh: /var/conf/ok.sh:2: stopped (the time limit (1 min))"));
    CHECK(in_log("ended: stopped (the time limit (1 min)) after 60 s"));
    cron_reset();
}

TEST(output_rate_limit_and_long_lines) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- flood", "added"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: line 9\n"));
    CHECK(!strstr(logged, "cron 1: line 10\n"));
    CHECK(in_log("cron 1: ... (40 lines not logged)"));
    // A line longer than a log line goes on in the next; control bytes show as '.'.
    char line[SHELL_LINE_MAX];
    snprintf(line, sizeof(line), "cron add every 1h -- say %0150d", 7);
    CHECK(says(&con, &con_chan, line, "added"));
    log_clear();
    pass(1);                                            // a new second for the rate limit
    CHECK(run_now(2));
    CHECK(in_log("cron 2: 000000000"));
    CHECK(in_log("0000007\n"));
    CHECK(log_lines == 5);          // the record of the run asked, started, two parts, ended
    cron_reset();
}

// A command that waits for more output room than cron's channel ever offers still runs (#1377):
// cp and mv ask for 768 bytes, sha256sum for 1024, longer paths would ask for more.
// In a script too. While the second's lines are used up it waits, and loses none.
TEST(a_command_that_wants_much_room_runs) {
    static const int needs[] = {480, 481, 512, 576, 768, 1024, 1536, 4096};
    for (size_t i = 0; i < sizeof(needs) / sizeof(needs[0]); i++) {
        fresh();
        char line[64];
        snprintf(line, sizeof(line), "cron add every 1h -- room %d", needs[i]);
        CHECK(says(&con, &con_chan, line, "added"));
        log_clear();
        CHECK(run_now(1));
        pass(5);
        CHECK(in_log("cron 1: room line 3\n"));
        CHECK(in_log("ended: ok"));
        CHECK(!cron_task_running());
    }
    fresh();
    ff_put("/var/conf/room.sh", "flood\nroom 768\n");
    CHECK(says(&con, &con_chan, "cron add every 1h -- sh /var/conf/room.sh", "added"));
    log_clear();
    CHECK(run_now(1));
    for (int i = 0; i < 10; i++)
        cron_poll();                    // the same second: flood has used its lines
    CHECK(!strstr(logged, "room line"));
    CHECK(cron_task_running());
    pass(5);
    CHECK(in_log("cron 1: ... (40 lines not logged)"));
    CHECK(in_log("cron 1: room line 1\ncron 1: room line 2\ncron 1: room line 3\n"));
    CHECK(in_log("ended: ok"));
    CHECK(!cron_task_running());
    cron_reset();
}

// Messages of several log lines, each after a wait for room, lose none of them to the rate limit:
// there is room only while the second has the lines left that 480 bytes may take, one more when a
// line is begun. Used up with nothing written since, the room comes back with the next second.
TEST(paced_messages_of_several_lines_lose_none) {
    static const struct {
        const char *script;
        int n;
    } runs[] = {
        {"long 8 250\n", 8},                            // 3 log lines each
        {"say one\nsay two\nlong 4 480\n", 4},          // 4, and 5 after the dashes
    };
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
        fresh();
        ff_put("/var/conf/long.sh", runs[i].script);
        CHECK(says(&con, &con_chan, "cron add every 1h -- sh /var/conf/long.sh", "added"));
        log_clear();
        CHECK(run_now(1));
        for (int k = 0; k < 20; k++)
            cron_poll();                // the same second: some of them, then it waits
        CHECK(cron_task_running());
        CHECK(!strstr(logged, "not logged"));
        pass(10);
        CHECK(in_log("ended: ok"));
        CHECK(!strstr(logged, "not logged"));
        for (int k = 1; k <= runs[i].n; k++) {
            char end[16];
            snprintf(end, sizeof(end), "end%02d\n", k);
            CHECK(in_log(end));
        }
        cron_reset();
    }
}

TEST(cron_off_persists_and_off_stop) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron off", "cron: off"));
    CHECK(off);
    log_clear();
    pass(55);
    CHECK(in_log("cron: entry 1 skipped: cron is off"));
    CHECK(!cron_task_running());
    CHECK(says(&ssh, &ssh_chan, "cron status", "cron: off (cron on turns it on)"));
    // A reboot: the table is read again, off still set (the setting is saved).
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    int kept_len = tab_len;
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    log_clear();
    cron_poll();
    CHECK(in_log("cron: 1 entry loaded; off (cron on turns it on)"));
    pass(60);
    CHECK(in_log("cron: entry 1 skipped: cron is off"));
    // cron run works while off; off leaves a running task, off --stop ends it.
    CHECK(says(&con, &con_chan, "cron on", "cron: on"));
    pass(60);
    CHECK(cron_task_running());
    CHECK(says(&con, &con_chan, "cron off", "the running task finishes"));
    CHECK(cron_task_running());
    CHECK(says(&con, &con_chan, "cron off --stop", "cron: off"));
    CHECK(!cron_task_running());
    CHECK(!strcmp(slow_reason, "cron off --stop"));
    off_save_fails = true;
    CHECK(says(&con, &con_chan, "cron on", "cron: the setting couldn't be saved: on trial"));
    CHECK(off);
    cron_reset();
}

TEST(waiting_for_the_clock_and_at_boot) {
    cron_reset();
    tab_len = CRON_FILE_NONE;
    fresh();
    CHECK(says(&con, &con_chan, "cron add at boot -- say booted", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- say tick", "added"));
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    int kept_len = tab_len;
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    clock_ok = false;
    log_clear();
    pass(600);
    CHECK(!strstr(logged, "started"));
    CHECK(says(&ssh, &ssh_chan, "cron status", "cron: on, waiting for the clock"));
    CHECK(says(&ssh, &ssh_chan, "cron", "next: when the clock is checked"));
    clock_ok = true;
    pass(1);
    CHECK(in_log("cron: entry 1 'say booted' started"));
    CHECK(in_log("cron 1: booted"));
    CHECK(!strstr(logged, "say tick"));                 // the first tick only starts
    pass(60);
    CHECK(in_log("cron 2: tick"));
    log_clear();
    pass(600);
    CHECK(!strstr(logged, "booted"));                   // once per boot
    cron_reset();
}

TEST(a_crash_during_a_task_disables_its_entry) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- say a", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- slow", "added"));
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    int kept_len = tab_len;

    // The watchdog reset the board while entry 2 ran.
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    marker = marker_for(2, "slow");
    crash = "watchdog timeout";
    log_clear();
    cron_poll();
    CHECK(in_log("cron: entry 2 was running at the crash (watchdog timeout): disabled ('cron run 2' "
                 "tries it, 'cron enable 2' puts it back)"));
    CHECK(strlen("cron: entry 16 was running at the crash (watchdog timeout): disabled ('cron run 16' "
                 "tries it, 'cron enable 16' puts it back)") < LOG_LINE_MAX);
    CHECK(strstr(tab_file, "2 every 1m off slow\n"));
    CHECK(strstr(tab_file, "1 every 1m on say a\n"));
    CHECK_EQ(marker, 0);
    pass(60);
    CHECK(in_log("cron 1: a"));
    CHECK(!strstr(logged, "'slow' started"));

    // A reboot asked for (or a power loss, which clears the register) disables nothing.
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    marker = marker_for(2, "slow");
    crash = NULL;
    log_clear();
    cron_poll();
    CHECK(!strstr(logged, "crash"));
    CHECK(strstr(tab_file, "2 every 1m on slow\n"));
    CHECK_EQ(marker, 0);

    // A reboot while entry 2 ran, then a boot with no card: the marker is cleared all the same,
    // so a later crash boot disables nothing (#772).
    cron_reset();
    marker = marker_for(2, "slow");
    crash = NULL;
    card = 0;
    cron_poll();
    CHECK_EQ(marker, 0);
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    card = 1;
    crash = "watchdog timeout";
    log_clear();
    cron_poll();
    CHECK(!strstr(logged, "crash"));
    CHECK(strstr(tab_file, "2 every 1m on slow\n"));

    // A crash while entry 2 ran, then another card whose entry 2 is another line: left on.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file), "1 every 1m on say a\n2 every 1m on say other\n");
    tab_len = (int)strlen(tab_file);
    marker = marker_for(2, "slow");
    crash = "watchdog timeout";
    log_clear();
    cron_poll();
    CHECK(!strstr(logged, "crash"));
    CHECK(strstr(tab_file, "2 every 1m on say other\n"));
    crash = NULL;
    cron_reset();
}

// A table that can't be read (#770): no entries, nothing saved over the file, read again every
// 10 s; once read, it runs as before, its `at boot` entries and a crash marker included.
TEST(a_table_that_cant_be_read) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 15m -- say one", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add at boot -- say two", "entry 2 added"));
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    cron_reset();                               // a boot
    marker = marker_for(1, "say one");          // entry 1 was running at a crash
    crash = "fault";
    read_fails = "can't be opened";
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab: can't be opened; no entries until it can be read"));
    CHECK(says(&con, &con_chan, "cron", "cron: /var/conf/cron.tab couldn't be read (can't be "
                                        "opened): no entries until it can be"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say new",
               "cron: /var/conf/cron.tab not written: the table on the card couldn't be read"));
    CHECK(says(&con, &con_chan, "cron", "couldn't be read"));   // the add was undone
    CHECK(!strcmp(tab_file, kept));
    CHECK(fs[1].len == CRON_FILE_NONE && fs[2].len == CRON_FILE_NONE);
    CHECK_EQ(marker, 0);                        // latched at the boot's first poll (#772)
    log_clear();
    reads = 0;
    pass(9);                                    // not read again within 10 s, nor logged
    CHECK_EQ(reads, 0);
    pass(1);
    CHECK(reads > 0);
    CHECK(!in_log("cron.tab"));                 // said once
    CHECK(!in_log("cron 2: two"));              // no `at boot` from an empty table
    read_fails = NULL;
    log_clear();
    pass(10);
    CHECK(in_log("cron: /var/conf/cron.tab read on a later try"));
    CHECK(in_log("cron: 2 entries loaded"));
    CHECK(in_log("cron: entry 1 was running at the crash (fault): disabled"));
    pass(60);                                   // the next minute's tick
    CHECK(in_log("cron 2: two"));               // `at boot`, once the table is read
    CHECK(strstr(tab_file, "1 every 15m off say one\n2 at boot on say two\n"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say new", "entry 3 added"));
    crash = NULL;

    // One that takes long to fail is tried less often: 50 times as long.
    read_fails = "can't be read";
    read_takes_us = 6000000;
    card = 3;
    log_clear();
    cron_poll();
    CHECK(in_log("(tried again every 300 s; nothing is saved till then)"));
    reads = 0;
    pass(290);
    CHECK_EQ(reads, 0);
    read_fails = NULL;
    read_takes_us = 0;
    pass(20);
    CHECK(reads > 0);
    CHECK(in_log("cron: /var/conf/cron.tab read on a later try"));

    // Another card that can't be read is said again; no memory for the buffer counts too.
    read_fails = "can't be read";
    card = 2;
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab: can't be read; no entries until"));
    read_fails = NULL;
    cron_reset();
}

// A table read while memory is short for its entries (#889): unread as when the buffer fails,
// whether the lines that didn't load can be kept or not, so no entry waits for a reboot to run
// and no save (the crash's, the console's) writes the partial table over the file; a later try
// loads every entry.
static void short_load(size_t fail_below, const char *why) {
    CHECK(says(&con, &con_chan, "cron add every 15m -- say one", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add every 15m -- say two", "entry 2 added"));
    CHECK(says(&con, &con_chan, "cron add every 15m -- say three", "entry 3 added"));
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    cron_reset();                               // a boot
    marker = marker_for(2, "say two");          // entry 2 was running at a crash
    crash = "fault";
    allocs_fail_below = fail_below;
    log_clear();
    tab_writes = 0;
    cron_poll();
    allocs_fail_below = 0;
    CHECK(in_log("cron: /var/conf/cron.tab:1: not enough memory; not loaded"));
    char want[160];
    snprintf(want, sizeof(want), "cron: /var/conf/cron.tab: %s; no entries until it can be read",
             why);
    CHECK(in_log(want));
    CHECK(!in_log("entries loaded"));
    CHECK(!in_log("at the crash"));             // not checked against a partial table
    CHECK_EQ(tab_writes, 0);
    snprintf(want, sizeof(want), "couldn't be read (%s)", why);
    CHECK(says(&con, &con_chan, "cron", want));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say new",
               "cron: /var/conf/cron.tab not written: the table on the card couldn't be read"));
    CHECK(says(&con, &con_chan, "cron del 1", "cron: no entry 1"));
    CHECK(says(&con, &con_chan, "cron disable 2", "cron: no entry 2"));
    CHECK_EQ(tab_writes, 0);
    CHECK(!strcmp(tab_file, kept));
    CHECK_EQ(marker, 0);                        // latched at the boot's first poll
    // Still short at the retry: tried again, its lines not logged again.
    log_clear();
    allocs_fail_below = fail_below;
    pass(10);
    allocs_fail_below = 0;
    CHECK(!in_log("cron.tab"));
    CHECK_EQ(tab_writes, 0);
    log_clear();
    pass(10);                                   // the retry, with memory back
    CHECK(in_log("cron: /var/conf/cron.tab read on a later try"));
    CHECK(in_log("cron: 3 entries loaded"));
    CHECK(in_log("cron: entry 2 was running at the crash (fault): disabled"));
    CHECK(!strcmp(tab_file, "1 every 15m on say one\n2 every 15m off say two\n"
                            "3 every 15m on say three\n"));
    CHECK(says(&con, &con_chan, "cron", "3 every 15m on say three\n"));
    CHECK(!strstr(type(&con, &con_chan, "cron"), "not loaded, kept"));
    crash = NULL;
    cron_reset();
}

TEST(a_table_loaded_short_of_memory) {
    // The entries' lines (8-10 bytes) fail; the kept lines (70 bytes) would fit.
    fresh();
    short_load(16, "not enough memory for its entries");
    // Everything but the read buffer fails: the same, said for the entries.
    fresh();
    short_load(1024, "not enough memory for its entries");

    // The entries fit, but not the bad line kept beside them: the next save would drop it.
    fresh();
    const char *file = "1 every 15m on say one\n2 weekly on say a line that doesn't load\n";
    snprintf(tab_file, sizeof(tab_file), "%s", file);
    tab_len = (int)strlen(tab_file);
    cron_reset();
    allocs_fail_from = 32;
    allocs_fail_below = 1024;
    log_clear();
    cron_poll();
    allocs_fail_from = allocs_fail_below = 0;
    CHECK(in_log("cron: /var/conf/cron.tab:2: unknown schedule 'weekly'"));
    CHECK(in_log("cron: /var/conf/cron.tab: not enough memory to keep the lines that didn't load; "
                 "no entries until it can be read"));
    CHECK(says(&con, &con_chan, "cron disable 1", "cron: no entry 1"));
    CHECK(!strcmp(tab_file, file));
    log_clear();
    pass(10);
    CHECK(in_log("cron: /var/conf/cron.tab read on a later try"));
    CHECK(in_log("cron: 1 entry loaded"));
    CHECK(says(&con, &con_chan, "cron disable 1", "disabled"));
    CHECK(!strcmp(tab_file, "1 every 15m off say one\n2 weekly on say a line that doesn't load\n"));
    cron_reset();
}

// A line added with spaces before it is held as a reload reads it, so the marker set while it
// runs still matches after the crash reset (#890).
TEST(a_line_with_leading_spaces_keeps_its_marker) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- ' slow'", "entry 1 added"));
    CHECK(strstr(tab_file, "1 every 1m on slow\n"));
    // Nothing but spaces is no line.
    CHECK(says(&con, &con_chan, "cron add every 1m -- '   '", "cron: no command"));
    CHECK(!strstr(type(&con, &con_chan, "cron"), "say"));
    log_clear();
    pass(55);                                   // 10:01: entry 1 starts
    CHECK(cron_task_running());
    uint32_t m = marker;
    CHECK_EQ(m, marker_for(1, "slow"));
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    int kept_len = tab_len;
    cron_reset();                               // the watchdog reset the board
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    marker = m;
    crash = "watchdog timeout";
    log_clear();
    cron_poll();
    CHECK(in_log("cron: entry 1 was running at the crash (watchdog timeout): disabled"));
    CHECK(strstr(tab_file, "1 every 1m off slow\n"));
    crash = NULL;
    cron_reset();
}

// Lines that don't load can't be switched off in their text: `sd adopt` is refused while the
// table has any, and nothing is written.
TEST(sd_adopt_is_refused_while_lines_dont_load) {
    fresh();
    snprintf(tab_file, sizeof(tab_file), "1 every 1m on say a\n2 weekly on say b\n");
    tab_len = (int)strlen(tab_file);
    cron_reset();
    cron_poll();
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    not_adopted = true;
    unsigned n = 99, n_gone = 99;
    const char *why = cron_switch_all_off(&n, &n_gone);
    CHECK(why && strstr(why, "has lines that don't load"));
    CHECK_EQ(n, 0);
    CHECK(!memcmp(kept, tab_file, sizeof(kept)));
    CHECK(says(&con, &con_chan, "cron", "1 every 1m on say a"));
    not_adopted = false;
    cron_reset();
}

TEST(a_bad_table_file) {
    fresh();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1m on say a\n2 weekly on say b\n1 every 2m on say c\n\n17 every 1m on x\n"
             "3 at 03:15 on say d\r\n");
    tab_len = (int)strlen(tab_file);
    cron_reset();
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab:2: unknown schedule 'weekly'"));
    CHECK(in_log("cron: /var/conf/cron.tab:3: entry 1 twice; not loaded (the line is kept as it "
                 "is)"));
    CHECK(in_log("cron: /var/conf/cron.tab:5: '17': an entry number 1-16 first; not loaded"));
    CHECK(in_log("cron: 2 entries loaded"));
    CHECK(says(&con, &con_chan, "cron", "3 at 03:15 on say d\n"));
    CHECK(says(&con, &con_chan, "cron", "not loaded, kept in the file: 2 weekly on say b\n"));
    // A save writes them back as they are, after the entries (a \r'\n' as '\n').
    CHECK(says(&con, &con_chan, "cron disable 3", "disabled"));
    CHECK(!strcmp(tab_file, "1 every 1m on say a\n3 at 03:15 off say d\n2 weekly on say b\n"
                            "1 every 2m on say c\n17 every 1m on x\n"));

    // Lines the add check refuses aren't loaded either, nor lines too long to run.
    char line[SHELL_LINE_MAX + 64];
    snprintf(line, sizeof(line), "5 every 1m on say %0*d\n", SHELL_LINE_MAX, 7);
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1m on conf reset\n2 every 1m on nosuch\n3 every 1m on say a | lua x\n"
             "4 every 1m on say fine\n%s", line);
    tab_len = (int)strlen(tab_file);
    cron_reset();
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab:1: conf reset: only on the serial console; not loaded"));
    CHECK(in_log("cron: /var/conf/cron.tab:2: give the path (lua <file>, sh <file>, native <file>, or /var/bin/<program>); "
                 "not loaded"));
    CHECK(in_log("cron: /var/conf/cron.tab:3: a Lua task is 'lua [-p | -s] [-m <size>] [-f] <file>', "
                 "nothing else"));
    CHECK(in_log("cron: /var/conf/cron.tab:5: the command line is too long; not loaded"));
    CHECK(in_log("cron: 1 entry loaded"));
    log_clear();
    pass(55);
    CHECK(in_log("cron 4: fine"));
    CHECK(!strstr(logged, "conf reset") && !strstr(logged, "x.sh") && !strstr(logged, "'say a"));
    CHECK(!strstr(logged, "cron 5"));
    // A crash marker's save keeps them too.
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    int kept_len = tab_len;
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    marker = marker_for(4, "say fine");
    crash = "fault";
    cron_poll();
    CHECK(strstr(tab_file, "4 every 1m off say fine\n1 every 1m on conf reset\n"));
    CHECK(strstr(tab_file, "3 every 1m on say a | lua x\n"));
    CHECK(strstr(tab_file, line));
    crash = NULL;
    // Another card: its table instead.
    tab_len = CRON_FILE_NONE;
    card = 2;
    cron_poll();
    CHECK(says(&con, &con_chan, "cron", "cron: no entries"));
    cron_reset();
}

// permissions.md §7, §8.1: the path rule is gone. A script is any path the runner may run: `cron
// add` asks the runner's open "to run" (cron_port_may_run()) of each file it names and passes what
// that passes, home, /tmp or /var/conf alike; one that isn't marked, or isn't readable, is refused
// with the layer's words, nothing added. A table's load doesn't ask: the run's open is the test.
TEST(a_script_is_any_path_the_runner_may_run) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- sh /home/alice/x.sh", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- lua /tmp/x.lua", "entry 2 added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- 'say a | sh /tmp/y.sh'", "entry 3 added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- sh x.sh", "entry 4 added"));
    CHECK(probes == 4);
    run_refused_why = "not marked to run: chmod +x";
    run_refused_path = "/home/alice/z.sh";
    CHECK(says(&con, &con_chan, "cron add every 1m -- sh /home/alice/z.sh",
               "cron: /home/alice/z.sh: not marked to run: chmod +x"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- sh /home/alice/x.sh", "entry 5 added"));
    run_refused_path = "/home/alice/z.lua";
    run_refused_why = "permission denied";
    CHECK(says(&con, &con_chan, "cron add every 1m -- lua /home/alice/z.lua",
               "cron: /home/alice/z.lua: permission denied"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- 'say a | sh /home/alice/z.lua'",
               "cron: /home/alice/z.lua: permission denied"));
    // The table's load doesn't ask.
    run_refused_path = NULL;
    snprintf(tab_file, sizeof(tab_file), "1 every 1m on sh /home/alice/q.sh\n");
    tab_len = (int)strlen(tab_file);
    cron_reset();
    probes = 0;
    cron_poll();
    CHECK_EQ(probes, 0);
    CHECK(in_log("cron: 1 entry loaded"));
    cron_reset();
}

// `native <file>`: a command as any other, but it needs core 1.
TEST(a_program) {
    fresh();
    probes = 0;
    CHECK(says(&con, &con_chan, "cron add every 1m -- native", "cron: native needs a file"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- native -m 4M", "cron: native needs a file"));
    CHECK_EQ(probes, 0);
    CHECK(says(&con, &con_chan, "cron add every 1m -- native -m 4M /bin/prog sync", "entry 1 added"));
    CHECK(probes == 1 && probe_uid == SHELL_UID_ROOT);          // root's program is root's
    CHECK(says(&con, &con_chan, "cron add -u alice every 1m -- 'say a | native prog'", "entry 2 added"));
    CHECK(probes == 2 && probe_uid == 1000);
    CHECK(says(&con, &con_chan, "cron del 2", ""));
    CHECK(says(&con, &con_chan, "cron add -u alice every 1m -- native prog", "entry 2 added"));
    run_refused_why = "not marked to run: chmod +x";
    run_refused_path = "/home/alice/prog";
    CHECK(says(&con, &con_chan, "cron add -u alice every 1m -- native prog", "cron: prog: not marked to run: chmod +x"));
    run_refused_why = run_refused_path = NULL;
    CHECK(says(&con, &con_chan, "cron add -u alice every 1m -- say native", "entry 3 added"));
    native_runs = 0;
    log_clear();
    CHECK(run_now(1));
    CHECK_EQ(native_runs, 1);
    CHECK(in_log("cron: entry 1 'native -m 4M /bin/prog sync' ended: ok"));
    core1_is = CRON_CORE1_TAKEN;
    CHECK(run_now(1));
    CHECK_EQ(native_runs, 1);
    CHECK(says(&con, &con_chan, "cron status", "entry 1: skipped: another program or script was running on core 1"));
    // Taken: skipped, said in the log and to its owner, and what doesn't need it goes on.
    core1_is = CRON_CORE1_TAKEN;
    log_clear();
    pass(60);
    CHECK_EQ(native_runs, 1);
    CHECK(in_log("cron: entry 1 skipped: core 1 is taken ('ps')"));
    CHECK(in_log("cron: entry 2 skipped: core 1 is taken ('ps')"));
    CHECK(in_log("cron: entry 3 of alice 'say native' ended: ok"));
    CHECK(says(&con, &con_chan, "cron status", "entry 2: skipped: another program or script was running on core 1"));
    // One that was stopped is waited for.
    core1_is = CRON_CORE1_ENDING;
    log_clear();
    pass(60);
    CHECK_EQ(native_runs, 1);
    CHECK(!strstr(logged, "skipped") && !cron_task_running());
    CHECK(says(&con, &con_chan, "cron status", "waiting for its turn: entry 1, 2, 3\n"));
    core1_is = CRON_CORE1_FREE;
    pass(1);
    CHECK_EQ(native_runs, 3);
    CHECK(says(&con, &con_chan, "cron status", "running: nothing"));
    // A Lua task too: it would be refused, and its run lost.
    CHECK(says(&con, &con_chan, "cron add every 1h -- lua /tmp/x.lua", "entry 4 added"));
    lua_uid = 9999;
    core1_is = CRON_CORE1_ENDING;
    CHECK(run_now(4));
    pass(2);
    CHECK_EQ(lua_uid, 9999);
    CHECK(says(&con, &con_chan, "cron status", "queued by cron run: entry 4"));
    core1_is = CRON_CORE1_FREE;
    pass(1);
    CHECK_EQ(lua_uid, 0);
    lua_state = CRON_LUA_OK;
    pass(1);
    CHECK(!cron_task_running());
    // ... and from the queue.
    core1_is = CRON_CORE1_ENDING;
    CHECK(says(&con, &con_chan, "cron add every 1m -- lua /tmp/y.lua", "entry 5 added"));
    lua_uid = 9999;
    pass(60);
    CHECK_EQ(lua_uid, 9999);
    core1_is = CRON_CORE1_FREE;
    pass(1);
    CHECK_EQ(lua_uid, 0);
    lua_state = CRON_LUA_OK;
    pass(1);
    CHECK(says(&con, &con_chan, "cron del 5", ""));
    native_runs = 3;
    // Off meanwhile, or the entry deleted: nothing waits for core 1.
    core1_is = CRON_CORE1_ENDING;
    pass(60);
    CHECK(says(&con, &con_chan, "cron del 1", ""));
    CHECK(says(&con, &con_chan, "cron off", ""));
    pass(2);
    CHECK_EQ(native_runs, 3);
    core1_is = CRON_CORE1_FREE;
    cron_reset();
}

TEST(a_lua_task) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- lua /var/conf/t.lua", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add every 1h limit=1 -- lua /sys/t2.lua", "entry 2 added"));
    log_clear();
    pass(55);                                           // 10:01
    CHECK(!strcmp(lua_path, "/var/conf/t.lua"));
    CHECK(!strcmp(lua_tag, "cron 1"));
    CHECK(in_log("cron: entry 1 'lua /var/conf/t.lua' started"));
    CHECK(cron_task_running());
    CHECK_EQ(marker, marker_for(1, "lua /var/conf/t.lua"));
    CHECK_EQ(shell_nth(2), NULL);                       // no runner shell for a Lua task
    pass(30);
    CHECK(cron_task_running());
    lua_state = CRON_LUA_OK;
    pass(1);
    CHECK(!cron_task_running());
    CHECK(in_log("cron: entry 1 'lua /var/conf/t.lua' ended: ok after 31 s"));
    CHECK_EQ(marker, 0);

    // A failed script; one refused (another script runs).
    lua_path[0] = 0;
    pass(29);                                           // 10:02
    CHECK(!strcmp(lua_path, "/var/conf/t.lua"));
    lua_state = CRON_LUA_FAILED;
    pass(1);
    CHECK(in_log("cron: entry 1 'lua /var/conf/t.lua' ended: failed after 1 s"));
    lua_refuse = "a script is already running (one at a time; see 'ps')";
    log_clear();
    pass(60);
    CHECK(in_log("cron: entry 1 'lua /var/conf/t.lua' refused: a script is already running"));
    CHECK(!cron_task_running());
    CHECK_EQ(marker, 0);
    CHECK(says(&con, &con_chan, "cron", "refused after 0 s"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron: entry 1 'lua /var/conf/t.lua' refused: a script is already running"));
    lua_refuse = NULL;

    // The limit asks the script to stop; the task ends when it has.
    CHECK(says(&con, &con_chan, "cron disable 1", "disabled"));
    log_clear();
    CHECK(run_now(2));
    pass(60);
    CHECK_EQ(lua_stops, 1);
    CHECK(cron_task_running());
    pass(2);
    CHECK_EQ(lua_stops, 1);                             // asked once
    lua_state = CRON_LUA_STOPPED;
    pass(1);
    CHECK(in_log("cron: entry 2 'lua /sys/t2.lua' ended: stopped (the time limit (1 min)) after 63 s"));

    // cron stop from SSH, and cron off --stop.
    CHECK(run_now(2));
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: entry 2 stopping"));
    CHECK_EQ(lua_stops, 2);
    CHECK(says(&ssh, &ssh_chan, "cron status", "running: entry 2"));
    lua_state = CRON_LUA_STOPPED;
    pass(1);
    CHECK(in_log("ended: stopped (cron stop from ssh test)"));
    CHECK(run_now(2));
    CHECK(says(&con, &con_chan, "cron off --stop", "cron: off (the running task is stopping)"));
    lua_state = CRON_LUA_STOPPED;
    pass(1);
    CHECK(in_log("ended: stopped (cron off --stop)"));
    CHECK(!cron_task_running());

    // A script that never stops (stuck in a long C call): let go 30 s after the stop, recorded
    // as failed, and the schedule goes on.
    CHECK(says(&con, &con_chan, "cron on", "cron: on"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say next", "entry 3 added"));
    CHECK(run_now(2));
    log_clear();
    pass(60);                                           // the limit: asked to stop
    CHECK(cron_task_running());
    pass(29);
    CHECK(cron_task_running());
    pass(1);
    CHECK(!cron_task_running());
    CHECK(in_log("cron: entry 2 didn't stop within 30 s: Lua is still running it"));
    CHECK(in_log("cron: entry 2 'lua /sys/t2.lua' ended: failed (it didn't stop) after 90 s"));
    CHECK_EQ(marker, 0);
    CHECK(says(&con, &con_chan, "cron", "failed after 1 min 30 s"));
    CHECK(run_now(3));      // shell tasks run on
    CHECK(in_log("cron 3: next"));
    cron_reset();
}

// A Lua task with `lua`'s options (#1137): -p and -m reach the start as typed, in either order,
// and a line without them starts with neither. The entry keeps its line as it was added.
TEST(a_lua_task_with_options) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- lua -p -m 2M /var/conf/big.lua",
               "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- lua -m 512k /sys/mid.lua", "entry 2 added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- lua /sys/plain.lua", "entry 3 added"));
    lua_state = CRON_LUA_RUNNING;
    CHECK(run_now(1));
    CHECK(!strcmp(lua_path, "/var/conf/big.lua"));
    CHECK(script_opts.psram);
    CHECK_EQ(script_opts.limit, 2u * 1024u * 1024u);
    CHECK(in_log("cron: entry 1 'lua -p -m 2M /var/conf/big.lua' started"));
    lua_state = CRON_LUA_OK;
    pass(1);
    lua_state = CRON_LUA_RUNNING;
    CHECK(run_now(2));
    CHECK(!strcmp(lua_path, "/sys/mid.lua"));
    CHECK(!script_opts.psram);
    CHECK_EQ(script_opts.limit, 512u * 1024u);
    lua_state = CRON_LUA_OK;
    pass(1);
    lua_state = CRON_LUA_RUNNING;
    CHECK(run_now(3));
    CHECK(!strcmp(lua_path, "/sys/plain.lua"));
    CHECK(!script_opts.psram);
    CHECK_EQ(script_opts.limit, 0u);
    lua_state = CRON_LUA_OK;
    pass(1);
    // A refusal at the start (-p on a board without PSRAM) is logged as any refusal is.
    lua_refuse = "-p needs PSRAM, and this board has none";
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron: entry 1 'lua -p -m 2M /var/conf/big.lua' refused: -p needs PSRAM"));
    lua_refuse = NULL;
    cron_reset();
}

// The table as `cron` lists its entries' lines.
static bool listed(const char *want) {
    const char *out = type(&con, &con_chan, "cron");
    if (strstr(out, want))
        return true;
    fprintf(stderr, "cron listed:\n%s\nnot: '%s'\n", out, want);
    return false;
}

// A reboot: RAM gone, the card's files as they are.
static void reboot(void) {
    fs_ops_left = -1;
    cron_reset();
    log_clear();
    cron_poll();
}

TEST(a_crash_during_a_save_loses_no_table) {
    // The power goes after k of a save's changes, for each k until the save completes: the next
    // boot has the table from before the save or after it, never none.
    for (int extra_old = 0; extra_old < 2; extra_old++)
        for (int k = 0; k < 8; k++) {
            fresh();
            CHECK(says(&con, &con_chan, "cron add every 1h -- say one", "added"));
            if (extra_old) {        // an .old an earlier crash left
                memcpy(fs[2].data, "9 every 1h on say stale\n", 25);
                fs[2].len = 24;
            }
            fs_ops_left = k;
            type(&con, &con_chan, "cron add every 1h -- say two");
            bool done = fs_ops_left > 0 || (fs_ops_left == 0 && fs[1].len == CRON_FILE_NONE &&
                                            fs[0].len != CRON_FILE_NONE &&
                                            strstr(fs[0].data, "say two") &&
                                            fs[2].len == CRON_FILE_NONE);
            reboot();
            CHECK(listed("1 every 1h on say one\n"));
            CHECK(!strstr(type(&con, &con_chan, "cron"), "stale"));
            if (fs[0].len == CRON_FILE_NONE)
                CHECK(in_log("cron: /var/conf/cron.tab is missing (a save was cut short): "
                             "cron.tab.old read"));
            // The next save puts things right.
            CHECK(says(&con, &con_chan, "cron add every 1h -- say three", "added"));
            CHECK(fs[0].len != CRON_FILE_NONE && fs[1].len == CRON_FILE_NONE &&
                  fs[2].len == CRON_FILE_NONE);
            reboot();
            CHECK(listed("1 every 1h on say one\n"));
            CHECK(listed("say three"));
            if (done)
                break;
        }
    cron_reset();
}

TEST(a_new_zone_restarts_the_tick) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- say tick", "added"));
    CHECK(says(&con, &con_chan, "cron add at 12:00 -- say noon", "added"));
    pass(55);                                           // 10:01 UTC
    CHECK(in_log("cron 1: tick"));
    // West (UTC-8): local time goes back 8 hours, and cron goes on at once.
    zone_offset = -8 * 3600;
    zone_id = 1;
    log_clear();
    pass(60);                                           // the tick starts again
    pass(60);
    CHECK(in_log("cron 1: tick"));
    // East again (UTC+4): 12 hours on, and none of them run.
    zone_offset = 4 * 3600;
    zone_id = 2;
    log_clear();
    pass(60);
    CHECK(!strstr(logged, "noon"));
    CHECK(!strstr(logged, "tick"));
    pass(60);
    CHECK(in_log("cron 1: tick"));
    CHECK(!strstr(logged, "noon"));
    // The same zone with a moved offset (DST): no restart, a repeated hour runs nothing twice.
    zone_offset = 3 * 3600;
    log_clear();
    pass(120);
    CHECK(!strstr(logged, "tick"));
    cron_reset();
}

TEST(entries_due_together_run_in_turn) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 15m limit=2 -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say hourly", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say also", "added"));
    log_clear();
    pass(3600 - 5);                                     // to 11:00: all three due
    CHECK(in_log("cron: entry 1 'slow' started"));
    CHECK(says(&ssh, &ssh_chan, "cron status",
               "waiting for its turn: entry 2, 3\n"));
    CHECK(!strstr(logged, "cron 2: hourly"));
    pass(120);                                          // slow's limit, then 2 and 3
    CHECK(in_log("cron: entry 1 'slow' ended: stopped (the time limit (2 min))"));
    CHECK(in_log("cron 2: hourly"));
    CHECK(in_log("cron 3: also"));
    CHECK(!strstr(logged, "skipped"));
    // A deleted entry leaves the queue; one due while an earlier minute's task runs waits.
    CHECK(says(&con, &con_chan, "cron add every 15m -- say four", "entry 4 added"));
    log_clear();
    pass(13 * 60);                                      // 11:15: 1 and 4 due
    CHECK(in_log("cron: entry 1 'slow' started"));
    CHECK(says(&con, &con_chan, "cron status", "waiting for its turn: entry 4\n"));
    CHECK(says(&con, &con_chan, "cron del 4", "deleted"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- say five", "entry 4 added"));
    pass(60);                                           // 11:16: due again, it waits for its turn
    CHECK(!strstr(logged, "entry 4 skipped"));
    pass(60);                                           // 11:17: 1 ends, then 4 runs
    CHECK(in_log("cron 4: five"));
    CHECK(!strstr(logged, "cron 4: four"));
    cron_reset();

    // Two at boot: both, in turn.
    fresh();
    CHECK(says(&con, &con_chan, "cron add at boot -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron add at boot -- say second", "added"));
    reboot();
    CHECK(in_log("cron: entry 1 'slow' started"));
    pass(600);
    CHECK(in_log("cron 2: second"));
    cron_reset();
}

TEST(a_deleted_running_entry_keeps_its_number) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- slow", "added"));
    CHECK(run_now(1));
    CHECK(says(&con, &con_chan, "cron del 1", "cron: entry 1 deleted (its running task finishes)"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say new", "cron: entry 2 added"));
    CHECK_EQ(marker, marker_for(1, "slow"));
    log_clear();
    CHECK(says(&con, &con_chan, "cron stop", "stopped"));
    CHECK(in_log("cron: entry 1 'slow' ended"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say newer", "cron: entry 1 added"));
    cron_reset();
}

TEST(off_says_once_per_entry) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- say a", "added"));
    CHECK(says(&con, &con_chan, "cron add every 2m -- say b", "added"));
    CHECK(says(&con, &con_chan, "cron off", "off"));
    log_clear();
    pass(600);
    CHECK_EQ(log_lines, 2);
    CHECK(in_log("cron: entry 1 skipped: cron is off (said once until cron is on again)"));
    CHECK(in_log("cron: entry 2 skipped: cron is off"));
    CHECK(says(&con, &con_chan, "cron on", "on"));
    pass(60);
    CHECK(says(&con, &con_chan, "cron off", "off"));
    log_clear();
    pass(120);
    CHECK(in_log("cron: entry 1 skipped: cron is off"));
    cron_reset();
}

TEST(kept_lines_and_del_and_room) {
    // cron del n takes the kept lines numbered n with it (they'd load as entry n after it).
    fresh();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1m on say a\n1 every 2m on say dup\n3 every 1m on conf reset\n"
             "13 every 1m on conf reset\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    CHECK(says(&con, &con_chan, "cron del 1",
               "cron: entry 1 deleted, and 1 line numbered 1 that didn't load"));
    CHECK(in_log("cron: a line that didn't load dropped from /var/conf/cron.tab (cron del); it "
                 "was:\ncron:   1 every 2m on say dup\n"));
    CHECK(says(&con, &con_chan, "cron del 3", "cron: deleted 1 line numbered 3 that didn't load"));
    CHECK(says(&con, &con_chan, "cron del 3", "cron: no entry 3"));
    CHECK(!strcmp(tab_file, "13 every 1m on conf reset\n"));
    reboot();
    CHECK(!strstr(type(&con, &con_chan, "cron"), "say dup"));

    // Kept lines never stop a save: with no room beside the entries, they go, into the log.
    fresh();
    char line[SHELL_LINE_MAX + 64];
    size_t len = (size_t)snprintf(tab_file, sizeof(tab_file), "1 every 1h on slow\n");
    for (int i = 0; len + 200 < (size_t)(CRON_MAX * (SHELL_LINE_MAX + 48)); i++) {
        snprintf(line, sizeof(line), "9 every 1m on conf reset %0170d\n", i);
        memcpy(tab_file + len, line, strlen(line) + 1);
        len += strlen(line);
    }
    tab_len = (int)len;
    reboot();
    CHECK(in_log("cron: 1 entry loaded"));
    snprintf(line, sizeof(line), "cron add every 1h -- say %0200d", 5);
    log_clear();
    CHECK(says(&con, &con_chan, line, "cron: entry 2 added"));
    CHECK(in_log("cron: a line that didn't load dropped from /var/conf/cron.tab (no room in the "
                 "file beside the entries); it was:\ncron:   9 every 1m on conf reset 000"));
    CHECK(strstr(tab_file, "2 every 1h on say 000") && !strstr(tab_file, "conf reset"));
    // The crash rule's disable is saved with them too (here it fits).
    memcpy(tab_file + tab_len, "9 every 1m on conf reset x\n", 28);
    tab_len += 27;
    fs_ops_left = -1;
    cron_reset();
    snprintf(line, sizeof(line), "say %0200d", 5);
    marker = marker_for(2, line);
    crash = "fault";
    log_clear();
    cron_poll();
    CHECK(!strstr(logged, "not saved"));
    CHECK(strstr(tab_file, "2 every 1h off say 000") && strstr(tab_file, "conf reset x\n"));
    crash = NULL;
    cron_reset();
}

// The card is gone, unmounted by nobody's hand, and an entry comes due: the card that is in is mounted and its
// table read before anything starts.
TEST(an_entry_starts_from_the_table_of_the_card_that_is_in) {
    static const struct { const char *tab; bool one, two; } on_card[] = {
        {"1 every 1d on say other\n", false, false},                           // other lines
        {"1 every 1m user=1000 on say one\n2 every 1m on say two\n", false, true},      // another user's
        {"1 every 1m off say one\n2 every 1m on say two\n", false, true},
        {"1 every 1m on say one\n2 every 1m on say two\n", true, true},         // the same
        {NULL, false, false},                                                 // it can't be read
        {"", true, true},                                                     // no card at all
    };
    enum { UNREAD = 4, NONE = 5 };
    for (int which = 0; which <= NONE; which++) {
        fresh();
        CHECK(says(&con, &con_chan, "cron add every 1m -- say one", "added"));
        CHECK(says(&con, &con_chan, "cron add every 1m -- say two", "added"));
        pass(50);
        card = 0;
        mounts_to = which == NONE ? 0 : 7;
        mount_tries = 0;
        read_fails = which == UNREAD ? "card error" : NULL;
        if (which < UNREAD)
            snprintf(tab_file, sizeof(tab_file), "%s", on_card[which].tab);
        tab_len = (int)strlen(tab_file);
        log_clear();
        pass(6);                                        // both come due
        CHECK_EQ(strstr(logged, "cron: entry 1 'say one' started") != NULL, on_card[which].one);
        CHECK_EQ(strstr(logged, "cron: entry 2 'say two' started") != NULL, on_card[which].two);
        CHECK_EQ(strstr(logged, "cron: entry 1 not started: ") != NULL, !on_card[which].one);
        CHECK_EQ(strstr(logged, "cron: entry 2 not started: ") != NULL, !on_card[which].two);
        CHECK(!strstr(logged, "say other"));
        CHECK(mount_tries >= 1 && mount_tries <= 2);
        read_fails = NULL;
        mounts_to = 0;
        cron_reset();
    }
    // `cron run`: an entry that is off, on that card too; and one it has otherwise.
    for (int same = 0; same < 2; same++) {
        fresh();
        CHECK(says(&con, &con_chan, "cron add every 1d -- say one", "added"));
        CHECK(says(&con, &con_chan, "cron disable 1", "disabled"));
        CHECK(says(&con, &con_chan, "cron run 1", "queued"));
        if (!same)
            snprintf(tab_file, sizeof(tab_file), "1 every 1d off say other\n");
        tab_len = (int)strlen(tab_file);
        card = 0;
        mounts_to = 7;
        log_clear();
        cron_poll();
        CHECK(in_log(same ? "cron: entry 1 'say one' started" : "cron: entry 1 not started: "));
        CHECK(same || !strstr(logged, "' started"));
        mounts_to = 0;
        cron_reset();
    }
}

// A card is in, but can't be mounted: what is due waits, each once, and the card is tried once a minute. Then
// that try works, or something else mounts it.
TEST(entries_wait_for_a_card_that_cant_be_mounted) {
    for (int other = 0; other < 2; other++) {
        fresh();
        CHECK(says(&con, &con_chan, "cron add every 1m -- say one", "added"));
        CHECK(says(&con, &con_chan, "cron add every 1m -- say two", "added"));
        CHECK(says(&con, &con_chan, "cron add every 1d -- say asked", "added"));
        CHECK(says(&con, &con_chan, "cron disable 3", "disabled"));
        pass(50);
        card = 0;
        mount_fails = true;
        mounts_to = 7;
        mount_tries = 0;
        log_clear();
        CHECK(says(&con, &con_chan, "cron run 3", "queued"));
        pass(240);
        CHECK(!strstr(logged, "' started"));
        CHECK(in_log("cron: entries wait: the card can't be mounted"));
        CHECK(mount_tries >= 3 && mount_tries <= 5);
        log_clear();
        if (other) {
            card = 7;
            pass(3);
        } else {
            mount_fails = false;
            pass(61);
        }
        CHECK(in_log("cron: entry 1 'say one' started"));
        CHECK(in_log("cron: entry 2 'say two' started"));
        CHECK(in_log("cron: entry 3 'say asked' started"));
        CHECK(!strstr(logged, "not started"));
        mount_fails = false;
        mounts_to = 0;
        cron_reset();
    }
}

TEST(a_card_change_empties_the_queue) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h limit=2 -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1h -- say two", "added"));
    pass(3600 - 5);                                     // 11:00: 1 runs, 2 waits
    CHECK(says(&con, &con_chan, "cron status", "waiting for its turn: entry 2"));
    // Another card, whose entry 2 is something else.
    snprintf(tab_file, sizeof(tab_file), "2 every 1d on say other\n");
    tab_len = (int)strlen(tab_file);
    card = 2;
    log_clear();
    pass(180);
    CHECK(in_log("cron: entry 1 'slow' ended"));
    CHECK(!strstr(logged, "other") && !strstr(logged, "cron 2:"));
    CHECK(!strstr(type(&con, &con_chan, "cron status"), "waiting"));
    cron_reset();

    // Due again while still waiting: said as such.
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m limit=3 -- slow", "added"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- say b", "added"));
    pass(55);                                           // 10:01: 1 runs, 2 waits
    log_clear();
    pass(60);                                           // 10:02: both due again
    CHECK(in_log("cron: entry 1 skipped: it is still running"));
    CHECK(in_log("cron: entry 2 skipped: it came due again while it still waits for its turn "
                 "(said once)"));
    log_clear();
    pass(60);                                           // 10:03: said once, not again
    CHECK(!in_log("entry 2 skipped"));
    cron_reset();
}

TEST(a_time_in_a_dst_gap_shows_the_change) {
    fresh();
    zone_offset = -8 * 3600;                            // 02:00 local -> 03:00 at 10:00 UTC
    dst_at = at(2027, 3, 14, 10, 0);
    now_t = at(2027, 3, 14, 9, 0) + 5;                  // 01:00 local
    CHECK(says(&con, &con_chan, "cron add at 02:30 -- say gap", "next run 2027-03-14 03:00 CET"));
    CHECK(says(&con, &con_chan, "cron add at 03:30 -- say after", "next run 2027-03-14 03:30 CET"));
    CHECK(says(&con, &con_chan, "cron add at 01:30 -- say before", "next run 2027-03-14 01:30 CET"));
    cron_reset();
    // A change that isn't whole minutes (a rule with seconds, #773): the search still ends.
    fresh();
    zone_offset = -8 * 3600;
    dst_at = at(2027, 3, 14, 10, 0);
    dst_step = 3645;
    now_t = at(2027, 3, 14, 9, 0) + 5;
    for (int m = 0; m < 60; m++) {
        char line[64];
        snprintf(line, sizeof(line), "cron add at 02:%02d -- say gap", m);
        CHECK(says(&con, &con_chan, line, "next run 2027-03-14 03:0"));
        CHECK(says(&con, &con_chan, "cron del 1", "deleted"));
    }
    dst_step = 3600;
    cron_reset();
}

// SRAM short of its reserve, as on a Pico 2 W (or a Plus with its pool full): the runner's
// HEAP_BULK request falls back keeping the reserve, so the task is refused, logged and listed as
// refused (#1164); with room again it runs.
TEST(a_task_short_of_the_reserve_is_refused) {
    fresh();
    sram_only();
    CHECK(says(&con, &con_chan, "cron add every 1h -- pwdx", "added"));
    log_clear();
    size_t fb = heap_bulk_fallbacks();
    CHECK(says(&con, &con_chan, "cron run 1", "queued"));
    fake_free = HEAP_RESERVE;
    cron_poll();
    fake_free = SIZE_MAX;
    CHECK(in_log("cron: entry 1 'pwdx' refused: not enough memory"));
    CHECK(!cron_task_running());
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK(says(&con, &con_chan, "cron", "refused after 0 s"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: cwd /root admin 0"));
    CHECK(in_log("cron: entry 1 'pwdx' ended: ok after 0 s"));
    cron_reset();
}


// --- a schedule per user (docs/design/permissions.md §8.1) -----------------------------------

// The ssh shell as a user (0 root, 1000 alice, 1001 bob...).
static void as_user(uint16_t uid) {
    shell_set_user(&ssh, uid, uid ? user_names[uid - 1000] : "root");
}

static bool as_says(uint16_t uid, const char *line, const char *expect) {
    as_user(uid);
    return says(&ssh, &ssh_chan, line, expect);
}

// The name of an installed program where a command stands becomes its path; the same word anywhere else stays.
TEST(an_installed_program_by_its_name) {
    static const struct { const char *typed, *kept; } L[] = {
        {"irc", "/var/bin/irc"},
        {"irc irc irc", "/var/bin/irc irc irc"},
        {"'irc -n irc'", "/var/bin/irc -n irc"},
        {"'say irc | irc irc'", "say irc | /var/bin/irc irc"},
        {"'irc a; irc b && plot-2|irc'", "/var/bin/irc a; /var/bin/irc b && /var/bin/plot-2|/var/bin/irc"},
        {"'say \"; irc\"; irc'", "say \"; irc\"; /var/bin/irc"},
        {"'say xirc ircx; irc > irc'", "say xirc ircx; /var/bin/irc > irc"},
        {"/var/bin/irc x", "/var/bin/irc x"},
    };
    for (unsigned i = 0; i < sizeof(L) / sizeof(*L); i++) {
        fresh();
        char line[200], want[200];
        snprintf(line, sizeof(line), "cron add every 1m -- %s", L[i].typed);
        CHECK(says(&con, &con_chan, line, "entry 1 added"));
        snprintf(want, sizeof(want), " on %s\n", L[i].kept);
        if (!strstr(fs[0].data, want))
            printf("%s: %s\n", L[i].typed, tab_file);
        CHECK(strstr(fs[0].data, want));
    }
    // It runs as a program, also after the table was read again; and it fails while it isn't there.
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- irc a", "entry 1 added"));
    native_runs = 0;
    CHECK(run_now(1));
    CHECK_EQ(native_runs, 1);
    card++;
    pass(60);
    CHECK_EQ(native_runs, 2);
    irc_gone = true;
    log_clear();
    CHECK(run_now(1));
    CHECK_EQ(native_runs, 2);
    CHECK(in_log("cron: entry 1 '/var/bin/irc a' ended: failed"));
    irc_gone = false;
    // Not a script there, nor a name that is the user's own first, nor one in quotes.
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- plot", GIVE_PATH));
    CHECK(says(&con, &con_chan, "cron add every 1m -- /var/bin/plot", GIVE_PATH));
    CHECK(says(&con, &con_chan, "cron add every 1m -- '\"irc\" x'", GIVE_PATH));
    CHECK(says(&con, &con_chan, "cron add every 1m -- 'irc; plot'", GIVE_PATH));
    // Each word that stands for a command is looked at, however it is written and whatever stands before it.
    static const char *const no[] = {
        "say a | %%; say b | plot", "%% | plot", "say a | %%; say b | %%; ./plot", "say a | %%", "say a;plot", "say a|plot", "say a && plot", "say a || plot", "say a |  plot",
        "  plot", "plot>f", "say a; plot > f", "pl\"o\"t", "pl\\ot", "say a | \"plot\"", "pl?t", "p*", "say a | pl?t", "say a; p*", "./p*", "/var/bin/p*", "\"p*\"",
        "plot$?", "say a | plot$?", "say a; $?", "say a | $?", "/var/bin/plot$?", "~/bin/plot", "say a | ~/bin/plot", "say a | irc; pl?t",
    };
    for (unsigned i = 0; i < sizeof(no) / sizeof(*no); i++) {
        fresh();
        char line[200];
        snprintf(line, sizeof(line), "cron add every 1m -- '%s'", no[i]);
        const bool refused = says(&con, &con_chan, line, GIVE_PATH);
        if (!refused)
            printf("not refused: %s\n", no[i]);
        CHECK(refused);
        // And one that stands in a table is set aside as the table is read.
        snprintf(tab_file, sizeof(tab_file), "1 every 1m on %s\n", no[i]);
        tab_len = (int)strlen(tab_file);
        cron_reset();
        log_clear();
        cron_poll();
        const bool aside = strstr(logged, "give the path") != NULL;
        if (!aside)
            printf("not set aside: %s\n", no[i]);
        CHECK(aside);
    }
    fresh();
    own_bin = "irc";
    CHECK(as_says(1000, "cron add every 1h -- irc", GIVE_PATH));
    CHECK(as_says(1001, "cron add every 1h -- irc", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron add -u alice every 1h -- irc", GIVE_PATH));       // the entry's user counts, not who types
    own_bin = NULL;
    // One that the user may not start is refused with the reason, and root's that others can change too.
    fresh();
    run_refused_why = "permission denied";
    run_refused_path = "/var/bin/irc";
    CHECK(says(&con, &con_chan, "cron add every 1m -- irc", "cron: /var/bin/irc: permission denied"));
    run_refused_why = run_refused_path = NULL;
    untrusted_path = "/var/bin/irc";
    untrusted_why = "others can write it";
    CHECK(says(&con, &con_chan, "cron add every 1m -- irc", "others can write it"));
    untrusted_path = NULL;
    // A line that its paths make too long is refused, never cut.
    fresh();
    char longest[SHELL_LINE_MAX + 1];
    int n = snprintf(longest, sizeof(longest), "cron add every 1m -- 'irc;irc;irc;irc;irc;irc ");
    memset(longest + n, 'a', sizeof(longest) - (size_t)n);
    snprintf(longest + SHELL_LINE_MAX - 1, 2, "'");
    CHECK(!says(&con, &con_chan, longest, "added") && tab_len <= 0);
}

// What a user's own `cron` shows: false when `want` isn't in it.
static bool lists(uint16_t uid, const char *want) {
    as_user(uid);
    return strstr(type(&ssh, &ssh_chan, "cron"), want) != NULL;
}

// Each entry is its user's: added by them, listed to them, numbered by its place in the one table.
TEST(entries_per_user) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- say a1", "entry 1 added"));
    CHECK(as_says(1001, "cron add every 1h -- say b1", "entry 2 added"));
    CHECK(as_says(1000, "cron add at 03:15 -- say a2", "entry 3 added"));
    CHECK(as_says(0, "cron add every 2h -- say r1", "entry 4 added"));
    CHECK(as_says(0, "cron add -u bob every 3h limit=5 -- say b2", "entry 5 added"));
    // The file: root's without a user, the others with theirs.
    CHECK(!strcmp(tab_file, "1 every 1h user=1000 on say a1\n2 every 1h user=1001 on say b1\n"
                            "3 at 03:15 user=1000 on say a2\n4 every 2h on say r1\n"
                            "5 every 3h limit=5 user=1001 on say b2\n"));
    // Each sees theirs, under the numbers of the table; root sees all, and whose.
    CHECK(lists(1000, "1 every 1h on say a1") && lists(1000, "3 at 03:15 on say a2"));
    CHECK(!lists(1000, "say b1") && !lists(1000, "say r1") && !lists(1000, "say b2"));
    CHECK(!lists(1000, "user="));
    CHECK(lists(1001, "2 every 1h on say b1") && lists(1001, "5 every 3h limit=5 on say b2"));
    CHECK(!lists(1001, "say a1") && !lists(1001, "say r1"));
    CHECK(lists(0, "1 every 1h user=1000 on say a1") && lists(0, "4 every 2h on say r1") &&
          lists(0, "5 every 3h limit=5 user=1001 on say b2"));
    CHECK(lists(0, "of alice") && lists(0, "of bob"));
    // Carol has none: the list says so, and says nothing of the others'.
    as_user(1002);
    const char *out = type(&ssh, &ssh_chan, "cron");
    CHECK(strstr(out, "cron: no entries") && !strstr(out, "say "));
    // The next runs of `status` are theirs too.
    as_user(1000);
    out = type(&ssh, &ssh_chan, "cron status");
    CHECK(strstr(out, "'say a1'") && strstr(out, "'say a2'") && !strstr(out, "say b1") &&
          !strstr(out, "say r1"));
    // A user's own delete frees their place; a number is the table's, so the next goes there.
    CHECK(as_says(1000, "cron del 1", "entry 1 deleted"));
    CHECK(as_says(1001, "cron add every 5h -- say b3", "entry 1 added"));
    CHECK(in_log("cron: entry 1 added: every 5h 'say b3', by bob"));
    CHECK(as_says(0, "cron del 5", "entry 5 deleted"));
    CHECK(in_log("cron: entry 5 of bob deleted: every 3h 'say b2', by root"));
    cron_reset();
}

// What root reads of a user's line is one line of text, also in a session that passes every byte on (`ssh board cron`).
static const char *plain(uint16_t uid, const char *line) {
    static const shell_io_t io = {.name = "ssh", .read = chan_read, .write = chan_write, .plain = true};
    shell_init(&ssh, &io, &ssh_chan);
    as_user(uid);
    ssh_chan.out_len = 0;
    ssh_chan.out[0] = 0;
    shell_exec(&ssh, line);
    for (int i = 0; i < 20 && ssh.job.fn; i++)
        shell_poll(&ssh);
    return ssh_chan.out;
}

TEST(another_users_line_moves_no_terminal) {
    fresh();
    CHECK(strstr(plain(1000, "cron add every 1h -- say a\xe2\x80\xae" "b\xc3\xa4"), "entry 1 added"));
    CHECK(strstr(tab_file, "say a\xe2\x80\xae" "b\xc3\xa4"));      // the line itself stays as it was given
    static const char *const lines[] = {"cron", "cron status"};
    for (unsigned i = 0; i < 2; i++) {
        const char *out = plain(0, lines[i]);
        CHECK(strstr(out, "say a.b\xc3\xa4") && !strstr(out, "\xe2\x80\xae"));
    }
    // A line that didn't load, and a long one, cut at a character's end.
    snprintf(tab_file, sizeof(tab_file), "1 weekly on say c\xe2\x80\xae" "\xc2\x9b" "d\n2 every 1h on say %s\n",
             "\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4"
             "\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4");
    tab_len = (int)strlen(tab_file);
    cron_reset();
    cron_poll();
    CHECK(strstr(plain(0, "cron"), "kept in the file: 1 weekly on say c..d\n"));
    CHECK(strstr(plain(0, "cron status"), "\xc3\xa4...'"));
    shell_init(&ssh, &io_ssh, &ssh_chan);
}

// A user can't see, change, run or remove another user's entry: its number answers as one that
// isn't there, and what the answers say tells nothing of it.
TEST(a_user_cant_reach_another_users_entries) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- say a1", "entry 1 added"));
    CHECK(as_says(0, "cron add every 1h -- slow", "entry 2 added"));
    CHECK(as_says(0, "cron add every 1h -- say r2", "entry 3 added"));
    const char *what[] = {"cron del 1", "cron enable 1", "cron disable 1", "cron run 1"};
    for (int i = 0; i < 4; i++)
        CHECK(as_says(1001, what[i], "cron: no entry 1"));
    CHECK(as_says(1000, "cron del 2", "cron: no entry 2"));              // root's
    CHECK(as_says(1000, "cron run 3", "cron: no entry 3"));
    CHECK(as_says(1000, "cron disable 2", "cron: no entry 2"));
    CHECK(as_says(1000, "cron del 9", "cron: no entry 9"));              // none at all: the same
    CHECK(strstr(tab_file, "1 every 1h user=1000 on say a1\n"));         // nothing changed
    CHECK(strstr(tab_file, "2 every 1h on slow\n") && strstr(tab_file, "3 every 1h on say r2\n"));
    // Root's task running: bob's stop and status don't find it, and a user is told only that one is.
    CHECK(as_says(0, "cron run 2", "cron: entry 2 queued"));
    cron_poll();
    CHECK(cron_task_running());
    CHECK(as_says(1001, "cron status", "running: nothing of yours"));
    CHECK(as_says(1001, "cron stop", "cron: no task is running"));
    CHECK(as_says(1000, "cron run 1", "cron: a task is running: one task at a time"));
    CHECK(!strstr(type(&ssh, &ssh_chan, "cron status"), "entry 2"));     // alice: not root's
    CHECK(as_says(0, "cron stop", "cron: entry 2 stopped"));
    pass(1);
    CHECK(!cron_task_running());
    // Her own task is hers to stop; bob can't, and root can.
    CHECK(as_says(0, "cron add -u alice every 1h -- slow", "entry 4 added"));
    CHECK(as_says(1000, "cron run 4", "queued"));
    cron_poll();
    CHECK(cron_task_running());
    CHECK(as_says(1001, "cron stop", "cron: no task is running"));
    CHECK(cron_task_running());
    CHECK(as_says(1000, "cron status", "running: entry 4 'slow'"));
    CHECK(as_says(1000, "cron stop", "cron: entry 4 stopped"));
    pass(1);
    CHECK(!cron_task_running());
    // Only root's `del` takes a line that didn't load, and a user's `add` never gets its number.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h user=1000 on say a\n1 every 2h on say dup\n2 weekly on say w\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    CHECK(as_says(1000, "cron del 1", "cron: entry 1 can't be deleted now: ask root"));
    CHECK(!lists(1000, "say dup") && !lists(1000, "not loaded"));
    CHECK(lists(0, "not loaded, kept in the file: 1 every 2h on say dup"));
    CHECK(lists(0, "not loaded, kept in the file: 2 weekly on say w"));
    CHECK(as_says(1000, "cron add every 1h -- say new", "entry 3 added"));   // not 2: kept there
    CHECK(as_says(0, "cron del 1", "cron: entry 1 deleted, and 1 line numbered 1"));
    CHECK(as_says(0, "cron del 1", "cron: no entry 1"));
    cron_reset();
}

// Root's entry runs as root, a user's as that user, from their home; a line from before has no
// user and is root's.
TEST(a_task_runs_as_its_entrys_user) {
    fresh();
    CHECK(as_says(0, "cron add every 1h -- whoru", "entry 1 added"));
    CHECK(as_says(1000, "cron add every 1h -- whoru", "entry 2 added"));
    CHECK(as_says(0, "cron add -u bob every 1h -- whoru", "entry 3 added"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: uid=0 user=root cwd=/root\n"));
    CHECK(in_log("cron: entry 1 'whoru' ended: ok"));                    // root's: no "of"
    CHECK(as_says(1000, "cron run 2", "queued"));
    cron_poll();
    CHECK(in_ulog("1000 /home/alice: cron 2: uid=1000 user=alice cwd=/home/alice\n"));
    CHECK(!strstr(logged, "uid=1000"));                                  // not in the board's log
    CHECK(in_log("cron: entry 2 of alice 'whoru' started"));
    CHECK(in_log("cron: entry 2 of alice 'whoru' ended: ok"));
    CHECK(as_says(0, "cron run 3", "queued"));                           // root asks, bob's runs
    cron_poll();
    CHECK(in_ulog("1001 /home/bob: cron 3: uid=1001 user=bob cwd=/home/bob\n"));
    // The tick runs them as they are, whoever asked, in turn.
    log_clear();
    pass(3600);
    CHECK(in_log("cron 1: uid=0 user=root"));
    CHECK(in_ulog("1000 /home/alice: cron 2: uid=1000 user=alice"));
    CHECK(in_ulog("1001 /home/bob: cron 3: uid=1001 user=bob"));
    // A table written before users: its lines carry none and are root's.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file), "1 every 1h on whoru\n2 every 1h user=1000 on whoru\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("cron 1: uid=0 user=root cwd=/root\n"));
    CHECK(lists(0, "1 every 1h on whoru"));
    CHECK(!lists(1000, "1 every 1h"));                                   // not hers
    CHECK(lists(1000, "2 every 1h on whoru"));
    cron_reset();
}

// What the record says of a change a task makes.
TEST(a_tasks_changes_are_recorded_as_its_entrys) {
    fresh();
    CHECK(as_says(0, "cron add every 1h -- logchg", "entry 1 added"));
    CHECK(as_says(1000, "cron add every 1h -- logchg", "entry 2 added"));
    log_clear();
    CHECK(run_now(1));
    CHECK(in_log("board changed, by root (scheduled entry 1)\n"));
    CHECK(as_says(1000, "cron run 2", "queued"));
    cron_poll();
    CHECK(in_log("board changed, by alice (scheduled entry 2)\n"));
    cron_reset();
}

// Nothing in a user's entry has root's reach: its line is checked as the user, and its runner is
// theirs at every point that tells root and a runner apart (lua, reboot).
TEST(a_users_entry_has_no_roots_reach) {
    fresh();
    now_us = (uint64_t)CRON_REBOOT_MIN_S * 1000000u;
    // At adding: what needs root is refused for the user, and not for root.
    CHECK(as_says(1000, "cron add every 1h -- 'say a | admincmd'", "cron: admincmd: needs root"));
    CHECK(as_says(1000, "cron add -u root every 1h -- say a", "add -u is root's"));
    CHECK(as_says(0, "cron add -u root every 1h -- admincmd", "entry 1 added"));
    CHECK(as_says(0, "cron add -u nosuch every 1h -- say a", "cron: no user nosuch"));
    CHECK(as_says(0, "cron add -u bob every 1h -- admincmd", "cron: admincmd: needs root"));
    // A line already in the table that needs root for its user is set aside, and root's is run.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h user=1000 on admincmd\n2 every 1h on admincmd\n"
             "3 every 1h user=1000 on luacheck\n4 every 1h on luacheck\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    CHECK(in_log("cron: /var/conf/cron.tab:1: admincmd: needs root; not loaded"));
    CHECK(!lists(1000, "admincmd"));
    CHECK(lists(0, "not loaded, kept in the file: 1 every 1h user=1000 on admincmd"));
    // A user's reboot is refused when it runs (the line is the shell's), root's is not.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file), "1 every 1h user=1000 on reboot\n2 every 1h on reboot\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    log_clear();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_ulog("1000 /home/alice: cron 1: reboot: needs root"));
    CHECK(!strstr(logged, "rebooting") && !strstr(ulog, "rebooting"));
    log_clear();
    CHECK(as_says(0, "cron run 2", "queued"));
    cron_poll();
    CHECK(in_log("cron 2: rebooting..."));                               // root's: allowed
    cron_reset();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h user=1000 on luacheck\n2 every 1h on luacheck\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    // The Lua rights of a line of the runner: a user's has theirs and neither of root's two.
    log_clear();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_ulog("cron 1: stop(1000)=1 stop(1001)=0 stop(nobody)=0 stop(root)=0 as=1000"));      // the gate is tested as the entry's user
    log_clear();
    CHECK(run_now(2));
    CHECK(in_log("cron 2: stop(1000)=1"));
    CHECK(in_log("stop(root)=1 as=0"));
    // A user's script that has a line that needs root: stopped there when it runs.
    cron_reset();
    ff_put("/home/alice/r.sh", "say first\nreboot\nsay never\n");
    snprintf(tab_file, sizeof(tab_file), "1 every 1h user=1000 on sh /home/alice/r.sh\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    log_clear();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    pass(3);
    CHECK(in_ulog("cron 1: reboot: needs root"));
    CHECK(in_ulog("cron 1: sh: /home/alice/r.sh:2: reboot failed; stopped"));
    CHECK(!strstr(logged, "rebooting") && !strstr(ulog, "rebooting"));
    cron_reset();
}

// The user's credential is what a script is tested with, at adding and the run; one with no
// record is refused, never run as "nobody"; a user who is none now is dropped.
TEST(a_task_needs_its_users_credential_and_a_user) {
    fresh();
    ff_put("/home/alice/a.sh", "say a\n");
    CHECK(as_says(1000, "cron add every 1h -- sh /home/alice/a.sh", "entry 1 added"));
    CHECK_EQ(probe_uid, 1000);                                           // asked as alice
    CHECK(as_says(0, "cron add every 1h -- sh /home/alice/a.sh", "entry 2 added"));
    CHECK_EQ(probe_uid, 0);
    CHECK(as_says(0, "cron add -u bob every 1h -- sh /home/alice/a.sh", "entry 3 added"));
    CHECK_EQ(probe_uid, 1001);
    run_refused_path = "/home/alice/a.sh";
    run_refused_why = "permission denied";
    CHECK(as_says(1001, "cron add every 1h -- sh /home/alice/a.sh",
                  "cron: /home/alice/a.sh: permission denied"));
    run_refused_why = NULL;
    // A relative path starts in the user's home, at adding and at the run.
    CHECK(as_says(1000, "cron add every 1h -- 'sh a.sh'", "entry 4 added"));
    CHECK(as_says(1000, "cron run 4", "queued"));
    log_clear();
    cron_poll();
    pass(4);
    CHECK(in_ulog("1000 /home/alice: cron 4: a"));
    CHECK(in_log("cron: entry 4 of alice 'sh a.sh' ended: ok"));
    // No credential record for alice: a new entry is refused, and the run of one that is there.
    no_cred_uid = 1000;
    CHECK(as_says(1000, "cron add every 1h -- say x", "no credential record for this user"));
    log_clear();
    CHECK(as_says(0, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_log("cron: entry 1 'sh /home/alice/a.sh' refused: no credential record for alice"));
    CHECK(!cron_task_running());
    no_cred_uid = -1;
    // Alice is removed while the card is away: her entry is dropped at its start, and said.
    removed_uid = 1000;
    log_clear();
    CHECK(as_says(0, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_log("cron: entry 1 'sh /home/alice/a.sh' dropped: user 1000 is no user now"));
    CHECK(!strstr(tab_file, "1 every 1h user=1000"));                    // and saved without
    CHECK(strstr(tab_file, "2 every 1h on sh /home/alice/a.sh\n"));
    // And at the read: the dropped lines are logged and gone, root's and bob's stay.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h user=1000 on say a\n2 every 1h on say r\n3 every 1h user=1001 on say b\n");
    tab_len = (int)strlen(tab_file);
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab:1: entry 1 dropped: user 1000 is no user now"));
    CHECK(in_log("cron: 2 entries loaded"));
    CHECK(lists(0, "say r") && lists(0, "say b") && !lists(0, "say a"));
    cron_reset();
}

// 4 entries a user and 12 for the users together; a user's limit is the default at most.
TEST(the_limits_of_a_users_entries) {
    fresh();
    for (int i = 1; i <= 4; i++) {
        char line[48];
        snprintf(line, sizeof(line), "cron add every 1h -- say a%d", i);
        CHECK(as_says(1000, line, "added"));
    }
    CHECK(as_says(1000, "cron add every 1h -- say a5", "cron: you have 4 entries"));
    CHECK(as_says(0, "cron add -u alice every 1h -- say a5", "cron: that user has 4 entries"));
    CHECK(as_says(1000, "cron del 2", "deleted"));
    CHECK(as_says(1000, "cron add every 1h -- say a5", "entry 2 added"));
    for (int u = 1001; u <= 1002; u++)
        for (int i = 0; i < 4; i++)
            CHECK(as_says((uint16_t)u, "cron add every 1h -- say x", "added"));
    // Twelve are the users'; a fourth user has no room, and root has the other four.
    CHECK(as_says(1003, "cron add every 1h -- say d", "cron: the table is full (16 entries)"));
    for (int i = 0; i < 4; i++)
        CHECK(as_says(0, "cron add every 1h -- say r", "added"));
    CHECK(as_says(0, "cron add every 1h -- say r", "cron: the table is full (16 entries)"));
    cron_reset();
    // The time limit: a user's may be 10 minutes, root's up to a day.
    fresh();
    CHECK(as_says(1000, "cron add every 1h limit=11 -- slow", "a user's task may run 10 minutes"));
    CHECK(as_says(1000, "cron add every 1h limit=10 -- slow", "entry 1 added"));
    CHECK(as_says(0, "cron add -u bob every 1h limit=30 -- slow", "a user's task may run 10"));
    CHECK(as_says(0, "cron add every 1h limit=30 -- slow", "entry 2 added"));
    // A table that has one longer (made by hand, or before this rule): it runs for 10.
    cron_reset();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h limit=30 user=1000 on slow\n2 every 1h limit=30 on slow\n");
    tab_len = (int)strlen(tab_file);
    reboot();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    pass(1);
    CHECK(as_says(1000, "cron status", "running: entry 1 'slow' for 1 s, 9 min 59 s left"));
    pass(600);
    CHECK(!cron_task_running());
    CHECK(in_log("cron: entry 1 of alice 'slow' ended: stopped (the time limit (10 min))"));
    CHECK(run_now(2));
    pass(11 * 60);
    CHECK(cron_task_running());                                          // root's has its 30
    cron_reset();
}

// A user's `cron run` obeys `cron off`, which root's ignores; a user types no user=.
TEST(cron_off_and_the_text_of_a_line) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- say a", "entry 1 added"));
    CHECK(as_says(0, "cron off", "off"));
    CHECK(as_says(1000, "cron run 1", "cron: cron is off (root turns it on)"));
    CHECK(as_says(0, "cron run 1", "queued"));
    cron_poll();
    CHECK(as_says(0, "cron on", "on"));
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(as_says(1000, "cron add every 1h user=0 -- say a", "cron: 'user=0': not part of a schedule"));
    CHECK(as_says(1000, "cron add -u bob every 1h -- say a", "cron: add -u is root's"));
    // A shell with no user has no schedule.
    shell_set_user(&ssh, SHELL_UID_NOBODY, "");
    CHECK(says(&ssh, &ssh_chan, "cron", "cron: scheduled tasks are a user's"));
    CHECK(says(&ssh, &ssh_chan, "cron add every 1h -- say a", "scheduled tasks are a user's"));
    cron_reset();
}

// The shell's ~ (files.c's shell_home()): the same homes.
const char *shell_home(shell_t *s, uint16_t uid, const char *user, bool mount, char *out, size_t cap) {
    (void)s, (void)mount;
    cron_port_home(uid, user, out, cap);
    return strcmp(out, "/") ? NULL : "~: you have no home directory";
}

// What was quoted in the words of a line is quoted in the entry: 'report*' is one name at each run too,
// and a bare one stays a pattern.
TEST(a_line_of_several_words_keeps_its_quotes) {
    static const char *const same[] = {
        "say 'report*' b?", "say '~' '~/x' ~", "say 'a;b' 'c&&d' '<' 'x|y' '>f'", "say '' 'a  b' 'it'\\''s'",
        "say 'report '* ~/'a b'?",
    };
    fresh();
    for (unsigned i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        char cmd[128], want[32];
        snprintf(cmd, sizeof(cmd), "cron add every 1h -- %s", same[i]);
        snprintf(want, sizeof(want), "entry %u added", i + 1);
        CHECK(as_says(0, cmd, want));
        CHECK(lists(0, same[i]));
    }
    CHECK(as_says(0, "cron add every 1h -- say report\\* \"a?\"", "entry 6 added"));
    CHECK(lists(0, "say 'report*' 'a?'"));
    reboot();
    CHECK(lists(0, "say 'report*' b?"));
    cron_reset();
}

// A bare ~ in an entry stays as typed and is the home of the entry's user at each run (#1771),
// whoever added it: root with -u, or an ordinary user with `sudo` (root's own entry then).
TEST(a_tilde_is_the_home_of_the_entrys_user) {
    fresh();
    CHECK(as_says(0, "cron add -u alice every 1h -- say ~/x '~/y'", "entry 1 added"));
    CHECK(lists(0, "say ~/x '~/y'"));
    CHECK(as_says(0, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_ulog("1000 /home/alice: cron 1: /home/alice/x ~/y\n"));
    CHECK(as_says(0, "cron add -u alice every 1h -- lua ~/job.lua", "entry 2 added"));
    CHECK(as_says(0, "cron run 2", "queued"));
    cron_poll();
    CHECK(!strcmp(lua_path, "/home/alice/job.lua") && lua_uid == 1000);
    lua_state = CRON_LUA_OK;
    pass(1);
    // `sudo cron add`: the line acts as root, so the entry is root's, and so is its ~.
    as_user(1000);
    static char line[] = "cron add every 1h -- say ~/r";
    char *root_line = heap_alloc(HEAP_SHELL, sizeof(line));
    CHECK(root_line != NULL);
    memcpy(root_line, line, sizeof(line));
    shell_run_elevated(&ssh, root_line);
    shell_poll(&ssh);
    log_clear();
    CHECK(run_now(3));
    CHECK(in_log("cron 3: /root/r\n"));
    cron_reset();
}

// An entry of several parts (`a && b; c`), quoted as one word at the prompt: it goes on after a ';' as cron's
// sh does, and ends as its last part did.
TEST(an_entry_may_have_several_parts) {
    fresh();
    CHECK(as_says(0, "cron add every 1h -- 'say a && say b; say c'", "entry 1 added"));
    CHECK(lists(0, "say a && say b; say c"));
    log_clear();
    CHECK(run_now(1));
    pass(5);
    CHECK(in_log("cron 1: a\n") && in_log("cron 1: b\n") && in_log("cron 1: c\n") && in_log("ended: ok"));
    CHECK(as_says(0, "cron add every 1h -- 'fails; say went on'", "entry 2 added"));
    log_clear();
    CHECK(run_now(2));
    pass(5);
    CHECK(in_log("cron 2: went on\n") && in_log("ended: ok"));
    CHECK(as_says(0, "cron add every 1h -- 'say x; fails && say never'", "entry 3 added"));
    log_clear();
    CHECK(run_now(3));
    pass(5);
    CHECK(in_log("cron 3: x\n") && !in_log("never\n") && in_log("ended: failed"));
    // Every part is checked: its command, its rights, its file.
    CHECK(as_says(0, "cron add every 1h -- 'say a; nosuch'", "cron: give the path"));
    CHECK(as_says(0, "cron add every 1h -- 'say a; lua /x.lua'", "cron: a Lua task is"));
    run_refused_why = "no such file";
    run_refused_path = "/gone.sh";
    CHECK(as_says(0, "cron add every 1h -- 'say a && sh /gone.sh'", "cron: /gone.sh: no such file"));
    CHECK(as_says(0, "cron add every 1h -- 'cd / && sh gone.sh'", "entry 4 added"));   // known when it runs
    CHECK(as_says(0, "cron del 4", "deleted"));
    run_refused_why = run_refused_path = NULL;
    CHECK(!lists(0, "say a; ") && !lists(0, "gone"));
    CHECK(as_says(0, "cron add every 1h -- 'say a &&'", "&& and || need a command"));
    CHECK(as_says(0, "cron add at boot -- 'say a; reboot'", "reboot will be refused at each boot"));
    cron_reset();
}

// A line with an operator the shell doesn't have: refused at adding; one stored earlier isn't loaded,
// with why in the log. Quoted it is text, at the run too.
TEST(a_line_with_an_operator_isnt_taken) {
    fresh();
    CHECK(as_says(0, "cron add every 1h -- 'say a < b'", "< isn't supported"));
    CHECK(as_says(0, "cron add every 1h -- say 'a;b'", "entry 1 added"));
    CHECK(lists(0, "say 'a;b'"));
    snprintf(tab_file, sizeof(tab_file), "1 every 1h on say a; say b < c\n");
    tab_len = (int)strlen(tab_file);
    cron_reset();
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab:1: < isn't supported"));
    CHECK(lists(0, "not loaded, kept in the file: 1 every 1h on say a; say b < c"));
    cron_reset();
}

// No home when it runs: refused, and logged where the entry's output goes; at the add only a
// file that must be looked at. A table loads all the same.
TEST(a_tilde_without_a_home) {
    fresh();
    CHECK(as_says(0, "cron add -u bob every 1h -- say ~/x", "entry 1 added"));
    CHECK(as_says(0, "cron add -u bob every 1h -- lua ~/job.lua", "entry 2 added"));
    no_home_uid = 1001;
    CHECK(as_says(0, "cron add -u bob every 1h -- lua ~/b.lua", "cron: ~: the entry's user has no home directory"));
    ff_put("/s", "say s\n");
    CHECK(as_says(0, "cron add -u bob every 1h -- sh ~/s", "cron: ~: the entry's user has no home directory"));
    reboot();
    CHECK(lists(0, "lua ~/job.lua"));
    for (unsigned n = 1; n <= 2; n++) {
        char cmd[16], want[64];
        lua_path[0] = 0;
        log_clear();
        ulog[0] = 0;
        snprintf(cmd, sizeof(cmd), "cron run %u", n);
        CHECK(as_says(0, cmd, "queued"));
        cron_poll();
        snprintf(want, sizeof(want), "cron %u: ~: you have no home directory\n", n);
        CHECK(in_ulog(want));
        CHECK(in_log("ended: failed") && !lua_path[0]);
    }
    no_home_uid = -1;
    cron_reset();
}

// Root's Lua task is as its `sh` scripts and programs are: refused at adding and at each run, and the list says so. A user's own
// is warned of at adding.
TEST(roots_lua_task_runs_nothing_others_can_change) {
    fresh();
    CHECK(as_says(0, "cron add every 1h -- say w", "entry 1 added"));
    CHECK(as_says(0, "cron add every 1h -- lua /var/conf/w.lua", "entry 2 added"));
    untrusted_why = "isn't root's, or group or others can write it";
    untrusted_path = untrusted_at = "/var/conf/w.lua";
#define SAID "/var/conf/w.lua isn't root's, or group or others can write it: root's schedule doesn't run it. " \
             "First 'chown root' and 'chmod go-w' it"
    CHECK(as_says(0, "cron add every 1h -- lua /var/conf/w.lua", "cron: " SAID));
    CHECK(as_says(0, "cron", "    refused: " SAID));
#undef SAID
    log_clear();
    lua_uid = 9999;
    CHECK(run_now(2));
    CHECK(!cron_task_running() && lua_uid == 9999 && !marker);          // nothing was started
    CHECK(in_log("cron: entry 2 refused: /var/conf/w.lua\n") && in_log("cron: entry 2: it isn't root's, or group"));
    CHECK(in_log("cron: entry 2 'lua /var/conf/w.lua' ended: refused after"));
    untrusted_path = NULL;                                              // put right: it runs
    log_clear();
    CHECK(run_now(2));
    CHECK(lua_uid == 0 && cron_task_running() && !in_log("refused"));
    lua_state = CRON_LUA_OK;
    pass(1);
    // A user's: the entry's user and root may change it, others may not.
    untrusted_path = "/home/alice/w.lua";
    CHECK(as_says(1000, "cron add every 1h -- lua /home/alice/w.lua",
                  "whoever can change it gets alice's rights"));
    CHECK_EQ(strcmp(untrusted_asked, "1000 /home/alice/w.lua"), 0);
    log_clear();
    CHECK(as_says(1000, "cron run 3", "queued"));
    cron_poll();
    CHECK(lua_uid == 1000 && !strstr(logged, "warning") && !in_log("refused"));
    cron_reset();
}

// Root's list begins with the boot script, if the boot won't run it; nobody else's says anything of it.
TEST(the_list_says_that_the_boot_script_is_refused) {
    fresh();
    boot_why = "is in a directory that isn't root's alone";
    boot_todo = "'chown root' and 'chmod go-w' /var/lua";
    CHECK(as_says(0, "cron", "the boot script doesn't start: /var/lua/autorun.lua is in a directory that isn't root's alone. "
                             "First 'chown root' and 'chmod go-w' /var/lua\n"));
    CHECK(as_says(0, "cron", "no entries"));
    as_user(1000);
    CHECK(!strstr(type(&ssh, &ssh_chan, "cron"), "boot script"));
    boot_why = NULL;
    as_user(0);
    CHECK(!strstr(type(&ssh, &ssh_chan, "cron"), "boot script"));
    cron_reset();
}

// Without Lua an entry isn't taken, but one that the card's table has stays, for an image with it.
TEST(a_lua_task_in_a_build_without_lua) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- lua /var/conf/t.lua", "entry 1 added"));
    no_lua = true;
    CHECK(says(&con, &con_chan, "cron add every 1m -- lua /var/conf/t.lua", "this image has no Lua"));
    const unsigned notes = boot_notes;
    cron_reset();                                       // a boot: the table is read again
    lua_refuse = "this image has no Lua";
    log_clear();
    pass(61);
    CHECK_EQ(boot_notes, notes + 1);
    CHECK(says(&con, &con_chan, "cron", "lua /var/conf/t.lua"));
    CHECK(in_log("cron: entry 1 'lua /var/conf/t.lua' refused: this image has no Lua"));
    CHECK(says(&con, &con_chan, "cron", "refused: its Lua script didn't start (the log says why)"));
    lua_refuse = NULL;
    no_lua = false;
    cron_reset();
}

static bool lacks(const char *what) {
    as_user(0);
    return !strstr(type(&ssh, &ssh_chan, "cron"), what);
}

// Runs entry n to its end.
static bool run_out(unsigned n) {
    bool ran = run_now(n);
    for (int i = 0; i < 20 && cron_task_running(); i++)
        pass(1);
    return ran && !cron_task_running();
}

// Root's `sh` scripts and programs that someone else can change: refused at adding and at each run, once in the log,
// and the list says so, before the next run too.
TEST(roots_schedule_runs_nothing_others_can_change) {
    fresh();
    ff_put("/srv/a.sh", "say ran a\nsh /srv/b.sh\nsay after b\n");
    ff_put("/srv/b.sh", "say ran b\n");
    CHECK(as_says(0, "cron add every 1h -- sh /srv/a.sh", "entry 1 added"));
    CHECK(as_says(0, "cron add every 1h -- native -m 4M /srv/prog", "entry 2 added"));
    CHECK(as_says(0, "cron add every 1h -- 'sh /srv/a.sh; sh /srv/a.sh; say last'", "entry 3 added"));
    log_clear();
    CHECK(run_out(1));
    CHECK(in_log("ran b") && in_log("after b") && in_log("ended: ok"));
    // Added before, changed since: the list says so at once, and the run is refused.
    untrusted_path = "/srv/a.sh";
    untrusted_path2 = "/srv/prog";
    untrusted_why = "is in a directory that isn't root's alone";
    untrusted_at = "/srv";
#define SAID "/srv/a.sh is in a directory that isn't root's alone (/srv): root's schedule doesn't run it. " \
             "Move it to a directory of root's, as /root"
    CHECK(as_says(0, "cron", "    refused: " SAID));
    CHECK(as_says(0, "cron add every 1h -- sh /srv/a.sh", "cron: " SAID));
    CHECK(as_says(0, "cron add every 1h -- 'say x | native /srv/prog'", "cron: /srv/prog is in a directory"));
    CHECK(lacks("say x"));
    log_clear();
    CHECK(run_out(1));
    CHECK(in_log("cron: entry 1 refused: /srv/a.sh\n") && !in_log("ran a"));
    CHECK(in_log("cron: entry 1: it is in a directory that isn't root's alone\n"));
    for (const char *l = logged; *l; l = strchr(l, '\n') + 1)
        CHECK(strcspn(l, "\n") < 130);                          // the log has 160 for it and what it puts before it
    CHECK(in_log("cron: entry 1 'sh /srv/a.sh' ended: refused after"));
    native_runs = 0;
    log_clear();
    CHECK(run_out(2));
    CHECK(in_log("cron: entry 2 refused: /srv/prog") && !native_runs && in_log("ended: refused"));
    // Twice in a run: said once, and the rest of the line runs.
    log_clear();
    CHECK(run_out(3));
    const char *once = strstr(logged, "refused: /srv/a.sh\n");
    CHECK(once && !strstr(once + 1, "refused: /") && in_log("last") && !in_log("ran a"));
    untrusted_path2 = NULL;                                     // put right since: the list has the last run's
    CHECK(as_says(0, "cron", "    refused: someone other than root could change what it runs"));
    // A script that such a script runs.
    untrusted_path = "/srv/b.sh";
    log_clear();
    CHECK(run_out(1));
    CHECK(in_log("ran a") && !in_log("ran b") && in_log("cron: entry 1 refused: /srv/b.sh") && in_log("ended: refused"));
    // Put right: it runs, and the list is as before.
    untrusted_path = untrusted_path2 = NULL;
    log_clear();
    CHECK(run_out(1) && run_out(2) && run_out(3));
    CHECK(in_log("ran b") && !in_log("refused"));
    CHECK(lacks("refused: /") && lacks("could change"));
    // The file itself, or no place to name.
    untrusted_path = untrusted_at = "/srv/a.sh";
    CHECK(as_says(0, "cron add every 1h -- sh /srv/a.sh",
                  "root's schedule doesn't run it. First 'chown root' and 'chmod go-w' it"));
    static char deep[SHELL_PATH_MAX];                           // a long path loses its start, not what to do
    memset(deep, 'd', sizeof(deep) - 1);
    memcpy(deep, "/srv/", 5);
    memcpy(deep + sizeof(deep) - 6, "/z.sh", 6);
    for (int above = 0; above < 2; above++) {
        char line[SHELL_PATH_MAX + 40];
        ff_put(deep, "say z\n");
        untrusted_path = deep;
        untrusted_at = above ? "/srv" : deep;
        snprintf(line, sizeof(line), "cron add every 1h -- sh %s", deep);
        CHECK(as_says(0, line, above ? "as /root\n" : "'chmod go-w' it\n"));
        CHECK(as_says(0, line, "/z.sh is in"));
    }
    untrusted_path = "/srv/a.sh";
    untrusted_at = "";
    CHECK(as_says(0, "cron add every 1h -- sh /srv/a.sh", "isn't root's alone: root's schedule doesn't run it. Move"));
    // What the list says of the run before stays, unless it was this.
    core1_is = CRON_CORE1_TAKEN;
    untrusted_path = "/srv/prog";
    CHECK(run_now(2));
    core1_is = CRON_CORE1_FREE;
    CHECK(as_says(0, "cron", "    refused: /srv/prog"));
    CHECK(as_says(0, "cron", "    skipped: another program"));
    untrusted_path = "/srv/a.sh";
    // A user's entry is asked for that user and only warned of, and root's shell by hand isn't the schedule's.
    CHECK(as_says(0, "cron add -u alice every 1h -- sh /srv/a.sh", "entry 4 added"));
    CHECK(!strcmp(untrusted_asked, "1000 /srv/a.sh"));
    log_clear();
    CHECK(run_out(4) && !in_log("refused"));
    CHECK(as_says(0, "sh /srv/a.sh", "ran a"));
#undef SAID
    cron_reset();
}

// A Lua task is its user's: their credential, name and starting place, not root's flag.
TEST(a_lua_task_is_its_users) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- lua /home/alice/t.lua", "entry 1 added"));
    CHECK(as_says(1000, "cron add every 1h -- lua t.lua", "entry 2 added"));
    CHECK(as_says(0, "cron add every 1h -- lua /var/conf/t.lua", "entry 3 added"));
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK_EQ(lua_uid, 1000);
    CHECK(!strcmp(lua_user, "alice"));
    CHECK(!strcmp(lua_path, "/home/alice/t.lua"));
    lua_state = CRON_LUA_OK;
    pass(1);
    CHECK(as_says(1000, "cron run 2", "queued"));                        // relative: from her home
    cron_poll();
    CHECK(!strcmp(lua_path, "/home/alice/t.lua"));
    lua_state = CRON_LUA_OK;
    pass(1);
    CHECK(as_says(0, "cron run 3", "queued"));
    cron_poll();
    CHECK_EQ(lua_uid, 0);
    CHECK(!strcmp(lua_path, "/var/conf/t.lua"));
    lua_state = CRON_LUA_OK;
    pass(1);
    CHECK(as_says(0, "cron add every 1h -- lua t.lua", "entry 4 added"));
    CHECK(as_says(0, "cron run 4", "queued"));                           // relative: from /root
    cron_poll();
    CHECK(!strcmp(lua_path, "/root/t.lua"));
    lua_state = CRON_LUA_OK;
    pass(1);
    cron_reset();
}

// `sd adopt`: root's entries are switched off and every other entry is removed (the card's uids
// are the old configuration's); entries of a user who is none here go the same way.
TEST(sd_adopt_removes_the_entries_that_arent_roots) {
    fresh();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h on say r1\n2 every 1h user=1000 on say a\n3 every 1h user=1001 off say b\n"
             "4 every 2h on say r2\n5 every 1h user=1000 on say a2\n6 every 1h user=1002 on say c\n");
    tab_len = (int)strlen(tab_file);
    not_adopted = true;
    removed_uid = 1002;                                 // carol isn't a user of this configuration
    cron_reset();
    cron_poll();
    unsigned nsw = 99, gone = 99;
    CHECK(cron_switch_all_off(&nsw, &gone) == NULL);
    CHECK_EQ(nsw, 2);                                   // root's two
    CHECK_EQ(gone, 4);                                  // alice's two, bob's, carol's
    CHECK(!strcmp(tab_file, "1 every 1h off say r1\n4 every 2h off say r2\n"));
    CHECK(in_log("cron: sd adopt switched off 2 entries of root's and removed 4 of users'"));
    CHECK(lists(0, "1 every 1h off say r1") && !lists(0, "say a") && !lists(0, "say b"));
    // Nothing of users' on the card, nothing on: nothing written.
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    tab_write_fails = "must not be written";
    CHECK(cron_switch_all_off(&nsw, &gone) == NULL);
    CHECK_EQ(nsw, 0);
    CHECK_EQ(gone, 0);
    CHECK(!memcmp(kept, tab_file, sizeof(kept)));
    tab_write_fails = NULL;
    not_adopted = false;
    cron_reset();
}

static const char *pipe_opens_not;          // pipe_file_open() fails with this
bool pipe_file_check(shell_t *s, const char *name, char *path, size_t size, uint32_t *card_id) {
    (void)s;
    *card_id = 1;
    snprintf(path, size, "%s", name);
    return true;
}
pipe_file_t *pipe_file_open(shell_t *s, const char *path, bool append, uint32_t card_id, const char **why) {
    static int file;
    (void)s; (void)path; (void)append; (void)card_id;
    *why = pipe_opens_not;
    return pipe_opens_not ? NULL : (pipe_file_t *)&file;
}

// A task whose `>` file can't be written has failed.
TEST(a_task_whose_file_cant_be_written_failed) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- 'say a > /f'", "entry 1 added"));
    pipe_opens_not = "card full";
    log_clear();
    CHECK(run_now(1));
    pass(1);
    CHECK(in_log("tee: /f: card full"));
    CHECK(in_log("cron: entry 1 'say a > /f' ended: failed"));
    pipe_opens_not = NULL;                      // opened, but a write fails (pipe.c's stand-in)
    log_clear();
    CHECK(run_now(1));
    pass(1);
    CHECK(in_log("cron: entry 1 'say a > /f' ended: failed"));
    cron_reset();
}

// `user del`: the user's entries go, the task running for them is stopped, and no one else's is
// touched; `config reset` takes every user's.
TEST(user_del_removes_the_entries_and_stops_the_task) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- slow", "entry 1 added"));
    CHECK(as_says(1001, "cron add every 1h -- say b", "entry 2 added"));
    CHECK(as_says(1000, "cron add every 1h -- say a", "entry 3 added"));
    CHECK(as_says(0, "cron add every 1h -- say r", "entry 4 added"));
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(cron_task_running());
    bool stopped = false;
    log_clear();
    CHECK_EQ(cron_user_removed(1000, &stopped), 2);
    CHECK(stopped);
    CHECK(!cron_task_running());
    CHECK(in_log("cron: entry 1 of alice 'slow' ended: stopped (its user was removed)"));
    CHECK(!strcmp(tab_file, "2 every 1h user=1001 on say b\n4 every 1h on say r\n"));
    CHECK_EQ(cron_user_removed(1000, &stopped), 0);                      // again: none
    CHECK(!stopped);
    CHECK_EQ(cron_user_removed(1001, &stopped), 1);                      // bob: none running
    CHECK(!stopped);
    CHECK(!strcmp(tab_file, "4 every 1h on say r\n"));
    CHECK(as_says(1000, "cron add every 1h -- say a", "entry 1 added"));
    CHECK(as_says(1001, "cron add every 1h -- say b", "entry 2 added"));
    CHECK_EQ(cron_user_removed(CRON_ALL_USERS, &stopped), 2);            // config reset
    CHECK(!strcmp(tab_file, "4 every 1h on say r\n"));
    cron_reset();
}

// `cron off --stop` in a task's own line, or in a script it runs, turns cron off and lets that
// task finish: its runner is in use.
TEST(off_stop_in_a_task_lets_it_finish) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- cron off --stop", "entry 1 added"));
    log_clear();
    CHECK(run_now(1));
    pass(1);
    CHECK(off);
    CHECK(!cron_task_running());
    CHECK(in_log("cron: off (this task finishes: it can't stop itself)"));
    CHECK(in_log("cron: entry 1 'cron off --stop' ended: ok"));
    CHECK(says(&con, &con_chan, "cron on", "cron: on"));
    ff_put("/var/conf/o.sh", "cron off --stop\nsay after it\n");
    CHECK(says(&con, &con_chan, "cron add every 1h -- sh /var/conf/o.sh", "entry 2 added"));
    log_clear();
    CHECK(run_now(2));
    pass(5);
    CHECK(off);
    CHECK(!cron_task_running());
    CHECK(in_log("after it"));
    CHECK(in_log("cron: entry 2 'sh /var/conf/o.sh' ended: ok"));
    off = false;
    cron_reset();
}

// A task is its user's while it runs, its entry deleted or not: they see and stop it, and it goes
// with them.
TEST(a_task_keeps_its_owner_when_its_entry_is_deleted) {
    fresh();
    for (int i = 0; i < 2; i++) {
        CHECK(as_says(1000, "cron add every 1h -- slow", "entry 1 added"));
        CHECK(as_says(1000, "cron run 1", "queued"));
        cron_poll();
        CHECK(cron_task_running());
        CHECK(as_says(1000, "cron del 1", "(its running task finishes)"));
        CHECK(as_says(1000, "cron status", "running: entry 1 'slow'"));
        CHECK(as_says(1001, "cron status", "running: nothing of yours"));
        CHECK(as_says(1001, "cron stop", "no task is running"));
        bool stopped = false;
        if (i) {
            CHECK_EQ(cron_user_removed(1001, &stopped), 0);     // another user: untouched
            CHECK(!stopped && cron_task_running());
            CHECK_EQ(cron_user_removed(1000, &stopped), 0);     // no entry is left to remove
            CHECK(stopped);
        } else {
            CHECK(as_says(1000, "cron stop", "entry 1 stopped"));
        }
        CHECK(!cron_task_running());
    }
    cron_reset();
}

// A line with a NUL byte doesn't load and is kept, byte for byte, and so is all that follows it.
TEST(a_nul_byte_in_the_table_loses_no_line) {
    fresh();
    static const char text[] = "1 every 1h on say one\n2 every 1h on say two\0x\n"
                               "3 every 1h on say three\n# a comment\n";
    memcpy(tab_file, text, sizeof(text));
    tab_len = (int)sizeof(text) - 1;
    cron_reset();
    log_clear();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab:2: it has a NUL byte; not loaded"));
    CHECK(in_log("cron: 2 entries loaded"));
    CHECK(lists(0, "not loaded, kept in the file: 2 every 1h on say two.x\n"));
    CHECK(lists(0, "not loaded, kept in the file: # a comment"));
    CHECK(says(&con, &con_chan, "cron add every 2h -- say four", "entry 4 added"));   // 2 is kept
    static const char saved[] = "1 every 1h on say one\n3 every 1h on say three\n"
                                "4 every 2h on say four\n2 every 1h on say two\0x\n# a comment\n";
    CHECK_EQ(tab_len, (int)sizeof(saved) - 1);
    CHECK(!memcmp(tab_file, saved, sizeof(saved) - 1));
    log_clear();
    CHECK(says(&con, &con_chan, "cron del 2", "deleted 1 line numbered 2 that didn't load"));
    CHECK(in_log("cron:   2 every 1h on say two.x"));
    CHECK(!strcmp(tab_file, "1 every 1h on say one\n3 every 1h on say three\n"
                            "4 every 2h on say four\n# a comment\n"));
    cron_reset();
}

// A table that can't be read asks for a pass at its next try only while a card is in: without one
// there is nothing to try, and a time that has passed would keep the loop awake.
TEST(an_unread_table_without_a_card_lets_the_loop_sleep) {
    fresh();
    cron_reset();
    read_fails = "card error";
    next_minute_us = UINT64_MAX;                // nothing else to wake for
    cron_poll();
    (void)loop_pass_begin();
    cron_poll();
    CHECK(loop_due_at() > now_us && loop_due_at() <= now_us + 3600 * 1000000ull);
    card = 0;
    pass(100);
    (void)loop_pass_begin();
    cron_poll();
    CHECK(loop_due_at() > now_us);
    read_fails = NULL;
    next_minute_us = 0;
    cron_reset();
}

// Without memory for the scripts' names the warning still comes, as a count.
TEST(the_open_script_warning_without_memory) {
    fresh();
    ff_put("/var/conf/w.sh", "say w\n");
    untrusted_path = "/var/conf/w.sh";
    untrusted_why = "is open";
    allocs_fail_from = 400;
    allocs_fail_below = 2000;
    CHECK(as_says(0, "cron add -u alice every 1h -- sh /var/conf/w.sh",
                  "cron: warning: 1 script the line runs can be changed by others too"));
    allocs_fail_from = allocs_fail_below = 0;
    cron_reset();
}


// --- turns, the user's own log and notices, an unadopted card (§8.1) ---------------------------

// The order tasks started in, as the letters of their users (r root, a alice, b bob), from the log.
static void started_order(char *out, size_t size) {
    size_t n = 0;
    for (const char *p = logged; (p = strstr(p, "' started")) && n + 1 < size; p++) {
        const char *line = p;
        while (line > logged && line[-1] != '\n')
            line--;
        const char *of = strstr(line, " of ");
        out[n++] = of && of < p ? of[4] : 'r';
    }
    out[n] = 0;
}

// A due entry waits for its turn and isn't skipped: root's 03:00 entry comes due while a user's
// task that runs every minute (with a 10 minute limit) runs, and runs the moment it ends.
TEST(a_waiting_entry_runs_at_its_turn_not_skipped) {
    fresh();
    CHECK(as_says(1000, "cron add every 1m limit=10 -- slow", "entry 1 added"));
    CHECK(as_says(0, "cron add at 10:05 -- say root", "entry 2 added"));
    log_clear();
    pass(55);                                           // 10:01: alice's task starts
    CHECK(cron_task_running());
    pass(4 * 60);                                       // 10:05: root's entry comes due, waits
    CHECK(!strstr(logged, "entry 2 skipped"));
    CHECK(!strstr(logged, "cron 2: root"));
    CHECK(as_says(0, "cron status", "waiting for its turn: entry 2\n"));
    as_user(1000);
    CHECK(!strstr(type(&ssh, &ssh_chan, "cron status"), "entry 2"));    // not hers to see
    pass(6 * 60 - 1);                                   // 10:10:59: still alice's
    CHECK(!strstr(logged, "cron 2: root"));
    pass(2);                                            // 10:11: her limit, then root's turn
    CHECK(in_log("cron: entry 1 of alice 'slow' ended: stopped (the time limit (10 min))"));
    CHECK(in_log("cron 2: root"));
    CHECK(strstr(logged, "' ended: stopped") < strstr(logged, "cron 2: root"));
    char order[8];
    started_order(order, sizeof(order));
    // Her entry came due at the same minute and waits behind root's: it runs again after.
    CHECK(!strcmp(order, "ara"));
    cron_reset();
}

// Root's entries first, then one for each user in turn, the user who ran longest ago first.
TEST(users_take_turns_after_root) {
    fresh();
    CHECK(as_says(0, "cron add every 1h limit=2 -- slow", "entry 1 added"));
    CHECK(as_says(1000, "cron add every 1h -- say a2", "entry 2 added"));
    CHECK(as_says(1000, "cron add every 1h -- say a3", "entry 3 added"));
    CHECK(as_says(1001, "cron add every 1h -- say b4", "entry 4 added"));
    CHECK(as_says(0, "cron add every 1h -- say r5", "entry 5 added"));
    log_clear();
    pass(3600 - 5);                                     // 11:00: all five due, 1 runs
    pass(130);
    // 1 (root, in order), then 5 (root's, before any user), then alice's first, bob's, alice's 2nd.
    const char *a2 = strstr(ulog, "a2"), *a3 = strstr(ulog, "a3"), *b4 = strstr(ulog, "b4");
    CHECK(a2 && a3 && b4 && a2 < b4 && b4 < a3);
    CHECK(in_log("cron 5: r5"));
    CHECK(strstr(logged, "cron 5: r5") > strstr(logged, "entry 1 'slow' ended"));
    char order[8];
    started_order(order, sizeof(order));
    CHECK(!strncmp(order, "rr", 2) && order[2] == 'a' && order[3] == 'b' && order[4] == 'a');
    cron_reset();
}

// Two users with an entry every minute take turns: neither has the board twice running.
TEST(two_users_alternate) {
    fresh();
    CHECK(as_says(1000, "cron add every 1m limit=1 -- slow", "entry 1 added"));
    CHECK(as_says(1001, "cron add every 1m limit=1 -- slow", "entry 2 added"));
    log_clear();
    pass(55 + 5 * 60);                                  // 10:01 to 10:06
    char order[16];
    started_order(order, sizeof(order));
    CHECK(strlen(order) >= 5);
    CHECK(!strncmp(order, "abab", 4));
    for (size_t i = 1; order[i]; i++)
        CHECK(order[i] != order[i - 1]);
    cron_reset();
}

// A user's output goes to their own cron.log, as them; root's to the board's log; the rate limit
// is the same; and the log has the run's start and end, not its output.
TEST(a_users_output_goes_to_their_own_log) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- say hello", "entry 1 added"));
    CHECK(as_says(0, "cron add every 1h -- say rootsays", "entry 2 added"));
    log_clear();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_ulog("1000 /home/alice: cron 1: hello\n"));
    CHECK(!strstr(logged, "cron 1: hello"));
    CHECK(in_log("cron: entry 1 of alice 'say hello' started"));
    CHECK(in_log("cron: entry 1 of alice 'say hello' ended: ok"));
    CHECK(run_now(2));
    CHECK(in_log("cron 2: rootsays"));
    CHECK(!strstr(ulog, "rootsays"));
    // The rate limit: ten lines a second, the rest counted, in the user's file.
    CHECK(as_says(0, "cron add -u bob every 1h -- flood", "entry 3 added"));
    log_clear();
    CHECK(as_says(1001, "cron run 3", "queued"));
    cron_poll();
    CHECK(in_ulog("1001 /home/bob: cron 3: line 9\n"));
    CHECK(!strstr(ulog, "cron 3: line 10\n"));
    CHECK(in_ulog("cron 3: ... (40 lines not written)"));
    CHECK(!strstr(logged, "line 9"));
    // A cron.log that can't be written: said once, in the log and in the user's list.
    ulog_why = "permission denied";
    log_clear();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_log("cron: entry 1 of alice: its output can't go to /home/alice/cron.log: "
                 "permission denied"));
    CHECK(lists(1000, "its output couldn't be written to cron.log"));
    ulog_why = NULL;
    cron_reset();
}

// A refusal goes to the user's cron.log and their list; a crash that switched an entry off, and
// a run that was skipped, show in the list and `cron status`, and not in anyone else's.
TEST(a_users_notices_show_in_their_own_list) {
    fresh();
    CHECK(as_says(1000, "cron add every 1h -- lua /home/alice/t.lua", "entry 1 added"));
    CHECK(as_says(1001, "cron add every 1m -- slow", "entry 2 added"));
    CHECK(as_says(0, "cron add every 1h -- say r", "entry 3 added"));
    // A Lua task that can't start: refused, said to her file and her list.
    lua_refuse = "a script is already running (one at a time; see 'ps')";
    log_clear();
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(in_ulog("1000 /home/alice: cron 1: refused: a script is already running"));
    CHECK(lists(1000, "refused: its Lua script didn't start"));
    CHECK(strstr(type(&ssh, &ssh_chan, "cron status"), "entry 1: refused: its Lua script"));
    CHECK(!lists(1001, "Lua script didn't start"));
    CHECK(lists(0, "refused: its Lua script didn't start"));
    lua_refuse = NULL;
    // No credential record: refused, in her list (no file to write it to).
    no_cred_uid = 1000;
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(lists(1000, "refused: no credential record"));
    no_cred_uid = -1;
    // The next run starts again with no note.
    CHECK(as_says(1000, "cron run 1", "queued"));
    cron_poll();
    CHECK(!lists(1000, "refused: no credential") && !lists(1000, "didn't start"));
    lua_state = CRON_LUA_OK;
    pass(1);
    // Skipped: bob's entry comes due while it still runs (`slow` for a minute), and cron off.
    pass(55);
    CHECK(cron_task_running());
    pass(60);
    CHECK(lists(1001, "skipped: it came due again while it was still running"));
    CHECK(!lists(1000, "skipped"));
    CHECK(as_says(0, "cron off", "off"));
    pass(60);
    CHECK(lists(1001, "skipped: cron was off ('cron on' is root's)"));
    CHECK(as_says(0, "cron on", "on"));
    cron_reset();

    // Switched off after a crash: in the owner's list, until it is enabled.
    fresh();
    CHECK(as_says(1000, "cron add every 1m -- say a", "entry 1 added"));
    CHECK(as_says(1001, "cron add every 1m -- slow", "entry 2 added"));
    char kept[sizeof(tab_file)];
    memcpy(kept, tab_file, sizeof(kept));
    int kept_len = tab_len;
    cron_reset();
    memcpy(tab_file, kept, sizeof(kept));
    tab_len = kept_len;
    marker = marker_for(2, "slow");
    crash = "watchdog timeout";
    cron_poll();
    CHECK(lists(1001, "switched off: it was running when the board crashed ('cron enable 2' puts "
                      "it back)"));
    CHECK(strstr(type(&ssh, &ssh_chan, "cron status"), "entry 2: switched off: it was running"));
    CHECK(!lists(1000, "crashed"));
    CHECK(as_says(1001, "cron enable 2", "enabled"));
    CHECK(!lists(1001, "crashed"));
    crash = NULL;
    cron_reset();
}

// A user's lines on a card that isn't adopted aren't loaded: a user with the same uid can't see
// or change them. Root sees them as lines kept, with its own entries loaded.
TEST(a_card_not_adopted_hides_its_users_lines_from_users) {
    fresh();
    snprintf(tab_file, sizeof(tab_file),
             "1 every 1h user=1000 on say a\n2 every 1h on say r\n3 every 1h user=1001 on say b\n");
    tab_len = (int)strlen(tab_file);
    not_adopted = true;
    cron_reset();
    cron_poll();
    CHECK(in_log("cron: /var/conf/cron.tab:1: a user's entry on a card that isn't adopted "
                 "('sd adopt'); not loaded"));
    CHECK(!lists(1000, "say a"));
    CHECK(!lists(1001, "say b"));
    CHECK(as_says(1000, "cron del 1", "cron: no entry 1"));
    CHECK(as_says(1000, "cron", "cron: no entries"));
    CHECK(lists(0, "say r"));
    CHECK(lists(0, "not loaded, kept in the file: 1 every 1h user=1000 on say a"));
    CHECK(lists(0, "not loaded, kept in the file: 3 every 1h user=1001 on say b"));
    // Nothing is lost: a save keeps them, and a user's add never takes their numbers.
    CHECK(as_says(0, "cron add every 2h -- say r2", "entry 4 added"));
    CHECK(strstr(tab_file, "1 every 1h user=1000 on say a\n"));
    CHECK(strstr(tab_file, "3 every 1h user=1001 on say b\n"));
    // `sd adopt` removes them.
    unsigned nsw, gone;
    CHECK(cron_switch_all_off(&nsw, &gone) == NULL);
    CHECK_EQ(gone, 2);
    CHECK(!strstr(tab_file, "user="));
    not_adopted = false;
    cron_reset();
}

// A line that runs two scripts warns of each that others can change, not only the last.
TEST(add_warns_of_each_script) {
    fresh();
    ff_put("/var/conf/a.sh", "say a\n");
    ff_put("/var/conf/b.sh", "say b\n");
    ff_put("/var/conf/c.sh", "say c\n");
    untrusted_path = "/var/conf/a.sh";
    untrusted_path2 = "/var/conf/b.sh";
    untrusted_why = "isn't root's, or group or others can write it";
    as_user(0);
    const char *out = type(&ssh, &ssh_chan, "cron add -u alice every 1h -- 'sh /var/conf/a.sh | sh /var/conf/b.sh'");
    CHECK(strstr(out, "entry 1 added"));
    CHECK(strstr(out, "cron: warning: /var/conf/a.sh isn't root's"));
    CHECK(strstr(out, "cron: warning: /var/conf/b.sh isn't root's"));
    // The one that is fine is not named; a line with a trusted last script still warns of the first.
    out = type(&ssh, &ssh_chan, "cron add -u alice every 1h -- 'sh /var/conf/a.sh | sh /var/conf/c.sh'");
    CHECK(strstr(out, "warning: /var/conf/a.sh") && !strstr(out, "c.sh isn't"));
    cron_reset();
}

#ifdef SOS_CRON_PSRAM
// --- over a PSRAM pool (test_cron_psram; psram.md §7 phase 3, #1164) ---------------------------
//
// Every case above runs again over a pool, so a task's runner lands there. Then: that it does and
// is given back when the task ends, and that a full pool sends it to SRAM, counted as a fallback.

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

// The runner embeds a shell and the entry's line twice (the inner line and the copy for messages).
#define RUNNER_MIN (sizeof(shell_t) + 2 * SHELL_LINE_MAX)

TEST(the_runner_lands_in_the_pool) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1h -- slow", "added"));
    size_t fb = heap_bulk_fallbacks(), sram = heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM);
    CHECK(run_now(1));
    CHECK(cron_task_running());
    CHECK(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_PSRAM) >= RUNNER_MIN);
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM), sram);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: entry 1 stopped"));
    CHECK(!cron_task_running());
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_PSRAM), 0);
    cron_reset();
}

TEST(a_full_pool_sends_the_runner_to_sram) {
    fresh();
    fill_pool();
    CHECK(says(&con, &con_chan, "cron add every 1h -- slow", "added"));
    size_t fb = heap_bulk_fallbacks(), sram = heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM);
    CHECK(run_now(1));
    CHECK(cron_task_running());
    CHECK(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM) >= sram + RUNNER_MIN);
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_PSRAM), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK(says(&ssh, &ssh_chan, "cron stop", "cron: entry 1 stopped"));
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM), sram);
    cron_reset();
}

#define OVER_THE_POOL fresh_pool();
#define POOL_CASES                                                                          \
    RUN(the_runner_lands_in_the_pool);                                                      \
    RUN(a_full_pool_sends_the_runner_to_sram);
#else
#define OVER_THE_POOL
#define POOL_CASES
#endif

// An entry from before, with a command that is a program now: kept, listed with what to do, never run, for its owner too.
TEST(an_entry_with_a_ported_command_is_refused_and_says_so) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- tar tf a", "cron: tar is a program now: sudo pkg install tar"));
    snprintf(tab_file, sizeof(tab_file), "1 every 1m on say a; tar cf b c\n2 every 1m user=1000 on unzip x\n3 every 1m on say fine\n");
    tab_len = (int)strlen(tab_file);
    for (int there = 0; there < 2; there++) {           // installed or not
        tar_there = there;
        cron_reset();
        log_clear();
        cron_poll();
        CHECK(in_log("cron: entry 1 won't run: tar is a program now: once its package, tar, is installed, add the entry again"));
        CHECK(in_log("cron: entry 2 won't run: unzip is a program now"));
        CHECK(!strstr(logged, "cron: entry 3 won't run"));
        CHECK(in_log("cron: 3 entries loaded"));
        CHECK(says(&con, &con_chan, "cron", "    refused: tar is a program now: once its package, tar, is installed, add the entry again\n"));
        CHECK(as_says(1000, "cron", "    refused: unzip is a program now: once its package, tar, is installed"));
        log_clear();
        pass(61);
        pass(5);
        CHECK(in_log("refused: tar is a program now"));
        CHECK(in_log("cron 3: fine") && !strstr(logged, "cron 1: a"));
    }
    CHECK(says(&con, &con_chan, "cron del 1", "entry 1 deleted"));
    CHECK(says(&con, &con_chan, "cron add every 1m -- tar tf a", "entry 1 added"));
    CHECK(says(&con, &con_chan, "cron", "/var/bin/tar tf a"));
    // Her own `tar` comes first for alice: the package is there, so it's the path that is asked for.
    own_bin = "tar";
    CHECK(as_says(1000, "cron add every 1h -- tar tf a", GIVE_PATH));
    tar_there = false;
    CHECK(as_says(1000, "cron add every 1h -- tar tf a", "cron: tar is a program now: sudo pkg install tar"));
    own_bin = NULL;
    // Behind another unknown word it is refused as that one is.
    CHECK(says(&con, &con_chan, "cron add every 1m -- 'say a | %%; say b | tar x'", GIVE_PATH));
}
#if !SOS_HAVE_NATIVE
// The same on a board that runs no programs: no package is named.
TEST(an_entry_with_a_missing_command_says_that_it_is_missing) {
    fresh();
    CHECK(says(&con, &con_chan, "cron add every 1m -- tar tf a", "cron: tar: unknown command (only on a Pico Plus 2 W, as a program)"));
    snprintf(tab_file, sizeof(tab_file), "1 every 1m user=1000 on say a; tar cf b c\n2 every 1m on say fine\n");
    tab_len = (int)strlen(tab_file);
    cron_reset();
    log_clear();
    cron_poll();
    CHECK(in_log("cron: entry 1 won't run: tar: unknown command (only on a Pico Plus 2 W, as a program)"));
    CHECK(in_log("cron: 2 entries loaded"));
    CHECK(as_says(1000, "cron", "    refused: tar: unknown command (only on a Pico Plus 2 W, as a program)\n"));
    log_clear();
    pass(61);
    pass(5);
    CHECK(in_log("refused: tar: unknown command") && !strstr(logged, "is a program now"));
    CHECK(in_log("cron 2: fine") && !strstr(logged, "cron 1: a"));
}
TEST_MAIN(RUN(an_entry_with_a_missing_command_says_that_it_is_missing);)
#else
TEST_MAIN(
    OVER_THE_POOL
    RUN(add_list_and_file); RUN(a_lua_task_in_a_build_without_lua);
    RUN(a_backslash_is_kept);
    RUN(add_checks);
    RUN(root_over_ssh_edits_the_table);
    RUN(a_due_entry_runs_with_its_output_in_the_log);
    RUN(a_refusal_fails_the_line);
    RUN(nothing_runs_from_a_card_that_isnt_adopted);
    RUN(sd_adopt_switches_every_entry_off);
    RUN(sd_adopt_is_refused_while_lines_dont_load);
    RUN(one_task_at_a_time);
    RUN(cron_run_queues_the_task_for_the_next_poll);
    RUN(the_time_limit_stops_a_task);
    RUN(a_reboot_from_a_task_soon_after_boot_is_refused);
    RUN(reboot_and_poweroff_are_roots_and_so_is_a_root_entrys_runner);
    RUN(a_scripts_starter_and_root_control_it_and_it_has_its_starters_rights);
    RUN(failures_questions_and_the_screen);
    RUN(a_script_task);
    RUN(output_rate_limit_and_long_lines);
    RUN(a_command_that_wants_much_room_runs);
    RUN(paced_messages_of_several_lines_lose_none);
    RUN(cron_off_persists_and_off_stop);
    RUN(waiting_for_the_clock_and_at_boot);
    RUN(a_crash_during_a_task_disables_its_entry);
    RUN(a_table_that_cant_be_read);
    RUN(a_table_loaded_short_of_memory);
    RUN(a_line_with_leading_spaces_keeps_its_marker);
    RUN(a_bad_table_file);
    RUN(an_installed_program_by_its_name);
    RUN(a_script_is_any_path_the_runner_may_run);
    RUN(a_program);
    RUN(a_lua_task);
    RUN(a_lua_task_with_options);
    RUN(a_crash_during_a_save_loses_no_table);
    RUN(a_new_zone_restarts_the_tick);
    RUN(entries_due_together_run_in_turn);
    RUN(a_deleted_running_entry_keeps_its_number);
    RUN(off_says_once_per_entry);
    RUN(kept_lines_and_del_and_room);
    RUN(an_entry_starts_from_the_table_of_the_card_that_is_in);
    RUN(entries_wait_for_a_card_that_cant_be_mounted);
    RUN(a_card_change_empties_the_queue);
    RUN(a_time_in_a_dst_gap_shows_the_change);
    RUN(a_task_short_of_the_reserve_is_refused);
    RUN(entries_per_user);
    RUN(another_users_line_moves_no_terminal);
    RUN(a_user_cant_reach_another_users_entries);
    RUN(a_task_runs_as_its_entrys_user);
    RUN(a_tasks_changes_are_recorded_as_its_entrys);
    RUN(a_users_entry_has_no_roots_reach);
    RUN(a_task_needs_its_users_credential_and_a_user);
    RUN(the_limits_of_a_users_entries);
    RUN(cron_off_and_the_text_of_a_line);
    RUN(a_line_of_several_words_keeps_its_quotes);
    RUN(a_tilde_is_the_home_of_the_entrys_user);
    RUN(an_entry_may_have_several_parts);
    RUN(a_line_with_an_operator_isnt_taken);
    RUN(a_tilde_without_a_home);
    RUN(roots_lua_task_runs_nothing_others_can_change);
    RUN(the_list_says_that_the_boot_script_is_refused);
    RUN(roots_schedule_runs_nothing_others_can_change);
    RUN(a_lua_task_is_its_users);
    RUN(sd_adopt_removes_the_entries_that_arent_roots);
    RUN(a_task_whose_file_cant_be_written_failed);
    RUN(user_del_removes_the_entries_and_stops_the_task);
    RUN(off_stop_in_a_task_lets_it_finish);
    RUN(a_task_keeps_its_owner_when_its_entry_is_deleted);
    RUN(a_nul_byte_in_the_table_loses_no_line);
    RUN(an_unread_table_without_a_card_lets_the_loop_sleep);
    RUN(the_open_script_warning_without_memory);
    RUN(a_waiting_entry_runs_at_its_turn_not_skipped);
    RUN(users_take_turns_after_root);
    RUN(two_users_alternate);
    RUN(a_users_output_goes_to_their_own_log);
    RUN(a_users_notices_show_in_their_own_list);
    RUN(a_card_not_adopted_hides_its_users_lines_from_users);
    RUN(add_warns_of_each_script); RUN(an_entry_with_a_ported_command_is_refused_and_says_so);
    POOL_CASES
)
#endif
