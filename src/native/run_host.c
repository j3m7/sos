// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a native program: see native.h and run.h. The file is opened and its header read at
// the start, since the layout decides what core 1 protects; the rest is read in native_poll(), 4 KB per
// pass, into memory that core 1 has cleared and doesn't touch meanwhile.

#include "native/native.h"

#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/core1.h"
#include "core/heap.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "cron/cron.h"
#include "files/files.h"
#include "files/path.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "native/box_chip.h"
#include "native/run.h"
#include "script/script_opts.h"
#include "script/script_rights.h"

#define NATIVE_MEM (2u * 1024 * 1024)   // the arena without -m
#define CLEAR_STEP (16 * 1024u)         // of the code region per pass
#define STOP_OUTPUT_US 1000000u         // what it printed has this long to go out after `core1 stop`

static native_task_t *task;             // NULL: none
static fs_file_t file;                  // open while it is loaded
static bool file_open;
static unsigned piece;                  // the one being read, and how much of it is in
static uint32_t piece_done;
static uint32_t cleared;                // bytes of the code region, before the first piece
static char load_error[80];             // why the file couldn't be loaded; "": it could
static char cut_why[160];               // why core 1 was reset under it; "": it wasn't
static shell_t *owner;                  // whose job it is; NULL once that has gone
static uint32_t gen;                    // the job's argument: which program it is of
static bool stop_elsewhere;             // `core1 stop` was asked
static uint64_t stop_free_at;
static uint16_t starter_uid;
static char starter_name[CONFIG_USER_NAME_MAX + 1];
static char desc[96];                   // the program's path, cut to fit
static char *args;                      // argv and envp as they go into its memory
static uint32_t args_len;
static native_calls_t *calls;           // the program's open files
static native_req_t req;                // the call being served, core 0's own copy
static bool serving;
static char close_error[64];            // of a file the program left open; "": none

static uint32_t out_waiting(void) {
    uint32_t n = task->head - task->tail;
    return n > NATIVE_OUT ? NATIVE_OUT : n;
}

static void file_done(void) {
    if (file_open)
        fs_close(&file);
    file_open = false;
}

static void finish(void) {
    file_done();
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
                 core1_stop_asked() ? "stopping" : "running", s,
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

static const core1_kind_t native_kind = {
    .name = "native", .entry = native_entry, .stack = 2048, .detail = native_detail, .boxed = true,
    .patience_s = 1, .plan = native_plan, .cut = native_cut, .show = native_show, .stop = native_stop,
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

// The file is open. Its layout in the memory taken for it, and its arguments.
static const char *prepare(const shell_t *sh, const fs_cred_t *cred, const core1_mem_t *mem, int argc,
                           char *const *argv) {
    uint8_t head[LOAD_HEAD], arch[LOAD_ARCH];
    const char *why;
    uint64_t size = fs_size(&file);
    if (size < LOAD_HEAD)
        return "not a program file";
    if (!read_at(0, head, sizeof head))
        return "the file can't be read";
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
    char *env[3] = { user, pwd };
    int envc = 2;
    if (!nobody) {
        files_home_dir(cred->uid, sh->user, dir, sizeof dir);
        if (dir[1]) {
            snprintf(home, sizeof home, "HOME=%s", dir);
            env[envc++] = home;
        }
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

// argv[0] is the program as it was typed, `path` the same resolved.
static const char *start(shell_t *sh, const char *path, int argc, char *const *argv, uint32_t limit) {
    static char why_not[64];
    if (cron_is_runner(sh))
        return "not from a schedule or the boot script";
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

    core1_mem_want_t want = { .tag = HEAP_NATIVE, .block = sizeof(native_task_t),
                              .arena = limit ? limit : NATIVE_MEM, .pool = HEAP_POOL_PSRAM };
    const core1_mem_t *mem = NULL;
    if (!core1_stack_take() || !(mem = core1_memory_take(&want)))
        why = "not enough memory (native -m <size> asks for less)";
    if (!why) {
        task = (native_task_t *)(void *)mem->block;
        memset(task, 0, sizeof *task);
        why = prepare(sh, cred, mem, argc, argv);
    }
    if (!why) {
        calls = heap_zalloc(HEAP_NATIVE, sizeof *calls);
        if (!calls)
            why = "out of memory";
        else if (!native_calls_begin(calls, cred, sh->cwd))
            why = "path too long";
    }
    if (!why) {
        piece = piece_done = cleared = 0;
        load_error[0] = cut_why[0] = close_error[0] = '\0';
        serving = false;
        starter_uid = sh->uid;
        snprintf(starter_name, sizeof starter_name, "%s", sh->user);
        snprintf(desc, sizeof desc, "%s", path);
        owner = sh;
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

// --- while it runs -----------------------------------------------------------------------------------

// One step of the loading: core 1 has cleared the memory and waits.
static void load_step(void) {
    const load_t *l = &task->at;
    uint8_t *arena = (uint8_t *)(uintptr_t)l->mem.code.start;
    uint32_t code = l->mem.code.end - l->mem.code.start;
    if (cleared < code) {
        uint32_t n = code - cleared < CLEAR_STEP ? code - cleared : CLEAR_STEP;
        memset(arena + cleared, 0, n);
        cleared += n;
        loop_due_now();
        return;
    }
    while (piece < LOAD_PIECES && piece_done == l->piece[piece].len)
        piece++, piece_done = 0;
    if (piece < LOAD_PIECES) {
        const load_piece_t *p = &l->piece[piece];
        uint32_t n = p->len - piece_done;
        if (n > sizeof task->data)
            n = sizeof task->data;
        if (!read_at(p->from + piece_done, task->data, n)) {
            snprintf(load_error, sizeof load_error, "the file can't be read, or was cut short");
            file_done();
            core1_stop();
            return;
        }
        memcpy(arena + (p->to - l->mem.code.start) + piece_done, task->data, n);
        piece_done += n;
        loop_due_now();
        return;
    }
    file_done();
    native_fix_copy(arena + (l->routine_at - l->mem.code.start));
    memcpy(arena + (l->stack_top - l->mem.code.start), args, args_len);
    heap_release(HEAP_NATIVE, args);
    args = NULL;
    __dmb();
    task->stage = NATIVE_LOADED;
    __sev();
}

// The program's call, if it has made one. It waits meanwhile, so `data` is core 0's.
static void serve(void) {
    if (!serving) {
        if (task->mail != NATIVE_ASKED)
            return;
        __dmb();
        req = task->req;
        serving = true;
    }
    native_ans_t ans;
    if (!native_calls_serve(calls, &req, task->data, &ans)) {
        loop_due_now();                 // a write behind a gap: some of it per pass
        return;
    }
    serving = false;
    task->ans = ans;
    __dmb();
    task->mail = NATIVE_ANSWERED;
    __sev();
}

// Core 1 is done with the program. What that left open is closed, one per pass; true when nothing is.
static bool files_closed(void) {
    fs_err_t err;
    if (!native_calls_close_one(calls, &err))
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
    finish();
}

void native_poll(void) {
    if (!task)
        return;
    if (core1_running()) {
        if (file_open && !core1_stop_asked()) {
            __dmb();
            if (task->stage == NATIVE_READY)
                load_step();
        }
        if (task->stage == NATIVE_LOADED && !core1_stop_asked())
            serve();
        if (!owner) {
            task->tail = task->head;    // nobody to show it to
            __sev();
        }
        return;
    }
    if (!files_closed())
        return;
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
    if (core1_running() || out_waiting() || !files_closed())
        return true;
    report(sh);
    finish();
    return false;
}

void native_forget(shell_t *sh) {
    if (!task || !sh || owner != sh)
        return;
    owner = NULL;
    core1_stop();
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
