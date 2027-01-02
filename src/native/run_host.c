// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a native program: see native.h and run.h. The file is opened and its header read at
// the start, since the layout decides what core 1 protects; the rest is read in native_poll(), LOAD_US
// per pass, into memory that core 1 has cleared and doesn't touch meanwhile.

#include "native/native.h"
#include "native/progrun.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/core1_mem.h"
#include "core/core1_places.h"
#include "core/health.h"
#include "core/heap.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/memlimit.h"
#include "core/meter.h"
#ifdef SOS_TEST_COMMANDS
#include "core/polltime.h"
#endif
#include "core/random.h"
#include "core/runid.h"
#include "core/secrets.h"
#include "core/settings.h"
#include "core/utf8cut.h"
#include "cron/cron.h"
#include "edit/taskscreen.h"
#include "files/files.h"
#include "files/maystart.h"
#include "files/path.h"
#include "files/rm.h"
#include "fs/fs.h"
#include "native/codecopy.h"
#include "native/codeload.h"
#include "native/run.h"
#include "net/progconn.h"
#include "shell/script_opts.h"
#include "shell/script_rights.h"
#include "shell/progline.h"
#include "shell/record.h"
#include "shell/termtext.h"
#include "time/timesync.h"

#define NATIVE_HEAP (1024u * 1024)      // of a program that doesn't say what heap it needs; its code, data and stack come on top
#define NATIVE_LEAST (64u * 1024)       // the smallest arena without -m
#define LOAD_US 20000u                  // work per pass while it is loaded, as the file commands'
#define LOAD_ROOM (8 * 1024u)           // read at once, if the SRAM has it to spare: a start is about a sixth shorter than with 4 KB
#define LOAD_LEAVES HEAP_RESERVE        // ... so much then stays free beyond what is kept for SSH and TLS
#define CLEAR_STEP (16 * 1024u)         // of the code region between two looks at the clock
#define CLEAN_US 5000000u               // a program that runs lines has this long to clean up after Ctrl-C
#define THROUGH_LOOK_US 1000000u        // while its line waits, its job still looks at it so often
#define STOP_OUTPUT_US 1000000u         // what it printed has this long to go out after `kill`

// All core 0 knows of one program.
// A program and its libraries: number 0 is the program.
#ifdef SOS_SHARED_LIBS
#define MODULES LOAD_MODULES
#else
#define MODULES 1u
#endif

// Its libraries while it is loaded.
typedef struct {
    char name[LOAD_LIB_NAME];
    fs_file_t file;
    codeload_t *load;
    load_t at;                          // as load_lib_layout() leaves it
} lib_t;
typedef struct {
    unsigned n;
    lib_t lib[LOAD_LIBS];
    uint8_t uses[LOAD_MODULES][LOAD_LIBS];
    bool done[LOAD_MODULES];            // all of it is in its place; number 0 is the program
} libs_t;

typedef struct {
    native_task_t *task;                // NULL: none
    native_aside_t *aside;              // task->aside as it was at the start: core 1 writes in *task, and core 0 through this
    core1_place_t *place;               // on core 1, while there is a task
    fs_file_t file;                     // open while it is loaded
    bool file_open;
    unsigned piece;                     // the one being read, and how much of it is in
    uint32_t piece_done;
    uint32_t cleared;                   // bytes of the code region, before the first piece
    codeload_t *load;                   // one in two parts, while it is loaded; the three above are for the others
    codeload_has_t has[MODULES];        // ... and its code, until its memory has been given back; behind it its libraries'
    libs_t *libs;                       // while it is loaded; NULL: it has none
    bool counted;                       // its code's use: codecopy_started()
    char load_error[128];               // why the file couldn't be loaded; "": it could
    char cut_why[160];                  // its fault, or that it was cut off; "": neither
    bool end_noted;                     // note_end() has looked
    shell_t *owner;                     // whose job it is; NULL once that has gone
    meter_id_t meter;                   // `time`'s of its line: core 0's work for it counts there
    uint32_t gen;                       // the job's argument, and `ps`'s number: which program it is of (core/runid.h)
    const void *job_line;               // shell_job_owner() of its line, for `ps`
    bool stop_elsewhere;                // `kill` was asked
    uint64_t stop_free_at;
    uint16_t starter_uid;
    char starter_name[CONFIG_USER_NAME_MAX + 1];
    char desc[96];                      // the program's path, cut to fit
    uint32_t stack_seen;                // native_look_stack()'s; 0: nobody has asked
    uint8_t name_at;                    // where its last part begins there; at the end: that was cut off
    char *args;                         // argv and envp as they go into its memory
    uint32_t args_len;
    openfiles_t *calls;                 // the program's open files
    openfiles_req_t req;                // the call being served, core 0's own copy
    bool serving;
    uint64_t served_us, served_from;    // core 0's work on its calls until now; since when on this one (0: on none)
    progrun_t *run;                     // the command line it runs; NULL until its first
    uint64_t cleans_until;              // Ctrl-C came while it ran lines that go through: it may clean up so long. 0: not so
    log_spare_t log_spare;              // what it may still say in the log
    bool runs_lines;                    // it may: its own file's mark (SOS_NOTE_RUNS_LINES)
    progconn_t *conns;                  // the program's connections; NULL until its first (docs/design/program-net.md §2)
    uint32_t noted_path;                // a hash of the protected path that was recorded (notes_change())
    uint8_t noted;                      // lines written of them, 2 at most
    char close_error[64];               // of a file the program left open; "": none
    uint8_t left;                       // which of aside->marks couldn't be removed, a bit each
    progline_t progress;                // SOS_CALL_PROGRESS
    // Its standard input.
    bool piped;                         // a pipe comes into its line
    bool input;                         // ... and has something for it: only its job's step can see that
    bool asking;                        // its shell waits for a line from the person; no step runs then
    bool over_told;                     // it has had the end because the shell's input is over
    uint32_t line_len, line_at;         // of aside->line: typed, and read of it
    // What it has written of the terminal's current line: a question is put behind that.
    char tail[80 + 1];
    uint32_t tail_len;
    bool tail_ok;                       // it is all there, and nothing in it but text
    uint32_t last_len;                  // of aside->last
    bool last_cut;                      // more was printed before it
    bool had_screen;                    // it opened one: its Ctrl-C was a key
    bool words_due;                     // its last words are to be shown: settled when its screen's view stops
#ifdef SOS_TEST_COMMANDS
    uint64_t look_us;                   // a look at its request began; 0: none is timed
#endif
} prog_t;

_Static_assert(CORE1_PLACES * MODULES + CODECOPY <= PARTS_USERS, "the references there can be at once (core/parts.h)");
#define PROGS CORE1_PLACES              // docs/design/two-programs.md
static prog_t progs[PROGS];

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

// Its memory is given back and nothing of it runs any more: whatever code it has, all of it.
static void give_code(void *of) {
    prog_t *p = of;
    for (unsigned i = 0; i < MODULES; i++) {
        if (p->counted && p->has[i].part.part)
            codecopy_ended(p->has[i].part.part);
        codeload_give(&p->has[i]);
    }
    p->counted = false;
}

static bool has_code(const prog_t *p) {
    bool has = false;
    for (unsigned i = 0; i < MODULES; i++)
        has = has || codeload_has(&p->has[i]);
    return has;
}

static void file_done(prog_t *p) {
    for (unsigned i = 0; p->libs && i < p->libs->n; i++) {
        codeload_end(p->libs->lib[i].load);
        fs_close(&p->libs->lib[i].file);
    }
    heap_release(HEAP_NATIVE, p->libs);
    p->libs = NULL;
    if (p->file_open)
        fs_close(&p->file);
    p->file_open = false;
    codeload_end(p->load);
    p->load = NULL;
}

_Static_assert(NATIVE_LINE == SHELL_LINE_MAX + 1, "a line of the shell's and a newline");
static void input_answer(shell_t *sh, char *answer, void *arg);

static void note_memory(const prog_t *p);

static bool line_goes_through(const prog_t *p) {
    return p->run && p->run->sh && p->run->through;
}

// Before its record goes, or its shell. Of a line that goes through only in its job's step, or when that has ended.
static void line_ends(prog_t *p) {
    progrun_end(p->run);
}

// Lines that go through and whose program has gone, while their job has no step: it is stopped (Ctrl-Z), or its output has no room.
// The job ends them in its next one, or as it is cancelled.
static progrun_t *left_lines;

static void line_left(prog_t *p) {
    p->run->job = job_of(p);
    p->run->next = left_lines;
    left_lines = p->run;
}

static void end_left_line(const void *job) {
    for (progrun_t **at = &left_lines; *at; at = &(*at)->next)
        if ((*at)->job == job) {
            progrun_t *r = *at;
            *at = r->next;
            r->in_step = true;
            progrun_free(r);
            return;
        }
}

static void finish(prog_t *p) {
    if (line_goes_through(p) && !p->run->in_step)
        line_left(p);
    else
        progrun_free(p->run);
    p->run = NULL;
    file_done(p);
    if (p->asking && p->owner)          // every way here ends the question first: a guard
        shell_question_drop_by(p->owner, input_answer, job_of(p));
    p->asking = false;
    if (p->owner)                       // else its line is over, and the number may be another one's: leaves_line()
        note_memory(p);
    heap_release(HEAP_NATIVE, p->args);
    p->args = NULL;
    heap_release(HEAP_NATIVE, p->calls);   // nothing in it is open: files_closed()
    p->calls = NULL;
    p->owner = NULL;
    p->task = NULL;
    p->aside = NULL;
    p->stop_elsewhere = false;
    p->stop_free_at = p->cleans_until = 0;
    core1_place_give(p->place);         // its memory, and core 1 when it was the last
    p->place = NULL;
}

// --- the kind ----------------------------------------------------------------------------------------

static void native_cut(void *of, const char *why) {
    prog_t *p = of;
    snprintf(p->cut_why, sizeof p->cut_why, "%s", why);
}

// Its name for core 1's messages and `health`, which everybody reads: without its directories, as in `ps`.
static const char *short_name(const prog_t *p) {
    return p->desc[p->name_at] ? p->desc + p->name_at : "a program";
}

// Core 1's words, each read once: it may be changing them.
// Code beside its arena that nobody shares.
static uint32_t own_code(const prog_t *p) {
    uint32_t n = 0;
    for (unsigned i = 0; i < MODULES; i++)
        n += p->has[i].bytes;
    return n;
}

static native_used_t used(const prog_t *p, uint32_t stack) {
    const sos_use_t use = { p->task->use.now, p->task->use.most, p->task->use.to };
    return native_used(&p->task->at, own_code(p), &use, stack);
}

// What it used, for `time`, while its memory is still its own. Before its end that is as of its last call.
static void note_memory(const prog_t *p) {
    const uint32_t whole = p->task->at.stack_top - p->task->at.stack_low;
    uint32_t stack = p->task->stack_used;
    bool at_least = whole > NATIVE_STACK_LOOK;
    if (!stack && p->task->low_sp) {    // it still runs, or core 1 was reset
        stack = p->task->at.stack_top - p->task->low_sp;
        at_least = true;
    }
    native_used_t u = used(p, stack);
    if (!u.known)
        return;
    meter_memory_t m = { .most = u.most, .given = u.given, .heap = u.heap, .blocks = u.blocks, .stack = u.stack,
                         .at_least = at_least && u.stack < whole };
    const uint32_t needs = native_needed(&p->task->at, p->task->refused);
    m.refused = needs && needs != NATIVE_TOO_MUCH ? needs + (u.given - native_arena(&p->task->at)) : needs;
    utf8_copy(m.name, sizeof m.name, short_name(p));
    termtext_line(m.name, sizeof m.name - 1, m.name);
    meter_memory(p->meter, &m);
}

// Its line is over before it is (Ctrl-C, a pipe nobody reads any more): `time` says what it had used at its last call.
static void leaves_line(prog_t *p) {
    line_ends(p);
    note_memory(p);
    if (p->owner)
        progline_clear(&p->progress, p->owner);
    p->owner = NULL;
}

// The same by its person: Ctrl-C, or the end of the session. Has it run lines that go through, it may clean up first.
static void leaves_stopped(prog_t *p) {
    const bool cleans = p->run && p->run->ran_through && runs(p) && !stopping(p);
    if (cleans) {
        shell_by_as(p->owner, p->starter_uid, p->run->by, sizeof p->run->by);
        progrun_stopped(p->run);
        p->cleans_until = time_us_64() + CLEAN_US;
        loop_due(p->cleans_until);
    }
    leaves_line(p);
    if (!cleans)
        stop(p);
}

static void native_row(void *of, core1_row_t *r) {
    const prog_t *p = of;
    r->uid = p->starter_uid;
    r->user = p->starter_name;
    r->shell = p->owner;
    r->line = p->job_line;
    if (p->asking && (r->state == CORE1_ROW_RUNS || r->state == CORE1_ROW_WAITS))
        r->state = CORE1_ROW_ASKS;
    // Code that it shares, or may share, is in `progmem` and nobody's here.
    const load_t *l = &p->task->at;
    uint32_t bytes = l->apart ? l->mem.data.end - l->mem.data.start + own_code(p) : l->mem.data.end - l->mem.code.start;
    r->mem_bytes = (bytes + 1023) & ~1023u;     // `ps` says it in KB; what lies beside code is no whole number of them
    native_used_t u = used(p, p->stack_seen);
    r->used_bytes = u.known ? u.now : 0;
    snprintf(r->what, sizeof r->what, "%s", p->desc);
    core1_row_name(r, p->name_at, strlen(p->desc));
}

// Nothing of the stack is read before its use_at is set: until the program runs there is the loader's in it.
static void native_look_stack(void *of) {
    prog_t *p = of;
    if (p->task->use_at)
        p->stack_seen = native_stack_used(&p->task->at, p->task->low_sp);
}

static void native_kill(void *of) {
    prog_t *p = of;
    p->stop_elsewhere = true;
}

#define PATIENCE_S 1                    // a program that never calls can't see a stop
static const core1_place_kind_t native_kind = {
    .name = "native", .entry = native_entry, .patience_s = PATIENCE_S, .program = true, .stops_by_cut = true, .doubles = true,
    .cut = native_cut, .row = native_row, .look = native_look_stack, .kill = native_kill,
};

// --- the start ---------------------------------------------------------------------------------------

// May who starts it start this open file (files/maystart.h)? NULL, or why not.
static const char *start_refusal(const shell_t *sh, bool by_name, const fs_file_t *f, const char *path) {
    static char why[96];
    fs_err_t err = FS_OK;
    if (native_may_start(files_cred_of(program_uid(sh)), by_name, f, path, &err))
        return NULL;
    if (err == FS_OK)
        snprintf(why, sizeof why, "not allowed (ls -l %s)", CARD_GATE_NATIVE);
    else
        snprintf(why, sizeof why, "can't read %s (%s): only root may start it", CARD_GATE_NATIVE, fs_strerror(err));
    return why;
}

static bool read_at(fs_file_t *f, uint32_t at, void *to, uint32_t n) {
    size_t got = 0;
    return fs_seek(f, at) == FS_OK && fs_read(f, to, n, &got) == FS_OK && got == n;
}

// The arena without -m. What is wrong with the file is prepare()'s to say.
// `code`: what of it lies beside the arena.
static uint32_t own_size(const prog_t *p, const codeload_heads_t *is, uint32_t code) {
    uint32_t n = load_wish(is->head, is->more, fs_size(&p->file), NATIVE_HEAP, NATIVE_ARGS_MAX, MEMLIMIT_LUA_MAX);
    return n > code && n - code >= NATIVE_LEAST ? n - code : NATIVE_LEAST;
}

// What of a program's or a library's file its layout needs. NULL, or why it can't be run.
static const char *read_heads(fs_file_t *f, bool lib, codeload_heads_t *is) {
    uint64_t size = fs_size(f);
    memset(is, 0, sizeof *is);
    if (!read_at(f, 0, is->head, size < LOAD_HEAD ? (uint32_t)size : LOAD_HEAD))
        return "the file can't be read";
    const char *why;
    uint32_t len = LOAD_LIB_MORE, at = lib ? load_lib_more_at(is->head, size, &why) : load_more_at(is->head, size, &len, &why);
    if (!at)
        return why;
    return read_at(f, at, is->more, len) ? NULL : "the file can't be read";
}

#ifdef SOS_SHARED_LIBS
#define LIB_DIR CARD_LIB "/"

// What a library's message says: "/var/lib/libc.so.1: <why>". NULL stays NULL. `said`: one message at a time, and it is at once
// printed or copied; never `why` itself.
static char said[sizeof ((prog_t *)0)->load_error];
static const char *of_lib(const char *name, const char *why) {
    if (why)
        snprintf(said, sizeof said, LIB_DIR "%s: %s", name, why);
    return why ? said : NULL;
}

// One more library, `name`: open, and its code's memory taken if it is clear already that it needs some.
static const char *add_lib(prog_t *p, const fs_cred_t *who, const char *name, codeload_heads_t *is) {
    char path[sizeof LIB_DIR + LOAD_LIB_NAME];
    lib_t *lib = &p->libs->lib[p->libs->n];
    snprintf(path, sizeof path, LIB_DIR "%s", name);
    fs_err_t err = fs_open(&lib->file, who, path, FS_O_READ);
    if (err == FS_NOENT) {
        snprintf(said, sizeof said, "it needs %s, which isn't there", path);
        return said;
    }
    if (err != FS_OK)
        return of_lib(name, fs_strerror(err));
    strcpy(lib->name, name);
    p->libs->n++;                       // from here on file_done() closes it
    const char *why = read_heads(&lib->file, true, is);
    uint32_t align, code = why ? 0 : load_lib_code(is->head, is->more, fs_size(&lib->file), &align);
    if (!why && !code)
        why = "it isn't a library for this version of SOS, or damaged";
    if (!why)
        why = codeload_begin(&lib->load, &p->has[p->libs->n], &lib->file, path, is, code, align, true, who);
    return of_lib(name, why);
}

// The libraries that the program names, and those that they name, each once. *data: what their data takes of the arena at most.
static const char *find_libs(prog_t *p, const fs_cred_t *who, codeload_heads_t *is, uint32_t *data) {
    const char *why;
    *data = 0;
    for (unsigned m = 0; m <= (p->libs ? p->libs->n : 0); m++) {
        fs_file_t *f = m ? &p->libs->lib[m - 1].file : &p->file;
        const char *own = m ? p->libs->lib[m - 1].name : NULL;
        if (m) {
            *is = *codeload_heads(p->libs->lib[m - 1].load);
            uint32_t n = load_lib_data(is->head, is->more, fs_size(f));
            *data = n < MEMLIMIT_LUA_MAX - *data ? *data + n : MEMLIMIT_LUA_MAX;    // more than there is: no memory then
        }
        uint8_t dynamic[LOAD_DYNAMIC];
        load_names_t names = { 0 };
        uint32_t len, at = load_dynamic_at(is->head, fs_size(f), m, &len, &why);
        if (!why && at && !read_at(f, at, dynamic, len))
            why = "the file can't be read";
        if (!why && at)
            why = load_names(&names, is->head, fs_size(f), m, dynamic, len);
        for (unsigned i = 0; !why && i < names.needs + (m != 0); i++) {
            char name[LOAD_LIB_NAME] = "";
            uint32_t from = i < names.needs ? names.need[i] : names.own;
            uint64_t left = fs_size(f) - from;
            if (!read_at(f, from, name, left < sizeof name ? (uint32_t)left : sizeof name) || !load_name_ok(name, sizeof name)) {
                why = "a library's name in it isn't one";
                break;
            }
            if (i == names.needs) {
                if (strcmp(name, own)) {
                    snprintf(said, sizeof said, LIB_DIR "%s: it says that it is %s", own, name);
                    return said;
                }
                break;
            }
            if (!p->libs && !(p->libs = heap_zalloc(HEAP_NATIVE, sizeof *p->libs)))
                return "out of memory";
            unsigned k = 0;
            while (k < p->libs->n && strcmp(p->libs->lib[k].name, name))
                k++;
            if (k == LOAD_LIBS)
                return "it needs more than four libraries";
            p->libs->uses[m][i] = (uint8_t)(k + 1);
            if (k == p->libs->n) {
                codeload_heads_t *other = heap_alloc(HEAP_NATIVE, sizeof *other);
                const char *no = other ? add_lib(p, who, name, other) : "out of memory";
                heap_release(HEAP_NATIVE, other);
                if (no)
                    return no;
            }
        }
        if (why)
            return m ? of_lib(own, why) : why;
    }
    return NULL;
}
#endif

// One in two parts: its layout, and those of its libraries behind it. Only the code's addresses depend on where the code is.
static const char *lay_out(prog_t *p, core1_span_t arena, uint32_t args) {
    load_t *l = &p->task->at;
    const codeload_heads_t *is = codeload_heads(p->load);
    const char *why = load_layout_apart(l, is->head, is->more, fs_size(&p->file), codeload_at(p->load), arena, args);
#ifdef SOS_SHARED_LIBS
    load_libs_t *libs = &p->aside->libs;
    for (unsigned i = 0; !why && p->libs && i < p->libs->n; i++) {
        lib_t *lib = &p->libs->lib[i];
        is = codeload_heads(lib->load);
        why = load_lib_layout(&lib->at, is->head, is->more, fs_size(&lib->file), codeload_at(lib->load), (core1_span_t){ l->heap, l->stack_low });
        l->heap = lib->at.heap;
        l->mem.lib[i] = lib->at.mem.code;
        libs->elf[i] = lib->at.elf;
    }
    if (!why && p->libs) {
        memcpy(libs->uses, p->libs->uses, sizeof libs->uses);
        libs->n = p->libs->n;
    }
#endif
    return why;
}

// The file is open. Its layout in the memory taken for it, and its arguments. $USER is "root" exactly
// when `cred`, the program's rights, is root's, whatever name the shell has (no other user may be called that, config.h); $HOME goes with it.
static const char *prepare(prog_t *p, const shell_t *sh, const fs_cred_t *cred, const core1_mem_t *mem,
                           const codeload_heads_t *is, int argc, char *const *argv) {
    const char *why;
    char user[8 + CONFIG_USER_NAME_MAX], home[8 + sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX];
    char dir[sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX];
    char *pwd = heap_alloc(HEAP_NATIVE, sizeof sh->cwd + 8);
    if (!pwd)
        return "out of memory";
    const char *name = fs_cred_is_root(cred) ? "root" : shell_user(sh);
    bool nobody = cred->uid == SHELL_UID_NOBODY || !name[0];
    snprintf(user, sizeof user, "USER=%s", nobody ? "nobody" : name);
    snprintf(pwd, sizeof sh->cwd + 8, "PWD=%s", sh->cwd);
    char zone[4 + CONFIG_TZ_RULE_MAX];
    char *env[4] = { user, pwd };
    int envc = 2;
    if (!nobody) {
        files_home_dir(cred->uid, name, dir, sizeof dir);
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
    if (!len)
        why = "too many arguments (256 words, 4 KB)";
    else if (p->load)
        why = lay_out(p, arena, len);
    else
        why = load_layout(&p->task->at, is->head, is->more, fs_size(&p->file), arena, len);
    if (!why) {
        p->args = heap_alloc(HEAP_NATIVE, len);
        if (!p->args)
            why = "out of memory";
    }
    if (!why) {
        p->args_len = len;
        p->task->cleared = native_first_clear(&p->task->at);
        native_args((uint8_t *)p->args, p->task->at.stack_top, argc, argv, envc, env);
        p->task->argc = (uint32_t)argc;
        p->task->argv = p->task->at.stack_top;
        p->task->envp = p->task->at.stack_top + 4 * ((uint32_t)argc + 1);
    }
    heap_release(HEAP_NATIVE, pwd);
    return why;
}

// `beside`: bytes that are taken first.
static bool arena_fits(size_t arena, size_t beside) {
    return heap_psram_top_fits(beside + core1_mem_arena_piece(arena) + core1_mem_arena_piece(sizeof(native_aside_t)) - CORE1_ARENA_WAY);
}

static const char *no_memory(size_t arena, bool apart) {
    static char why[128];
    char is[16], wants[16];
    const size_t aside = core1_mem_arena_piece(sizeof(native_aside_t)) - CORE1_ARENA_WAY;      // below the arena, in the same piece
    if (arena_fits(arena, 0))              // it is SRAM that lacks
        return "not enough memory";
    size_t most = heap_pool_largest_free(HEAP_POOL_PSRAM);
    most = most > CORE1_ARENA_WAY + aside ? most - CORE1_ARENA_WAY - aside : 0;     // what is left for an arena (core1_mem.h)
    snprintf(why, sizeof why, "not enough memory: %s is free in one piece, it needs %s%s (native -m <size> asks for less)",
             native_size_said(most, is, sizeof is), native_size_said(arena, wants, sizeof wants), apart ? " beside its code" : "");
    return why;
}

// A program of root's is about to change `path`: recorded as a command's change is (files_note_change()), the first protected
// path and then once that there are more. What SOS removes at its end (an unfinished file) was recorded as it was made.
static void notes_change(void *of, const char *path) {
    prog_t *p = of;
    if (p->noted > 1 || !path_is_protected(path))
        return;
    uint32_t h = 2166136261u;
    for (const char *c = path; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    if (p->noted && p->noted_path == h)
        return;
    const char *more = p->noted++ ? "more protected paths: " : "";
    p->noted_path = h;
    // As root: this is no step of its line's job, whose rights shell_log_change() would go by.
    if (p->owner || !p->run)
        shell_log_change_as(p->owner, SHELL_UID_ROOT, "native: %.60s: asks to change %s%.100s", p->desc, more, path);
    else                                // it cleans up
        record_change(p->run->by, "native: %.60s: asks to change %s%.60s", p->desc, more, path);
}

// The calls say only EBUSY of it: whose directory it is isn't every program's to know. A program of root's isn't held up by what
// other users' shells work in, or anybody could keep root's `pkg` from updating a package.
static bool somebody_works_in(void *of, const char *path) {
    const prog_t *p = of;
    const char *who;
    return rm_cwd_used_by_others(p->calls->who, path, &who) != NULL;
}

// argv[0] is the program as `native` was given it (by name: its whole path), `path` the same resolved.
static const char *start(prog_t *p, shell_t *sh, const char *path, int argc, char *const *argv, uint32_t limit, bool by_name) {
    static char why_not[64];
    const char *why;
    if (!box_chip_ok(NULL))
        return "the chip's settings would let Non-secure code reach flash or OTP";
    why = core1_places_refusal(false);
    if (why)
        return why;
    const fs_cred_t *cred = files_cred_own(program_uid(sh));
    if (!cred)
        return "no credential record for this user: the board needs a restart";
    fs_err_t err = fs_open(&p->file, cred, path, FS_O_READ | FS_O_EXEC);
    if (err != FS_OK) {
        snprintf(why_not, sizeof why_not, "%s", fs_strerror(err));
        return why_not;
    }
    p->file_open = true;
    why = start_refusal(sh, by_name, &p->file, path);       // before anything of it is read, and before the warning: one answer
    if (why) {
        file_done(p);
        return why;
    }
    files_warn_untrusted(sh, "native", path);

    codeload_heads_t is;
    why = read_heads(&p->file, false, &is);
    uint32_t align, code = why ? 0 : load_code(is.head, is.more, fs_size(&p->file), &align), libs = 0;
    const uint32_t size = why ? 0 : own_size(p, &is, code);
    const bool runs_lines = !why && load_runs_lines(is.more);
    for (const prog_t *o = progs; runs_lines && !why && o < progs + PROGS; o++)
        if (o->task && o->cleans_until && o->starter_uid == shell_uid(sh))     // what it is about to remove would look finished
            why = "the one that was stopped is still cleaning up: try again in a second";
    if (code) {                         // first: what is left is the arena's
        codecopy_counts();
        why = codeload_begin(&p->load, &p->has[0], &p->file, path, &is, code, align, false, cred);
    }
#ifdef SOS_SHARED_LIBS
    if (!why && code)
        why = find_libs(p, cred, &is, &libs);
    if (p->libs)
        libs = (libs + LOAD_DESCS + 1023u) & ~1023u;        // the arena is whole KB, as own_size() has it
#endif
    if (why) {
        file_done(p);
        give_code(p);
        return why;
    }
    core1_mem_want_t want = { .tag = HEAP_NATIVE, .block = sizeof(native_task_t), .aside = sizeof(native_aside_t),
                              .arena = limit ? limit : size + libs, .pool = HEAP_POOL_PSRAM };
    const core1_mem_t *mem = NULL;
    core1_place_t *place = core1_place_take(&want);
    if (!place)
        why = core1_places_ending() ? "core 1 is still stopping a program: try again in a second" : no_memory(want.arena, code);
    if (!why) {
        p->place = place;
        core1_place_beside(place, give_code, p);
        mem = core1_place_memory(place);
        p->task = (native_task_t *)(void *)mem->block;
        memset(p->task, 0, sizeof *p->task);
        p->task->aside = p->aside = (native_aside_t *)(void *)mem->aside;
        why = prepare(p, sh, cred, mem, &is, argc, argv);
    }
    if (!why) {
        p->calls = heap_zalloc(HEAP_NATIVE, sizeof *p->calls);
        if (!p->calls)
            why = "out of memory";
        else if (!openfiles_begin(p->calls, &p->aside->paths, cred, sh->cwd))
            why = "path too long";
        else {
            p->calls->changes_of = p;
            p->calls->busy = somebody_works_in;
            p->calls->mark_paths = p->aside->marks;
            p->calls->changes = fs_cred_is_root(cred) ? notes_change : NULL;
            p->noted = 0;
        }
    }
    if (!why) {
        p->piece = p->piece_done = p->cleared = 0;
        p->load_error[0] = p->cut_why[0] = p->close_error[0] = '\0';
        p->runs_lines = runs_lines;
        p->cleans_until = 0;
        memset(&p->log_spare, 0, sizeof p->log_spare);
        p->left = 0;
        p->progress = (progline_t){ 0 };
        p->serving = p->asking = p->over_told = p->end_noted = p->had_screen = p->input = false;
        p->line_len = p->line_at = p->tail_len = p->last_len = p->stack_seen = 0;
        p->tail_ok = true;
        p->piped = shell_input_piped(sh);
        bool person = shell_has_terminal(sh) && !shell_output_piped(sh);
        // In the background its output has no terminal, but `fg` lets the person answer (input_step()): a
        // program that asks first whether it may, shows its question.
        p->task->tty[0] = !p->piped && (person || (((shell_in_background(sh) && !shell_output_piped(sh)) ||
                                                          shell_part_asks(sh)) && shell_session_terminal(sh)));
        p->task->tty[1] = person;
        p->task->tty[2] = person && !shell_errors_kept(sh);
        p->starter_uid = shell_uid(sh);
        snprintf(p->starter_name, sizeof p->starter_name, "%s", shell_user(sh));
        utf8_copy(p->desc, sizeof p->desc, path);
        p->name_at = (uint8_t)path_name_at(path, strlen(p->desc));
        p->owner = sh;
        p->meter = meter_enter(0, 0);   // the one entered: a script's line has none of its own
        p->gen = runid_next();
        p->job_line = shell_job_owner(sh);
        place->arg = p->task;
        place->frames = p->task->at.mem.data;       // with the gap: the fault handler takes no frame that the chip couldn't write
        place->doubles_kept = p->task->doubles;     // zeros: the whole task is
        if (p->load)
            codeload_go(p->load, p->gen);
        for (unsigned i = 0; p->libs && i < p->libs->n; i++)
            codeload_go(p->libs->lib[i].load, p->gen);
        why = box_regions_loading(&place->table, &p->task->at.mem)
                  ? core1_place_start(place, &(core1_place_job_t){ .kind = &native_kind, .name = short_name(p), .id = p->gen, .of = p })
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
        p->aside = NULL;
        p->place = NULL;
        if (place)
            core1_place_give(place);
        else
            give_code(p);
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

static bool load_failed(prog_t *p, const char *why) {
    snprintf(p->load_error, sizeof p->load_error, "%s", why);
    file_done(p);
    stop(p);
    return false;
}

static bool load_done(prog_t *p) {
    file_done(p);
    p->counted = codecopy_counts();             // now: one that isn't counted doesn't end for another either
    for (unsigned i = 0; p->counted && i < MODULES; i++)        // code of its own alone is in no list, and isn't counted
        if (p->has[i].part.part)
            codecopy_started(p->has[i].part.part);
    memcpy((void *)(uintptr_t)p->task->at.stack_top, p->args, p->args_len);
    heap_release(HEAP_NATIVE, p->args);
    p->args = NULL;
    __dmb();
    p->task->stage = NATIVE_LOADED;
    core1_place_news(p->place);
    return false;
}

// A step for the program or one of its libraries, whichever has something to do. One that waits for another start doesn't hold up
// the rest: two programs could wait for each other's libraries else, until both give up.
static bool load_apart(prog_t *p, uint8_t *buf, uint32_t room) {
    bool cleared = p->task->stage == NATIVE_READY, all = true;
    __dmb();
    for (unsigned i = 0; i < 1 + (p->libs ? p->libs->n : 0); i++) {
        const char *why;
        uint64_t due;
        lib_t *lib = i ? &p->libs->lib[i - 1] : NULL;
        bool *done = p->libs ? &p->libs->done[i] : NULL;
        if (done && *done)
            continue;
        codeload_step_t is = codeload_step(lib ? lib->load : p->load, lib ? &lib->at : &p->task->at, buf, room,
                                           cleared, time_us_64(), &due, &why);
        if (is == CODELOAD_MORE)
            return true;
        if (is == CODELOAD_FAILED)
#ifdef SOS_SHARED_LIBS
            return load_failed(p, lib ? of_lib(lib->name, why) : why);
#else
            return load_failed(p, why);
#endif
        if (is == CODELOAD_LATER && due != UINT64_MAX)
            loop_due(due);
        all = all && is == CODELOAD_DONE;
        if (done)
            *done = is == CODELOAD_DONE;
    }
    if (!all)
        return false;
    // The layout again, now that it is known where all code lies. Core 1 waits, and looks at it after NATIVE_LOADED.
    const char *why = lay_out(p, p->task->at.mem.data, p->args_len);
    if (!why && p->task->at.heap > p->task->cleared)
        why = "its data don't lie where they were to (a bug)";       // never: only addresses of code depend on where it is
    return why ? load_failed(p, why) : load_done(p);
}

// One step of the loading: core 1 has cleared the memory and waits. False: it is over, the file is bad, or it has to wait.
static bool load_part(prog_t *p, uint8_t *buf, uint32_t room) {
    if (p->load)
        return load_apart(p, buf, room);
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
        // Up to the next multiple of what is read at once: from there on it is whole blocks, by one card command.
        uint32_t n = room - (part->from + p->piece_done) % room;
        if (n > part->len - p->piece_done)
            n = part->len - p->piece_done;
        if (!read_at(&p->file, part->from + p->piece_done, buf, n))
            return load_failed(p, "the file can't be read, or was cut short");
        memcpy(arena + (part->to - l->mem.code.start) + p->piece_done, buf, n);
        p->piece_done += n;
        return true;
    }
    return load_done(p);
}

static void load_step(prog_t *p) {
    uint64_t began = time_us_64();
    // For this pass only: nobody has it while a start waits, and no end of one has to give it back.
    uint8_t *large = heap_admits(LOAD_ROOM + heap_reserve() + LOAD_LEAVES) ? heap_alloc(HEAP_NATIVE, LOAD_ROOM) : NULL;
    while (load_part(p, large ? large : p->aside->data, large ? LOAD_ROOM : sizeof p->aside->data))
        if (time_us_64() - began >= LOAD_US) {
            loop_due_now();
            break;
        }
    heap_release(HEAP_NATIVE, large);
}

// --- the time its calls take (test builds, `load polls`) --------------------------------------------------

#ifdef SOS_TEST_COMMANDS
static const char *call_name(prog_t *p) {
    static const char *const names[] = {
        [SOS_CALL_OPEN] = "open", [SOS_CALL_CLOSE] = "close", [SOS_CALL_READ] = "read", [SOS_CALL_WRITE] = "write",
        [SOS_CALL_LSEEK] = "lseek", [SOS_CALL_FSTAT] = "fstat", [SOS_CALL_STAT] = "stat", [SOS_CALL_ACCESS] = "access",
        [SOS_CALL_UNLINK] = "unlink", [SOS_CALL_RENAME] = "rename", [SOS_CALL_MKDIR] = "mkdir",
        [SOS_CALL_RMDIR] = "rmdir", [SOS_CALL_CHMOD] = "chmod", [SOS_CALL_FSYNC] = "fsync",
        [SOS_CALL_UTIMENS] = "utimens", [SOS_CALL_FSETATTR] = "fsetattr",
        [SOS_CALL_KEEP] = "keep", [SOS_CALL_RENAME_AS] = "rename as", [SOS_CALL_SETATTR_IF] = "setattr if",
        [SOS_CALL_UNLINK_IF] = "unlink if", [SOS_CALL_TAKE_PERM] = "take perm",
        [SOS_CALL_MKDIR_STAT] = "mkdir stat", [SOS_CALL_PROGRESS] = "progress",
        [SOS_CALL_OPENDIR] = "opendir", [SOS_CALL_READDIR] = "readdir", [SOS_CALL_CLOSEDIR] = "closedir",
        [SOS_CALL_GETCWD] = "getcwd", [SOS_CALL_TIME] = "time", [SOS_CALL_SCREEN_OPEN] = "screen open",
        [SOS_CALL_SCREEN_DRAW] = "screen draw", [SOS_CALL_SCREEN_KEY] = "screen key",
        [SOS_CALL_SCREEN_CLOSE] = "screen close", [SOS_CALL_CONNECT] = "connect", [SOS_CALL_START_TLS] = "start tls",
        [SOS_CALL_CONN_INFO] = "conn info", [SOS_CALL_POLL] = "poll", [SOS_CALL_SECRET_SEND] = "secret send",
        [SOS_CALL_RANDOM] = "random", [SOS_CALL_RANDOM_KEY] = "random key",
        [SOS_CALL_RUN] = "run", [SOS_CALL_RUN_INFO] = "run info", [SOS_CALL_LOG] = "log",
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

// Its wait, and not core 0's work: for a key, a connection, a person's line.
static bool waits_itself(const prog_t *p) {
    return p->req.number == SOS_CALL_POLL || p->req.number == SOS_CALL_SCREEN_KEY ||
           (p->req.number == SOS_CALL_READ && p->req.arg[0] == 0);
}

static void served_begins(prog_t *p) {
    p->served_from = waits_itself(p) ? 0 : time_us_64();
}

static void served_ends(prog_t *p) {
    if (p->served_from)
        p->served_us += time_us_64() - p->served_from;
    p->served_from = 0;
}

static void answered(prog_t *p, int32_t value, uint32_t len) {
    look_ends(p, true);
    p->task->ans = (openfiles_ans_t){ .value = value, .len = len };
    served_ends(p);
    p->serving = false;
    __dmb();
    p->task->mail = NATIVE_ANSWERED;
    core1_place_news(p->place);
}

static bool reads_input(const prog_t *p) {
    return p->serving && p->req.number == SOS_CALL_READ && p->req.arg[0] == 0;
}

// What is left of the line typed; false: nothing.
static bool from_line(prog_t *p) {
    uint32_t n = p->line_len - p->line_at;
    if (!n)
        return false;
    if (n > p->req.arg[1])
        n = p->req.arg[1];
    memcpy(p->aside->data, p->aside->line + p->line_at, n);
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

static bool shows_progress(const prog_t *p) {
    return p->serving && p->req.number == SOS_CALL_PROGRESS;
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
    else if (line_goes_through(p))      // its output would be under the screen
        answered(p, -SOS_EBUSY, 0);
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
    if (p->req.number == SOS_CALL_RANDOM || p->req.number == SOS_CALL_RANDOM_KEY) {
        uint32_t n = p->req.arg[0] < SOS_RANDOM_MAX ? p->req.arg[0] : SOS_RANDOM_MAX;
        bool ok = (p->req.number == SOS_CALL_RANDOM || !health_keys_ready(HEALTH_GATE_KEYS)) && random_bytes(NULL, p->aside->data, n);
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
            p->conns->root = shell_user_is_root(p->starter_uid);
        }
    }
    if (!p->conns) {
        answered(p, p->req.number == SOS_CALL_CONNECT || p->req.number == SOS_CALL_POLL ? -SOS_ENOMEM : -SOS_EBADF, 0);
        return true;
    }
    p->conns->input = !p->piped ? PROGCONN_NO_PIPE : p->input ? PROGCONN_INPUT : PROGCONN_NO_INPUT;
    p->conns->keys = !taskscreen_is_open(job_of(p)) ? PROGCONN_NO_SCREEN : taskscreen_has_keys(job_of(p)) ? PROGCONN_KEYS : PROGCONN_NO_KEYS;
    p->conns->line = !p->run || !p->run->open ? PROGCONN_NO_LINE : p->run->sh ? PROGCONN_LINE_RUNS : PROGCONN_LINE_OVER;
    openfiles_ans_t ans;
    uint64_t due;
    if (progconn_serve(p->conns, &p->req, p->aside->data, time_us_64(), &ans, &due))
        answered(p, ans.value, ans.len);
    else if (due != UINT64_MAX)
        loop_due(due);                  // or the network wakes the loop
    return true;
}

// A command line (progrun.h). It starts in the step of the shell's job that the program's screen is: run_beside(); one that goes through
// in the step of its own: through_step().
static bool asks_run(const prog_t *p) {
    return p->serving && p->req.number == SOS_CALL_RUN;
}

static bool asks_through(const prog_t *p) {
    return asks_run(p) && progrun_wants_through(p->aside->data, p->req.len);
}

static void serve_run(prog_t *p) {
    if (!p->runs_lines)
        answered(p, -SOS_EACCES, 0);
    else if (p->owner && asks_through(p))
        taskscreen_is_open(job_of(p)) ? answered(p, -SOS_EBUSY, 0) : loop_due_now();
    else if (!p->owner || !taskscreen_is_open(job_of(p)))
        answered(p, -SOS_ENOTTY, 0);
    else if (p->piped)                  // the shell's line has the commands before it
        answered(p, -SOS_EBUSY, 0);
    else
        loop_due_now();
}

// The other calls on it; false: none of them.
static bool serve_line(prog_t *p) {
    uint32_t len = 0;
    int32_t is;
    if (p->req.number != SOS_CALL_RUN_INFO && p->req.number != SOS_CALL_READ && p->req.number != SOS_CALL_CLOSE)
        return false;
    if (p->req.arg[0] != SOS_RUN_HANDLE) {
        if (p->req.number == SOS_CALL_RUN_INFO)
            answered(p, -SOS_EBADF, 0);
        return p->req.number == SOS_CALL_RUN_INFO;
    }
    if (p->req.number == SOS_CALL_RUN_INFO) {
        is = progrun_info(p->run, p->req.arg[1], p->aside->data, &len);
    } else if (p->req.number == SOS_CALL_READ) {
        is = progrun_read(p->run, p->req.arg[1], p->aside->data, &len);
    } else if (!p->run || !p->run->open) {
        is = -SOS_EBADF;
    } else if (line_goes_through(p)) {
        is = -SOS_EBUSY;                // it ends by itself, or with the program
    } else {
        line_ends(p);
        p->run->open = false;
        is = 0;
    }
    answered(p, is, len);
    return true;
}

#define LEFT_PIECE 80                   // what LOG_LINE_MAX leaves beside the time and the words

// Its entry in the log (SOS_CALL_LOG). Root's programs speak where root's changes are; what another user's says can't look like one.
static void serve_log(prog_t *p) {
    static log_spare_t users;           // one limit for all users: a program that is started again and again is no way around it
    const bool root = shell_user_is_root(p->starter_uid);
    const char *name = short_name(p);
    char raw[SOS_LOG_TEXT + 1], text[SOS_LOG_TEXT + 1];
    unsigned left_out;
    memcpy(raw, p->aside->data, p->req.len);       // at most SOS_LOG_TEXT (run_call.c)
    raw[p->req.len] = '\0';
    termtext_line(text, sizeof text, raw);
    const bool may = log_spare_take(root ? &p->log_spare : &users, time_us_64(), &left_out);
    if (left_out && may)
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "programs: %u entries were left out before this", left_out);
    else if (left_out)
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s's %.24s: many entries: most are left out here from now on", p->starter_name, name);
    if (may && root && p->owner)
        shell_log_change_as(p->owner, p->starter_uid, "%.24s: %s", name, text);
    else if (may && root)
        record_change(p->run ? p->run->by : p->starter_name, "%.24s: %s", name, text);
    // Whose it is comes first, where a long text can't push it out of the line; and that goes on in the next.
    for (const char *s = text; may && !root && (*s || s == text); s += strnlen(s, LEFT_PIECE)) {
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s's %.24s: %s%.*s", p->starter_name, name, s == text ? "" : "...", LEFT_PIECE, s);
        if (!*s)
            break;
    }
    answered(p, may ? 0 : -SOS_EAGAIN, 0);
}

static void conns_end(prog_t *p) {
    if (p->conns)
        progconn_end(p->conns);
    heap_release(HEAP_NATIVE, p->conns);
    p->conns = NULL;
}

// The calls that aren't about files. A read of the input that has to wait is left to job_step().
static bool serve_own(prog_t *p) {
    if (serve_line(p))
        return true;
    switch (p->req.number) {
    case SOS_CALL_READ:
        if (!reads_input(p))
            return false;
        if (!p->owner)
            answered(p, 0, 0);             // it cleans up: nobody is there
        else if (line_goes_through(p) || (!p->piped && taskscreen_is_open(job_of(p))))
            answered(p, -SOS_EBUSY, 0);    // its question would be between the line's words, or under the screen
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
    case SOS_CALL_PROGRESS:             // job_step() draws it, behind what it printed before
        if (p->req.len > SOS_PROGRESS_MAX || p->req.arg[0] > p->req.len)
            answered(p, -SOS_EINVAL, 0);
        else if (taskscreen_is_open(job_of(p)))
            answered(p, -SOS_EBUSY, 0);
        else if (!p->owner)
            answered(p, -SOS_ENOTTY, 0);
        else
            loop_due_now();
        return true;
    case SOS_CALL_RUN:
        serve_run(p);
        return true;
    case SOS_CALL_LOG:
        serve_log(p);
        return true;
    case SOS_CALL_GETCWD: {
        uint32_t n = (uint32_t)strlen(p->calls->paths->cwd) + 1;
        if (n > p->req.arg[0]) {
            answered(p, -SOS_ERANGE, 0);
            return true;
        }
        memcpy(p->aside->data, p->calls->paths->cwd, n);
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
        memcpy(p->aside->data, &us, sizeof us);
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
        served_begins(p);
        if (serve_own(p))
            return;
    }
    if (reads_input(p)) {
        if (!p->owner)
            answered(p, 0, 0);          // (it waited when its person left)
        return;
    }
    if (asks_screen(p)) {
        serve_screen(p);
        return;
    }
    if (asks_run(p)) {
        serve_run(p);
        return;
    }
    if (shows_progress(p)) {            // job_step()'s, which may not come for a while: the terminal has no room
        if (!p->owner)
            answered(p, -SOS_ENOTTY, 0);
        return;
    }
    if (serve_conns(p))
        return;
    openfiles_ans_t ans;
    if (!openfiles_serve(p->calls, &p->req, p->aside->data, &ans)) {
        loop_due_now();                 // a write behind a gap: some of it per pass
        return;
    }
    look_ends(p, true);
    p->task->ans = ans;
    served_ends(p);
    p->serving = false;
    __dmb();
    p->task->mail = NATIVE_ANSWERED;
    core1_place_news(p->place);
}

// The program's call, if it has made one. It waits meanwhile, so `data` is core 0's.
static void serve(prog_t *p) {
    if (!p->serving && p->task->mail != NATIVE_ASKED)
        return;
    look_begins(p);
    serve_now(p);
    if (asks_screen(p) || reads_input(p) || shows_progress(p) || asks_run(p))
        look_dropped(p);
    look_ends(p, false);
}

// Core 1 is done with the program. What that left open is closed, one per pass; true when nothing is.
static bool files_closed(prog_t *p) {
    fs_err_t err;
    conns_end(p);
    if (!openfiles_close_one(p->calls, &err))
        return true;
    if (p->calls->left) {
        for (int i = 0; i < OPENFILES_MARKS; i++)
            p->left |= (uint8_t)((p->calls->left == p->aside->marks[i]) << i);
    } else if (err != FS_OK && !p->close_error[0])
        snprintf(p->close_error, sizeof p->close_error, "a file it left open: %s", fs_strerror(err));
    loop_due_now();
    return false;
}

// What report() and the log say of its files.
static void say_files(prog_t *p, shell_t *sh) {
    if (p->close_error[0])
        shell_eprintf(sh, "native: %s: %s\n", p->desc, p->close_error);
    for (int i = 0; i < OPENFILES_MARKS; i++) {
        if (!(p->left >> i & 1))
            continue;
        char *name = (char *)p->aside->data;    // nobody's any more
        termtext_line(name, OPENFILES_PATH - 1, p->aside->marks[i]);
        shell_eprintf(sh, "native: %s: ", p->desc);     // in pieces: the path alone may be longer than it takes
        shell_ewrite(sh, name, strlen(name));
        shell_eprintf(sh, " is left (remove it)\n");
    }
}


// The end without the shell's job: what report() would have said of its files goes to the log.
static void finish_unseen(prog_t *p) {
    if (p->close_error[0])
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "native: %s: %s", p->desc, p->close_error);
    for (int i = 0; i < OPENFILES_MARKS; i++)   // a long path in several lines, as one is cut (LOG_LINE_MAX)
        for (const char *s = p->aside->marks[i]; (p->left >> i & 1) && *s; s += strnlen(s, LEFT_PIECE))
            log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "native: %.24s: left, remove it: %s%.*s", p->desc, s == p->aside->marks[i] ? "" : "...", LEFT_PIECE, s);
    if (p->owner)
        progline_clear(&p->progress, p->owner);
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
        leaves_stopped(p);
    }
    if (runs(p)) {
        if (p->file_open && !stopping(p)) {
            __dmb();
            if (p->task->stage == NATIVE_READY || p->load)      // code apart isn't core 1's to clear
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
        if (p->cleans_until && !stopping(p)) {
            if (time_us_64() >= p->cleans_until)
                stop(p);
            else
                loop_due(p->cleans_until);
        }
        if (!p->owner) {
            p->task->tail = p->task->head;    // nobody to show it to
            core1_place_news(p->place);
        }
        return;
    }
    note_end(p);
    if (!files_closed(p))
        return;
    // Ended while its shell waited for a line (`kill`): no step runs there to notice it.
    if (p->asking && p->owner) {
        shell_t *sh = p->owner;
        shell_hide_input(sh);
        shell_question_drop_by(sh, input_answer, job_of(p));
        p->asking = false;
        shell_eprintf(sh, "native: %s: %s\n", p->desc, p->cut_why[0] ? p->cut_why : "stopped ('kill')");
        say_files(p, sh);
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

// A program often asks for the next piece of a file as soon as it has this one. Without waiting for the next pass it gets it
// in this one, while nothing else wants the loop: a pass costs about 1 ms, which was up to a third of such a call's time.
#define FOLLOW_US      10000u           // from the poll's start: then the other polls have their turn. One more call may be under way
#define FOLLOW_QUIET_US 50000u          // not so long after a wake from outside: a transfer or an echo needs several passes, and they
                                        // would be longer, though each wake ends this (measured: uploads about 5 % slower)
#define FOLLOW_WAIT_US 300u             // for the next request: a program takes its 4 KB and asks again in less

static bool asks_file(const prog_t *p) {
    return p->task && !p->serving && p->task->mail == NATIVE_ASKED && runs(p) && !stopping(p) &&
           p->task->stage == NATIVE_LOADED && native_file_call(&p->task->req);
}

// The programs in turns, one call each, from `at` on. The wait is for a program on the other core; one on this core can't ask
// meanwhile, and would only lose FOLLOW_WAIT_US here.
static void serve_following(unsigned at, uint64_t from) {
    uint64_t now = time_us_64(), answer = now;
    while (now - from < FOLLOW_US && now - answer < FOLLOW_WAIT_US && !loop_wanted(WAKE_FILE_CALL, now)) {
        loop_take(WAKE_FILE_CALL);      // before the look: a request after it sets the bit again
        unsigned i = 0;
        while (i < PROGS && !asks_file(&progs[(at + i) % PROGS]))
            i++;
        if (i < PROGS) {
            at = (at + i) % PROGS;
            prog_t *p = &progs[at++];
            meter_id_t was = meter_enter(p->meter, now);
            serve(p);
            answer = time_us_64();
            meter_leave(was, answer);
        }
        now = time_us_64();
    }
    for (const prog_t *p = progs; p < progs + PROGS; p++)
        if (asks_file(p))
            loop_wake(WAKE_FILE_CALL);  // its bit may be taken already
}

// One request of each, and each time another one is first; then the files' that follow.
void native_poll(void) {
    static unsigned first;
    static uint64_t quiet_from;
    const uint64_t from = time_us_64();
    if (loop_woken_by(WAKE_OUTSIDE))
        quiet_from = from + FOLLOW_QUIET_US;
    bool served = false;
    first = (first + 1) % PROGS;
    for (unsigned i = 0; i < PROGS; i++) {
        prog_t *p = &progs[(first + i) % PROGS];
        if (!p->task)
            continue;
        const bool asks = asks_file(p);
        meter_id_t was = meter_enter(p->meter, time_us_64());
        poll_task(p);
        meter_leave(was, time_us_64());
        served |= asks && !p->serving;
    }
    if (served && from >= quiet_from)
        serve_following(first, from);
    loop_rest_follows();                // the copy below counts as what comes after
    codecopy_poll();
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
    if (left)
        progline_clear(&p->progress, sh);
    while (left) {
        const bool err = p->task->err;              // the same for all of `left`
        int space = (err ? shell_ewrite_space(sh) : shell_write_space(sh)) / 2;     // room for "\n" -> "\r\n"
        if (space <= 0)
            return;
        uint32_t from = p->task->tail % NATIVE_OUT, n = left;
        if (n > NATIVE_OUT - from)
            n = NATIVE_OUT - from;
        if (n > (uint32_t)space)
            n = (uint32_t)space;
        (err ? shell_ewrite : shell_write)(sh, p->aside->out + from, n);
        note_tail(p, p->aside->out + from, n);
        __dmb();
        p->task->tail += n;
        left -= n;
        core1_place_news(p->place);                        // core 1 may wait for room
    }
    if (out_waiting(p))
        loop_due_now();
}

#ifdef SOS_SHARED_LIBS
// Why link_fix() didn't get to its end. Core 1 left the name in the record (run_core1.c); it is the file's, so it is shown as text.
static const char *link_error(const prog_t *p) {
    char name[NATIVE_NAME];
    if (p->task->end == NATIVE_NO_ROOM)
        return "the program needs more memory";
    termtext_line(name, sizeof name - 1, (const char *)p->aside->data);
    snprintf(said, sizeof said, "%s '%s', which the installed libraries don't have: update them", p->task->module ? "a library of it needs" : "it needs", name);
    return said;
}
#endif

static void report(prog_t *p, shell_t *sh) {
    progline_clear(&p->progress, sh);
    say_files(p, sh);
    if (p->close_error[0] || p->left)
        shell_job_failed(sh);
    if (p->cut_why[0]) {
        shell_eprintf(sh, "native: %s\n", p->cut_why);
    } else if (p->load_error[0]) {
        shell_eprintf(sh, "native: %s: %s\n", p->desc, p->load_error);
    } else if (p->task->end == NATIVE_EXITED) {
        if (p->task->status && p->task->output_cut)
            shell_job_failed(sh);
        else if (p->task->status)               // it ran to its own end
            shell_job_failed_whole(sh);
        if (p->task->status == 130 && p->had_screen)    // as a program ends that answers a Ctrl-C by it
            shell_drop_rest(sh);
        return;
    } else {
        shell_eprintf(sh, "native: %s: %s\n", p->desc,
                      p->task->end == NATIVE_STOPPED   ? "stopped"
#ifdef SOS_SHARED_LIBS
                      : p->task->end == NATIVE_MISSING || p->task->end == NATIVE_NO_ROOM ? link_error(p)
                      : p->task->end == NATIVE_DAMAGED && p->task->module ? "a library of it is damaged"
#endif
                      : p->task->end == NATIVE_DAMAGED ? "the program file is damaged"
                      : p->task->end == NATIVE_NOT_OUR_TWO ? LOAD_NOT_OUR_TWO
                      : p->task->end == NATIVE_BAD_CHIP
                          ? "core 1's security settings aren't as SOS expects: not started"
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
        memmove(p->aside->last, p->aside->last + (p->last_len - keep), keep);
        p->last_len = keep;
    }
    for (uint32_t i = 0; i < take; i++)
        p->aside->last[p->last_len++] = p->aside->out[(p->task->tail + (n - take) + i) % NATIVE_OUT];
    if (n) {
        __dmb();
        p->task->tail += n;
        core1_place_news(p->place);                        // core 1 may wait for room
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
                             .data = p->aside->data };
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
    while (p->last_cut && from < p->last_len && ((unsigned char)p->aside->last[from] & 0xc0) == 0x80)
        from++;                         // the rest of a character whose start is gone
    shell_write(sh, p->aside->last + from, p->last_len - from);
    if (p->aside->last[p->last_len - 1] != '\n')
        shell_write(sh, "\n", 1);
}

static bool screen_then(shell_t *sh, void *arg, bool cancel) {
    prog_t *p = prog_of(arg);
    const bool line = shell_line_has_screen(sh);        // others run before it: they end with it, or go on
    if (!p)
        return line ? shell_line_goes_on(sh, cancel) : job_step(sh, arg, cancel);       // says so. A Ctrl-C may be the next program's
    int key = taskscreen_ended_by(arg);
    if (cancel || key) {
        if (key)
            shell_printf(sh, "^%c\n", key + '@');
        shell_drop_rest(sh);
        return line ? shell_line_goes_on(sh, true) : job_step(sh, arg, true);
    }
    if (p->words_due && p->last_len)
        show_last(p, sh);
    p->words_due = false;
    p->last_len = 0;
    p->last_cut = false;
    if (line)
        return shell_line_goes_on(sh, false);
    shell_run_job(sh, job_step, arg);
    return true;
}

// A wait on connections, keys and the pipe: poll_task() serves it in every pass, and a key's step here. A read of the pipe has
// screen_beside() for its next step.
static bool screen_waits(void *job) {
    const prog_t *p = prog_of(job);
    return p && p->serving && (p->req.number == SOS_CALL_POLL || reads_input(p));
}

static uint64_t screen_served_us(void *job) {
    const prog_t *p = prog_of(job);
    return p ? p->served_us + (p->served_from ? time_us_64() - p->served_from : 0) : 0;
}

// For its wait (SOS_POLL_INPUT): only here does the shell say which line it is.
static void look_at_pipe(prog_t *p, shell_t *sh) {
    const bool was = p->input;
    p->input = p->piped && shell_input_ready(sh);
    if (p->input && !was)
        loop_due_now();
}

static void read_pipe(prog_t *p, shell_t *sh) {
    uint32_t want = p->req.arg[1] < sizeof p->aside->data ? p->req.arg[1] : sizeof p->aside->data;
    int n = shell_read_in(sh, p->aside->data, want);
    if (n > 0)
        answered(p, n, (uint32_t)n);
    else if (n == SHELL_IN_END)
        answered(p, 0, 0);
    else if (n < 0)
        answered(p, -SOS_EIO, 0);      // what came is incomplete
    look_ends(p, false);
    look_at_pipe(p, sh);
}

// The command line that it runs: started or stepped in the step of its screen, whose shell that is and whose rights the line has.
// Whoever has the shell by then must be who started the program.
static uint64_t run_beside(prog_t *p) {
    shell_t *sh = p->owner;
    const bool under_way = p->run && p->run->sh;
    if (asks_run(p) && !p->piped && !asks_through(p)) {
        look_begins(p);
        if (!p->run)                    // the shell's words lie in it: read and written by core 0 alone
            p->run = heap_zalloc_in(HEAP_NATIVE, HEAP_BULK, sizeof *p->run);
        if (shell_output_piped(sh) || shell_in_background(sh) || sh->io->unattended)    // (no screen opens there)
            answered(p, -SOS_ENOTTY, 0);
        else if (shell_uid(sh) != p->starter_uid)
            answered(p, -SOS_EACCES, 0);
        else
            answered(p, p->run ? progrun_start(p->run, sh, short_name(p), p->calls->paths->cwd, p->aside->data, p->req.len) : -SOS_ENOMEM, 0);
        look_ends(p, false);
    }
    if (under_way && progrun_step(p->run)) {    // also beside a second request, which is refused
        loop_due_now();                 // for its wait
    }
    return p->run && p->run->sh ? FSHOST_NOW : FSHOST_NONE;
}

static void screen_ends(void *job) {
    prog_t *p = prog_of(job);           // gone already: so is its line
    if (p)
        line_ends(p);
}

// With its screen open its job is the screen's: the line it runs, the pipe's bytes, and a step of the commands before it.
static uint64_t screen_beside(void *job, uint32_t *wake_on) {
    prog_t *p = prog_of(job);
    if (!p || !p->owner)
        return FSHOST_NONE;
    if (!runs(p) || stopping(p)) {
        line_ends(p);                   // at once: the program may take a while yet
        return FSHOST_NONE;
    }
    if (!p->piped)
        return run_beside(p);
    if (reads_input(p)) {
        look_begins(p);
        read_pipe(p, p->owner);
    }
    uint64_t due = shell_line_feed(p->owner, wake_on);
    look_at_pipe(p, p->owner);
    return reads_input(p) && p->input ? FSHOST_NOW : due;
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
    .served_us = screen_served_us,
    .beside = screen_beside,
    .ends = screen_ends,
    .then = screen_then,
};

// Its request to open one: refused without a terminal of its own, or done once all it printed before is out. True:
// the job is the screen's now.
static bool screen_step(prog_t *p, shell_t *sh) {
    if (!asks_screen(p) || p->req.number != SOS_CALL_SCREEN_OPEN || taskscreen_is_open(job_of(p)) || !runs(p) ||
        stopping(p))
        return false;
    look_begins(p);
    if (shell_output_piped(sh) || shell_in_background(sh) || sh->io->unattended) {      // (cron's, ssh's command)
        answered(p, -SOS_ENOTTY, 0);
        return false;
    }
    if (out_waiting(p))
        return false;
    progline_clear(&p->progress, sh);
    p->last_len = 0;
    p->last_cut = p->words_due = false;
    if (p->piped)
        shell_line_screen(sh, true);
    if (taskscreen_start(sh, &screen_ops, job_of(p), "native"))
        return p->had_screen = true;
    if (p->piped)
        shell_line_screen(sh, false);
    answered(p, -SOS_ENOMEM, 0);
    return false;
}

// The program reads its input, and all it printed before is out. True: the question is the shell's now,
// and its answer starts the job again.
static bool input_step(prog_t *p, shell_t *sh) {
    look_begins(p);
    if (p->piped) {
        read_pipe(p, sh);
        return false;
    }
    if ((shell_output_piped(sh) && !shell_part_asks(sh)) || sh->io->unattended) {     // in a pipe, a line of a shell script, cron's: nobody to ask
        answered(p, 0, 0);
        return false;
    }
    // The shell draws the line again as it is edited, from its question on: that is what the program has
    // put in front of it, which is on the screen already.
    look_dropped(p);
    progline_clear(&p->progress, sh);
    p->tail[p->tail_len] = '\0';
    p->asking = true;
    bool person = shell_has_terminal(sh) || shell_in_background(sh) || shell_part_asks(sh);     // (then for `fg` to ask)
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
        leaves_stopped(p);              // native_poll() finishes up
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
            memcpy(p->aside->line, answer, p->line_len);
            p->aside->line[p->line_len++] = '\n';
            p->line_at = 0;
            from_line(p);
        }
    }
    shell_run_job(sh, job_step, job_of(p));
}

// The program's progress line, as a command's (shell/progline.h). The answer: in how many ms the next one would be drawn.
static void progress_step(prog_t *p, shell_t *sh) {
    progline_t *line = &p->progress;
    const uint32_t head = p->req.arg[0], n = p->req.len;
    if (!n) {
        progline_clear(line, sh);
        answered(p, 0, 0);
        return;
    }
    if (!line->on)
        progline_start(line, sh, true);
    if (!line->on) {
        answered(p, -SOS_ENOTTY, 0);
        return;
    }
    // Not over the start of a line that the program has printed.
    if (!p->tail_len && p->tail_ok && progline_due(line, sh)) {
        char text[2][SOS_PROGRESS_MAX + 1];
        memcpy(text[0], p->aside->data, head);
        memcpy(text[1], p->aside->data + head, n - head);
        text[0][head] = text[1][n - head] = '\0';
        for (int i = 0; i < 2; i++)
            termtext_line(text[i], SOS_PROGRESS_MAX, text[i]);
        progline_draw(line, sh, text[0], text[1]);
    }
    uint64_t since = time_us_64() - line->drawn_us;
    answered(p, since < PROGLINE_EVERY_US ? (int32_t)((PROGLINE_EVERY_US - since + 999) / 1000) : PROGLINE_EVERY_US / 1000, 0);
}

// By itself, not because somebody stopped it: 130 is how a program ends that answers a Ctrl-C.
static bool failed_by_itself(const prog_t *p) {
    const native_end_t end = p->task->end;
    return end == NATIVE_EXITED ? p->task->status != 0 && p->task->status != 130 : end == NATIVE_FAULTED || end == NATIVE_BAD_STACK;
}

typedef struct {
    uint32_t has, needs;                // its arena, and what that should have been; 0: nothing to say
    uint32_t code;                      // what its next start takes beside it, as nobody else has it in memory
    bool may;                           // who started it may say `native -m`
} refused_t;

static refused_t look_refused(const prog_t *p) {
    refused_t r = { .has = native_arena(&p->task->at), .needs = failed_by_itself(p) ? native_needed(&p->task->at, p->task->refused) : 0 };
    fs_err_t err;
    if (!r.needs)
        return r;
    for (unsigned i = 0; i < MODULES; i++) {
        const part_t *part = p->has[i].part.part;
        r.code += part ? (parts_users(part) < 2 ? part->bytes : 0) : p->has[i].bytes;
    }
    const fs_cred_t *who = files_cred_of(p->starter_uid);
    r.may = who && native_may_start(who, false, NULL, NULL, &err);
    return r;
}

// It failed, and had been refused memory: most likely that is why, and the person can give it more. Nobody can say that it will be
// enough. Once its memory is given back, as the next start would find it.
static void hint(shell_t *sh, const prog_t *p, const refused_t *r) {
    const unsigned long had = (r->has + 1023) / 1024, kb = (r->needs + 1023ul) / 1024, step = 256;
    if (r->needs == NATIVE_TOO_MUCH) {
        shell_eprintf(sh, "native: %s: was refused memory: it has %lu KB and asked for more than a program can have\n", p->desc, had);
        return;
    }
    const unsigned long give = (kb + step - 1) / step * step;       // at most the 8 MB that r->needs is at most
    shell_eprintf(sh, "native: %s: was refused memory: it has %lu KB and asked for %lu KB", p->desc, had, kb);
    if (!arena_fits(give * 1024, 0))
        shell_eprintf(sh, ", which isn't free now\n");
    else if (!arena_fits(give * 1024, r->code))         // its code may find another place, or not
        shell_eprintf(sh, "\n");
    else if (r->may)
        shell_eprintf(sh, " (native -m %luK gives it more, or cc -heap-size=<bytes>)\n", give);
    else
        shell_eprintf(sh, " (root can give it more: native -m %luK)\n", give);
}

// A line that goes through is started, stepped and ended here alone: only in its job's step does the shell say whose line it is.
// False: the program's record has gone meanwhile.
static bool through_step(prog_t *p, shell_t *sh, void *job) {
    const bool under_way = line_goes_through(p);
    if (!under_way && (!asks_through(p) || !runs(p) || stopping(p) || out_waiting(p) || taskscreen_is_open(job)))
        return true;
    if (!p->run)
        p->run = heap_zalloc_in(HEAP_NATIVE, HEAP_BULK, sizeof *p->run);
    progrun_t *r = p->run;
    if (!r) {
        answered(p, -SOS_ENOMEM, 0);
        return true;
    }
    r->in_step = true;
    if (under_way) {
        if (asks_through(p) && runs(p) && !stopping(p))
            answered(p, -SOS_EBUSY, 0); // one at a time
        if (!runs(p) || stopping(p))
            progrun_end(r);
        else if (progrun_step(r))
            loop_due_now();             // for its wait
    } else {
        progline_clear(&p->progress, sh);
        const int32_t is = shell_uid(sh) != p->starter_uid ? -SOS_EACCES
                         : progrun_start(r, sh, short_name(p), p->calls->paths->cwd, p->aside->data, p->req.len);
        if (prog_of(job) == p)
            answered(p, is, 0);
    }
    if (prog_of(job) != p)
        return false;
    r->in_step = false;
    // Not for as long as the line's wait, an hour's `sleep`: `kill` and the program's own end are noticed here.
    const uint64_t soon = time_us_64() + THROUGH_LOOK_US;
    if (line_goes_through(p) && sh->job.wait.at > soon)
        sh->job.wait.at = soon;
    return true;
}

static bool job_step(shell_t *sh, void *arg, bool cancel) {
    prog_t *p = prog_of(arg);
    if (!p) {
        end_left_line(arg);
        if (!cancel) {
            shell_eprintf(sh, "native: the program was stopped ('kill')\n");
            shell_job_failed(sh);
        }
        return false;
    }
    if (cancel) {                       // Ctrl-C, or the session ended: native_poll() finishes up
        if (p->run)
            p->run->in_step = true;
        leaves_stopped(p);
        if (p->run)
            p->run->in_step = false;
        return false;
    }
    drain(p, sh);
    look_at_pipe(p, sh);
    if (!through_step(p, sh, arg))
        return false;
    if (screen_step(p, sh))
        return true;
    if (shows_progress(p) && runs(p) && !stopping(p) && !out_waiting(p))
        progress_step(p, sh);
    if (reads_input(p) && runs(p) && !stopping(p) && !out_waiting(p) && input_step(p, sh))
        return false;
    if (runs(p) || out_waiting(p) || !files_closed(p))
        return true;
    note_end(p);
    report(p, sh);
    const refused_t r = look_refused(p);
    if (p->run)
        p->run->in_step = true;         // the program may have ended since through_step(): its line ends here
    finish(p);
    if (r.needs)
        hint(sh, p, &r);
    return false;
}

void native_forget(shell_t *sh) {
    for (progrun_t **at = &left_lines; *at;) {      // (its jobs were cancelled before, and ended them: a guard)
        progrun_t *r = *at;
        if (r->sh != sh) {
            at = &r->next;
            continue;
        }
        *at = r->next;
        progrun_free(r);
    }
    for (prog_t *p = progs; p < progs + PROGS; p++) {
        if (!p->task || !sh || p->owner != sh)
            continue;
        line_ends(p);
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
    return core1_places_on() && !core1_places_refusal(false);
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
    const bool by_name = sh->by_name;   // this command's, whatever becomes of it
    sh->by_name = false;
    prog_t *p = progs;
    while (p < progs + PROGS - 1 && (p->task || has_code(p)))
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
        shell_job_misused(sh);
        return;
    }
    if (!why) {
        path = heap_alloc(HEAP_NATIVE, sizeof sh->cwd);
        if (!path)
            why = "out of memory";
        else if (!path_resolve(sh->cwd, argv[at], path, sizeof sh->cwd))
            why = "path too long";
        else if (cron_refuses(sh, path))
            why = "refused";
        else
            why = start(p, sh, path, argc - at, argv + at, limit, by_name);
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
