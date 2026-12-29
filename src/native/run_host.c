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
#include "core/core1_places.h"
#include "core/core1_tick.h"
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
#define START_MOST_US 28000000u         // ... and then waits this long, if nobody is there to end it
#define START_SAY_US 2000000u           // one that has to wait for core 1 this long says so
#define STOP_OUTPUT_US 1000000u         // what it printed has this long to go out after `core1 stop`

// All core 0 knows of one program.
typedef struct {
    native_task_t *task;                // NULL: none
    core1_place_t *place;               // on core 1, while there is a task
    fs_file_t file;                     // open while it is loaded
    bool file_open;
    unsigned piece;                     // the one being read, and how much of it is in
    uint32_t piece_done;
    uint32_t cleared;                   // bytes of the code region, before the first piece
    char load_error[80];                // why the file couldn't be loaded; "": it could
    char cut_why[160];                  // its fault, or that it was cut off; "": neither
    bool end_noted;                     // note_end() has looked
    shell_t *owner;                     // whose job it is; NULL once that has gone
    meter_id_t meter;                   // `time`'s of its line: core 0's work for it counts there
    uint32_t gen;                       // the job's argument: which program it is of
    const void *line;                   // the pipeline it is part of, only to compare; NULL: none
    bool wait_said;
    uint64_t say_wait_at;               // that it waits for core 1 to begin is said then; 0: it was, or needn't be
    bool stop_elsewhere;                // `core1 stop` was asked
    uint64_t stop_free_at;
    uint16_t starter_uid;
    char starter_name[CONFIG_USER_NAME_MAX + 1];
    char desc[96];                      // the program's path, cut to fit
    char *args;                         // argv and envp as they go into its memory
    uint32_t args_len;
    openfiles_t *calls;                 // the program's open files
    openfiles_req_t req;                // the call being served, core 0's own copy
    bool serving;
    progconn_t *conns;                  // the program's connections; NULL until its first (docs/design/program-net.md §2)
    char close_error[64];               // of a file the program left open; "": none
    // Its standard input.
    bool piped;                         // a pipe comes into its line
    bool asking;                        // its shell waits for a line from the person; no step runs then
    bool over_told;                     // it has had the end because the shell's input is over
    uint32_t line_len, line_at;         // of task->line: typed, and read of it
    // What it has written of the terminal's current line: a question is put behind that.
    char tail[80 + 1];
    uint32_t tail_len;
    bool tail_ok;                       // it is all there, and nothing in it but text
    uint32_t last_len;                  // of task->last
    bool last_cut;                      // more was printed before it
    bool words_due;                     // its last words are to be shown: settled when its screen's view stops
#ifdef SOS_TEST_COMMANDS
    uint64_t look_us;                   // a look at its request began; 0: none is timed
#endif
} prog_t;

#define PROGS CORE1_PLACES              // docs/design/two-programs.md
static prog_t progs[PROGS];
static uint32_t last_gen;               // the last one's: never 0, and never one a job may still have

// The program a job is of; NULL when that has gone.
static prog_t *prog_of(const void *job) {
    for (prog_t *p = progs; p < progs + PROGS; p++)
        if (p->task && p->gen == (uint32_t)(uintptr_t)job)
            return p;
    return NULL;
}

static void *job_of(const prog_t *p) {
    return (void *)(uintptr_t)p->gen;
}

static bool runs(const prog_t *p) {
    return core1_place_running(p->place);
}

static bool stopping(const prog_t *p) {
    return p->place->stop;
}

static void stop(prog_t *p) {
    core1_place_stop(p->place);
}

static uint32_t out_waiting(const prog_t *p) {
    uint32_t n = p->task->head - p->task->tail;
    return n > NATIVE_OUT ? NATIVE_OUT : n;
}

static void file_done(prog_t *p) {
    if (p->file_open)
        fs_close(&p->file);
    p->file_open = false;
}

_Static_assert(NATIVE_LINE == SHELL_LINE_MAX + 1, "a line of the shell's and a newline");
static void input_answer(shell_t *sh, char *answer, void *arg);

static void finish(prog_t *p) {
    file_done(p);
    if (p->asking && p->owner)          // every way here ends the question first: a guard
        shell_question_drop_by(p->owner, input_answer, job_of(p));
    p->asking = false;
    heap_release(HEAP_NATIVE, p->args);
    p->args = NULL;
    heap_release(HEAP_NATIVE, p->calls);   // nothing in it is open: files_closed()
    p->calls = NULL;
    p->owner = NULL;
    p->task = NULL;
    p->stop_elsewhere = false;
    p->stop_free_at = 0;
    core1_place_give(p->place);         // its memory, and core 1 when it was the last
    p->place = NULL;
}

// --- the kind ----------------------------------------------------------------------------------------

static void native_cut(void *of, const char *why) {
    prog_t *p = of;
    snprintf(p->cut_why, sizeof p->cut_why, "%s", why);
}

static unsigned number_of(const prog_t *p) {
    return (unsigned)(p - progs) + 1;
}

static unsigned taken(void) {
    unsigned n = 0;
    for (const prog_t *p = progs; p < progs + PROGS; p++)
        n += p->task != NULL;
    return n;
}

static const char *native_detail(void) {
    if (taken() > 1)
        return "two programs";
    for (const prog_t *p = progs; p < progs + PROGS; p++)
        if (p->task)
            return p->desc;
    return "a program";
}

static const char *starter_text(const prog_t *p) {
    return p->starter_name[0] ? p->starter_name : shell_user_is_root(p->starter_uid) ? "root" : "nobody";
}

static void show_one(shell_t *sh, const prog_t *p) {
    unsigned long s = core1_place_seconds(p->place);
    if (taken() > 1)                    // for `core1 stop <number>`
        shell_printf(sh, "%u: ", number_of(p));
    if (!script_may_control(sh, p->starter_uid)) {
        shell_printf(sh, "a native program is running, started by %s, for %lu s\n", starter_text(p), s);
        return;
    }
    char size[24];
    shell_printf(sh, "%s: started by %s, %s, for %lu s, %s of memory\n", p->desc, starter_text(p),
                 stopping(p) ? "stopping" : p->asking ? "waiting for a line" : "running", s,
                 script_opts_size_text(p->task->at.mem.data.end - p->task->at.mem.code.start, size, sizeof size));
}

static void native_show(shell_t *sh) {
    for (const prog_t *p = progs; p < progs + PROGS; p++)
        if (p->task)
            show_one(sh, p);
}

static void stop_one(shell_t *sh, prog_t *p) {
    if (!script_may_control(sh, p->starter_uid)) {
        shell_eprintf(sh, "core1 stop: the program was started by %s: only they and root may stop it\n",
                      starter_text(p));
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "stopping %s\n", p->desc);
    p->stop_elsewhere = true;
    stop(p);
}

static void native_stop(shell_t *sh) {
    if (taken() > 1) {
        shell_eprintf(sh, "core1 stop: which one? 'core1 stop <number>' ('core1' lists them)\n");
        shell_job_failed(sh);
        return;
    }
    for (prog_t *p = progs; p < progs + PROGS; p++)
        if (p->task)
            stop_one(sh, p);
}

static void native_stop_nth(shell_t *sh, unsigned n) {
    if (n <= PROGS && progs[n - 1].task) {
        stop_one(sh, &progs[n - 1]);
        return;
    }
    shell_eprintf(sh, "core1 stop: there is no program %u ('core1' lists them)\n", n);
    shell_job_failed(sh);
}

#define PATIENCE_S 1                    // a program that never calls can't see a stop
static const core1_kind_t native_kind = {
    .name = "native", .entry = core1_places_run, .stack = (CORE1_PLACES + 1) * CORE1_PLACE_STACK, .places = true,
    .detail = native_detail, .tick = core1_tick_nothing, .show = native_show, .stop = native_stop,
    .stop_nth = native_stop_nth,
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

static bool read_at(prog_t *p, uint32_t at, void *to, uint32_t n) {
    size_t got = 0;
    return fs_seek(&p->file, at) == FS_OK && fs_read(&p->file, to, n, &got) == FS_OK && got == n;
}

// The arena without -m. What is wrong with the file is prepare()'s to say.
static uint32_t own_size(const uint8_t head[LOAD_HEAD]) {
    uint32_t n = load_wish(head, native_fix_size(), NATIVE_ARGS_MAX, MEMLIMIT_LUA_MAX);
    return n > NATIVE_MEM ? n : NATIVE_MEM;
}

// The file is open. Its layout in the memory taken for it, and its arguments.
static const char *prepare(prog_t *p, const shell_t *sh, const fs_cred_t *cred, const core1_mem_t *mem,
                           const uint8_t head[LOAD_HEAD], int argc, char *const *argv) {
    uint8_t arch[LOAD_ARCH];
    const char *why;
    uint64_t size = fs_size(&p->file);
    uint32_t arch_at = load_arch_at(head, size, &why);
    if (!arch_at)
        return why;
    if (!read_at(p, arch_at, arch, sizeof arch))
        return "the file can't be read";

    char user[8 + CONFIG_USER_NAME_MAX], home[8 + sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX];
    char dir[sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX];
    char *pwd = heap_alloc(HEAP_NATIVE, sizeof sh->cwd + 8);
    if (!pwd)
        return "out of memory";
    // Root's program runs as "nobody", who has no home.
    bool nobody = cred->uid == SHELL_UID_NOBODY || !shell_user(sh)[0];
    snprintf(user, sizeof user, "USER=%s", nobody ? "nobody" : shell_user(sh));
    snprintf(pwd, sizeof sh->cwd + 8, "PWD=%s", sh->cwd);
    char zone[4 + CONFIG_TZ_RULE_MAX];
    char *env[4] = { user, pwd };
    int envc = 2;
    if (!nobody) {
        files_home_dir(cred->uid, shell_user(sh), dir, sizeof dir);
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
    why = len ? load_layout(&p->task->at, head, arch, size, arena, native_fix_size(), len)
              : "too many arguments (32 words, 4 KB)";
    if (!why) {
        p->args = heap_alloc(HEAP_NATIVE, len);
        if (!p->args)
            why = "out of memory";
    }
    if (!why) {
        p->args_len = len;
        native_args((uint8_t *)p->args, p->task->at.stack_top, argc, argv, envc, env);
        p->task->argc = (uint32_t)argc;
        p->task->argv = p->task->at.stack_top;
        p->task->envp = p->task->at.stack_top + 4 * ((uint32_t)argc + 1);
    }
    heap_release(HEAP_NATIVE, pwd);
    return why;
}

static const char *size_said(size_t n, char *to, size_t cap) {
    if (n >= 1024 * 1024)
        snprintf(to, cap, "%u.%u MB", (unsigned)(n >> 20), (unsigned)((n & 0xfffff) * 10 >> 20));
    else
        snprintf(to, cap, "%u KB", (unsigned)(n >> 10));
    return to;
}

static const char *no_memory(size_t arena) {
    static char why[128];
    char is[16], wants[16];
    size_t most = heap_pool_largest_free(HEAP_POOL_PSRAM);
    if (most >= arena)                  // it is SRAM that lacks
        return "not enough memory";
    snprintf(why, sizeof why, "not enough memory: %s is free in one piece, it needs %s (native -m <size> asks for less)",
             size_said(most, is, sizeof is), size_said(arena, wants, sizeof wants));
    return why;
}

// argv[0] is the program as `native` was given it (by name: its whole path), `path` the same resolved.
static const char *start(prog_t *p, shell_t *sh, const char *path, int argc, char *const *argv, uint32_t limit) {
    static char why_not[64];
    const char *why = gate_refusal(sh);
    if (why)
        return why;
    if (!box_chip_ok(NULL))
        return "the chip's settings would let Non-secure code reach flash or OTP";
    for (const prog_t *q = progs; q < progs + PROGS; q++)
        if (q->task && q->owner == sh && sh->job.chain && q->line == sh->job.chain)
            return "a program can't be piped into another";
    why = core1_places_refusal(&native_kind);
    if (why)
        return why;
    const fs_cred_t *cred = files_cred_own(script_uid(sh));
    if (!cred)
        return "no credential record for this user: the board needs a restart";
    fs_err_t err = fs_open(&p->file, cred, path, FS_O_READ | FS_O_EXEC);
    if (err != FS_OK) {
        snprintf(why_not, sizeof why_not, "%s", fs_strerror(err));
        return why_not;
    }
    p->file_open = true;
    files_warn_untrusted(sh, "native", path);

    uint8_t head[LOAD_HEAD];
    if (fs_size(&p->file) < LOAD_HEAD || !read_at(p, 0, head, sizeof head)) {
        why = fs_size(&p->file) < LOAD_HEAD ? "not a program file" : "the file can't be read";
        file_done(p);
        return why;
    }
    core1_mem_want_t want = { .tag = HEAP_NATIVE, .block = sizeof(native_task_t),
                              .arena = limit ? limit : own_size(head), .pool = HEAP_POOL_PSRAM };
    const core1_mem_t *mem = NULL;
    core1_place_t *place = core1_stack_take() ? core1_place_take(&want) : NULL;
    if (!place)
        why = core1_places_ending() ? "core 1 is still stopping a program: try again in a second" : no_memory(want.arena);
    if (!why) {
        p->place = place;
        mem = core1_place_memory(place);
        p->task = (native_task_t *)(void *)mem->block;
        memset(p->task, 0, sizeof *p->task);
        why = prepare(p, sh, cred, mem, head, argc, argv);
    }
    if (!why) {
        p->calls = heap_zalloc(HEAP_NATIVE, sizeof *p->calls);
        if (!p->calls)
            why = "out of memory";
        else if (!openfiles_begin(p->calls, cred, sh->cwd))
            why = "path too long";
    }
    if (!why) {
        p->piece = p->piece_done = p->cleared = 0;
        p->load_error[0] = p->cut_why[0] = p->close_error[0] = '\0';
        p->serving = p->asking = p->over_told = p->end_noted = false;
        p->line_len = p->line_at = p->tail_len = p->last_len = 0;
        p->tail_ok = true;
        p->piped = shell_input_piped(sh);
        bool person = shell_has_terminal(sh) && !shell_output_piped(sh);
        // In the background its output has no terminal, but `fg` lets the person answer (input_step()): a
        // program that asks first whether it may, shows its question.
        p->task->tty[0] = !p->piped && (person || (shell_in_background(sh) && !shell_output_piped(sh) &&
                                             shell_session_terminal(sh)));
        p->task->tty[1] = p->task->tty[2] = person;
        p->starter_uid = shell_uid(sh);
        snprintf(p->starter_name, sizeof p->starter_name, "%s", shell_user(sh));
        snprintf(p->desc, sizeof p->desc, "%s", path);
        p->say_wait_at = time_us_64() + START_SAY_US;
        p->wait_said = false;
        p->line = sh->job.chain;
        p->owner = sh;
        p->meter = meter_enter(0, 0);   // the one entered: a script's line has none of its own
        if (!++last_gen)
            ++last_gen;
        p->gen = last_gen;
        place->entry = native_entry;
        place->arg = p->task;
        place->frames = p->task->at.mem.data;
        place->table = (core1_regions_t){0};
        why = box_regions(&place->table, &p->task->at.mem)
                  ? core1_place_start(&native_kind, place, &(core1_place_job_t){ .name = p->desc, .cut = native_cut,
                                                                                .of = p, .patience_s = PATIENCE_S })
                  : "its memory can't be protected (a bug)";
    }
    if (why) {
        file_done(p);
        heap_release(HEAP_NATIVE, p->args);
        p->args = NULL;
        heap_release(HEAP_NATIVE, p->calls);
        p->calls = NULL;
        p->owner = NULL;
        p->task = NULL;
        p->place = NULL;
        if (place)
            core1_place_give(place);
        else
            core1_memory_give();        // core 1's stack, if it was taken for this
    }
    return why;
}

// What core 1 has left of the end: called once runs(p) was found false, before the end is reported or
// anything is freed. Whoever comes first does it.
static void note_end(prog_t *p) {
    if (!p->task || p->end_noted || runs(p))
        return;
    p->end_noted = true;
    __dmb();
    if (p->cut_why[0])                  // core 1 had to be reset (native_cut())
        return;
    if (p->task->end == NATIVE_FAULTED)
        core1_place_fault_text(p->place, &p->task->fault, p->cut_why, sizeof p->cut_why);
    else if (p->task->end == NATIVE_CUT)
        core1_place_cut_text(p->place, p->cut_why, sizeof p->cut_why);
}

// --- while it runs -----------------------------------------------------------------------------------

// One step of the loading: core 1 has cleared the memory and waits. False: it is over, or the file is bad.
static bool load_part(prog_t *p) {
    const load_t *l = &p->task->at;
    uint8_t *arena = (uint8_t *)(uintptr_t)l->mem.code.start;
    uint32_t code = l->mem.code.end - l->mem.code.start;
    if (p->cleared < code) {
        uint32_t n = code - p->cleared < CLEAR_STEP ? code - p->cleared : CLEAR_STEP;
        memset(arena + p->cleared, 0, n);
        p->cleared += n;
        return true;
    }
    while (p->piece < LOAD_PIECES && p->piece_done == l->piece[p->piece].len)
        p->piece++, p->piece_done = 0;
    if (p->piece < LOAD_PIECES) {
        const load_piece_t *part = &l->piece[p->piece];
        // Up to the file's next block: a read across two of them takes three card commands, not one.
        uint32_t n = sizeof p->task->data - (part->from + p->piece_done) % sizeof p->task->data;
        if (n > part->len - p->piece_done)
            n = part->len - p->piece_done;
        if (!read_at(p, part->from + p->piece_done, p->task->data, n)) {
            snprintf(p->load_error, sizeof p->load_error, "the file can't be read, or was cut short");
            file_done(p);
            stop(p);
            return false;
        }
        memcpy(arena + (part->to - l->mem.code.start) + p->piece_done, p->task->data, n);
        p->piece_done += n;
        return true;
    }
    file_done(p);
    native_fix_copy(arena + (l->routine_at - l->mem.code.start));
    memcpy(arena + (l->stack_top - l->mem.code.start), p->args, p->args_len);
    heap_release(HEAP_NATIVE, p->args);
    p->args = NULL;
    __dmb();
    p->task->stage = NATIVE_LOADED;
    __sev();
    return false;
}

static void load_step(prog_t *p) {
    uint64_t began = time_us_64();
    while (load_part(p))
        if (time_us_64() - began >= LOAD_US) {
            loop_due_now();
            return;
        }
}

// --- the time its calls take (test builds, `load polls`) --------------------------------------------------

#ifdef SOS_TEST_COMMANDS
static const char *call_name(prog_t *p) {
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
    if (p->req.number == SOS_CALL_READ && p->req.arg[0] == 0)
        return "input";
    if (progconn_takes(&p->req)) {
        switch (p->req.number) {
        case SOS_CALL_READ:  return "conn read";
        case SOS_CALL_WRITE: return "conn write";
        case SOS_CALL_CLOSE: return "conn close";
        default:             break;
        }
    }
    const char *name = p->req.number < sizeof names / sizeof *names ? names[p->req.number] : NULL;
    return name ? name : "unknown";
}

static void look_begins(prog_t *p) {
    p->look_us = time_us_64();
}

// The look counts for nothing: the view's or the job's step is where the call is served.
static void look_dropped(prog_t *p) {
    p->look_us = 0;
}

// Once for each look: at the answer, or when the look is over without one.
static void look_ends(prog_t *p, bool has_answer) {
    if (p->look_us)
        polltime_call(&sos_polltime, call_name(p), time_us_64() - p->look_us, has_answer);
    p->look_us = 0;
}
#else
static void look_begins(prog_t *p) { (void)p; }
static void look_dropped(prog_t *p) { (void)p; }
static void look_ends(prog_t *p, bool has_answer) { (void)p; (void)has_answer; }
#endif

static void answered(prog_t *p, int32_t value, uint32_t len) {
    look_ends(p, true);
    p->task->ans = (openfiles_ans_t){ .value = value, .len = len };
    p->serving = false;
    __dmb();
    p->task->mail = NATIVE_ANSWERED;
    __sev();
}

static bool reads_input(prog_t *p) {
    return p->serving && p->req.number == SOS_CALL_READ && p->req.arg[0] == 0;
}

// What is left of the line typed; false: nothing.
static bool from_line(prog_t *p) {
    uint32_t n = p->line_len - p->line_at;
    if (!n)
        return false;
    if (n > p->req.arg[1])
        n = p->req.arg[1];
    memcpy(p->task->data, p->task->line + p->line_at, n);
    p->line_at += n;
    answered(p, (int32_t)n, n);
    return true;
}

// A call for its full screen. The view answers it while it is open, and job_step() opens it or refuses to: only that
// may give the shell's job away, and only in its step does the shell say whether the job is in the background or in
// a pipe. What neither would answer is answered here. Looked at in every pass until then.
static bool asks_screen(prog_t *p) {
    return p->serving && p->req.number >= SOS_CALL_SCREEN_OPEN && p->req.number <= SOS_CALL_SCREEN_CLOSE;
}

static void serve_screen(prog_t *p) {
    if (taskscreen_is_open(job_of(p)))
        return;
    if (p->req.number == SOS_CALL_SCREEN_CLOSE)
        answered(p, 0, 0);
    else if (p->req.number != SOS_CALL_SCREEN_OPEN || p->req.arg[0] < 2 * sizeof(uint16_t))
        answered(p, -SOS_EINVAL, 0);
    else if (!p->owner)
        answered(p, -SOS_ENOTTY, 0);
}

static int32_t open_secret(void *of, const char *name, const char *host, uint16_t port, char out[PROGCONN_SECRET]) {
    _Static_assert(PROGCONN_SECRET == SECRET_LEN_MAX + 1, "one length");
    const prog_t *p = of;
    switch (secrets_open(p->calls->who->uid, name, host, port, out)) {
    case SECRET_OK:           return 0;
    case SECRET_NONE:         return -SOS_ENOENT;
    case SECRET_OTHER_SERVER: return -SOS_EACCES;
    case SECRET_NO_MEMORY:    return -SOS_ENOMEM;
    default:                  return -SOS_EIO;
    }
}

// The calls on connections; false: not one. One that waits stays the request being served.
static bool serve_conns(prog_t *p) {
    if (p->req.number == SOS_CALL_RANDOM) {
        uint32_t n = p->req.arg[0] < SOS_RANDOM_MAX ? p->req.arg[0] : SOS_RANDOM_MAX;
        bool ok = random_bytes(NULL, p->task->data, n);
        answered(p, ok ? (int32_t)n : -SOS_EIO, ok ? n : 0);
        return true;
    }
    if (!progconn_takes(&p->req))
        return false;
    if (!p->conns && (p->req.number == SOS_CALL_CONNECT || p->req.number == SOS_CALL_POLL)) {     // a wait for keys alone too
        p->conns = heap_zalloc_in(HEAP_NATIVE, HEAP_BULK, sizeof *p->conns);
        if (p->conns) {
            p->conns->secret = open_secret;
            p->conns->secret_of = p;
        }
    }
    if (!p->conns) {
        answered(p, p->req.number == SOS_CALL_CONNECT || p->req.number == SOS_CALL_POLL ? -SOS_ENOMEM : -SOS_EBADF, 0);
        return true;
    }
    p->conns->keys = !taskscreen_is_open(job_of(p)) ? PROGCONN_NO_SCREEN : taskscreen_has_keys(job_of(p)) ? PROGCONN_KEYS : PROGCONN_NO_KEYS;
    openfiles_ans_t ans;
    uint64_t due;
    if (progconn_serve(p->conns, &p->req, p->task->data, time_us_64(), &ans, &due))
        answered(p, ans.value, ans.len);
    else if (due != UINT64_MAX)
        loop_due(due);                  // or the network wakes the loop
    return true;
}

static void conns_end(prog_t *p) {
    if (p->conns)
        progconn_end(p->conns);
    heap_release(HEAP_NATIVE, p->conns);
    p->conns = NULL;
}

// The calls that aren't about files. A read of the input that has to wait is left to job_step().
static bool serve_own(prog_t *p) {
    switch (p->req.number) {
    case SOS_CALL_READ:
        if (!reads_input(p))
            return false;
        if (taskscreen_is_open(job_of(p)))
            answered(p, -SOS_EBUSY, 0);    // its question would be under the screen
        else if (!p->req.arg[1])
            answered(p, 0, 0);
        else if (!from_line(p))
            loop_due_now();
        return true;
    case SOS_CALL_SCREEN_OPEN:
    case SOS_CALL_SCREEN_DRAW:
    case SOS_CALL_SCREEN_KEY:
    case SOS_CALL_SCREEN_CLOSE:
        serve_screen(p);
        if (p->serving)
            loop_due_now();             // for the view, or job_step()
        return true;
    case SOS_CALL_GETCWD: {
        uint32_t n = (uint32_t)strlen(p->calls->cwd) + 1;
        if (n > p->req.arg[0]) {
            answered(p, -SOS_ERANGE, 0);
            return true;
        }
        memcpy(p->task->data, p->calls->cwd, n);
        answered(p, (int32_t)n, n);
        return true;
    }
    case SOS_CALL_TIME: {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        int64_t us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
        if (!timesync_clock_set()) {
            answered(p, -SOS_EAGAIN, 0);
            return true;
        }
        memcpy(p->task->data, &us, sizeof us);
        answered(p, 0, sizeof us);
        return true;
    }
    default:
        return false;
    }
}

static void serve_now(prog_t *p) {
    if (!p->serving) {
        if (p->task->mail != NATIVE_ASKED)
            return;
        __dmb();
        p->req = p->task->req;
        p->serving = true;
        if (serve_own(p))
            return;
    }
    if (reads_input(p))
        return;
    if (asks_screen(p)) {
        serve_screen(p);
        return;
    }
    if (serve_conns(p))
        return;
    openfiles_ans_t ans;
    if (!openfiles_serve(p->calls, &p->req, p->task->data, &ans)) {
        loop_due_now();                 // a write behind a gap: some of it per pass
        return;
    }
    look_ends(p, true);
    p->task->ans = ans;
    p->serving = false;
    __dmb();
    p->task->mail = NATIVE_ANSWERED;
    __sev();
}

// The program's call, if it has made one. It waits meanwhile, so `data` is core 0's.
static void serve(prog_t *p) {
    if (!p->serving && p->task->mail != NATIVE_ASKED)
        return;
    look_begins(p);
    serve_now(p);
    if (asks_screen(p) || reads_input(p))
        look_dropped(p);
    look_ends(p, false);
}

// Core 1 is done with the program. What that left open is closed, one per pass; true when nothing is.
static bool files_closed(prog_t *p) {
    fs_err_t err;
    conns_end(p);
    if (!openfiles_close_one(p->calls, &err))
        return true;
    if (err != FS_OK && !p->close_error[0])
        snprintf(p->close_error, sizeof p->close_error, "a file it left open: %s", fs_strerror(err));
    loop_due_now();
    return false;
}

// The end without the shell's job: what report() would have said of its files goes to the log.
static void finish_unseen(prog_t *p) {
    if (p->close_error[0])
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "native: %s: %s", p->desc, p->close_error);
    taskscreen_forget(job_of(p));                // its shell closes it when it goes on
    finish(p);
}

static void serve_if_asked(prog_t *p) {
    if (runs(p) && p->task->stage == NATIVE_LOADED && !stopping(p))
        serve(p);
}

static void poll_task(prog_t *p) {
    // Its question went away with the shell's line or session: nobody will answer.
    if (p->asking && p->owner && !shell_question_pending_by(p->owner, input_answer, job_of(p))) {
        p->asking = false;
        p->owner = NULL;
        stop(p);
    }
    if (runs(p)) {
        if (p->file_open && !stopping(p)) {
            __dmb();
            if (p->task->stage == NATIVE_READY)
                load_step(p);
        }
        if (p->conns) {
#ifdef SOS_TEST_COMMANDS
            uint64_t from = time_us_64();
            progconn_tick(p->conns);    // handshakes and what goes out: no call's
            polltime_call(&sos_polltime, "(connections)", time_us_64() - from, false);
#else
            progconn_tick(p->conns);
#endif
        }
        serve_if_asked(p);
        if (!p->owner) {
            p->task->tail = p->task->head;    // nobody to show it to
            __sev();
        }
        return;
    }
    note_end(p);
    if (!files_closed(p))
        return;
    // Ended while its shell waited for a line (`core1 stop`): no step runs there to notice it.
    if (p->asking && p->owner) {
        shell_t *sh = p->owner;
        shell_hide_input(sh);
        shell_question_drop_by(sh, input_answer, job_of(p));
        p->asking = false;
        shell_eprintf(sh, "native: %s: %s\n", p->desc, p->cut_why[0] ? p->cut_why : "stopped ('core1 stop')");
        if (p->close_error[0])
            shell_eprintf(sh, "native: %s: %s\n", p->desc, p->close_error);
        shell_show_input(sh);
        finish(p);
        return;
    }
    // Over. Its shell's job collects it; without one, or when that shell doesn't take its output after a
    // stop from elsewhere, this does.
    if (!p->owner) {
        finish_unseen(p);
    } else if (p->stop_elsewhere) {
        uint64_t now = time_us_64();
        if (!p->stop_free_at)
            p->stop_free_at = now + STOP_OUTPUT_US;
        if (now >= p->stop_free_at)
            finish_unseen(p);
        else
            loop_due(p->stop_free_at);
    }
}

// One request of each in a pass, and each time another one is first.
void native_poll(void) {
    static unsigned first;
    first = (first + 1) % PROGS;
    for (unsigned i = 0; i < PROGS; i++) {
        prog_t *p = &progs[(first + i) % PROGS];
        if (!p->task)
            continue;
        meter_id_t was = meter_enter(p->meter, time_us_64());
        poll_task(p);
        meter_leave(was, time_us_64());
    }
}

static void note_tail(prog_t *p, const char *s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r')
            continue;                   // the shell's filter lets none through
        if (c == '\n') {
            p->tail_len = 0;
            p->tail_ok = true;
        } else if (c < 0x20 || c == 0x7f || p->tail_len == sizeof p->tail - 1) {
            p->tail_ok = false;
        } else {
            p->tail[p->tail_len++] = (char)c;
        }
    }
}

static void drain(prog_t *p, shell_t *sh) {
    uint32_t left = out_waiting(p);
    __dmb();
    while (left) {
        int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
        if (space <= 0)
            return;
        uint32_t from = p->task->tail % NATIVE_OUT, n = left;
        if (n > NATIVE_OUT - from)
            n = NATIVE_OUT - from;
        if (n > (uint32_t)space)
            n = (uint32_t)space;
        shell_write(sh, p->task->out + from, n);
        note_tail(p, p->task->out + from, n);
        __dmb();
        p->task->tail += n;
        left -= n;
        __sev();                        // core 1 may wait for room
    }
    if (out_waiting(p))
        loop_due_now();
}

static void report(prog_t *p, shell_t *sh) {
    if (p->close_error[0]) {
        shell_eprintf(sh, "native: %s: %s\n", p->desc, p->close_error);
        shell_job_failed(sh);
    }
    if (p->cut_why[0]) {
        shell_eprintf(sh, "native: %s\n", p->cut_why);
    } else if (p->load_error[0]) {
        shell_eprintf(sh, "native: %s: %s\n", p->desc, p->load_error);
    } else if (p->task->end == NATIVE_EXITED) {
        if (!p->task->status)
            return;
    } else {
        shell_eprintf(sh, "native: %s: %s\n", p->desc,
                      p->task->end == NATIVE_STOPPED   ? "stopped"
                      : p->task->end == NATIVE_DAMAGED ? "the program file is damaged"
                      : p->task->end == NATIVE_BAD_CHIP
                          ? "core 1's SAU lets Non-secure code out of the boot ROM: not started"
                                                    : "a call from a stack that isn't its own");
    }
    shell_job_failed(sh);
}

static bool job_step(shell_t *sh, void *arg, bool cancel);

// --- its full screen (edit/taskscreen.h, native.md §13) -------------------------------------------------

static bool screen_there(const void *job) {
    return prog_of(job) != NULL;
}

// Not dropped without a trace: a C program's last words are plain output. Never in note_tail(), as the
// terminal's own screen comes back as it was.
static uint32_t screen_drop_output(void *job) {
    prog_t *p = prog_of(job);
    if (!p)
        return 0;
    uint32_t n = out_waiting(p);
    __dmb();
    uint32_t take = n < NATIVE_LAST ? n : NATIVE_LAST, keep = NATIVE_LAST - take;
    if (p->last_len > keep || take < n)
        p->last_cut = true;
    if (p->last_len > keep) {
        memmove(p->task->last, p->task->last + (p->last_len - keep), keep);
        p->last_len = keep;
    }
    for (uint32_t i = 0; i < take; i++)
        p->task->last[p->last_len++] = p->task->out[(p->task->tail + (n - take) + i) % NATIVE_OUT];
    if (n) {
        __dmb();
        p->task->tail += n;
        __sev();                        // core 1 may wait for room
    }
    return n;
}

static bool screen_over(void *job) {
    const prog_t *p = prog_of(job);
    return !p || !p->owner || !runs(p);
}

static void screen_serve(void *job) {
    prog_t *p = prog_of(job);
    if (p)
        serve_if_asked(p);
}

static void screen_answer(void *job, int32_t value, uint32_t len) {
    prog_t *p = prog_of(job);
    if (p)
        answered(p, value, len);
}

static bool screen_request(void *job, taskscreen_req_t *r) {
    prog_t *p = prog_of(job);
    if (!p || !asks_screen(p))
        return false;
    look_begins(p);                      // to its answer; one that only waits for a key isn't counted here
    *r = (taskscreen_req_t){ .op = p->req.number, .ms = p->req.arg[1], .room = p->req.arg[0], .len = p->req.len,
                             .data = p->task->data };
    return true;
}

// It ended with its screen open, and not well: what it printed last says why.
static bool screen_failed(void *job) {
    prog_t *p = prog_of(job);
    if (!p)
        return false;
    bool over = !runs(p);
    note_end(p);
    p->words_due = over && p->last_len &&
           (p->cut_why[0] || (p->task->end == NATIVE_EXITED ? p->task->status != 0 : p->task->end != NATIVE_STOPPED));
    return p->words_due;
}

static void show_last(prog_t *p, shell_t *sh) {
    uint32_t from = 0;
    if (p->tail_len || !p->tail_ok)
        shell_write(sh, "\n", 1);        // after a line it began before the screen
    while (p->last_cut && from < p->last_len && ((unsigned char)p->task->last[from] & 0xc0) == 0x80)
        from++;                         // the rest of a character whose start is gone
    shell_write(sh, p->task->last + from, p->last_len - from);
    if (p->task->last[p->last_len - 1] != '\n')
        shell_write(sh, "\n", 1);
}

static bool screen_then(shell_t *sh, void *arg, bool cancel) {
    prog_t *p = prog_of(arg);
    if (!p)
        return job_step(sh, arg, cancel);       // says so. A Ctrl-C may be the next program's
    bool interrupted = taskscreen_interrupted(arg);
    if (cancel || interrupted) {
        if (interrupted)
            shell_printf(sh, "^C\n");
        return job_step(sh, arg, true);
    }
    if (p->words_due && p->last_len)
        show_last(p, sh);
    p->words_due = false;
    p->last_len = 0;
    p->last_cut = false;
    shell_run_job(sh, job_step, arg);
    return true;
}

// A wait on connections and keys: poll_task() serves it in every pass, and a key's step here.
static bool screen_waits(void *job) {
    const prog_t *p = prog_of(job);
    return p && p->serving && p->req.number == SOS_CALL_POLL;
}

static const taskscreen_ops_t screen_ops = {
    .there = screen_there,
    .serve = screen_serve,
    .drop_output = screen_drop_output,
    .over = screen_over,
    .request = screen_request,
    .answer = screen_answer,
    .shows_dropped = screen_failed,
    .waits = screen_waits,
    .then = screen_then,
};

// Its request to open one: refused without a terminal of its own, or done once all it printed before is out. True:
// the job is the screen's now.
static bool screen_step(prog_t *p, shell_t *sh) {
    if (!asks_screen(p) || p->req.number != SOS_CALL_SCREEN_OPEN || taskscreen_is_open(job_of(p)) || !runs(p) ||
        stopping(p))
        return false;
    look_begins(p);
    if (p->piped || shell_output_piped(sh) || shell_in_background(sh)) {
        answered(p, -SOS_ENOTTY, 0);
        return false;
    }
    if (out_waiting(p))
        return false;
    p->last_len = 0;
    p->last_cut = p->words_due = false;
    if (taskscreen_start(sh, &screen_ops, job_of(p), "native"))
        return true;
    answered(p, -SOS_ENOMEM, 0);
    return false;
}

// The program reads its input, and all it printed before is out. True: the question is the shell's now,
// and its answer starts the job again.
static bool input_step(prog_t *p, shell_t *sh) {
    look_begins(p);
    if (p->piped) {
        uint32_t want = p->req.arg[1] < sizeof p->task->data ? p->req.arg[1] : sizeof p->task->data;
        int n = shell_read_in(sh, p->task->data, want);
        if (n > 0)
            answered(p, n, (uint32_t)n);
        else if (n == SHELL_IN_END)
            answered(p, 0, 0);
        else if (n < 0)
            answered(p, -SOS_EIO, 0);      // what came is incomplete
        look_ends(p, false);
        return false;
    }
    if (shell_output_piped(sh) || sh->io->unattended) {     // in a pipe, a line of a shell script, cron's: nobody to ask
        answered(p, 0, 0);
        return false;
    }
    // The shell draws the line again as it is edited, from its question on: that is what the program has
    // put in front of it, which is on the screen already.
    look_dropped(p);
    p->tail[p->tail_len] = '\0';
    p->asking = true;
    bool person = shell_has_terminal(sh) || shell_in_background(sh);    // (then for `fg` to ask)
    bool shown = p->tail_ok && p->tail_len && person;
    shell_ask_eof(sh, shown ? p->tail : "", input_answer, job_of(p));
    if (shown || !person)   // (what may not be drawn again keeps a row of its own)
        shell_ask_here(sh);
    return true;
}

// A line; SHELL_EOF for Ctrl-D; NULL for Ctrl-C, which stops the program as it does while it runs. When the
// shell's input itself is over (`ssh -T` with a file), a program that asks again after it was told so is
// stopped: it could go on asking for ever.
static void input_answer(shell_t *sh, char *answer, void *arg) {
    prog_t *p = prog_of(arg);
    if (!p || p->owner != sh)
        return;
    p->asking = false;
    if (answer == SHELL_EOF && sh->input_over) {
        if (p->over_told) {
            shell_eprintf(sh, "native: %s: stopped (it asked again after the input ended)\n", p->desc);
            shell_job_failed(sh);
            answer = NULL;
        }
        p->over_told = true;
    }
    if (!answer) {
        p->owner = NULL;                // native_poll() finishes up
        stop(p);
        return;
    }
    p->tail_len = 0;                    // the person's Enter ended the line
    p->tail_ok = true;
    if (reads_input(p) && runs(p) && !stopping(p)) {
        look_begins(p);
        if (answer == SHELL_EOF) {
            answered(p, 0, 0);
        } else {
            p->line_len = (uint32_t)strnlen(answer, SHELL_LINE_MAX);
            memcpy(p->task->line, answer, p->line_len);
            p->task->line[p->line_len++] = '\n';
            p->line_at = 0;
            from_line(p);
        }
    }
    shell_run_job(sh, job_step, job_of(p));
}

// It can't begin while the other one computes: once it has waited for core 1 for a while its shell says so, once.
// Where nobody could end the wait with a Ctrl-C (cron, whose other entries would wait behind it) it has an end of its
// own: true.
static bool waits_too_long(prog_t *p, shell_t *sh) {
    if (!p->say_wait_at)
        return false;
    if (!runs(p) || p->task->begun) {
        p->say_wait_at = 0;
        return false;
    }
    uint64_t now = time_us_64();
    if (p->task->stage == NATIVE_READY) // it waits for core 0, which loads it
        p->say_wait_at = now + START_SAY_US;
    if (now >= p->say_wait_at) {
        if (p->wait_said) {
            shell_eprintf(sh, "native: core 1 had no time for it in %u s: not started\n", (START_SAY_US + START_MOST_US) / 1000000u);
            return true;
        }
        p->say_wait_at = now + START_SAY_US;
        for (const prog_t *q = progs; q < progs + PROGS; q++)
            if (q != p && q->task && runs(q)) {
                shell_eprintf(sh, "native: waiting for core 1: %s is computing\n",
                              script_may_control(sh, q->starter_uid) ? q->desc : "another program");
                p->wait_said = true;
                p->say_wait_at = shell_session_terminal(sh) ? 0 : now + START_MOST_US;
                break;
            }
    }
    if (p->say_wait_at)
        loop_due(p->say_wait_at);
    return false;
}

static bool job_step(shell_t *sh, void *arg, bool cancel) {
    prog_t *p = prog_of(arg);
    if (!p) {
        if (!cancel) {
            shell_eprintf(sh, "native: the program was stopped ('core1 stop')\n");
            shell_job_failed(sh);
        }
        return false;
    }
    bool gives_up = !cancel && waits_too_long(p, sh);
    if (gives_up)
        shell_job_failed(sh);
    if (cancel || gives_up) {           // Ctrl-C, or the session ended: native_poll() finishes up
        p->owner = NULL;
        stop(p);
        return false;
    }
    drain(p, sh);
    if (screen_step(p, sh))
        return true;
    if (reads_input(p) && runs(p) && !stopping(p) && !out_waiting(p) && input_step(p, sh))
        return false;
    if (runs(p) || out_waiting(p) || !files_closed(p))
        return true;
    note_end(p);
    report(p, sh);
    finish(p);
    return false;
}

void native_forget(shell_t *sh) {
    for (prog_t *p = progs; p < progs + PROGS; p++) {
        if (!p->task || !sh || p->owner != sh)
            continue;
        p->owner = NULL;
        p->asking = false;              // its question went with the shell
        stop(p);
    }
}

bool native_stopping(void) {
    for (const prog_t *p = progs; p < progs + PROGS; p++)
        if (p->task && (!p->owner || stopping(p)))
            return true;
    return false;
}

bool native_has_room(void) {
    return core1_kind() == &native_kind && !core1_places_refusal(&native_kind);
}

bool native_stop_user(uint16_t uid) {
    if (shell_user_is_root(uid) || uid == SHELL_UID_NOBODY)
        return false;
    bool any = false;
    for (prog_t *p = progs; p < progs + PROGS; p++) {
        if (!p->task || p->starter_uid != uid)
            continue;
        p->stop_elsewhere = true;
        stop(p);
        any = true;
    }
    return any;
}

void native_command(shell_t *sh, int argc, char **argv) {
    prog_t *p = progs;
    while (p < progs + PROGS - 1 && p->task)
        p++;                            // with none free start() says so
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
            why = start(p, sh, path, argc - at, argv + at, limit);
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
    shell_run_job(sh, job_step, job_of(p));
}
