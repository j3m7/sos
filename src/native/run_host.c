// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a native program: see native.h and run.h. The file is opened and its header read at
// the start, since the layout decides what core 1 protects; the rest is read in native_poll(), LOAD_US
// per pass, into memory that core 1 has cleared and doesn't touch meanwhile.

#include "native/native.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/heap.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/memlimit.h"
#include "core/meter.h"
#ifdef SOS_TEST_COMMANDS
#include "core/polltime.h"
#endif
#include "core/random.h"
#include "core/secrets.h"
#include "core/settings.h"
#include "edit/taskscreen.h"
#include "files/files.h"
#include "files/path.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "native/run.h"
#include "net/progconn.h"
#include "script/script_opts.h"
#include "script/script_rights.h"
#include "time/timesync.h"

#define NATIVE_MEM (2u * 1024 * 1024)   // the arena without -m, unless the program asks for more
#define LOAD_US 20000u                  // work per pass while it is loaded, as the file commands'
#define CLEAR_STEP (16 * 1024u)         // of the code region between two looks at the clock
#define STOP_OUTPUT_US 1000000u         // what it printed has this long to go out after `core1 stop`

static native_task_t *task;             // NULL: none
static fs_file_t file;                  // open while it is loaded
static bool file_open;
static unsigned piece;                  // the one being read, and how much of it is in
static uint32_t piece_done;
static uint32_t cleared;                // bytes of the code region, before the first piece
static char load_error[80];             // why the file couldn't be loaded; "": it could
static char cut_why[160];               // its fault, or that it was cut off; "": neither
static bool end_noted;                  // note_end() has looked
static shell_t *owner;                  // whose job it is; NULL once that has gone
static meter_id_t meter;                // `time`'s of its line: core 0's work for it counts there
static uint32_t gen;                    // the job's argument: which program it is of
static bool stop_elsewhere;             // `core1 stop` was asked
static uint64_t stop_free_at;
static uint16_t starter_uid;
static char starter_name[CONFIG_USER_NAME_MAX + 1];
static char desc[96];                   // the program's path, cut to fit
static char *args;                      // argv and envp as they go into its memory
static uint32_t args_len;
static openfiles_t *calls;              // the program's open files
static openfiles_req_t req;             // the call being served, core 0's own copy
static bool serving;
static progconn_t *conns;               // the program's connections; NULL until its first (docs/design/program-net.md §2)
static char close_error[64];            // of a file the program left open; "": none
// Its standard input.
static bool piped;                      // a pipe comes into its line
static bool asking;                     // its shell waits for a line from the person; no step runs then
static bool over_told;                  // it has had the end because the shell's input is over
static uint32_t line_len, line_at;      // of task->line: typed, and read of it
// What it has written of the terminal's current line: a question is put behind that.
static char tail[80 + 1];
static uint32_t tail_len;
static bool tail_ok;                    // it is all there, and nothing in it but text
static uint32_t last_len;               // of task->last
static bool last_cut;                   // more was printed before it

static uint32_t out_waiting(void) {
    uint32_t n = task->head - task->tail;
    return n > NATIVE_OUT ? NATIVE_OUT : n;
}

static void file_done(void) {
    if (file_open)
        fs_close(&file);
    file_open = false;
}

_Static_assert(NATIVE_LINE == SHELL_LINE_MAX + 1, "a line of the shell's and a newline");
static void input_answer(shell_t *sh, char *answer, void *arg);

static void finish(void) {
    file_done();
    if (asking && owner)                // every way here ends the question first: a guard
        shell_question_drop(owner, input_answer);
    asking = false;
    heap_release(HEAP_NATIVE, args);
    args = NULL;
    heap_release(HEAP_NATIVE, calls);   // nothing in it is open: files_closed()
    calls = NULL;
    owner = NULL;
    task = NULL;
    stop_elsewhere = false;
    stop_free_at = 0;
    __dmb();
    core1_end();
}

// --- the kind ----------------------------------------------------------------------------------------

static bool native_plan(core1_regions_t *t, const core1_mem_t *mem) {
    return task && mem->arena && box_regions(t, &task->at.mem);
}

static void native_cut(const char *why) {
    snprintf(cut_why, sizeof cut_why, "%s", why);
}

static const char *native_detail(void) {
    return desc;
}

static const char *starter_text(void) {
    return starter_name[0] ? starter_name : shell_user_is_root(starter_uid) ? "root" : "nobody";
}

static void native_show(shell_t *sh) {
    unsigned long s = core1_task_seconds();
    if (!script_may_control(sh, starter_uid)) {
        shell_printf(sh, "a native program is running, started by %s, for %lu s\n", starter_text(), s);
        return;
    }
    char size[24];
    shell_printf(sh, "%s: started by %s, %s, for %lu s, %s of memory\n", desc, starter_text(),
                 core1_stop_asked() ? "stopping" : asking ? "waiting for a line" : "running", s,
                 script_opts_size_text(task->at.mem.data.end - task->at.mem.code.start, size, sizeof size));
}

static void native_stop(shell_t *sh) {
    if (!script_may_control(sh, starter_uid)) {
        shell_eprintf(sh, "core1 stop: the program was started by %s: only they and root may stop it\n",
                      starter_text());
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "stopping %s\n", desc);
    stop_elsewhere = true;
    core1_stop();
}

// Its registers, by which core 0 has it cut off.
static const box_regs_t *native_regs(void) {
    return &task->regs;
}

static const core1_kind_t native_kind = {
    .name = "native", .entry = native_entry, .stack = 2048, .detail = native_detail, .boxed = true,
    .patience_s = 1, .stops_by_cut = true, .tick = native_tick, .plan = native_plan,
    .leaves = native_regs, .cut = native_cut,
    .show = native_show, .stop = native_stop,
};

// --- the start ---------------------------------------------------------------------------------------

// The gate /sys/bin/native, tested with the starter's credential (groups.md §5). NULL, or why not.
static const char *gate_refusal(const shell_t *sh) {
    static char why[96];
    const stage_gate_t *g = stage_gate_find("native");
    fs_err_t err = FS_OK;
    if (!g)
        return "there is no gate for it: it can't be started";
    if (stage_gate_allows(files_cred_of(script_gate_uid(sh, SHELL_UID_NOBODY)), g, &err))
        return NULL;
    if (err == FS_OK)
        snprintf(why, sizeof why, "not allowed (ls -l %s)", g->path);
    else
        snprintf(why, sizeof why, "can't read %s (%s): only root may start it", g->path, fs_strerror(err));
    return why;
}

static bool read_at(uint32_t at, void *to, uint32_t n) {
    size_t got = 0;
    return fs_seek(&file, at) == FS_OK && fs_read(&file, to, n, &got) == FS_OK && got == n;
}

// The arena without -m. What is wrong with the file is prepare()'s to say.
static uint32_t own_size(const uint8_t head[LOAD_HEAD]) {
    uint32_t n = load_wish(head, native_fix_size(), NATIVE_ARGS_MAX, MEMLIMIT_LUA_MAX);
    return n > NATIVE_MEM ? n : NATIVE_MEM;
}

// The file is open. Its layout in the memory taken for it, and its arguments.
static const char *prepare(const shell_t *sh, const fs_cred_t *cred, const core1_mem_t *mem,
                           const uint8_t head[LOAD_HEAD], int argc, char *const *argv) {
    uint8_t arch[LOAD_ARCH];
    const char *why;
    uint64_t size = fs_size(&file);
    uint32_t arch_at = load_arch_at(head, size, &why);
    if (!arch_at)
        return why;
    if (!read_at(arch_at, arch, sizeof arch))
        return "the file can't be read";

    char user[8 + CONFIG_USER_NAME_MAX], home[8 + sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX];
    char dir[sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX];
    char *pwd = heap_alloc(HEAP_NATIVE, sizeof sh->cwd + 8);
    if (!pwd)
        return "out of memory";
    // Root's program runs as "nobody", who has no home.
    bool nobody = cred->uid == SHELL_UID_NOBODY || !sh->user[0];
    snprintf(user, sizeof user, "USER=%s", nobody ? "nobody" : sh->user);
    snprintf(pwd, sizeof sh->cwd + 8, "PWD=%s", sh->cwd);
    char zone[4 + CONFIG_TZ_RULE_MAX];
    char *env[4] = { user, pwd };
    int envc = 2;
    if (!nobody) {
        files_home_dir(cred->uid, sh->user, dir, sizeof dir);
        if (dir[1]) {
            snprintf(home, sizeof home, "HOME=%s", dir);
            env[envc++] = home;
        }
    }
    if (settings()->tz_name[0]) {               // without a name the rule isn't a zone (main.c)
        snprintf(zone, sizeof zone, "TZ=%s", settings()->tz_rule);
        env[envc++] = zone;
    }
    uint32_t len = native_args(NULL, 0, argc, argv, envc, env);
    core1_span_t arena = { (uint32_t)(uintptr_t)mem->arena,
                           (uint32_t)((uintptr_t)mem->arena + mem->arena_len) };
    why = len ? load_layout(&task->at, head, arch, size, arena, native_fix_size(), len)
              : "too many arguments (32 words, 4 KB)";
    if (!why) {
        args = heap_alloc(HEAP_NATIVE, len);
        if (!args)
            why = "out of memory";
    }
    if (!why) {
        args_len = len;
        native_args((uint8_t *)args, task->at.stack_top, argc, argv, envc, env);
        task->argc = (uint32_t)argc;
        task->argv = task->at.stack_top;
        task->envp = task->at.stack_top + 4 * ((uint32_t)argc + 1);
    }
    heap_release(HEAP_NATIVE, pwd);
    return why;
}

// argv[0] is the program as `native` was given it (by name: its whole path), `path` the same resolved.
static const char *start(shell_t *sh, const char *path, int argc, char *const *argv, uint32_t limit) {
    static char why_not[64];
    const char *why = gate_refusal(sh);
    if (why)
        return why;
    if (!box_chip_ok(NULL))
        return "the chip's settings would let Non-secure code reach flash or OTP";
    if (core1_kind())                   // says whose
        return core1_start(&native_kind, NULL);
    const fs_cred_t *cred = files_cred_own(script_uid(sh));
    if (!cred)
        return "no credential record for this user: the board needs a restart";
    fs_err_t err = fs_open(&file, cred, path, FS_O_READ | FS_O_EXEC);
    if (err != FS_OK) {
        snprintf(why_not, sizeof why_not, "%s", fs_strerror(err));
        return why_not;
    }
    file_open = true;
    files_warn_untrusted(sh, "native", path);

    uint8_t head[LOAD_HEAD];
    if (fs_size(&file) < LOAD_HEAD || !read_at(0, head, sizeof head)) {
        why = fs_size(&file) < LOAD_HEAD ? "not a program file" : "the file can't be read";
        file_done();
        return why;
    }
    core1_mem_want_t want = { .tag = HEAP_NATIVE, .block = sizeof(native_task_t),
                              .arena = limit ? limit : own_size(head), .pool = HEAP_POOL_PSRAM };
    const core1_mem_t *mem = NULL;
    if (!core1_stack_take() || !(mem = core1_memory_take(&want)))
        why = "not enough memory (native -m <size> asks for less)";
    if (!why) {
        task = (native_task_t *)(void *)mem->block;
        memset(task, 0, sizeof *task);
        why = prepare(sh, cred, mem, head, argc, argv);
    }
    if (!why) {
        calls = heap_zalloc(HEAP_NATIVE, sizeof *calls);
        if (!calls)
            why = "out of memory";
        else if (!openfiles_begin(calls, cred, sh->cwd))
            why = "path too long";
    }
    if (!why) {
        piece = piece_done = cleared = 0;
        load_error[0] = cut_why[0] = close_error[0] = '\0';
        serving = asking = over_told = end_noted = false;
        line_len = line_at = tail_len = last_len = 0;
        tail_ok = true;
        piped = shell_input_piped(sh);
        bool person = shell_has_terminal(sh) && !shell_output_piped(sh);
        // In the background its output has no terminal, but `fg` lets the person answer (input_step()): a
        // program that asks first whether it may, shows its question.
        task->tty[0] = !piped && (person || (shell_in_background(sh) && !shell_output_piped(sh) &&
                                             shell_session_terminal(sh)));
        task->tty[1] = task->tty[2] = person;
        starter_uid = sh->uid;
        snprintf(starter_name, sizeof starter_name, "%s", sh->user);
        snprintf(desc, sizeof desc, "%s", path);
        owner = sh;
        meter = meter_enter(0, 0);      // the one entered: a script's line has none of its own
        if (!++gen)
            ++gen;
        why = core1_start(&native_kind, task);
    }
    if (why) {
        file_done();
        heap_release(HEAP_NATIVE, args);
        args = NULL;
        heap_release(HEAP_NATIVE, calls);
        calls = NULL;
        owner = NULL;
        task = NULL;
        core1_memory_give();
    }
    return why;
}

// What core 1 has left of the end: called once core1_running() was found false, before the end is reported or
// anything is freed. Whoever comes first does it.
static void note_end(void) {
    if (!task || end_noted || core1_running())
        return;
    end_noted = true;
    __dmb();
    if (cut_why[0])                     // core 1 had to be reset (native_cut())
        return;
    if (task->end == NATIVE_FAULTED)
        core1_fault_text(&task->fault, cut_why, sizeof cut_why);
    else if (task->end == NATIVE_CUT)
        core1_cut_text(cut_why, sizeof cut_why);
}

// --- while it runs -----------------------------------------------------------------------------------

// One step of the loading: core 1 has cleared the memory and waits. False: it is over, or the file is bad.
static bool load_part(void) {
    const load_t *l = &task->at;
    uint8_t *arena = (uint8_t *)(uintptr_t)l->mem.code.start;
    uint32_t code = l->mem.code.end - l->mem.code.start;
    if (cleared < code) {
        uint32_t n = code - cleared < CLEAR_STEP ? code - cleared : CLEAR_STEP;
        memset(arena + cleared, 0, n);
        cleared += n;
        return true;
    }
    while (piece < LOAD_PIECES && piece_done == l->piece[piece].len)
        piece++, piece_done = 0;
    if (piece < LOAD_PIECES) {
        const load_piece_t *p = &l->piece[piece];
        // Up to the file's next block: a read across two of them takes three card commands, not one.
        uint32_t n = sizeof task->data - (p->from + piece_done) % sizeof task->data;
        if (n > p->len - piece_done)
            n = p->len - piece_done;
        if (!read_at(p->from + piece_done, task->data, n)) {
            snprintf(load_error, sizeof load_error, "the file can't be read, or was cut short");
            file_done();
            core1_stop();
            return false;
        }
        memcpy(arena + (p->to - l->mem.code.start) + piece_done, task->data, n);
        piece_done += n;
        return true;
    }
    file_done();
    native_fix_copy(arena + (l->routine_at - l->mem.code.start));
    memcpy(arena + (l->stack_top - l->mem.code.start), args, args_len);
    heap_release(HEAP_NATIVE, args);
    args = NULL;
    __dmb();
    task->stage = NATIVE_LOADED;
    __sev();
    return false;
}

static void load_step(void) {
    uint64_t began = time_us_64();
    while (load_part())
        if (time_us_64() - began >= LOAD_US) {
            loop_due_now();
            return;
        }
}

// --- the time its calls take (test builds, `load polls`) --------------------------------------------------

#ifdef SOS_TEST_COMMANDS
static uint64_t look_us;                // a look at the request began; 0: none is timed

static const char *call_name(void) {
    static const char *const names[] = {
        [SOS_CALL_OPEN] = "open", [SOS_CALL_CLOSE] = "close", [SOS_CALL_READ] = "read", [SOS_CALL_WRITE] = "write",
        [SOS_CALL_LSEEK] = "lseek", [SOS_CALL_FSTAT] = "fstat", [SOS_CALL_STAT] = "stat", [SOS_CALL_ACCESS] = "access",
        [SOS_CALL_UNLINK] = "unlink", [SOS_CALL_RENAME] = "rename", [SOS_CALL_MKDIR] = "mkdir",
        [SOS_CALL_RMDIR] = "rmdir", [SOS_CALL_CHMOD] = "chmod", [SOS_CALL_FSYNC] = "fsync",
        [SOS_CALL_OPENDIR] = "opendir", [SOS_CALL_READDIR] = "readdir", [SOS_CALL_CLOSEDIR] = "closedir",
        [SOS_CALL_GETCWD] = "getcwd", [SOS_CALL_TIME] = "time", [SOS_CALL_SCREEN_OPEN] = "screen open",
        [SOS_CALL_SCREEN_DRAW] = "screen draw", [SOS_CALL_SCREEN_KEY] = "screen key",
        [SOS_CALL_SCREEN_CLOSE] = "screen close", [SOS_CALL_CONNECT] = "connect", [SOS_CALL_START_TLS] = "start tls",
        [SOS_CALL_CONN_INFO] = "conn info", [SOS_CALL_POLL] = "poll", [SOS_CALL_SECRET_SEND] = "secret send",
        [SOS_CALL_RANDOM] = "random",
    };
    if (req.number == SOS_CALL_READ && req.arg[0] == 0)
        return "input";
    if (progconn_takes(&req)) {
        switch (req.number) {
        case SOS_CALL_READ:  return "conn read";
        case SOS_CALL_WRITE: return "conn write";
        case SOS_CALL_CLOSE: return "conn close";
        default:             break;
        }
    }
    const char *name = req.number < sizeof names / sizeof *names ? names[req.number] : NULL;
    return name ? name : "unknown";
}

static void look_begins(void) {
    look_us = time_us_64();
}

// The look counts for nothing: the view's or the job's step is where the call is served.
static void look_dropped(void) {
    look_us = 0;
}

// Once for each look: at the answer, or when the look is over without one.
static void look_ends(bool has_answer) {
    if (look_us)
        polltime_call(&sos_polltime, call_name(), time_us_64() - look_us, has_answer);
    look_us = 0;
}
#else
static void look_begins(void) {}
static void look_dropped(void) {}
static void look_ends(bool has_answer) { (void)has_answer; }
#endif

static void answered(int32_t value, uint32_t len) {
    look_ends(true);
    task->ans = (openfiles_ans_t){ .value = value, .len = len };
    serving = false;
    __dmb();
    task->mail = NATIVE_ANSWERED;
    __sev();
}

static bool reads_input(void) {
    return serving && req.number == SOS_CALL_READ && req.arg[0] == 0;
}

// What is left of the line typed; false: nothing.
static bool from_line(void) {
    uint32_t n = line_len - line_at;
    if (!n)
        return false;
    if (n > req.arg[1])
        n = req.arg[1];
    memcpy(task->data, task->line + line_at, n);
    line_at += n;
    answered((int32_t)n, n);
    return true;
}

// A call for its full screen. The view answers it while it is open, and job_step() opens it or refuses to: only that
// may give the shell's job away, and only in its step does the shell say whether the job is in the background or in
// a pipe. What neither would answer is answered here. Looked at in every pass until then.
static bool asks_screen(void) {
    return serving && req.number >= SOS_CALL_SCREEN_OPEN && req.number <= SOS_CALL_SCREEN_CLOSE;
}

static void serve_screen(void) {
    if (taskscreen_is_open())
        return;
    if (req.number == SOS_CALL_SCREEN_CLOSE)
        answered(0, 0);
    else if (req.number != SOS_CALL_SCREEN_OPEN || req.arg[0] < 2 * sizeof(uint16_t))
        answered(-SOS_EINVAL, 0);
    else if (!owner)
        answered(-SOS_ENOTTY, 0);
}

static int32_t open_secret(const char *name, const char *host, uint16_t port, char out[PROGCONN_SECRET]) {
    _Static_assert(PROGCONN_SECRET == SECRET_LEN_MAX + 1, "one length");
    switch (secrets_open(calls->who->uid, name, host, port, out)) {
    case SECRET_OK:           return 0;
    case SECRET_NONE:         return -SOS_ENOENT;
    case SECRET_OTHER_SERVER: return -SOS_EACCES;
    case SECRET_NO_MEMORY:    return -SOS_ENOMEM;
    default:                  return -SOS_EIO;
    }
}

// The calls on connections; false: not one. One that waits stays the request being served.
static bool serve_conns(void) {
    if (req.number == SOS_CALL_RANDOM) {
        uint32_t n = req.arg[0] < SOS_RANDOM_MAX ? req.arg[0] : SOS_RANDOM_MAX;
        bool ok = random_bytes(NULL, task->data, n);
        answered(ok ? (int32_t)n : -SOS_EIO, ok ? n : 0);
        return true;
    }
    if (!progconn_takes(&req))
        return false;
    if (!conns && (req.number == SOS_CALL_CONNECT || req.number == SOS_CALL_POLL)) {     // a wait for keys alone too
        conns = heap_zalloc_in(HEAP_NATIVE, HEAP_BULK, sizeof *conns);
        if (conns)
            conns->secret = open_secret;
    }
    if (!conns) {
        answered(req.number == SOS_CALL_CONNECT || req.number == SOS_CALL_POLL ? -SOS_ENOMEM : -SOS_EBADF, 0);
        return true;
    }
    conns->keys = !taskscreen_is_open() ? PROGCONN_NO_SCREEN : taskscreen_has_keys() ? PROGCONN_KEYS : PROGCONN_NO_KEYS;
    openfiles_ans_t ans;
    uint64_t due;
    if (progconn_serve(conns, &req, task->data, time_us_64(), &ans, &due))
        answered(ans.value, ans.len);
    else if (due != UINT64_MAX)
        loop_due(due);                  // or the network wakes the loop
    return true;
}

static void conns_end(void) {
    if (conns)
        progconn_end(conns);
    heap_release(HEAP_NATIVE, conns);
    conns = NULL;
}

// The calls that aren't about files. A read of the input that has to wait is left to job_step().
static bool serve_own(void) {
    switch (req.number) {
    case SOS_CALL_READ:
        if (!reads_input())
            return false;
        if (taskscreen_is_open())
            answered(-SOS_EBUSY, 0);    // its question would be under the screen
        else if (!req.arg[1])
            answered(0, 0);
        else if (!from_line())
            loop_due_now();
        return true;
    case SOS_CALL_SCREEN_OPEN:
    case SOS_CALL_SCREEN_DRAW:
    case SOS_CALL_SCREEN_KEY:
    case SOS_CALL_SCREEN_CLOSE:
        serve_screen();
        if (serving)
            loop_due_now();             // for the view, or job_step()
        return true;
    case SOS_CALL_GETCWD: {
        uint32_t n = (uint32_t)strlen(calls->cwd) + 1;
        if (n > req.arg[0]) {
            answered(-SOS_ERANGE, 0);
            return true;
        }
        memcpy(task->data, calls->cwd, n);
        answered((int32_t)n, n);
        return true;
    }
    case SOS_CALL_TIME: {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        int64_t us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
        if (!timesync_clock_set()) {
            answered(-SOS_EAGAIN, 0);
            return true;
        }
        memcpy(task->data, &us, sizeof us);
        answered(0, sizeof us);
        return true;
    }
    default:
        return false;
    }
}

static void serve_now(void) {
    if (!serving) {
        if (task->mail != NATIVE_ASKED)
            return;
        __dmb();
        req = task->req;
        serving = true;
        if (serve_own())
            return;
    }
    if (reads_input())
        return;
    if (asks_screen()) {
        serve_screen();
        return;
    }
    if (serve_conns())
        return;
    openfiles_ans_t ans;
    if (!openfiles_serve(calls, &req, task->data, &ans)) {
        loop_due_now();                 // a write behind a gap: some of it per pass
        return;
    }
    look_ends(true);
    task->ans = ans;
    serving = false;
    __dmb();
    task->mail = NATIVE_ANSWERED;
    __sev();
}

// The program's call, if it has made one. It waits meanwhile, so `data` is core 0's.
static void serve(void) {
    if (!serving && task->mail != NATIVE_ASKED)
        return;
    look_begins();
    serve_now();
    if (asks_screen() || reads_input())
        look_dropped();
    look_ends(false);
}

// Core 1 is done with the program. What that left open is closed, one per pass; true when nothing is.
static bool files_closed(void) {
    fs_err_t err;
    conns_end();
    if (!openfiles_close_one(calls, &err))
        return true;
    if (err != FS_OK && !close_error[0])
        snprintf(close_error, sizeof close_error, "a file it left open: %s", fs_strerror(err));
    loop_due_now();
    return false;
}

// The end without the shell's job: what report() would have said of its files goes to the log.
static void finish_unseen(void) {
    if (close_error[0])
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "native: %s: %s", desc, close_error);
    taskscreen_forget();                // its shell closes it when it goes on
    finish();
}

static void serve_if_asked(void) {
    if (core1_running() && task->stage == NATIVE_LOADED && !core1_stop_asked())
        serve();
}

static void poll_task(void) {
    // Its question went away with the shell's line or session: nobody will answer.
    if (asking && owner && !shell_question_pending(owner, input_answer)) {
        asking = false;
        owner = NULL;
        core1_stop();
    }
    if (core1_running()) {
        if (file_open && !core1_stop_asked()) {
            __dmb();
            if (task->stage == NATIVE_READY)
                load_step();
        }
        if (conns) {
#ifdef SOS_TEST_COMMANDS
            uint64_t from = time_us_64();
            progconn_tick(conns);       // handshakes and what goes out: no call's
            polltime_call(&sos_polltime, "(connections)", time_us_64() - from, false);
#else
            progconn_tick(conns);
#endif
        }
        serve_if_asked();
        if (!owner) {
            task->tail = task->head;    // nobody to show it to
            __sev();
        }
        return;
    }
    note_end();
    if (!files_closed())
        return;
    // Ended while its shell waited for a line (`core1 stop`): no step runs there to notice it.
    if (asking && owner) {
        shell_t *sh = owner;
        shell_hide_input(sh);
        shell_question_drop(sh, input_answer);
        asking = false;
        shell_eprintf(sh, "native: %s: %s\n", desc, cut_why[0] ? cut_why : "stopped ('core1 stop')");
        if (close_error[0])
            shell_eprintf(sh, "native: %s: %s\n", desc, close_error);
        shell_show_input(sh);
        finish();
        return;
    }
    // Over. Its shell's job collects it; without one, or when that shell doesn't take its output after a
    // stop from elsewhere, this does.
    if (!owner) {
        finish_unseen();
    } else if (stop_elsewhere) {
        uint64_t now = time_us_64();
        if (!stop_free_at)
            stop_free_at = now + STOP_OUTPUT_US;
        if (now >= stop_free_at)
            finish_unseen();
        else
            loop_due(stop_free_at);
    }
}

void native_poll(void) {
    if (!task)
        return;
    meter_id_t was = meter_enter(meter, time_us_64());
    poll_task();
    meter_leave(was, time_us_64());
}

static void note_tail(const char *s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r')
            continue;                   // the shell's filter lets none through
        if (c == '\n') {
            tail_len = 0;
            tail_ok = true;
        } else if (c < 0x20 || c == 0x7f || tail_len == sizeof tail - 1) {
            tail_ok = false;
        } else {
            tail[tail_len++] = (char)c;
        }
    }
}

static void drain(shell_t *sh) {
    uint32_t left = out_waiting();
    __dmb();
    while (left) {
        int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
        if (space <= 0)
            return;
        uint32_t from = task->tail % NATIVE_OUT, n = left;
        if (n > NATIVE_OUT - from)
            n = NATIVE_OUT - from;
        if (n > (uint32_t)space)
            n = (uint32_t)space;
        shell_write(sh, task->out + from, n);
        note_tail(task->out + from, n);
        __dmb();
        task->tail += n;
        left -= n;
        __sev();                        // core 1 may wait for room
    }
    if (out_waiting())
        loop_due_now();
}

static void report(shell_t *sh) {
    if (close_error[0]) {
        shell_eprintf(sh, "native: %s: %s\n", desc, close_error);
        shell_job_failed(sh);
    }
    if (cut_why[0]) {
        shell_eprintf(sh, "native: %s\n", cut_why);
    } else if (load_error[0]) {
        shell_eprintf(sh, "native: %s: %s\n", desc, load_error);
    } else if (task->end == NATIVE_EXITED) {
        if (!task->status)
            return;
    } else {
        shell_eprintf(sh, "native: %s: %s\n", desc,
                      task->end == NATIVE_STOPPED   ? "stopped"
                      : task->end == NATIVE_DAMAGED ? "the program file is damaged"
                      : task->end == NATIVE_BAD_CHIP
                          ? "core 1's SAU lets Non-secure code out of the boot ROM: not started"
                                                    : "a call from a stack that isn't its own");
    }
    shell_job_failed(sh);
}

static bool job_step(shell_t *sh, void *arg, bool cancel);

// --- its full screen (edit/taskscreen.h, native.md §13) -------------------------------------------------

static bool words_due;                  // its last words are to be shown: settled when the view stops

static bool screen_there(const void *job) {
    return task && (uint32_t)(uintptr_t)job == gen;
}

// Not dropped without a trace: a C program's last words are plain output. Never in note_tail(), as the
// terminal's own screen comes back as it was.
static uint32_t screen_drop_output(void) {
    uint32_t n = out_waiting();
    __dmb();
    uint32_t take = n < NATIVE_LAST ? n : NATIVE_LAST, keep = NATIVE_LAST - take;
    if (last_len > keep || take < n)
        last_cut = true;
    if (last_len > keep) {
        memmove(task->last, task->last + (last_len - keep), keep);
        last_len = keep;
    }
    for (uint32_t i = 0; i < take; i++)
        task->last[last_len++] = task->out[(task->tail + (n - take) + i) % NATIVE_OUT];
    if (n) {
        __dmb();
        task->tail += n;
        __sev();                        // core 1 may wait for room
    }
    return n;
}

static bool screen_over(void) {
    return !owner || !core1_running();
}

static bool screen_request(taskscreen_req_t *r) {
    if (!asks_screen())
        return false;
    look_begins();                      // to its answer; one that only waits for a key isn't counted here
    *r = (taskscreen_req_t){ .op = req.number, .ms = req.arg[1], .room = req.arg[0], .len = req.len,
                             .data = task->data };
    return true;
}

// It ended with its screen open, and not well: what it printed last says why.
static bool screen_failed(void) {
    bool over = task && !core1_running();
    note_end();
    words_due = over && last_len &&
           (cut_why[0] || (task->end == NATIVE_EXITED ? task->status != 0 : task->end != NATIVE_STOPPED));
    return words_due;
}

static void show_last(shell_t *sh) {
    uint32_t from = 0;
    if (tail_len || !tail_ok)
        shell_write(sh, "\n", 1);        // after a line it began before the screen
    while (last_cut && from < last_len && ((unsigned char)task->last[from] & 0xc0) == 0x80)
        from++;                         // the rest of a character whose start is gone
    shell_write(sh, task->last + from, last_len - from);
    if (task->last[last_len - 1] != '\n')
        shell_write(sh, "\n", 1);
}

static bool screen_then(shell_t *sh, void *arg, bool cancel) {
    if (!screen_there(arg))
        return job_step(sh, arg, cancel);       // says so. A Ctrl-C may be the next program's
    bool interrupted = taskscreen_interrupted();
    if (cancel || interrupted) {
        if (interrupted)
            shell_printf(sh, "^C\n");
        return job_step(sh, arg, true);
    }
    if (words_due && last_len)
        show_last(sh);
    words_due = false;
    last_len = 0;
    last_cut = false;
    shell_run_job(sh, job_step, arg);
    return true;
}

// A wait on connections and keys: poll_task() serves it in every pass, and a key's step here.
static bool screen_waits(void) {
    return serving && req.number == SOS_CALL_POLL;
}

static const taskscreen_ops_t screen_ops = {
    .there = screen_there,
    .serve = serve_if_asked,
    .drop_output = screen_drop_output,
    .over = screen_over,
    .request = screen_request,
    .answer = answered,
    .shows_dropped = screen_failed,
    .waits = screen_waits,
    .then = screen_then,
};

// Its request to open one: refused without a terminal of its own, or done once all it printed before is out. True:
// the job is the screen's now.
static bool screen_step(shell_t *sh) {
    if (!asks_screen() || req.number != SOS_CALL_SCREEN_OPEN || taskscreen_is_open() || !core1_running() ||
        core1_stop_asked())
        return false;
    look_begins();
    if (piped || shell_output_piped(sh) || shell_in_background(sh)) {
        answered(-SOS_ENOTTY, 0);
        return false;
    }
    if (out_waiting())
        return false;
    last_len = 0;
    last_cut = words_due = false;
    if (taskscreen_start(sh, &screen_ops, (void *)(uintptr_t)gen, "native"))
        return true;
    answered(-SOS_ENOMEM, 0);
    return false;
}

// The program reads its input, and all it printed before is out. True: the question is the shell's now,
// and its answer starts the job again.
static bool input_step(shell_t *sh) {
    look_begins();
    if (piped) {
        uint32_t want = req.arg[1] < sizeof task->data ? req.arg[1] : sizeof task->data;
        int n = shell_read_in(sh, task->data, want);
        if (n > 0)
            answered(n, (uint32_t)n);
        else if (n == SHELL_IN_END)
            answered(0, 0);
        else if (n < 0)
            answered(-SOS_EIO, 0);      // what came is incomplete
        look_ends(false);
        return false;
    }
    if (shell_output_piped(sh) || sh->io->unattended) {     // in a pipe, a line of a shell script, cron's: nobody to ask
        answered(0, 0);
        return false;
    }
    // The shell draws the line again as it is edited, from its question on: that is what the program has
    // put in front of it, which is on the screen already.
    look_dropped();
    tail[tail_len] = '\0';
    asking = true;
    bool person = shell_has_terminal(sh) || shell_in_background(sh);    // (then for `fg` to ask)
    bool shown = tail_ok && tail_len && person;
    shell_ask_eof(sh, shown ? tail : "", input_answer, (void *)(uintptr_t)gen);
    if (shown || !person)   // (what may not be drawn again keeps a row of its own)
        shell_ask_here(sh);
    return true;
}

// A line; SHELL_EOF for Ctrl-D; NULL for Ctrl-C, which stops the program as it does while it runs. When the
// shell's input itself is over (`ssh -T` with a file), a program that asks again after it was told so is
// stopped: it could go on asking for ever.
static void input_answer(shell_t *sh, char *answer, void *arg) {
    if ((uint32_t)(uintptr_t)arg != gen || !task || owner != sh)
        return;
    asking = false;
    if (answer == SHELL_EOF && sh->input_over) {
        if (over_told) {
            shell_eprintf(sh, "native: %s: stopped (it asked again after the input ended)\n", desc);
            shell_job_failed(sh);
            answer = NULL;
        }
        over_told = true;
    }
    if (!answer) {
        owner = NULL;                   // native_poll() finishes up
        core1_stop();
        return;
    }
    tail_len = 0;                       // the person's Enter ended the line
    tail_ok = true;
    if (reads_input() && core1_running() && !core1_stop_asked()) {
        look_begins();
        if (answer == SHELL_EOF) {
            answered(0, 0);
        } else {
            line_len = (uint32_t)strnlen(answer, SHELL_LINE_MAX);
            memcpy(task->line, answer, line_len);
            task->line[line_len++] = '\n';
            line_at = 0;
            from_line();
        }
    }
    shell_run_job(sh, job_step, (void *)(uintptr_t)gen);
}

static bool job_step(shell_t *sh, void *arg, bool cancel) {
    if ((uint32_t)(uintptr_t)arg != gen || !task) {
        if (!cancel) {
            shell_eprintf(sh, "native: the program was stopped ('core1 stop')\n");
            shell_job_failed(sh);
        }
        return false;
    }
    if (cancel) {                       // Ctrl-C, or the session ended: native_poll() finishes up
        owner = NULL;
        core1_stop();
        return false;
    }
    drain(sh);
    if (screen_step(sh))
        return true;
    if (reads_input() && core1_running() && !core1_stop_asked() && !out_waiting() && input_step(sh))
        return false;
    if (core1_running() || out_waiting() || !files_closed())
        return true;
    note_end();
    report(sh);
    finish();
    return false;
}

void native_forget(shell_t *sh) {
    if (!task || !sh || owner != sh)
        return;
    owner = NULL;
    asking = false;                     // its question went with the shell
    core1_stop();
}

bool native_stopping(void) {
    return task && !owner;
}

bool native_stop_user(uint16_t uid) {
    if (!task || starter_uid != uid || shell_user_is_root(uid) || uid == SHELL_UID_NOBODY)
        return false;
    stop_elsewhere = true;
    core1_stop();
    return true;
}

void native_command(shell_t *sh, int argc, char **argv) {
    int at = 1;
    uint32_t limit = 0;
    const char *why = NULL;
    char *path = NULL;
    if (argc > 1 && !strcmp(argv[1], "-m")) {
        why = argc > 2 ? script_opts_size(argv[2], &limit) : "-m needs a size";
        at = 3;
    }
    if (!why && (argc <= at || !argv[at][0] || argv[at][0] == '-')) {
        shell_eprintf(sh, "usage: native [-m <size>] <file> [<arg>...]\n");
        shell_job_failed(sh);
        return;
    }
    if (!why) {
        path = heap_alloc(HEAP_NATIVE, sizeof sh->cwd);
        if (!path)
            why = "out of memory";
        else if (!path_resolve(sh->cwd, argv[at], path, sizeof sh->cwd))
            why = "path too long";
        else
            why = start(sh, path, argc - at, argv + at, limit);
        heap_release(HEAP_NATIVE, path);
    }
    if (why) {
        if (path)
            shell_eprintf(sh, "native: %s: %s\n", argv[at], why);
        else
            shell_eprintf(sh, "native: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    shell_run_job(sh, job_step, (void *)(uintptr_t)gen);
}
