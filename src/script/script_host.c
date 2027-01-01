// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a script on core 1, whatever its language (script_lang.h): the shell command, and the requests the script on core 1 makes
// (files on the SD card, log, time, HTTPS). Requests are answered from the main loop, one per
// pass, each a bounded amount of work, so the watchdog, SSH and the console keep going whatever
// the script does. The script's output goes to the shell that started it, as fast as that
// shell's channel takes it.

#include "script/script_host.h"
#include "script/script_mem.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "core/cardpaths.h"

#include "chat/chat.h"
#include "core/core1_statics.h"
#include "core/random.h"
#include "core/fault.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/memlimit.h"
#include "core/meter.h"
#include "core/settings.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/updrun.h"
#endif
#include "core/runid.h"
#include "core/utf8cut.h"
#include "core/wdog.h"
#include "edit/taskscreen.h"
#include "files/asdir.h"
#include "files/path.h"
#if SOS_HAVE_FILES                      // the card's files (serve_file()); autorun.lua
#include "cron/cron.h"
#include "cron/cron_port.h"
#include "files/files.h"
#include "files/samepath.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "script/script_held.h"
#endif
#if SOS_HAVE_FILES && (SOS_HAVE_LUA || SOS_HAVE_PYTHON)
#include "script/script_files.h"
#define SCRIPT_FILES 1                  // files a script keeps open
#else
#define SCRIPT_FILES 0
#endif
#include "lua/lua_lang.h"
#include "net/http.h"
#include "script/script_bridge.h"
#include "script/script_hash.h"
#include "script/script_health.h"
#include "script/script_http_ask.h"
#include "script/script_net.h"
#include "script/script_opts.h"
#include "script/script_rights.h"
#include "script/script_run.h"
#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"
#include "shell/termtext.h"
#include "shell/words.h"
#include "time/timesync.h"

#if !SCRIPT_IN_PIECE
script_told_t script_told_static;       // core 0's (script_bridge.h), which core 1 reads
#endif

// --- what core 0 knows of a script ----------------------------------------------------------------

#define JOBS SCRIPT_RUNS

// The large parts, from the heap while there is a script: 1.5 KB of each place's SRAM.
typedef struct {
    char desc[96];                      // what's running, for `ps` and its start and end
    uint8_t name_at, name_end;          // everybody's part of it: a file's name, or "lua -e" without the code
    // What its own log lines are tagged with: the script's path, or "lua -e" for code given
    // on the command line (its code would make a long, noisy prefix on every line). Core 1's place has it as the name.
    char tag[48];
    char input_prompt[SCRIPT_INPUT_PROMPT_MAX + 1];     // sos.input's: the shell's to redraw until it is answered
    char repl_pending[SCRIPT_LINE_MAX + 1];     // the prompt's line to hand over
    char bg_line[LOG_LINE_MAX + 1];     // a background script's line, until it is whole
#if SOS_HAVE_FILES
    char file_home[SHELL_PATH_MAX];     // to_file's
    // The file or directory it is reading, held open from one request to the next (script_held.h,
    // #517); let go by any other request and by finish().
    script_held_t held;
#endif
} job_more_t;

typedef struct {
    script_run_t run;                   // where it runs on core 1
    const script_lang_t *lang;          // the language of the script that runs, or ran last; NULL before the
                                        // first. Changed only in start_job(), once no script runs
    // Its memory's two parts (script_bridge.h), and what is in them. NULL: no script has them.
    script_told_t *told;
    script_own_t *own;
    script_job_t *job;
    script_ans_t *ans;
    script_req_t *req;
    script_left_t *left;
    uint32_t gen;                       // its number (script_host_start_bg()'s handle), which its shell jobs carry
    uint64_t start_us;
    // Who has it.
    shell_t *owner;                     // shell that started the script; NULL once it's gone
    const void *owner_line;             // shell_job_owner() of the owner's line, for `ps`
    meter_id_t meter;                   // that line's (core/meter.h); 0: none
    bool background;                    // started with `-b` or at boot: output to the log
    bool by_cron;                       // script_host_start_bg()
    // Who started it (permissions.md §8, §10), recorded at its start: `kill` and the path and
    // arguments `ps` shows are for them and root. The uid is kept, since `owner` goes with its shell; the
    // name is what `ps` says. One of root's schedule or the boot's is root's.
    uint16_t starter_uid;
    char starter_name[SHELL_USER_MAX + 1];
#if SOS_HAVE_FILES
    // Who it is to the file layer (permissions.md §8): its starter's record, root's too, taken from
    // files_cred_own() at the start and kept with the job, since a
    // `lua -b` script outlives its shell. A fixed record (files.c): `user del` turns a removed user's
    // into "nobody"'s. Every file call a request makes (core 1 asks, core 0 serves here,
    // docs/design/ext4.md §4.6 rule 9) is as this one, by cred_of().
    const fs_cred_t *cred;
    uint32_t noted_path;                // a hash of the protected path that was recorded (notes_change())
    uint8_t noted;                      // lines written of them, 2 at most
#endif
    job_more_t *more;                   // there from its start until core 1 has let go of it; NULL: no script
    // The words after its name, core 0's own copy for `ps`, freed when the script ends. What the script
    // reads (script_job.args, and script_job.code) is another copy, in its own block: it may write
    // there, so core 0 doesn't read that one again.
    char *args;

    // Its request.
    uint32_t taken;                     // the one in script_ans: its number
    bool unanswered;                    // ... and it has no answer yet
#if SOS_HAVE_FILES
    // The card a write's first chunk landed on (script_bridge.h, LR_WRITE_*). Not a Lua permission
    // (#415): the host's file service keeping one write on one card (#446).
    files_card_t write_card;
    // The file that write made (fs_file_id()): its appends, rename and removal are for it alone,
    // whatever the path names by then.
    fs_id_t write_id;
#endif
#if SCRIPT_FILES
    openfiles_t *files;                 // what it keeps open (script_files.h); NULL: nothing
#endif
    script_hash_t hash;                 // the hash it is computing
    http_req_t *http;                   // its web request, if any
    bool http_started;                  // the pending LR_HTTP_REQUEST has been started
    uint32_t http_held;                 // body bytes in the payload, of a piece not yet given
    uint64_t net_again_us;              // no network request starts before; 0: at once
    bool net_started;                   // script_net.c works on the request taken

    // Its input. A pipe comes into the script (`<command> | lua f`): sos.stdin reads it from
    // job_step(); else it's empty.
    bool stdin_piped;
    // sos.input (#1138): the script's question is with its shell (shell_ask_eof()) and no step of
    // the script's job runs until the answer starts one again (input_answer()).
    bool input_asked;
    bool input_over_told;               // it has had nil because the shell's input is over (#1155)

    // The interactive prompt.
    bool repl;                          // the owner is at the prompt (`lua` alone)
    bool repl_sent;                     // the line was handed over to core 1
    bool repl_reset_next;                       // drop the unfinished statement with the next line
    bool repl_more;                             // the statement continues: lang->more
    // Its own Up/Down and Ctrl-R history (shell_ask_history, #669): there while the prompt
    // is, wiped and freed with it in finish(); NULL if it couldn't be had (no history then).
    char *repl_hist;

    // What it puts in the log.
    log_quota_t quota;
    size_t bg_len;                      // of more->bg_line
#if SOS_HAVE_FILES
    // A user's scheduled script (script_host_start_bg() with a user): what it prints and logs goes to
    // the cron.log of their home, as them, not to the board's log (permissions.md §8.1). If that
    // can't be written it is said once in the log, and the lines go nowhere.
    bool to_file;
    bool file_failed;
    const fs_cred_t *file_cred;
#endif

    // Its end.
    bool stop_elsewhere;                // `kill` asked for it, until finish()
    bool was_cut;                       // script_host_cut() took it off core 1, until finish()
    uint64_t stop_free_at;              // when the script is freed; 0: core 1 isn't done yet
    // How the last background script here ended. Read only by script_host_bg_state() (cron's, card-only).
    uint32_t done_gen;
    script_bg_state_t done_state;
} job_t;

static job_t jobs[JOBS];
static size_t last_stack_peak, last_stack_size;     // the last script's own stack
static size_t last_float_peak;

// Who starts a script: the shell's user, or without a shell whom its caller names (script_by_t). Neither: nobody does, and
// start_job() refuses it.
static uint16_t starter(const shell_t *sh, const script_by_t *by) {
    return sh ? program_uid(sh) : by ? by->uid : SHELL_UID_NOBODY;
}

#if SOS_HAVE_FILES
// Is `by` what it says? A uid that was never set is no one's here, not root's.
static bool by_valid(const script_by_t *by) {
    switch (by->kind) {
    case SCRIPT_BY_BOOT:
    case SCRIPT_BY_ROOTS_SCHEDULE: return shell_user_is_root(by->uid);
    case SCRIPT_BY_USERS_ENTRY:
        return !shell_user_is_root(by->uid) && by->uid != SHELL_UID_NOBODY && config_user_name(settings(), by->uid);
    default: return false;
    }
}

// Does it run as root with nobody at it: the boot script, root's schedule, and a script that a line of its `sh` runs?
// What it runs must then be root's alone (permissions.md §8.1).
static bool roots_unattended(const shell_t *sh, const script_by_t *by) {
    return sh ? cron_is_runner(sh) && shell_is_root(sh) : by->kind != SCRIPT_BY_USERS_ENTRY;
}
#endif

// Has it root's rights? What the file layer goes by, for what isn't a file.
static bool is_roots(const job_t *j) {
#if SOS_HAVE_FILES
    return j->cred && fs_cred_is_root(j->cred);
#else
    return shell_user_is_root(j->starter_uid);
#endif
}

static void input_answer(shell_t *sh, char *answer, void *arg);
static const char *input_nobody(const job_t *j);
static const char *at_prompt(const job_t *j, const char *what);

// What a script puts in the log (sos.log, and a background script's output) goes in at most
// SCRIPT_LOG_PER_SEC lines a second; beyond that lines are counted and dropped, so a script
// logging in a loop doesn't push everything else (failed logins, warnings) out of the log
// history. Always the user facility, tagged with the script.
#define SCRIPT_LOG_PER_SEC 10

// A network request not answered yet is served again after this at the latest: its answer wakes
// the loop (WAKE_NET), its timeouts don't.
#define SCRIPT_NET_POLL_US 100000u

#if SOS_HAVE_FILES
static void job_file_line(job_t *j, const char *text) {
    char line[LOG_LINE_MAX + 64];
    snprintf(line, sizeof(line), "%s: %s", j->more->tag, text);
    const char *why = cron_port_user_log(j->file_cred, j->more->file_home, line);
    if (why && !j->file_failed) {
        j->file_failed = true;
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "%s: its output can't go to %s/" CRON_USER_LOG ": "
                "%s", j->more->tag, j->more->file_home, why);
    }
}
#endif

// One line of the script's, at `level`: the log's, or the user's file.
static void job_line(job_t *j, int level, const char *text) {
#if SOS_HAVE_FILES
    if (j->to_file) {
        job_file_line(j, text);
        return;
    }
#endif
    log_msg(SOS_LOG_USER | level, "%s: %s", j->more->tag, text);
}

static void script_log_dropped(job_t *j) {
    unsigned n = log_quota_dropped(&j->quota);
    if (n) {
        char text[64];
        snprintf(text, sizeof(text), "... %u lines dropped (more than %d a second)", n,
                 SCRIPT_LOG_PER_SEC);
        job_line(j, SOS_LOG_INFO, text);
    }
}

// One line from the script, if the rate limit lets it through.
static void script_log(job_t *j, int level, const char *text) {
    if (!log_quota_take(&j->quota, SCRIPT_LOG_PER_SEC))
        return;
    script_log_dropped(j);
    job_line(j, level, text);
}
// Of a job looked at only: the runner notes there how its script was ended, once.
static script_run_t *run_of(const job_t *j) {
    return (script_run_t *)(uintptr_t)&j->run;
}

// Where the script is: CORE1_IDLE while there is none of ours; else as core 1 has it
// (core/core1.h), from its start until finish() ends it. While files it left open are being closed it
// still runs, as far as anybody else is concerned.
static int job_state(const job_t *j) {
    int state = script_run_state(run_of(j));
#if SCRIPT_FILES
    if (state == CORE1_DONE && j->files)
        return CORE1_RUNNING;
#endif
    return state;
}

static bool job_over(const job_t *j) {  // its code has ended, whatever is still to be closed
    return script_run_state(run_of(j)) == CORE1_DONE;
}

static bool job_stopping(const job_t *j) {
    return script_run_stopping(&j->run);
}

// The script's shell jobs, its questions and its screen carry its number as their argument. `kill` can free the
// script while the shell's output is stalled and none of its jobs run (stop_release(), #1046): a
// job that then goes on must not take the next script, perhaps the same shell's, for its own.
static void *job_arg(const job_t *j) {
    return (void *)(uintptr_t)j->gen;
}

// The script with this number; NULL when it has gone.
static job_t *job_numbered(uint32_t gen) {
    for (job_t *j = jobs; j < jobs + JOBS; j++)
        if (j->gen == gen && job_state(j) != CORE1_IDLE)
            return j;
    return NULL;
}

static job_t *job_of(const void *arg) {
    return job_numbered((uint32_t)(uintptr_t)arg);
}

// The first that core 1 has, from `j` on; NULL: none.
static job_t *job_on_core1(job_t *j) {
    for (; j < jobs + JOBS; j++)
        if (job_state(j) != CORE1_IDLE)
            return j;
    return NULL;
}

// The end of a shell job whose script has gone: said to its shell, unless it is being cancelled. Without the
// language's name: what is known of the script may be the next one's by now.
static bool job_gone_say(shell_t *sh, const char *what, bool cancel) {
    if (!cancel) {
        shell_eprintf(sh, "the %s was stopped ('kill')\n", what);
        shell_job_failed(sh);
    }
    return false;
}

// Ask our script to stop (Ctrl-C, its shell gone, `kill`); nothing if core 1 runs none.
static void job_stop(job_t *j) {
    if (job_state(j) != CORE1_IDLE)
        script_run_stop(&j->run);
}

// `kill` (or its user's removal) was asked: once core 1 is done, what the script printed has
// this long to go out, then the script is freed without it (stop_release()).
#define STOP_OUTPUT_US 1000000u

static void job_stop_elsewhere(job_t *j) {
    j->stop_elsewhere = true;
    job_stop(j);
}

// The script may still act: its shell is there, or it runs in the background. A script whose
// shell has gone has been stopped and changes nothing more.
static bool script_alive(const job_t *j) {
    return j->owner || j->background;
}

// --- answering requests ----------------------------------------------------------------------

// Core 0's messages reach the script whole (#220). The longest are http_error()'s, bounded by
// HTTP_ERROR_MAX; the rest (the file layer's, paths, "interrupted") are shorter.
_Static_assert(sizeof(((script_ans_t *)0)->error) >= HTTP_ERROR_MAX, "script_ans.error must hold any HTTP error");

// A request that isn't answered at once (HTTP, the network) and that nobody waits for any more:
// what it holds is let go of. `given_up`: by the script, which still runs. Nothing to let go of: nothing.
static void req_let_go(job_t *j, bool given_up);

// The prompt's line, or its Tab, is with core 1.
static bool repl_busy(const job_t *j) {
    return j->job->repl_seq != j->left->repl_done;
}

// Is a request waiting? Its fields are core 0's own from the first look on (script_bridge.h).
static bool req_take(job_t *j) {
    if (!j->told)
        return false;                   // no script (drop_memory() left nothing to let go of)
    uint32_t seq = j->req->seq;
    if (seq == j->ans->seq || job_over(j)) {
        if (j->unanswered) {            // one taken up, whose answer nobody waits for any more
            j->taken = j->ans->seq;
            j->unanswered = false;
            req_let_go(j, !job_over(j));
        }
        return false;                   // (a script that is over waits for no answer)
    }
    if (seq == j->taken)
        return true;                    // taken up in an earlier pass
    __dmb();                            // the fields after their number, as core 1 wrote them (#518)
    j->ans->type = j->req->type;
    memcpy(j->ans->path, j->req->path, sizeof(j->req->path));
    j->ans->path[sizeof(j->req->path) - 1] = '\0';
    j->ans->offset = j->req->offset;
    j->ans->place = j->req->place;
    j->ans->arg = j->req->arg;
    j->ans->mark = j->req->mark;     // or the call, which is smaller
    j->ans->what_for = j->req->what_for;
    j->ans->len = j->req->len;
    if (j->unanswered)                  // one before it wasn't answered: this one is in its place
        req_let_go(j, true);
    j->taken = seq;
    j->unanswered = true;
    return true;
}

// It is answered: core 1 goes on.
static void req_done(job_t *j) {
    __dmb();
    j->ans->seq = j->taken;
    j->unanswered = false;
    script_run_news(&j->run);
}

// The payload as a string of core 0's own, in place of the path, which the caller has used: up to
// SCRIPT_REQ_PATH_MAX bytes, as much as any request's text is used of.
_Static_assert(SCRIPT_REQ_PATH_MAX >= SHELL_LINE_MAX && SCRIPT_REQ_PATH_MAX > LOG_LINE_MAX &&
               SCRIPT_REQ_PATH_MAX > SCRIPT_REBOOT_WHY_MAX, "req_text(j) holds a message, a line or a reason");
static const char *req_text(job_t *j) {
    memcpy(j->ans->path, j->job->data, sizeof(j->ans->path) - 1);
    j->ans->path[sizeof(j->ans->path) - 1] = '\0';
    return j->ans->path;
}

// Bytes in the output ring. Never more than it holds: after a head that can't be, its last bytes.
static uint32_t out_waiting(job_t *j) {
    uint32_t head = j->own->out_head, n = head - j->told->out_tail;
    if (n > SCRIPT_OUT_SIZE) {
        j->told->out_tail = head - SCRIPT_OUT_SIZE;
        n = SCRIPT_OUT_SIZE;
    }
    return n;
}

static void out_drop(job_t *j) {
    j->told->out_tail = j->own->out_head;
}

// Where a script runs is the first thing in its record.
_Static_assert(offsetof(job_t, run) == 0, "job_at()");
static job_t *job_at(script_run_t *r) {
    return r ? (job_t *)(void *)r : NULL;
}

// The script was taken off core 1. What it leaves is core 0's now, and holds whatever it had written: it gets the
// answer a script that failed leaves.
void script_host_cut(script_run_t *r, const char *why) {
    job_t *j = job_at(r);
    if (!j || !j->told)
        return;
    j->taken = j->req->seq;
    j->ans->seq = j->req->seq;                  // no request of its is answered any more: one
                                                      // taken up is let go of at the next look (req_take())
    j->was_cut = true;
    j->left->ok = false;
    j->left->mem_peak = 0;
    j->left->repl_done = j->job->repl_seq;
    j->left->repl_incomplete = 0;
    j->left->repl_names_len = 0;
    snprintf(j->left->error, sizeof(j->left->error), "%s", why);
}

// Why the script failed, once core 1 is done with it.
static const char *left_error(job_t *j) {
    j->left->error[sizeof(j->left->error) - 1] = '\0';
    return j->left->error;
}

static bool req_error(job_t *j, const char *msg) {
    snprintf(j->ans->error, sizeof(j->ans->error), "%s", msg);
    j->ans->result = -1;
    return false;
}

#if SOS_HAVE_FILES
// --- the card's files: what a script reads and lists, sos.copy, sos.hashfile, a download's file --

// Normalize the request's path and make sure the card is there.
static bool req_path(job_t *j, char *out) {
    if (!path_resolve("/", j->ans->path, out, SCRIPT_REQ_PATH_MAX))
        return req_error(j, "path too long");
    if (!sdcard_mount(NULL))
        return req_error(j, "no SD card");
    return true;
}

// Never NULL, which is no credential at all to the file layer: it would test nothing.
static const fs_cred_t *cred_of(const job_t *j) {
    return j->cred ? j->cred : &FS_USER;
}

// A script of root's is about to change `path`: recorded as a command's change is (files_note_change()), the first
// protected path and then once that there are more; a program's are in native/run_host.c.
static void notes_change(void *of, const char *path) {
    job_t *j = of;
    if (!fs_cred_is_root(cred_of(j)) || j->noted > 1 || !path_is_protected(path))
        return;
    uint32_t h = 2166136261u;
    for (const char *c = path; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    if (j->noted && j->noted_path == h)
        return;
    const char *more = j->noted++ ? "more protected paths: " : "";
    j->noted_path = h;
    shell_log_change_as(j->owner, SHELL_UID_ROOT, "%s: asks to change %s%.100s", j->more->tag, more, path);
}

// Whether the script may change what is at `path` is the file layer's to say, which tests each call as cred_of()
// (permissions.md §8). Here only: is its session still there?
static bool req_may_write(job_t *j, const char *path) {
    if (!script_alive(j))
        return req_error(j, "not allowed to change this path");
    notes_change(j, path);
    return true;
}

// A read or stat failure that means nothing is there: LR_READ and LR_STAT give
// SCRIPT_REQ_NOT_FOUND for it (a missing entry, a missing or file directory on the way, a name no
// card can hold).
static bool not_found(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR || err == FS_INVAL ||
           err == FS_NAMETOOLONG;
}

static void serve_read(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    size_t n = 0;
    if (!req_path(j, path)) {
        script_held_release(&j->more->held);
        return;
    }
    j->more->held.what_for = j->ans->what_for;
    int r = script_held_read_id(&j->more->held, path, j->ans->offset, files_card(), time_us_64(),
                             &j->ans->mark, j->job->data, SCRIPT_REQ_DATA, &n, &j->ans->mark);
    j->more->held.what_for = SCRIPT_READ_DATA;
    if (r == SCRIPT_HELD_CARD_CHANGED || r == FS_STALE) {     // the held handle's card, gone
        req_error(j, FILES_CARD_CHANGED);
        return;
    }
    if (r == SCRIPT_HELD_FILE_CHANGED) {
        req_error(j, "the file was replaced or cut while being read");
        return;
    }
    if (r == SCRIPT_HELD_UNTRUSTED) {
        char why[sizeof(j->ans->error)];
        snprintf(why, sizeof(why), "it %s: root's scripts don't load it", j->more->held.why);
        req_error(j, why);
        return;
    }
    if (r != FS_OK) {
        req_error(j, fs_strerror((fs_err_t)r));
        if (not_found((fs_err_t)r))
            j->ans->result = SCRIPT_REQ_NOT_FOUND;
        return;
    }
    j->ans->len = (uint32_t)n;
    j->ans->result = (int64_t)n;
}

static void serve_write(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    fs_file_t f;
    if (!req_path(j, path) || !req_may_write(j, path))
        return;
    if (j->ans->len > SCRIPT_REQ_DATA) {
        req_error(j, "too long");
        return;
    }
    // Not locked against its own script; and a file made in the held directory is let go of too
    // (#990: an open FatFs DIR didn't see its directory grow past the size it opened with).
    if ((j->more->held.kind != SCRIPT_HELD_NONE && !strcmp(j->more->held.path, path)) || script_held_is_child(&j->more->held, path))
        script_held_release(&j->more->held);
    if (j->ans->offset == LR_WRITE_MORE) {
        if (files_card_changed(j->write_card)) {
            req_error(j, FILES_CARD_CHANGED);
            return;
        }
    } else {
        j->write_card = files_card();
    }
    // A download's .part (LR_WRITE_NEW) is private until it takes its mode at the finish's rename
    // (permissions.md §5).
    bool more = j->ans->offset == LR_WRITE_MORE;
    unsigned mode = FS_O_WRITE |
                    (more ? FS_O_APPEND
                     : j->ans->offset == LR_WRITE_NEW ? FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE
                                                      : FS_O_CREATE | FS_O_TRUNC);
    fs_err_t err = fs_open(&f, cred_of(j), path, mode);
    if (err == FS_EXIST) {
        req_error(j, "exists (move or remove it)");
        return;
    }
    size_t n = 0;
    fs_id_t id;
    if (err == FS_OK && (err = fs_file_id(&f, &id)) != FS_OK)
        fs_close(&f);
    if (err == FS_OK && more && (id.ino != j->write_id.ino || id.gen != j->write_id.gen)) {
        fs_close(&f);
        req_error(j, "the file was moved or replaced while being written");
        return;
    }
    if (err == FS_OK) {
        j->write_id = id;
        fs_err_t we = fs_write(&f, j->job->data, j->ans->len, &n);
        fs_err_t ce = fs_close(&f);
        // A short write (FS_NOSPC) is said after the close's own result, as before.
        err = we == FS_NOSPC ? FS_OK : we;
        if (err == FS_OK)
            err = ce;
        if (err == FS_OK && n != j->ans->len)
            err = FS_NOSPC;                     // card full
    }
    if (err != FS_OK) {
        req_error(j, fs_strerror(err));
        return;
    }
    j->ans->result = (int64_t)n;
}

static void serve_list(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (!req_path(j, path)) {
        script_held_release(&j->more->held);
        return;
    }
    uint32_t used = 0;
    int64_t count = 0;
    int r = script_held_list(&j->more->held, path, &j->ans->place, &j->ans->arg, files_card(),
                          time_us_64(), j->job->data, SCRIPT_REQ_DATA, &used, &count);
    if (r == SCRIPT_HELD_CARD_CHANGED || r == FS_STALE) {     // the held handle's card, gone
        req_error(j, FILES_CARD_CHANGED);
        return;
    }
    if (r == SCRIPT_HELD_FILE_CHANGED) {
        req_error(j, "the directory was replaced while being read");
        return;
    }
    if (r != FS_OK) {
        req_error(j, fs_strerror((fs_err_t)r));
        return;
    }
    j->ans->len = used;
    j->ans->result = count;
}

// An lfs.dir loop ended (a break, an error, Ctrl-C): let go of its directory now, not after
// SCRIPT_HELD_IDLE_US, so the script can remove or rename it. Anything else held stays.
static void serve_dir_close(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (j->more->held.kind == SCRIPT_HELD_DIR && path_resolve("/", j->ans->path, path, sizeof(path)) &&
        !strcmp(path, j->more->held.path))
        script_held_release(&j->more->held);
}

// What a copy or a download wrote before it failed.
static void serve_remove(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (!req_path(j, path) || !req_may_write(j, path))
        return;
    if (files_card_changed(j->write_card)) {    // the name is another card's now (#446)
        req_error(j, FILES_CARD_CHANGED);
        return;
    }
    const char *other = files_not_made(cred_of(j), path, &j->write_id);
    if (other) {
        req_error(j, other);
        return;
    }
    fs_err_t err = fs_remove(cred_of(j), path);
    if (err != FS_OK)
        req_error(j, fs_strerror(err));
}

// What is at `path`, looked up as `who`: its size, time and kind in *st, or why not. Not inlined: the fs_stat_t
// (296 bytes) is in this frame only, not in serve_rename()'s or serve_stat()'s under their own
// work, nor in autorun_check()'s under the job's start.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  script_stat_t *st) {
    fs_stat_t fst;
    fs_err_t err = fs_stat(who, path, &fst);
    if (err == FS_OK)
        *st = (script_stat_t){ .size = fst.size, .time = fst.mtime.sec, .dir = fst.kind == FS_KIND_DIR,
                            .dated = true };
    return err;
}

// A download's .part put in place. A file at `to` is replaced, a directory not.
static void serve_rename(job_t *j) {
    char from[SCRIPT_REQ_PATH_MAX], to[SCRIPT_REQ_PATH_MAX];
    if (!req_path(j, from) || !req_may_write(j, from))
        return;
    if (!path_resolve("/", req_text(j), to, sizeof(to))) {
        req_error(j, "path too long");
        return;
    }
    if (!req_may_write(j, to))
        return;
    // One entry (the same path, or one inode under two names): the replacement would delete it (#492).
    samepath_t same = samepath_move(cred_of(j), from, to);
    const char *refused = samepath_refusal(same);
    if (refused) {
        req_error(j, refused);
        return;
    }
    // Only on the card its pieces went to (#446).
    if (files_card_changed(j->write_card)) {
        req_error(j, FILES_CARD_CHANGED);
        return;
    }
    const char *other = files_not_made(cred_of(j), from, &j->write_id);
    if (other) {
        req_error(j, other);
        return;
    }
    // The root is never in the way: f_stat() refused it, where fs_stat() gives a directory, and
    // the rename then says why it can't be done, as before.
    // The finished .part takes the mode of the file it replaces, or a new file's, before that file
    // goes (fs_take_mode()). Failing, the file at `to` stays and nothing is renamed: the script
    // gets the error. As the script, as every call here.
    fs_err_t err = fs_take_mode(cred_of(j), from, to, FS_MODE_FILE);
    if (err != FS_OK) {
        req_error(j, fs_strerror(err));
        return;
    }
    script_stat_t ts;
    if (strcmp(to, "/") && stat_at(cred_of(j), to, &ts) == FS_OK && ts.dir) {
        req_error(j, "a directory is in the way");
        return;
    }
    // In one step: whatever fails, the file at `to` stays.
    err = fs_rename(cred_of(j), from, to, FS_RENAME_REPLACE);
    if (err != FS_OK)
        req_error(j, fs_strerror(err));
}

// sos.copy's first question: do `from` and `to` name one entry (samepath.h)?
// Copying a file onto itself would truncate it (the first write creates `to` anew).
static void serve_same(job_t *j) {
    char from[SCRIPT_REQ_PATH_MAX], to[SCRIPT_REQ_PATH_MAX];
    if (!req_path(j, from))
        return;
    if (!path_resolve("/", req_text(j), to, sizeof(to))) {
        req_error(j, "path too long");
        return;
    }
    samepath_t same = samepath_move(cred_of(j), from, to);
    if (same == SAMEPATH_TOO_LONG) {
        req_error(j, "path too long");
        return;
    }
    j->ans->result = same == SAMEPATH_SAME;
}

// Python's import: size, kind and time; SCRIPT_REQ_NOT_FOUND if there's nothing at the path.
static void serve_stat(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (!req_path(j, path))
        return;
    script_stat_t st = {0};
    if (!strcmp(path, "/")) {                   // the root: a directory, no size or time
        st.dir = true;
    } else {
        // A directory's size and time as the card has them; a time of 0 is a date, 1970-01-01.
        fs_err_t err = stat_at(cred_of(j), path, &st);
        if (err != FS_OK) {
            req_error(j, fs_strerror(err));
            if (not_found(err))
                j->ans->result = SCRIPT_REQ_NOT_FOUND;
            else if (err == FS_ACCES)
                j->ans->result = SCRIPT_REQ_REFUSED;
            return;
        }
    }
    memcpy(j->job->data, &st, sizeof(st));
    j->ans->len = sizeof(st);
}

// sos.hashfile: one request reads and hashes for at most this long (sums.c's STEP_US).
#define HASH_FILE_STEP_US 20000

// sos.hashfile's step (SCRIPT_HASH_FILE): result the bytes hashed, 0 at the end.
static void serve_hash_file(job_t *j) {
    char path[SCRIPT_REQ_PATH_MAX];
    uint64_t got;
    if (!req_path(j, path)) {
        script_hash_drop(&j->hash);
        return;
    }
    const char *err = script_hash_file(&j->hash, cred_of(j), path, j->job->data, SCRIPT_REQ_DATA,
                                       HASH_FILE_STEP_US, &got);
    if (err)
        req_error(j, err);
    else
        j->ans->result = (int64_t)got;
}

// Before any request: the script has moved on from what it read, so what is held is let go of,
// except for:
// - LR_READ, LR_LIST: the reads that use it (another path lets go in script_held.c);
// - LR_WRITE: sos.copy writes each chunk it reads, and the file it reads stays held across
//   them; a write to that file, or one that makes an entry in the held directory, lets go
//   first, in serve_write();
// - LR_DIR_CLOSE, which lets go only of its own directory.
// Everything else lets go, so nothing that can make or grow an entry in a held directory
// runs while it is open (LR_RENAME either side, a script's own calls, and the rest), as an open
// exFAT DIR didn't see entries past the size it opened with (#990). Kept over ext4, whose listing in hash
// order may or may not show an entry made during it.
static void held_before(job_t *j) {
    if (j->ans->type != LR_READ && j->ans->type != LR_LIST && j->ans->type != LR_WRITE &&
        j->ans->type != LR_DIR_CLOSE)
        script_held_release(&j->more->held);
}

static void held_drop(job_t *j) { script_held_release(&j->more->held); }
// No script: the next one's credential is set at its start (start_job()).
static void cred_drop(job_t *j) {
    j->cred = NULL;
    j->more->held.who = NULL;
}
static void held_idle(job_t *j) {
    if (!j->more)
        return;
    script_held_idle(&j->more->held, time_us_64());
    if (j->more->held.open)
        loop_due(j->more->held.used_us + SCRIPT_HELD_IDLE_US);
}

#if SCRIPT_FILES
_Static_assert(SCRIPT_REQ_DATA == SOS_IO_MAX && sizeof(script_call_t) <= sizeof(script_file_mark_t),
               "a call's data is a request's, and req_take() copies all of it");

// LR_FILES. What the script was reading has been let go of (held_before()), so a file of its own isn't
// in the way. False: not finished.
static bool serve_call(job_t *j) {
    openfiles_req_t q = { .number = j->ans->call.number, .len = j->ans->len };
    memcpy(q.arg, j->ans->call.arg, sizeof(q.arg));
    // As req_may_write(): nothing is changed once nobody is there. The script is being stopped.
    if (!script_alive(j)) {
        req_error(j, "interrupted");
        return true;
    }
    openfiles_ans_t a;
    const char *why;
    if (!script_files_serve(&j->files, cred_of(j), &q, j->job->data, &a, &why, notes_change, j))
        return false;
    j->ans->len = a.len;
    if (a.value < 0) {
        req_error(j, why);
        j->ans->arg = (uint32_t)-a.value;
    } else {
        j->ans->result = a.value;
        j->ans->arg = a.end;
    }
    return true;
}

// Core 1 is done: what the script left open is closed, one a pass, before anybody hears of the end. A
// close that fails is the script's failure.
static void files_end(job_t *j) {
    if (!job_over(j) || !j->files)
        return;
    const char *why;
    if (script_files_close_one(&j->files, &why))
        loop_due_now();
    if (why && j->left->ok) {
        j->left->ok = false;
        snprintf(j->left->error, sizeof(j->left->error), "a file it left open: %s", why);
    }
}
#else
static bool serve_call(job_t *j) {
    (void)j;
    req_error(j, "unknown request");
    return true;
}

static void files_end(job_t *j) { (void)j; }
#endif

// A request about the card's files: answered, and true; false if it isn't one.
static bool serve_file(job_t *j) {
    switch (j->ans->type) {
    case LR_READ:   serve_read(j); break;
    case LR_WRITE:  serve_write(j); break;
    case LR_LIST:   serve_list(j); break;
    case LR_DIR_CLOSE: serve_dir_close(j); break;
    case LR_REMOVE: serve_remove(j); break;
    case LR_RENAME: serve_rename(j); break;
    case LR_STAT:   serve_stat(j); break;
    case LR_SAME:   serve_same(j); break;
    default:        return false;
    }
    return true;
}
#else
// No card on this board (build-targets.md §3): Lua has no `io` or `lfs` there (open_libs()), but
// `require`, sos.copy, sos.hashfile and a download's file still ask. Each request fails with
// SCRIPT_NO_CARD. sos.features().FILES says so up front.
static void serve_hash_file(job_t *j) {
    script_hash_drop(&j->hash);
    req_error(j, SCRIPT_NO_CARD);
}

static void held_before(job_t *j) { (void)j; }
static void held_drop(job_t *j) { (void)j; }
static void cred_drop(job_t *j) { (void)j; }
static void held_idle(job_t *j) { (void)j; }
static void files_end(job_t *j) { (void)j; }
static bool serve_call(job_t *j) {
    (void)j;
    req_error(j, SCRIPT_NO_CARD);
    return true;
}

static bool serve_file(job_t *j) {
    (void)j;
    switch (j->ans->type) {
    case LR_READ: case LR_WRITE: case LR_LIST: case LR_DIR_CLOSE: case LR_REMOVE:
    case LR_RENAME: case LR_STAT: case LR_SAME:
        req_error(j, SCRIPT_NO_CARD);
        return true;
    default:
        return false;
    }
}
#endif

// A refused sos.reboot() in the log: under the script's limit, since it can ask again and again.
static void __attribute__((format(printf, 2, 3))) reboot_refused(job_t *j, const char *fmt, ...) {
    if (!log_quota_take(&j->quota, SCRIPT_LOG_PER_SEC))
        return;
    char why[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "%s asked for a reboot%s", j->more->tag, why);
}

// sos.reboot([why]). Refused in the first SCRIPT_REBOOT_MIN_S after boot: a normal restart runs
// /var/lua/autorun.lua again (only a crash or watchdog reset skips it), so a script that
// reboots at once would otherwise loop. A script whose shell has gone changes nothing more, this included.
static void serve_reboot(job_t *j) {
    uint64_t up_s = time_us_64() / 1000000;
    if (!script_alive(j)) {
        req_error(j, "the script's session has ended");
        return;
    }
    if (!is_roots(j)) {
        req_error(j, "not allowed: only a script of root's may reboot");
        reboot_refused(j, ": refused, not root's");
        return;
    }
    if (up_s < SCRIPT_REBOOT_MIN_S) {
        char msg[sizeof(j->ans->error)];
        snprintf(msg, sizeof(msg), "refused: up %u s, reboot needs %u", (unsigned)up_s,
                 (unsigned)SCRIPT_REBOOT_MIN_S);
        req_error(j, msg);
        reboot_refused(j, " after %u s up: refused", (unsigned)up_s);
        return;
    }
#ifdef SOS_UPDATE_INSTALL
    const char *no = updrun_no_restart();
    if (no) {
        req_error(j, no);
        reboot_refused(j, ": refused: %s", no);
        return;
    }
#endif
    const char *why = req_text(j);
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "reboot (from %s script %s%s%s)", j->lang->title, j->more->tag,
            *why ? ": " : "", why);
    wdog_reboot();
}

// sos.hash, sos.hmac, sos.hashfile: one step (script_hash.c).
static void serve_hash(job_t *j) {
    if (j->ans->offset == SCRIPT_HASH_FILE) {
        serve_hash_file(j);
        return;
    }
    if (j->ans->len > SCRIPT_REQ_DATA) {
        req_error(j, "too long");
        return;
    }
    size_t n = 0;
    uint8_t digest[SCRIPT_HASH_MAX];
    const char *err = script_hash_step(&j->hash, j->ans->offset, j->ans->arg, j->job->data, j->ans->len,
                                    digest, &n);
    if (err) {
        req_error(j, err);
        return;
    }
    memcpy(j->job->data, digest, n);
    j->ans->len = (uint32_t)n;
}

// sos.wall(msg): to every shell, from the script (its tag as the sender). SCRIPT_LOG_PER_SEC for all scripts
// together, as they fill one ring, and it never waits: a full ring of unread messages is an error.
static log_quota_t wall_quota;
static void serve_wall(job_t *j) {
    if (!script_alive(j)) {
        req_error(j, "the script's session has ended");
        return;
    }
    if (!log_quota_take(&wall_quota, SCRIPT_LOG_PER_SEC)) {
        req_error(j, "more than 10 messages a second");
        return;
    }
    int n = chat_wall_from(j->more->tag, req_text(j));
    if (n == -2)
        req_error(j, "not enough free memory for the messages");
    else if (n < 0)
        req_error(j, "other shells haven't read the last messages yet: try again");
    else
        j->ans->result = n;
}

// sos.clock_sync(): as `timectl sync`, with the limit it has for everyone but root, so a script in a
// loop can't hammer the NTS server.
static void serve_timesync(job_t *j) {
    if (!script_alive(j)) {
        req_error(j, "the script's session has ended");
        return;
    }
    const char *why = timesync_request_nts_limited();
    if (why) {
        req_error(j, why);
        return;
    }
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "%s started a time sync", j->more->tag);
}

// sos.random(n): bytes from wolfCrypt's DRBG, seeded by the chip's TRNG (core/random.h).
static void serve_random(job_t *j) {
    uint32_t n = j->ans->offset;
    if (n > SCRIPT_REQ_DATA || !random_bytes(NULL, j->job->data, n)) {
        req_error(j, "no random bytes");
        return;
    }
    j->ans->len = n;
}

// sos.sensors, sos.mem, ...: a read-only table (script_health.c).
static void serve_info(job_t *j) {
    if (j->ans->offset == LH_DMESG && !is_roots(j)) {  // the log is root's (permissions.md §10)
        req_error(j, "not allowed: only a script of root's may read the log");
        return;
    }
    size_t n = j->ans->offset < LH_TABLES
        ? script_health_fill(&j->run, (script_health_table_t)j->ans->offset, j->ans->arg, j->job->data,
                             SCRIPT_REQ_DATA) : 0;
    if (!n)
        req_error(j, "no such table, or it didn't fit");
    j->ans->len = (uint32_t)n;
}

// --- HTTPS (sos.http) ----------------------------------------------------------------------------
//
// The script's request (one at a time) belongs to core 0; core 1 sees only what the answers copy
// out. HTTPS requests are answered from the main loop only (script_host_poll(true)), never from
// inside a shell job: the TLS handshake needs stack, and an SSH session's job runs deep inside
// sshd_poll().

static void http_drop(job_t *j) {
    http_close(j->http);
    j->http = NULL;
    j->http_started = false;
    j->http_held = 0;
}

_Static_assert(HTTP_HEADERS_MAX <= SCRIPT_REQ_DATA, "the headers must fit in one answer");
_Static_assert(HTTP_REASON_MAX < SCRIPT_REQ_PATH_MAX, "the reason must fit in script_ans.path");

// After a network request that was let go of without an answer, the script's next one starts this much later.
#define NET_AGAIN_US 5000000u

static bool net_too_soon(const job_t *j) { return time_us_64() < j->net_again_us; }

// The request the script packed (script_http_ask.h), unpacked from a copy; its body, which may be too
// large for the payload, is only copied from where the script has it.
static http_req_t *start_http(job_t *j, const char **err) {
    size_t len = j->ans->len;
    http_opts_t o;
    // the caller's headers: secret (psram.md §3.3)
    script_http_ask_t *ask = len <= SCRIPT_REQ_DATA
        ? heap_alloc_in(HEAP_HTTP, HEAP_INTERNAL, sizeof(*ask) + len) : NULL;
    if (!ask) {
        *err = "out of memory";
        return NULL;
    }
    memcpy(ask->packed, j->job->data, len);
    http_req_t *r = NULL;
    if (!script_http_unpack(ask, len, &o) || !script_run_owns(&j->run, o.body, o.body_len)) {
        *err = "not a request";
    } else {
        o.root = is_roots(j);    // not what the script says of itself
        r = http_start(&o, err);
    }
    heap_release(HEAP_HTTP, ask);
    return r;
}

// Answer LR_HTTP_REQUEST once the headers are in.
static bool serve_http_request(job_t *j) {
    if (!j->http_started) {
        if (net_too_soon(j))
            return false;
        const char *err;
        http_drop(j);                           // one left over from a request the script abandoned
        j->http = start_http(j, &err);
        if (!j->http)
            return !req_error(j, err);
        j->http_started = true;
    }
    http_state_t st = http_poll(j->http);
    if (st == HTTP_FAILED) {
        req_error(j, http_error(j->http));
        http_drop(j);
        return true;
    }
    if (st < HTTP_BODY)
        return false;
    const http_resp_t *p = http_response(j->http);
    snprintf(j->ans->path, sizeof(j->ans->path), "%s", p->reason);
    memcpy(j->job->data, p->hdr, p->hdr_len);
    j->ans->len = (uint32_t)p->hdr_len;
    j->ans->arg = p->left_out;
    j->ans->result = p->status;
    return true;
}

_Static_assert(sizeof(script_http_stats_t) + HTTP_URL_MAX + 1 <= SCRIPT_REQ_DATA,
               "the timings and the URL must fit in one answer");

static uint32_t clamp_u32(uint64_t v) {
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

// The finished request's timings and last URL, into the answer that ends its body (the handshake
// is truncated to whole milliseconds on core 1, as the `http` command prints it).
static void http_stats(job_t *j) {
    script_http_stats_t s = {
        .redirects = http_redirects(j->http),
        .headers_ms = http_headers_ms(j->http),
        .elapsed_ms = http_elapsed_ms(j->http),
        .decoded = http_decoded(j->http),
    };
    const tls_stats_t *ts = http_tls_stats(j->http);
    if (ts) {                                   // always, for https:// (the only scheme)
        s.tls = true;
        s.dates_unchecked = ts->dates_unchecked;
        s.tls12 = ts->tls12;
        s.handshake_us = clamp_u32(ts->handshake_us);
        s.longest_step_us = ts->longest_step_us;
        s.heap_peak = clamp_u32(ts->heap_peak);
        s.cert = ts->cert_known;
        s.cert_not_before = ts->cert_not_before;
        s.cert_not_after = ts->cert_not_after;
        memcpy(s.cert_subject, ts->cert_subject, sizeof(s.cert_subject));
        memcpy(s.cert_issuer, ts->cert_issuer, sizeof(s.cert_issuer));
    }
    memcpy(j->job->data, &s, sizeof(s));
    snprintf((char *)j->job->data + sizeof(s), HTTP_URL_MAX + 1, "%s", http_url(j->http));
}

static int read_body(void *from, void *buf, size_t len) { return http_read(from, buf, len); }

// Answer LR_HTTP_READ with the body's next piece: a full answer, what is left at its end, or more
// than the script still takes (its offset; script_http_piece()). One that is partly filled stays
// in the payload, which is this request's until its answer, and is filled further each pass: the
// timeouts are http_read()'s as before, and a stop is seen first in every pass (serve_http()).
static bool serve_http_read(job_t *j) {
    if (!j->http)
        return !req_error(j, "no request");
    script_http_piece_t piece = script_http_piece(read_body, j->http, j->job->data, SCRIPT_REQ_DATA,
                                                  j->ans->offset, &j->http_held);
    if (piece == SCRIPT_HTTP_PIECE_WAIT && j->http_held)
        return false;                           // held until it is whole, or the body ends
    uint32_t got = j->http_held;
    j->http_held = 0;
    if (!got) {
        http_state_t st = http_poll(j->http);
        if (st == HTTP_FAILED) {                // cut short, or timed out
            req_error(j, http_error(j->http));
            http_drop(j);
            return true;
        }
        if (st != HTTP_DONE)
            return false;                       // nothing yet
        http_stats(j);
        http_drop(j);                           // the end: len 0, and the timings
    }
    j->ans->len = got;
    j->ans->result = got;
    return true;
}

// Returns true once the request is answered.
static bool serve_http(job_t *j) {
    if (job_stopping(j) || !script_alive(j)) {
        http_drop(j);
        return !req_error(j, "interrupted");
    }
    switch (j->ans->type) {
    case LR_HTTP_REQUEST: return serve_http_request(j);
    case LR_HTTP_READ:    return serve_http_read(j);
    default:              http_drop(j); return true;    // LR_HTTP_CLOSE
    }
}

static void net_drop(job_t *j) {
    script_net_drop((unsigned)(j - jobs));
    j->net_started = false;
}

// sos.wifi.scan, sos.net.resolve, sos.ping (script_net.c): true once answered.
static bool serve_net(job_t *j) {
    if (job_stopping(j) || !script_alive(j)) {
        net_drop(j);
        return !req_error(j, "interrupted");
    }
    if (!j->net_started && net_too_soon(j))
        return false;
    size_t len;
    const char *err;
    if (!script_net_serve((unsigned)(j - jobs), (int)j->ans->type, j->ans->path, j->ans->offset, j->job->data, SCRIPT_REQ_DATA,
                       &len, &err)) {
        j->net_started = true;
        return false;
    }
    j->net_started = false;
    if (err)
        req_error(j, err);
    else
        j->ans->len = (uint32_t)len;
    return true;
}

static void req_let_go(job_t *j, bool given_up) {
    bool net = j->http_started || j->net_started;
    if (j->http_started)                // (one whose headers were given stays the script's)
        http_drop(j);
    j->http_held = 0;
    if (j->net_started)
        net_drop(j);
    if (net && given_up)
        j->net_again_us = time_us_64() + NET_AGAIN_US;
}

// Answer the pending request, if it can be answered here and now.
static void serve(job_t *j, bool main_loop) {
    held_before(j);                             // what the script read is let go of, mostly
    if (j->ans->type == LR_STDIN) {
        // Answered from job_step(), the script's own step, which can read the pipe; here only
        // when there is nothing to wait for: no pipe (the end), or the script is stopping.
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        j->ans->len = 0;
        if (j->stdin_piped && !job_stopping(j) && script_alive(j))
            return;
        if (job_stopping(j) || !script_alive(j))
            req_error(j, "interrupted");
    } else if (j->ans->type == LR_INPUT) {
        // Asked from job_step() (serve_input()) and answered by the person (input_answer());
        // here only when the script is stopping or has nobody to ask.
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        j->ans->len = 0;
        if (job_stopping(j) || !script_alive(j))
            req_error(j, "interrupted");
        else if (input_nobody(j))
            req_error(j, input_nobody(j));
        else if (taskscreen_is_open(job_arg(j))) // its question would be under the screen
            req_error(j, "the screen is open: read keys with s:key(), or close it first");
        else
            return;
    } else if (j->ans->type == LR_SCREEN) {
        // Opened from job_step() (serve_screen_open()) and answered by the screen's view after;
        // here only when the script is stopping, has no terminal, or no screen is open.
        // Nothing of the request is touched until it is answered here: a draw's length is
        // the view's to read.
        bool stopping = job_stopping(j) || !script_alive(j);
        if (!stopping && (taskscreen_is_open(job_arg(j)) ||
                          (j->ans->offset == SOS_CALL_SCREEN_OPEN && !input_nobody(j))))
            return;
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        j->ans->len = 0;
        if (stopping)
            req_error(j, "interrupted");
        else if (j->ans->offset == SOS_CALL_SCREEN_OPEN)
            req_error(j, j->background ? "no screen: the script runs in the background"
                                 : at_prompt(j, "no screen"));
        else if (j->ans->offset != SOS_CALL_SCREEN_CLOSE)    // (a close of a closed screen is done)
            req_error(j, "the screen isn't open");
    } else if (j->ans->type == LR_HTTP_REQUEST || j->ans->type == LR_HTTP_READ ||
               j->ans->type == LR_HTTP_CLOSE) {
        if (!main_loop)
            return;
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        if (!serve_http(j)) {                   // not yet: again next pass, which its data
            loop_due(time_us_64() + SCRIPT_NET_POLL_US);   // wakes (WAKE_NET); its timeouts don't
            return;
        }
        j->http_started = false;
    } else if (j->ans->type == LR_SCAN || j->ans->type == LR_RESOLVE ||
               j->ans->type == LR_PING) {
        if (!main_loop)
            return;
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        if (!serve_net(j)) {                    // as above
            loop_due(time_us_64() + SCRIPT_NET_POLL_US);
            return;
        }
    } else if (j->ans->type == LR_FILES) {
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        if (!serve_call(j)) {                   // a write behind a gap: some of it a pass
            loop_due_now();
            return;
        }
    } else {
        j->ans->result = 0;
        j->ans->error[0] = '\0';
        switch (j->ans->type) {
        case LR_LOG: {
            int level = (int)j->ans->offset;    // checked by sos.log on core 1; checked again
            if (level < SOS_LOG_ERR || level > SOS_LOG_DEBUG)
                level = SOS_LOG_NOTICE;
            script_log(j, level, req_text(j));
            break;
        }
        case LR_TIME: {
            if (!timesync_clock_set())          // the clock may hold a time from before a restart
                req_error(j, "the clock isn't set");
            else
                j->ans->result = time(NULL);
            break;
        }
        case LR_INFO:   serve_info(j); break;
        case LR_WALL:   serve_wall(j); break;
        case LR_TIMESYNC: serve_timesync(j); break;
        case LR_RANDOM: serve_random(j); break;
        case LR_REBOOT: serve_reboot(j); break;
        case LR_HASH:   serve_hash(j); break;
        default:
            if (!serve_file(j))                 // the card's files
                req_error(j, "unknown request");
            break;
        }
    }
    req_done(j);
}

// --- the running script ----------------------------------------------------------------------

// "<what> at the lua prompt: ...", until the next call.
static const char *at_prompt(const job_t *j, const char *what) {
    static char why[80];
    snprintf(why, sizeof(why), "%s at the %s prompt: it reads the keyboard itself", what, j->lang->name);
    return why;
}

// Why sos.input has nobody to ask, whatever the shell is doing: NULL when the script runs in a
// shell's foreground (serve_input() then looks at the line it is part of).
#define INPUT_NO_TERMINAL "nobody to ask: the script runs in a pipe or a shell script"
static const char *input_nobody(const job_t *j) {
    if (j->background)
        return "nobody to ask: the script runs in the background";
    if (j->repl)
        return at_prompt(j, "not");
    return NULL;
}
static void repl_answer(shell_t *sh, char *answer, void *arg);
static bool repl_step(shell_t *sh, void *arg, bool cancel);
static bool repl_quit_step(shell_t *sh, void *arg, bool cancel);

// The prompt's shell runs one of its jobs (a line, or the quitting), in the foreground or as a
// background job (shell/shell.h: Ctrl-Z, `lua &`). A job left of an earlier prompt isn't (#1046).
static bool repl_job_runs(const job_t *j, const shell_t *sh) {
    return shell_job_is(sh, repl_step, job_arg(j)) || shell_job_is(sh, repl_quit_step, job_arg(j));
}

static void wipe(void *p, size_t n) {   // what was typed isn't left in the heap
    for (volatile char *v = p; n; n--)
        *v++ = 0;
}

static void repl_hist_free(job_t *j) {
    if (!j->repl_hist)
        return;
    wipe(j->repl_hist, SHELL_HISTORY_BYTES);
    heap_release(HEAP_LUA, j->repl_hist);
    j->repl_hist = NULL;
}

// The script's memory (the language's `want`): the request payload, the output ring and, on the Plus 2 W,
// its arena. It is there from start_job() until script_run_give(), in finish(); core 1 uses it
// only between CORE1_START and CORE1_DONE. NULL when it can't be had.
//
// `line` more bytes come after the language's own in the SRAM block, at *at: for the command line's
// code or arguments, which the script must be able to read where nothing else of core 0's is
// (docs/design/script-box.md §4).
static const core1_mem_t *take_memory(job_t *j, uint32_t limit, bool psram, size_t line, char **at) {
    core1_mem_want_t want = j->lang->want(limit, psram);
    size_t own = want.block;
    want.block += line;
    const core1_mem_t *mem = script_run_take(&j->run, &want);
    if (!mem)
        return NULL;
    j->told = script_mem_told(mem);
    j->own = script_mem_own(mem, &(core1_mem_want_t){.block = own});
    memset(j->told, 0, sizeof(*j->told));   // the last user's of this memory: a path, a message, an error
    memset(j->own, 0, sizeof(*j->own));
    j->told->own = j->own;
    j->job = &j->told->job;
    j->ans = &j->told->ans;
    j->req = &j->own->req;
    j->left = &j->own->left;
    j->job->data = j->lang->req_data(mem);
    j->job->out = j->lang->out_buf(mem);
    *at = (char *)mem->block + own;
    return mem;
}

// `-f`: why a script that take_memory() would be asked for with the same values can't have its stack in SRAM; NULL: it can.
static const char *no_fast_stack(const script_lang_t *l, uint32_t limit, bool psram, size_t line) {
    core1_mem_want_t want = l->want(limit, psram);
    want.block += line;
    return script_mem_no_fast_stack(want);
}

// What it says it uses, or used at most (1), of its limit: the script can write anything there.
static uint32_t mem_used(const job_t *j, unsigned which) {
    uint32_t n = j->left->mem_used[which];
    return n < j->job->mem_limit ? n : j->job->mem_limit;
}

// What it used at most, for `time`, while its memory is still its own.
static void note_memory(const job_t *j) {
    if (!j->left || !mem_used(j, 1))
        return;
    meter_memory_t m = {.most = mem_used(j, 1), .given = j->job->mem_limit};
    size_t at = j->more->name_at, n = j->more->name_end > at ? j->more->name_end - at : 0;
    utf8_copy(m.name, n + 1 < sizeof m.name ? n + 1 : sizeof m.name, j->more->desc + at);
    termtext_line(m.name, sizeof m.name - 1, m.name);
    if (!m.name[0])
        strcpy(m.name, "a script");
    meter_memory(j->meter, &m);
}

// Its line, or its shell, is over before it is: script_host_poll() finishes up. The line's number may be another's by then.
static void leaves_line(job_t *j) {
    note_memory(j);
    j->meter = 0;
    j->owner = NULL;
}

// Before the runner frees it: nothing left to drain from a buffer that is going.
static void drop_memory(job_t *j) {
    if (!j->told)
        return;
    j->taken = 0;                       // and nothing left to answer
    j->unanswered = false;
    j->told = NULL;
    j->own = NULL;
    j->job = NULL;
    j->ans = NULL;
    j->req = NULL;
    j->left = NULL;
}

static bool more_take(job_t *j) {
    j->more = heap_alloc_reserved(HEAP_LUA, sizeof(*j->more));
    if (j->more)
        memset(j->more, 0, sizeof(*j->more));
    return j->more != NULL;
}

// Last of all: core 1's place has the name in it until script_run_give().
static void more_free(job_t *j) {
    if (!j->more)
        return;
    wipe(j->more->repl_pending, sizeof(j->more->repl_pending));
    heap_release(HEAP_LUA, j->more);
    j->more = NULL;
}

// A start that didn't happen after all: the runner frees core 1's stack too if it was taken for it.
static void give_memory(job_t *j) {
    drop_memory(j);
    script_run_give(&j->run);
    more_free(j);
}

static void finish(job_t *j) {
    held_drop(j);
    cred_drop(j);
    script_log_dropped(j);
#if SOS_HAVE_FILES
    j->to_file = false;
#endif
    http_drop(j);
    j->http_started = false;
    net_drop(j);                           // a scan, lookup or ping the script didn't wait out
    script_hash_drop(&j->hash);            // one the script didn't finish
    heap_release(HEAP_LUA, j->args);
    j->args = NULL;
    if (j->input_asked && j->owner)     // (every path ends the question first: a guard)
        shell_question_drop_by(j->owner, input_answer, job_arg(j));
    j->input_asked = false;
    j->input_over_told = false;
    last_stack_peak = script_run_stack_peak(&j->run, &last_stack_size);
    last_float_peak = j->left ? j->left->fp_peak : 0;
    note_memory(j);
    drop_memory(j);                     // script_run_give() frees it, below
    if (j->repl && j->owner)            // (every path ends the question first: a guard), here
        shell_question_drop_by(j->owner, repl_answer, job_arg(j)); // or in a stopped background job
    repl_hist_free(j);
    j->owner = NULL;
    j->stop_elsewhere = j->was_cut = false;
    j->stop_free_at = 0;
    j->repl = false;
    j->background = false;
    j->stdin_piped = false;
    __dmb();
    script_run_give(&j->run);
    more_free(j);
}

// --- background scripts --------------------------------------------------------------------------
//
// `lua -b <file>`, or /var/lua/autorun.lua at boot: no shell, so the output goes to the log, a
// line at a time (INFO, so it's in `dmesg` but not on the console), and the end is logged too.

// Lines reach the log through script_log(), so they share sos.log's rate limit.

// Room for a line's text in one log message, after the "<script>: " prefix.
static size_t bg_room(const job_t *j) {
    size_t prefix = strlen(j->more->tag) + 2;
    return prefix + 40 < LOG_LINE_MAX ? LOG_LINE_MAX - prefix : 40;
}

static void bg_flush_line(job_t *j) {
    if (!j->bg_len)
        return;
    j->more->bg_line[j->bg_len] = '\0';
    script_log(j, SOS_LOG_INFO, j->more->bg_line);
    j->bg_len = 0;
}

// Move what core 1 has written so far into the log. Only what was there on entry: core 1
// refills the buffer as it's drained, so "until it's empty" could go on forever.
static void bg_drain(job_t *j) {
    __dmb();
    size_t room = bg_room(j);
    for (uint32_t n = out_waiting(j); n; n--) {
        char c = j->job->out[j->told->out_tail % SCRIPT_OUT_SIZE];
        __dmb();
        j->told->out_tail++;
        if (c == '\n' || j->bg_len == room) {  // a long line continues on the next one
            bg_flush_line(j);
            if (c == '\n')
                continue;
        }
        j->more->bg_line[j->bg_len++] = ((unsigned char)c < 0x20 && c != '\t') || c == 0x7f ? '.' : c;
    }
    script_run_news(&j->run);   // core 1 may be waiting for room
    // Core 1 wrote while this drained: it saw the ring not empty, so it didn't wake the loop
    // (sos_lua_write()). The rest goes at the next pass, at once (wake-on-event.md §3.3).
    __dmb();
    if (out_waiting(j))
        loop_due_now();
}

// The error on its own line (WARNING); its traceback, if any, a line at a time (INFO), as many as a script may
// log in a second, whatever it logged itself before.
static void bg_log_error(job_t *j, unsigned secs) {
    const char *e = left_error(j), *nl = strchr(e, '\n');
    log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "%s: %s failed after %u s: %.*s", j->lang->name, j->more->desc, secs,
            nl ? (int)(nl - e) : (int)strlen(e), e);
    j->quota = (log_quota_t){0};
    while (nl) {
        e = nl + 1;
        nl = strchr(e, '\n');
        int len = nl ? (int)(nl - e) : (int)strlen(e);
        while (len && (*e == '\t' || *e == ' '))
            e++, len--;
        if (len) {
            char text[LOG_LINE_MAX + 8];
            snprintf(text, sizeof(text), "  %.*s", len, e);
            script_log(j, SOS_LOG_INFO, text);
        }
    }
    script_log_dropped(j);
}

static void bg_poll(job_t *j) {
    bg_drain(j);
    if (job_state(j) != CORE1_DONE || out_waiting(j))
        return;
    bg_flush_line(j);
    script_log_dropped(j);
    unsigned s = (unsigned)((time_us_64() - j->start_us) / 1000000);
    j->done_gen = j->gen;
    j->done_state = j->left->ok ? SCRIPT_BG_OK : job_stopping(j) ? SCRIPT_BG_STOPPED : SCRIPT_BG_FAILED;
    if (j->left->ok)
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s: %s finished after %u s", j->lang->name, j->more->desc, s);
    else if (job_stopping(j))
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s: %s stopped after %u s", j->lang->name, j->more->desc, s);
    else
        bg_log_error(j, s);
    finish(j);
}

#if SOS_HAVE_FILES
static void autorun_check(void);
static uint64_t autorun_due(void);
#endif

// A stopped script is freed by its shell's job once its output is out. A shell whose client has
// stopped reading (or whose job is paused) doesn't get there, and would hold the one script slot
// until its connection ends: free the script here instead, its last output lost (#1046). The
// shell's job says so when it goes on (job_of() finds none).
static void stop_release(job_t *j) {
    if (!j->stop_elsewhere || !j->owner || job_state(j) != CORE1_DONE)
        return;
    uint64_t now = time_us_64();
    if (!j->stop_free_at)
        j->stop_free_at = now + STOP_OUTPUT_US;
    if (now < j->stop_free_at) {
        loop_due(j->stop_free_at);
        return;
    }
    out_drop(j);
    taskscreen_forget(job_arg(j));
    finish(j);
}

// One script's turn: each pass of the main loop for all, and from its own shell's job, which serves no other one.
static void job_poll(job_t *j, bool main_loop) {
    files_end(j);
    if (job_over(j)) {                          // not held until its shell's job comes to finish(): others may wait for them
        http_drop(j);
        net_drop(j);
        script_hash_drop(&j->hash);
    }
    held_idle(j);                               // not left locked while the script waits
    if (req_take(j)) {
        serve(j, main_loop);
    }
    // At the prompt, the owner's shell is always either answering our question or running one of
    // our jobs (in the foreground or in the background). If it's doing neither, its session ended
    // (shell_end() cancelled the question, or shell_init() dropped it): close the prompt.
    if (j->repl && j->owner && job_state(j) != CORE1_IDLE && !repl_job_runs(j, j->owner) &&
        !shell_question_pending_by(j->owner, repl_answer, job_arg(j))) {
        leaves_line(j);
        j->job->repl_quit = true;
        job_stop(j);
    }
    // The prompt ended while its shell waited for a line: stopped from elsewhere (`kill`).
    // Nothing on that shell would notice, so close it here and give the shell back. (Not under a job's
    // step: that could be another script's of the same shell, with its own output and question.)
    if (main_loop && j->repl && j->owner && job_state(j) == CORE1_DONE && !repl_job_runs(j, j->owner)) {
        shell_t *sh = j->owner;
        out_drop(j);
        shell_hide_input(sh);
        shell_question_drop_by(sh, repl_answer, job_arg(j));
        if (j->left->ok)
            shell_eprintf(sh, "%s: the prompt was stopped ('kill')\n", j->lang->name);
        else                                    // cut off (script_host_cut()): why
            shell_eprintf(sh, "%s: %s\n", j->lang->name, left_error(j));
        shell_show_input(sh);
        finish(j);
        return;
    }
    // sos.input's question (#1138) is with the owner's shell. Gone from there unanswered (the
    // session ended, or the shell dropped it with the line it was part of): nobody will answer,
    // and the script stops as it does when its shell goes while it runs.
    if (j->input_asked && j->owner && !shell_question_pending_by(j->owner, input_answer, job_arg(j))) {
        j->input_asked = false;
        leaves_line(j);
        job_stop(j);
    }
    // The script ended while its shell waited for the answer: stopped from elsewhere (`core1
    // stop`). Nothing on that shell would notice, so take the question back and say so.
    if (main_loop && j->input_asked && j->owner && job_state(j) == CORE1_DONE) {
        shell_t *sh = j->owner;
        out_drop(j);
        shell_hide_input(sh);
        shell_question_drop_by(sh, input_answer, job_arg(j));
        j->input_asked = false;
        shell_eprintf(sh, "%s: the script was stopped ('kill')\n", j->lang->name);
        shell_show_input(sh);
        finish(j);
        return;
    }
    if (main_loop)                              // never under the shell's job, which goes on after
        stop_release(j);
    if (j->background && job_state(j) != CORE1_IDLE) {
        bg_poll(j);
    } else if (!j->owner && job_state(j) != CORE1_IDLE) {
        out_drop(j);            // nobody to show it to
        script_run_news(&j->run);
        if (job_state(j) == CORE1_DONE)
            finish(j);
    }
}

void script_host_poll(bool main_loop) {
#if SOS_HAVE_FILES
    autorun_check();                            // the card's autorun.lua (Lua's)
    loop_due(autorun_due());
#endif
    for (job_t *j = jobs; j < jobs + JOBS; j++)
        job_poll(j, main_loop);
}

// Copy the script's output to the shell, as much as its channel takes now. Only what was there on
// entry, as in bg_drain().
static void drain(job_t *j, shell_t *sh) {
    __dmb();
    uint32_t left = out_waiting(j);
    __dmb();                                    // the head first, then what it says is there
    while (left) {
        const bool err = j->own->out_err != 0;  // the same for all of `left`: it changes in an empty ring
        int space = (err ? shell_ewrite_space(sh) : shell_write_space(sh)) / 2;     // room for "\n" -> "\r\n"
        if (space <= 0)
            return;
        uint32_t start = j->told->out_tail % SCRIPT_OUT_SIZE;
        uint32_t n = left;
        if (n > SCRIPT_OUT_SIZE - start)
            n = SCRIPT_OUT_SIZE - start;           // up to the end of the ring
        if (n > (uint32_t)space)
            n = (uint32_t)space;
        (err ? shell_ewrite : shell_write)(sh, j->job->out + start, n);
        __dmb();
        j->told->out_tail += n;
        left -= n;
        script_run_news(&j->run);   // core 1 may be waiting for room
    }
    __dmb();
    if (out_waiting(j))                          // written meanwhile: the next pass, at once
        loop_due_now();
}

// sos.stdin's request, from the script's own step: the shell then knows the script is the command
// reading the pipe (shell_read_in()). Nothing there yet: the request waits for the next pass.
static void serve_stdin(job_t *j, shell_t *sh) {
    if (!req_take(j))
        return;
    if (j->ans->type != LR_STDIN || !j->stdin_piped)
        return;
    uint32_t want = j->ans->offset;
    if (want == 0 || want > SCRIPT_REQ_DATA)
        want = SCRIPT_REQ_DATA;
    int n = shell_read_in(sh, j->job->data, want);
    if (n == 0)
        return;
    j->ans->error[0] = '\0';
    if (n == SHELL_IN_END) {
        j->ans->len = 0;
        j->ans->result = 0;
    } else if (n < 0) {
        j->ans->len = 0;
        req_error(j, "input failed");          // SHELL_IN_FAILED: what came is incomplete
    } else {
        j->ans->len = (uint32_t)n;
        j->ans->result = n;
    }
    req_done(j);
}

static bool job_step(shell_t *sh, void *arg, bool cancel);

// sos.input's request (#1138), from the script's own step, once everything the script printed
// before it is out: the question becomes the shell's (true: the step ends, and the answer
// starts the job again). A script in a pipe, or run as a line of a shell script, has no
// terminal of its own to ask at: it is told so.
static bool serve_input(job_t *j, shell_t *sh) {
    if (!req_take(j))
        return false;
    if (j->ans->type != LR_INPUT || job_stopping(j) || out_waiting(j))
        return false;                   // (a stopping script's is answered by serve())
    if (j->stdin_piped || (shell_output_piped(sh) && !shell_part_asks(sh))) {
        j->ans->len = 0;
        req_error(j, INPUT_NO_TERMINAL);
        req_done(j);
        return false;
    }
    snprintf(j->more->input_prompt, sizeof(j->more->input_prompt), "%.*s", SCRIPT_INPUT_PROMPT_MAX, req_text(j));
    for (char *p = j->more->input_prompt; *p; p++)    // one line: the shell draws it again in place
        if (*p == '\n')
            *p = '.';
    j->input_asked = true;
    bool here = j->ans->arg == 1, person = shell_has_terminal(sh) || shell_in_background(sh) || shell_part_asks(sh);
    if (here && !person)
        j->more->input_prompt[0] = '\0';
    shell_ask_eof(sh, j->more->input_prompt, input_answer, job_arg(j));
    if (here && (j->more->input_prompt[0] || !person))
        shell_ask_here(sh);             // io.read(): its text is on the screen
    return true;
}

// The person's answer: a line, Ctrl-D on an empty line (SHELL_EOF: the end of input, nil for the
// script), or NULL for Ctrl-C at the question, which stops the script as it does while it runs.
// When the input itself is over (sh->input_over: a piped `ssh -T`), the first question gets nil
// and a script that asks again is stopped: it could go on asking for ever (#1155).
static void input_answer(shell_t *sh, char *answer, void *arg) {
    job_t *j = job_of(arg);
    if (!j)
        return;                         // (the script has gone: a guard)
    j->input_asked = false;
    if (j->owner != sh)
        return;
    if (answer == SHELL_EOF && sh->input_over) {
        if (j->input_over_told) {
            shell_eprintf(sh, "%s: the script was stopped (it asked again after the input "
                          "ended)\n", j->lang->name);
            shell_job_failed(sh);
            answer = NULL;
        }
        j->input_over_told = true;
    }
    if (!answer) {
        job_stop(j);
        leaves_line(j);                 // script_host_poll() answers the request and finishes up
        return;
    }
    if (req_take(j) && j->ans->type == LR_INPUT) {
        j->ans->error[0] = '\0';
        if (answer == SHELL_EOF) {
            j->ans->len = 0;
            j->ans->result = 0;
        } else {
            size_t n = strlen(answer);  // a shell line: at most SHELL_LINE_MAX bytes
            memcpy(j->job->data, answer, n);
            j->ans->len = (uint32_t)n;
            j->ans->result = 1;
        }
        req_done(j);
    }
    shell_run_job(sh, job_step, job_arg(j));
}

// --- sos.screen: the script's full screen (edit/taskscreen.h) -----------------------------------------

static bool screen_there(const void *job) {
    return job_of(job) != NULL;
}

static void screen_serve(void *job) {
    job_t *j = job_of(job);
    if (j)
        job_poll(j, false);             // the script's other requests (its files, the time)
    __dmb();
}

static uint32_t screen_drop_output(void *job) {
    job_t *j = job_of(job);
    if (!j)
        return 0;
    uint32_t printed = out_waiting(j);
    if (printed) {
        j->told->out_tail += printed;
        script_run_news(&j->run);   // core 1 may be waiting for room
    }
    return printed;
}

static bool screen_over(void *job) {
    const job_t *j = job_of(job);
    return !j || !j->owner || job_state(j) == CORE1_DONE;
}

static bool screen_request(void *job, taskscreen_req_t *r) {
    job_t *j = job_of(job);
    if (!j || !req_take(j) || j->ans->type != LR_SCREEN)
        return false;                   // (served by script_host_poll(), or not yet)
    *r = (taskscreen_req_t){ .op = j->ans->offset, .ms = j->ans->arg, .room = SOS_SCREEN_DATA,
                             .len = j->ans->len, .data = j->job->data };
    return true;
}

static void screen_done(job_t *j, int64_t result, uint32_t len, const char *why) {
    j->ans->error[0] = '\0';
    if (why)
        req_error(j, why);
    j->ans->result = result;
    j->ans->len = len;
    req_done(j);
}

// The view's answer, an error in a script's words.
static void screen_answer(void *job, int32_t value, uint32_t len) {
    job_t *j = job_of(job);
    if (!j)
        return;
    screen_done(j, value < 0 ? -1 : value, len,
                value >= 0             ? NULL
                : value == -SOS_ENOMEM ? "not enough memory for the screen's rows"
                : value == -SOS_EBUSY  ? "a screen is already open"
                : value == -SOS_EINVAL ? "a draw that isn't one"
                                       : "unknown request");
}

// The screen has closed: the script's own job again; or the session ended, and it stops.
static bool screen_then(shell_t *sh, void *arg, bool cancel) {
    job_t *j = job_of(arg);
    if (!j)
        return job_gone_say(sh, "script", cancel);
    bool interrupted = taskscreen_ended_by(arg);
    if (cancel || interrupted) {
        if (interrupted)
            shell_printf(sh, "^C\n");
        job_step(sh, arg, true);
        return false;
    }
    shell_run_job(sh, job_step, job_arg(j));
    return true;
}

static const taskscreen_ops_t screen_ops = {
    .there = screen_there,
    .serve = screen_serve,
    .drop_output = screen_drop_output,
    .over = screen_over,
    .request = screen_request,
    .answer = screen_answer,
    .then = screen_then,
};

// sos.screen.open()'s request, from the script's own step once everything it printed before is
// out: the job becomes the screen's view (true). Refused for a script with no terminal of its
// own (a pipe, a shell script's line, the background).
static bool serve_screen_open(job_t *j, shell_t *sh) {
    taskscreen_req_t r;
    if (!screen_request(job_arg(j), &r) || r.op != SOS_CALL_SCREEN_OPEN || job_stopping(j) || out_waiting(j) ||
        taskscreen_is_open(job_arg(j)))
        return false;                   // (a stopping script's is answered by serve())
    const char *why = NULL;
    if (j->stdin_piped || shell_output_piped(sh) || shell_in_background(sh))
        why = shell_in_background(sh) ? "no screen: the script runs in the background"
                                      : "no screen: the script runs in a pipe or a shell script";
    else if (sh->io->unattended)                // cron's, or ssh's command
        why = "no screen: the script has no terminal";
    else if (!taskscreen_start(sh, &screen_ops, job_arg(j), j->lang->name))
        why = "not enough memory for the screen";
    if (why)
        screen_done(j, -1, 0, why);
    return !why;
}

// Why the script failed. What it printed before an error of its own is all there is, as on Linux; stopped or
// cut off, it had more to print.
static void say_error(job_t *j, shell_t *sh) {
    shell_eprintf(sh, "%s: %s\n", j->lang->name, left_error(j));
    if (j->was_cut || j->stop_elsewhere)
        shell_job_failed(sh);
    else
        shell_job_failed_whole(sh);
}

// Shell job: show the script's output; when it's done, say how it ended.
static bool job_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = job_of(arg);
    if (!j)
        return job_gone_say(sh, "script", cancel);
    if (cancel) {                               // Ctrl-C, or the session ended
        job_stop(j);
        leaves_line(j);                         // script_host_poll() finishes up
        return false;
    }
    serve_stdin(j, sh);                         // sos.stdin: the pipe is read from here
    job_poll(j, false);                         // answer its request without waiting a pass
    drain(j, sh);
    if (serve_screen_open(j, sh))               // sos.screen: the job is the screen's view now,
        return true;                            // and this job again once it closes
    if (serve_input(j, sh))                     // sos.input: the shell asks; input_answer()
        return false;                           // starts this job again
    if (job_state(j) != CORE1_DONE || out_waiting(j))
        return true;
    if (!j->left->ok)
        say_error(j, sh);
    finish(j);
    return false;
}

// --- the interactive prompt (`lua` alone) ------------------------------------------------------
//
// The prompt is a question (shell_ask_eof) whose answers are lines of Lua. Each line runs as a
// short shell job (repl_step) that hands it to core 1 and shows its output; then the prompt is
// asked again, "> " or ">> " if the statement continues. Ctrl-C while a line runs interrupts it
// (and drops an unfinished statement); Ctrl-C at the prompt drops the unfinished statement.
// Ctrl-D on an empty line, or "exit", leaves.

_Static_assert(SCRIPT_LINE_MAX >= SHELL_LINE_MAX, "a shell line must fit in script_job.repl_line");

// Tab at the prompt: core 1, waiting for the next line, lists the names that could finish the
// one being typed (lua/lua_complete.h: raw table access only, so none of the script's code
// runs). It takes microseconds; if core 1 hasn't answered within REPL_TAB_WAIT_US (or is still
// busy with an earlier Tab, or stopping a line), nothing is offered this time, and the next
// line waits for it as it waits for a line interrupted with Ctrl-C (repl_step).
#define REPL_TAB_WAIT_US 20000

static bool repl_tab(shell_t *sh, shell_value_fn fn, void *arg) {
    job_t *j = job_of(shell_question_arg(sh, repl_answer));         // whose question it is: the session may have another prompt, stopped
    if (!j || j->owner != sh || !j->repl || job_state(j) != CORE1_RUNNING || repl_busy(j) || !j->job->data)
        return false;
    size_t s = sh->le.cursor;               // the name before the cursor (shell line editing)
    while (s > 0 && strchr(j->lang->name_chars, sh->le.text[s - 1]))
        s--;
    size_t n = sh->le.cursor - s;           // <= SHELL_LINE_MAX <= SCRIPT_LINE_MAX
    memcpy(j->job->repl_line, sh->le.text + s, n);
    j->job->repl_line[n] = '\0';
    j->job->repl_complete = true;
    __dmb();
    j->job->repl_seq++;
    script_run_news(&j->run);
    uint64_t until = time_us_64() + REPL_TAB_WAIT_US;
    while (repl_busy(j) && time_us_64() < until)
        tight_loop_contents();
    if (repl_busy(j))
        return false;
    __dmb();
    j->job->repl_complete = false;
    // Each name copied before it is used (script_bridge.h), into the answer's path: no request waits at
    // the prompt. A name too long for a line is of no use there.
    uint32_t len = j->left->repl_names_len;
    const char *p = (const char *)j->job->data, *end = p + (len < SCRIPT_REQ_DATA ? len : SCRIPT_REQ_DATA);
    while (p < end) {
        size_t n_name = 0;
        bool whole = true;
        while (p < end) {
            char ch = *p++;
            if (!ch)
                break;
            whole = n_name < sizeof(j->ans->path) - 1;
            if (whole)
                j->ans->path[n_name++] = ch;
        }
        j->ans->path[n_name] = '\0';
        if (whole)
            fn(j->ans->path, NULL, arg);
    }
    return false;
}

static void repl_ask(job_t *j, shell_t *sh) {
    // "# ": it is root's until it ends, `sudo lua` too.
    shell_ask_eof(sh, j->repl_more ? j->lang->more : is_roots(j) ? "# " : "> ", repl_answer, job_arg(j));
    shell_ask_complete_chars(sh, repl_tab, j->lang->name_chars);
    shell_ask_history(sh, j->repl_hist, j->repl_hist ? SHELL_HISTORY_BYTES : 0);
}

// Core 0's own knowledge that the script is where a line is waited for: the question repl_ask()
// put to the owner's shell is still there, or its answer is a line core 0 hasn't handed over yet
// (repl_step() waits for the line before to end). Not once the prompt is to be left (a stop from
// elsewhere, Ctrl-D): then the script is one that should end. While a line runs, a Tab is
// answered or the prompt is being left it isn't, whatever core 1 says of itself.
bool script_host_at_prompt(script_run_t *r) {
    const job_t *j = job_at(r);
    if (!j || !j->repl || !j->owner || j->job->repl_quit)
        return false;
    return shell_question_pending_by(j->owner, repl_answer, job_arg(j)) ||
           (!j->repl_sent && shell_job_is(j->owner, repl_step, job_arg(j)));
}

// Core 1 has ended the session (it couldn't start, or after exit): report and finish.
static bool repl_ended(job_t *j, shell_t *sh) {
    drain(j, sh);
    if (out_waiting(j))
        return true;
    if (!j->left->ok)
        say_error(j, sh);
    finish(j);
    return false;
}

// Shell job: run one line on core 1 and show its output.
static bool repl_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = job_of(arg);
    if (!j)
        return job_gone_say(sh, "prompt", cancel);
    // The prompt is to be left (`kill`, its user's removal): no further line, and the stop
    // that was asked stays asked.
    if (j->job->repl_quit)
        return repl_quit_step(sh, arg, cancel);
    if (cancel) {           // Ctrl-C (or the session ended: then script_host_poll() closes the prompt)
        job_stop(j);
        j->repl_reset_next = true;
        j->repl_more = false;
        repl_ask(j, sh);
        return false;
    }
    job_poll(j, false);
    if (job_state(j) == CORE1_DONE)
        return repl_ended(j, sh);
    if (!j->repl_sent) {
        // Still stopping a line interrupted with Ctrl-C. For a script without privilege the runner
        // must say so too: until it is in its wait for a line it gets none, and the stop that was
        // asked stays asked, whatever the script says of its line (and at its start, while its
        // arena is cleared, the line waits for the first wait).
        // (Nor one that is over, whose files are still being closed.)
        if (repl_busy(j) || job_over(j) || script_run_not_in_line(&j->run))
            return true;
        out_drop(j);            // what that line printed after Ctrl-C
        script_run_stop_clear(&j->run);
        memcpy(j->job->repl_line, j->more->repl_pending, sizeof(j->job->repl_line));
        j->job->repl_complete = false;          // a line, even after a Tab that timed out
        j->job->repl_reset = j->repl_reset_next;
        j->repl_reset_next = false;
        __dmb();
        j->job->repl_seq++;
        script_run_news(&j->run);
        j->repl_sent = true;
        return true;
    }
    drain(j, sh);
    __dmb();
    if (repl_busy(j) || out_waiting(j))
        return true;
    http_drop(j);                               // one that an error in the line left open
    script_hash_drop(&j->hash);                    // and a hash (sos.hashfile's file) it left
    j->repl_more = j->left->repl_incomplete;
    repl_ask(j, sh);
    return false;
}

// Shell job: wait for core 1 to close the session.
static bool repl_quit_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = job_of(arg);
    if (!j)
        return job_gone_say(sh, "prompt", cancel);
    if (cancel) {
        leaves_line(j);                         // script_host_poll() finishes up
        return false;
    }
    job_poll(j, false);
    if (job_state(j) != CORE1_DONE) {
        drain(j, sh);
        return true;
    }
    return repl_ended(j, sh);
}

static bool is_exit(const char *s) {
    while (*s == ' ')
        s++;
    if (strncmp(s, "exit", 4))
        return false;
    for (s += 4; *s == ' '; s++)
        ;
    return !*s;
}

static void repl_answer(shell_t *sh, char *answer, void *arg) {
    job_t *j = job_of(arg);
    if (!j || j->owner != sh || !j->repl)
        return;                         // (the prompt has gone: a guard)
    // Leaving: asked here, or already from elsewhere (`kill`, its user's removal). Then whatever
    // is typed runs nothing and takes no stop back.
    if (j->job->repl_quit || answer == SHELL_EOF || (answer && !j->repl_more && is_exit(answer))) {
        j->job->repl_quit = true;
        job_stop(j);                    // in case a line is still stopping
        script_run_news(&j->run);
        shell_run_job(sh, repl_quit_step, job_arg(j));
        return;
    }
    if (!answer) {                              // Ctrl-C at the prompt
        // A script without privilege that isn't in its wait for a line still runs the line before,
        // whatever it said of it: the Ctrl-C is for that line. (An honest one is on its way to its
        // wait: a few instructions, or at its start the clearing of its arena, in which no script
        // code runs and nothing looks for a stop. In the wait a stop does nothing, and the next
        // line takes it back.)
        if (script_run_not_in_line(&j->run))
            job_stop(j);
        j->repl_reset_next = true;
        j->repl_more = false;
        repl_ask(j, sh);
        return;
    }
    snprintf(j->more->repl_pending, sizeof(j->more->repl_pending), "%s", answer);
    j->repl_sent = false;
    shell_run_job(sh, repl_step, job_arg(j));
}

// --- the command ---------------------------------------------------------------------------

#if SOS_HAVE_FILES
// Whether the script file `path` may be run by `who`: read and execute, tested here at the
// command where the user sees the answer (permissions.md §3), and again at each read of the
// load (script_held_read_id(): the run flag). NULL, or why not.
static const char *may_run(const fs_cred_t *who, const char *path) {
    static char why[SCRIPT_REQ_PATH_MAX + 40];
    fs_file_t *f = heap_alloc_in(HEAP_LUA, HEAP_FAST, sizeof(*f));
    if (!f)
        return "out of memory";
    fs_err_t err = fs_open(f, who, path, FS_O_READ | FS_O_EXEC);
    if (err == FS_OK)
        fs_close(f);
    heap_release(HEAP_LUA, f);
    if (err == FS_OK)
        return NULL;
    snprintf(why, sizeof(why), "%s: %s", path, fs_strerror(err));
    return why;
}

// Whether a script of language `l` may be started by this start (docs/design/groups.md §5): NULL, or why not. The
// gate is the file /sys/bin/<its name>, tested with the starter's credential. Where there is no gate to
// read (no card, one not adopted, the file missing, a read error) the
// language is closed to all but root. Kept out of start_job()'s frame: the shell's stack is tight.
static __attribute__((noinline)) const char *gate_refusal(const script_lang_t *l, uint16_t uid) {
    static char why[96];
    const stage_gate_t *g = stage_gate_find(l->name);
    fs_err_t err = FS_OK;
    if (!g)                             // not in stage.c's table: closed to everyone, never open
        return "this language has no gate: it can't be started";
    if (stage_gate_allows(files_cred_of(uid), g, &err))
        return NULL;
    if (err == FS_OK)
        snprintf(why, sizeof(why), "not allowed (ls -l %s)", g->path);
    else if (err == FS_EXIST)
        snprintf(why, sizeof(why), "%s is not a regular file: only root may start %s", g->path, l->title);
    else if (err == FS_NOCARD)
        snprintf(why, sizeof(why), "no adopted card to read %s from: only root may start %s", g->path, l->title);
    else
        snprintf(why, sizeof(why), "can't read %s (%s): only root may start %s", g->path, fs_strerror(err),
                 l->title);
    return why;
}
#endif

#if SOS_HAVE_FILES
// The home whose lib directory is on the script's package.path (docs/design/run-by-name.md §7):
// /home/<name> of the user it runs as, only when it is theirs (files_home_dir(), as `cd` and the
// search of `bin` ask); root's is /root. Empty for "nobody"'s (a shell with no channel), and for a user with no home
// of their own. A shell's start is its user's
// (shell_user(sh)); a task's is the entry's (`by`). Its own frame: the card's answer.
static __attribute__((noinline)) void job_home(char *out, size_t cap, const shell_t *sh, const script_by_t *by) {
    uint16_t uid = starter(sh, by);
    const char *name = sh ? shell_user(sh) : by->name;
    char home[SCRIPT_HOME_MAX];
    out[0] = '\0';
    if (uid == SHELL_UID_NOBODY || !name[0])
        return;
    files_home_dir(uid, name, home, sizeof(home));
    if (home[1])                        // "/": none
        snprintf(out, cap, "%s", home);
}
#endif

// What the log and messages of core 1 call it: its prompt or code by the tag ("lua prompt", "lua -e"), else the file's name.
static const char *job_name(const job_t *j) {
    const char *slash = j->job->path[0] ? strrchr(j->job->path, '/') : NULL;
    return slash ? slash + 1 : j->job->path[0] ? j->job->path : j->more->tag;
}

// Start a script on core 1: code (`lua -e`), a file, or the prompt (both NULL). Returns NULL, or
// why it couldn't start.
// nargs, args: the words after a file's name, for the script (#1135); copied here.
// tag: the log lines' tag in place of the path's (cron's "cron 3"), set before core 1 starts.
// by: who starts it if `sh` is NULL.
// opts: where its state goes and the most it may allocate (script_opts.h); all zero: PSRAM on a board
// that has it, else SRAM (docs/design/lua-arena.md §5.2), that pool's default limit, and a stack where there is room.
static const char *start_job(const script_lang_t *l, shell_t *sh, const char *code, const char *path, int nargs,
                             char *const *args, const char *cwd, bool bg, const char *tag,
                             const script_by_t *by, const script_opts_t *opts, job_t **started) {
#if SOS_HAVE_FILES
    if (!sh && (!by || !by_valid(by)))
        return "nobody who may starts it";
    // First, for every form (-e, a file, the prompt, a task, the boot's script): the one place
    // every start goes through.
    const char *no_gate = gate_refusal(l, starter(sh, by));
    if (no_gate)
        return no_gate;
#endif
#if SCRIPT_IN_PIECE
    // Two of one line are the two sides of a `|`: a script's output can't go into another one yet. (A session's others,
    // with `&` or stopped by Ctrl-Z, are of other lines.)
    for (const job_t *other = jobs; sh && !bg && other < jobs + JOBS; other++)
        if (other->owner == sh && other->owner_line == shell_job_owner(sh) && job_state(other) != CORE1_IDLE)
            return "a script can't read another script's output: write it to a file";
#endif
    job_t *j = jobs;
    while (j < jobs + JOBS && job_state(j) != CORE1_IDLE)
        j++;
    if (j == jobs + JOBS)
        return JOBS > 1 ? "core 1 has no place for another script ('ps')"
                        : "a script is already running (one at a time; see 'ps')";
    bool psram = !opts->sram && heap_pool_ready(HEAP_POOL_PSRAM);
    // -p asked for the pool: no silent SRAM.
    if (opts->psram && !psram)
        return "-p needs PSRAM, and this board has none";
    // `lua -m`'s for this run (#1137), else the pool's default: 128 KB in SRAM (64 KB on the Plus
    // 2 W), 2 MB in PSRAM (#1169; `mem limit lua` / `lua-psram` in a test build).
    uint32_t limit = opts->limit ? opts->limit
                                 : memlimit_get(psram ? l->limit_psram : l->limit);
    const char *no_run_now = script_run_refusal(l->kind);
    if (no_run_now)
        return no_run_now;
#if SOS_HAVE_FILES
    // Its starter's credential, kept with the job (`cred`). None for this uid (the table is
    // full, permissions.md §8): refused, never run as someone else, "nobody" included.
    const fs_cred_t *cred = files_cred_own(starter(sh, by));
    if (!cred)
        return "no credential record for this user: the board needs a restart";
    // A script file needs the execute flag for the credential it will run as (§3): said here, at
    // the command, or in the log for a task or the boot script.
    if (path) {
        if (sh && cron_refuses(sh, path))       // in a line of root's schedule: said in the log
            return "refused";
        const char *no_run = may_run(cred, path);
        if (no_run)
            return no_run;
        // A root shell's `lua <file>` or `lua -b <file>`: say so if the file isn't root's alone
        // to change: it gets root's rights.
        if (sh)
            files_warn_untrusted(sh, l->name, path);
    }
#endif
    j->lang = l;
    // Nothing of the last script's, on either side.
#if !SCRIPT_IN_PIECE                    // else it starts with values of its own (core1_user_vars())
    core1_statics_clear_scripts();
#endif
    j->taken = 0;
    j->unanswered = false;
    j->net_again_us = 0;
#if SOS_HAVE_FILES
    j->write_card = 0;
    j->write_id = (fs_id_t){0};
#endif
    // Core 1's stack (if parked) and core 0's own part, then the script's memory, above the reserve (#710): in that
    // order, so that what is said to fit is what is left beside them.
    if (!script_run_stack())
        return SCRIPT_START_REFUSED;
    if (!more_take(j)) {
        give_memory(j);
        return SCRIPT_START_REFUSED;
    }
    size_t code_len = code ? strlen(code) : 0;
    size_t args_len = !code && path ? script_args_pack(NULL, nargs, args) : 0;
    const char *no_room = opts->fast ? no_fast_stack(l, limit, psram, code ? code_len + 1 : args_len) : NULL;
    if (!no_room)
        no_room = l->admit(limit, psram);
    char *line = NULL;
    const core1_mem_t *mem =
        no_room ? NULL : take_memory(j, limit, psram, code ? code_len + 1 : args_len, &line);
    if (!mem) {
        give_memory(j);
        return no_room ? no_room : psram ? SCRIPT_START_REFUSED_PSRAM : SCRIPT_START_REFUSED;
    }
    size_t name_at = 0, name_end;
    if (code) {
        memcpy(line, code, code_len + 1);
        j->job->code = line;
        j->job->code_len = code_len;
        snprintf(j->more->desc, sizeof(j->more->desc), "%s %s %s", l->name, l->code_opt, code);
        name_end = strlen(l->name) + 1 + strlen(l->code_opt);
        snprintf(j->more->tag, sizeof(j->more->tag), "%s %s", l->name, l->code_opt);
    } else if (path) {
        if (args_len) {
            j->args = heap_alloc(HEAP_LUA, args_len);
            if (!j->args) {
                give_memory(j);
                return "out of memory";
            }
            script_args_pack(j->args, nargs, args);
            memcpy(line, j->args, args_len);
            j->job->args = line;
            j->job->args_len = args_len;
        }
        snprintf(j->job->path, sizeof(j->job->path), "%s", path);
        utf8_copy(j->more->desc, sizeof(j->more->desc), path);
        name_end = strlen(j->more->desc);
        name_at = path_name_at(path, name_end);
        snprintf(j->more->tag, sizeof(j->more->tag), "%s", tag ? tag : path);
    } else {
        j->job->repl = true;
        snprintf(j->more->desc, sizeof(j->more->desc), "the prompt");
        name_end = strlen(j->more->desc);
        snprintf(j->more->tag, sizeof(j->more->tag), "%s prompt", l->name);
    }
    j->more->name_at = (uint8_t)name_at;
    j->more->name_end = (uint8_t)name_end;
    snprintf(j->job->cwd, sizeof(j->job->cwd), "%s", cwd);
#if SOS_HAVE_FILES
    job_home(j->job->home, sizeof(j->job->home), sh, by);
#endif
    snprintf(j->job->tz_name, sizeof(j->job->tz_name), "%s", settings()->tz_name);
    snprintf(j->job->tz_rule, sizeof(j->job->tz_rule), "%s", settings()->tz_rule);
    j->job->mem_limit = limit;
    j->job->psram = psram;
    j->told->mem = *mem;
    j->job->mem = &j->told->mem;
    j->owner = bg ? NULL : sh;
    j->background = bg;
    j->by_cron = false;
    j->owner_line = j->owner ? shell_job_owner(sh) : NULL;
    j->meter = j->owner ? meter_enter(0, 0) : 0;    // the line's, which runs now
    j->starter_uid = starter(sh, by);
    snprintf(j->starter_name, sizeof(j->starter_name), "%s", sh ? shell_user(sh) : by ? by->name : "");
#if SOS_HAVE_FILES
    j->more->held.alone = roots_unattended(sh, by);
    j->noted = 0;
    j->cred = cred;
    j->more->held.who = cred;
#endif
    j->bg_len = 0;
    j->quota = (log_quota_t){0};
    j->start_us = time_us_64();
    j->gen = runid_next();              // no program's either: edit/taskscreen.h knows both by it
    const char *why = script_run_start(&j->run, l->kind, job_name(j), j->told);
    if (why) {
        heap_release(HEAP_LUA, j->args);
        j->args = NULL;
        j->owner = NULL;
        j->background = false;
        cred_drop(j);
        give_memory(j);
        return why;
    }
    if (started)
        *started = j;
    return NULL;
}

#if SOS_HAVE_FILES
// --- autorun (Lua's) -------------------------------------------------------------------------------------
//
// A few seconds after boot, /var/lua/autorun.lua (if the card has one) starts as a background
// script. Not after a crash or watchdog reset, though, so a script that brings the device down can't do it
// again at every boot: then it's skipped (and logged), and the next normal boot runs it again.

#define AUTORUN_PATH CARD_AUTORUN
#define AUTORUN_DELAY_US 3000000
// A card that answers but isn't ready at 3 s (slow, a passing driver error, a card job holding
// it) is tried again every AUTORUN_RETRY_US until AUTORUN_GIVE_UP_US; then the last try says why
// (#519). No card at all ends it at once, silently: each try against an empty socket without a
// detect pin runs the driver's init and its timeouts in the main loop.
#define AUTORUN_RETRY_US 2000000
#define AUTORUN_GIVE_UP_US 13000000

static bool autorun_done;
static uint64_t autorun_next_us = AUTORUN_DELAY_US;

// When autorun_check() next has something to do: UINT64_MAX once it is done.
static uint64_t autorun_due(void) {
    return autorun_done ? UINT64_MAX : autorun_next_us;
}

const char *script_host_boot_refused(char *todo, size_t size) {
    fs_stat_t st;
    if (fs_card_not_adopted() || fs_stat(&FS_ROOT, AUTORUN_PATH, &st) != FS_OK)
        return NULL;
    char at[sizeof(AUTORUN_PATH)];          // it, or a directory above it
    const char *why = files_untrusted_why(&FS_ROOT, 0, AUTORUN_PATH, at, sizeof(at));
    if (why && at[0]) {
        snprintf(todo, size, "'chown root' and 'chmod go-w' %s", at);
    } else if (why) {                       // no owner or mode is known to be wrong
        snprintf(todo, size, "look for the card's errors in the log ('dmesg')");
    } else if (st.kind == FS_KIND_FILE && !(st.mode & 0111)) {
        why = "isn't marked to run";
        snprintf(todo, size, "look at it and at what it loads, then 'chmod +x' it");
    }
    return why;
}

// True: it is refused, and the log says why and what to do. Its own frame: the path isn't there under the start.
static __attribute__((noinline)) bool boot_refused(void) {
    char todo[SCRIPT_BOOT_TODO];
    const char *why = script_host_boot_refused(todo, sizeof(todo));
    if (!why)
        return false;
    log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "lua: %s not started: it %s", AUTORUN_PATH, why);
    log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "lua: first %s", todo);
    return true;
}

static void autorun_check(void) {
    uint64_t now = time_us_64();
    if (autorun_done || now < autorun_next_us)
        return;
    bool last = now >= AUTORUN_GIVE_UP_US;
    if (!(last ? sdcard_mount(NULL) : sdcard_mount_retry())) {
        if (sdcard_last_mount_no_card()) {      // no card: nothing to run, nothing to say
            autorun_done = true;
            return;
        }
        autorun_next_us = now + AUTORUN_RETRY_US;
        if (!last)
            return;
        autorun_done = true;
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING,
                "lua: %s not started: the card couldn't be mounted", AUTORUN_PATH);
        return;
    }
    autorun_done = true;
    // Nothing runs from a card that isn't adopted (docs/design/permissions.md §6): it could
    // come from a computer or another board.
    if (fs_card_not_adopted()) {
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "lua: %s not started: the card isn't adopted "
                "('sd info')", AUTORUN_PATH);
        return;
    }
    script_stat_t st;
    fs_err_t found = stat_at(&FS_ROOT, AUTORUN_PATH, &st);
    if (found != FS_OK) {
        if (found != FS_NOENT && found != FS_NOPATH && found != FS_NOTDIR)  // none: quiet
            log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "lua: %s not started: %s", AUTORUN_PATH,
                    fs_strerror(found));
        return;
    }
    const char *why = fault_last() ? fault_last() : wdog_caused_reset() ? "watchdog timeout" : NULL;
    if (why) {
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING,
                "lua: %s not started: the last reset was a %s", AUTORUN_PATH, why);
        return;
    }
    if (boot_refused())
        return;
    // The defaults (#1137: autorun takes no options).
    const script_by_t by = {.kind = SCRIPT_BY_BOOT, .uid = SHELL_UID_ROOT, .name = "root"};
    const char *err = start_job(&lua_lang, NULL, NULL, AUTORUN_PATH, 0, NULL, "/", true, NULL,
                                &by, &(script_opts_t){0}, NULL);
    if (err)
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "lua: %s not started: %s", AUTORUN_PATH, err);
    else
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "lua: running %s in the background", AUTORUN_PATH);
}

// --- what only the card's code asks for: cron's background scripts (script_host.h), and the
// script's directory for rm's check of the directories in use (files/rm_cwd.c) -------------

const char *script_host_cwd(unsigned i, const shell_t **sh) {
    for (const job_t *j = jobs; j < jobs + JOBS; j++) {
        int state = job_state(j);
        if ((state != CORE1_START && state != CORE1_RUNNING) || !j->job->cwd[0] || i--)
            continue;
        *sh = j->owner;
        return j->job->cwd;
    }
    return NULL;
}

const char *script_host_start_bg(const script_lang_t *l, const char *path, const char *tag,
                                 const script_opts_t *opts, const script_by_t *by, uint32_t *handle) {
    // An ordinary user's task is that user's (§8.1). It starts in its user's home, root's too, as an `sh` task does.
    const bool user_task = by->kind == SCRIPT_BY_USERS_ENTRY;
    char home[SHELL_PATH_MAX] = "/";
    if (user_task || by->kind == SCRIPT_BY_ROOTS_SCHEDULE)
        files_home_dir(by->uid, by->name, home, sizeof(home));
    job_t *j = NULL;
    const char *err = start_job(l, NULL, NULL, path, 0, NULL, home, true, tag, by, opts, &j);
    if (err || !j)                      // never NULL without an error
        return err ? err : SCRIPT_START_REFUSED;
    // A user's script writes to their cron.log (§8.1); nothing it prints reaches the board's log.
    j->to_file = user_task;
    j->file_failed = false;
    if (user_task) {
        j->file_cred = j->cred;
        snprintf(j->more->file_home, sizeof(j->more->file_home), "%s", home);
    }
    *handle = j->gen;
    j->by_cron = true;
    log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s: running %s in the background (%s)", j->lang->name, j->more->desc,
            j->more->tag);
    return NULL;
}

script_bg_state_t script_host_bg_state(uint32_t handle) {
    if (job_numbered(handle))
        return SCRIPT_BG_RUNNING;
    for (const job_t *j = jobs; j < jobs + JOBS; j++)
        if (handle == j->done_gen)
            return j->done_state;
    return SCRIPT_BG_FAILED;                       // not a background job's handle, or long gone
}

void script_host_bg_stop(uint32_t handle) {
    job_t *j = job_numbered(handle);
    if (j && j->background)
        job_stop(j);
}
#endif // SOS_HAVE_FILES

// --- the command ---------------------------------------------------------------------------

bool script_host_running(void) {
    return job_on_core1(jobs) != NULL;
}

const char *script_host_name(void) {
    const job_t *j = job_on_core1(jobs);
    return j ? job_name(j) : "a script";
}

bool script_host_owns(const void *p, size_t len) {
    for (job_t *j = jobs; (j = job_on_core1(j)) != NULL; j++)
        if (script_run_owns(&j->run, p, len))
            return true;
    return false;
}

bool script_host_runs(const script_lang_t *l) {
    for (job_t *j = jobs; (j = job_on_core1(j)) != NULL; j++)
        if (j->lang == l)
            return true;
    return false;
}

// Of those that run the one that went deepest, else the last one's.
size_t script_host_stack_peak(size_t *size) {
    size_t most = 0, its;
    for (job_t *j = jobs; (j = job_on_core1(j)) != NULL; j++) {
        size_t peak = script_run_stack_peak(&j->run, &its);
        if (peak > most) {
            most = peak;
            *size = its;
        }
    }
    if (most)
        return most;
    *size = last_stack_size;
    return last_stack_peak;
}

size_t script_host_float_peak(void) {
    return last_float_peak;
}

unsigned script_host_in_psram(void) {
    unsigned n = 0;
    for (job_t *j = jobs; (j = job_on_core1(j)) != NULL; j++)
        n += j->job->psram;
    return n;
}

static void forget_owner(job_t *j) {
    leaves_line(j);                             // script_host_poll() finishes up
    if (j->input_asked) {                       // sos.input: its question went with the shell,
        j->input_asked = false;                 // and the script stops as with a running job
        job_stop(j);
    }
    if (j->repl && job_state(j) != CORE1_IDLE) { // the prompt: its question was dropped
        j->job->repl_quit = true;
        job_stop(j);
    }
}

void script_host_forget(shell_t *sh) {
    for (job_t *j = jobs; sh && j < jobs + JOBS; j++)
        if (j->owner == sh)
            forget_owner(j);
}

#define PS_ARGS_MAX 61                  // `ps` shows this much of a script's arguments: a
                                        // space and 60 characters

// The script's words after its name, single-spaced and cut to fit (#1135).
static void words_text(const job_t *j, char words[PS_ARGS_MAX + 4]) {
    size_t n = 0;
    words[0] = '\0';
    for (size_t at = 0; at < j->job->args_len && n <= PS_ARGS_MAX;
         at += strlen(j->args + at) + 1)
        n = n == PS_ARGS_MAX ? n + 1            // full, and another word: cut
                             : n + (size_t)snprintf(words + n, PS_ARGS_MAX + 1 - n, " %s",
                                                    j->args + at);
    if (n > PS_ARGS_MAX)
        strcpy(words + PS_ARGS_MAX, "...");
}

bool script_host_row(script_run_t *run, core1_row_t *r) {
    char words[PS_ARGS_MAX + 4];
    const job_t *j = job_at(run);
    if (!j)
        return false;
    words_text(j, words);
    r->uid = j->starter_uid;
    r->user = j->starter_name;
    r->shell = j->owner;
    r->line = j->owner_line;
    r->cron = j->by_cron;
    if (j->input_asked && (r->state == CORE1_ROW_RUNS || r->state == CORE1_ROW_WAITS))
        r->state = CORE1_ROW_ASKS;
    r->mem_bytes = j->job->mem_limit;
    r->used_bytes = mem_used(j, 0);
    snprintf(r->what, sizeof r->what, "%.*s%s", (int)sizeof j->more->desc - 1, j->more->desc, words);
    core1_row_name(r, j->more->name_at, j->more->name_end);
    return true;
}

static void kill_job(job_t *j) {
    if (j->repl)
        j->job->repl_quit = true;               // the prompt: leave it, not just the line
    job_stop_elsewhere(j);
}

void script_host_kill(script_run_t *r) {
    job_t *j = job_at(r);
    if (j)
        kill_job(j);
}

#if !SCRIPT_IN_PIECE
// The kinds': core 1's only task, on the Pico 2 W.
static script_run_t *script_host_one(void) {
    job_t *j = job_on_core1(jobs);
    return j ? &j->run : NULL;
}

void script_kind_cut(const char *why) {
    script_host_cut(script_host_one(), why);
}

bool script_kind_row(unsigned i, core1_row_t *r) {
    return !i && script_host_row(script_host_one(), r);
}

const char *script_kind_kill(uint32_t id) {
    (void)id;
    script_host_kill(script_host_one());
    return NULL;
}

bool script_kind_at_prompt(void) {
    return script_host_at_prompt(script_host_one());
}
#endif

// A script `uid` started, the first from `j` on; NULL: none. Never root's or "nobody"'s (a shell's without a channel).
static job_t *job_by(uint16_t uid, job_t *j) {
    if (shell_user_is_root(uid) || uid == SHELL_UID_NOBODY)
        return NULL;
    for (; j < jobs + JOBS; j++)
        if (job_state(j) != CORE1_IDLE && j->starter_uid == uid)
            return j;
    return NULL;
}

bool script_host_user_running(uint16_t uid) {
    return job_by(uid, jobs) != NULL;
}

bool script_host_stop_user(uint16_t uid) {
    bool any = false;
    for (job_t *j = jobs; (j = job_by(uid, j)) != NULL; j++) {
        kill_job(j);
        any = true;
    }
    return any;
}

// The command's forms, and the command has failed. In brackets when it may also be typed alone (a prompt).
static void host_usage(shell_t *sh, const script_lang_t *l) {
    const char *open = l->release ? "[" : "", *close = l->release ? "]" : "";
#if SOS_HAVE_FILES
    shell_eprintf(sh, "usage: %s " SCRIPT_OPTS_USE " %s<file> [<arg>...] | -b <file> [<arg>...] | %s <code>%s\n",
                  l->name, open, l->code_opt, close);
#else
    shell_eprintf(sh, "usage: %s " SCRIPT_OPTS_USE " %s%s <code>%s  (" SCRIPT_NO_CARD ": no script files)\n",
                  l->name, open, l->code_opt, close);
#endif
    shell_job_misused(sh);
}

void script_host_command(shell_t *sh, int argc, char **argv, const script_lang_t *l) {
    // The options first, with any form that starts a script (script_opts.h): -p or -s, -f, where its
    // state goes, and -m <size>, its limit for this run (#1137), which any user may pass: the
    // reserve and the pool's room still hold.
    script_opts_t o;
    int after = 1;                              // the first word after the options
    const char *bad = script_opts_take(argc, argv, &after, &o);
    if (bad) {
        shell_eprintf(sh, "%s: %s\n", l->name, bad);
        shell_job_failed(sh);
        return;
    }
    if (after > 1) {
        argc -= after - 1;
        argv += after - 1;
    }
    const char *opt = argc > 1 ? argv[1] : NULL;
    if (!opt && !l->release) {                  // a language without a prompt
        host_usage(sh, l);
        return;
    }
    // After a '|' only a script that runs here reads the pipe (sos.stdin): -b and the prompt
    // are refused before they do anything, so an aborted line leaves no side effect.
    if (shell_input_piped(sh) && (!opt || !strcmp(opt, "-b"))) {
#if SOS_HAVE_FILES
        shell_eprintf(sh, "%s: %s doesn't read a pipe; use %s <file> or %s %s <code>\n", l->name,
                      !opt ? "the prompt" : opt, l->name, l->name, l->code_opt);
#else
        shell_eprintf(sh, "%s: %s doesn't read a pipe; use %s %s <code>\n", l->name,
                      !opt ? "the prompt" : opt, l->name, l->code_opt);
#endif
        shell_job_failed(sh);
        return;
    }
    const char *code = NULL, *file = NULL, *err;
    char path[SCRIPT_REQ_PATH_MAX];
    bool bg = false;
    int nargs = 0;                              // the words after <file>: the script's (#1135)
    char **args = NULL;
    char *joined = NULL;                        // the code, of several words
    if (opt && !strcmp(opt, l->code_opt)) {
        // The code is free text: the words after -e, single-spaced (`lua -e print(1 +  1)`), or
        // one quoted word kept as it is (`lua -e 'print("a  b")'`).
        // Not words_join(): names in place of a pattern don't lie one after the other.
        size_t len = 0;
        for (int i = 2; i < argc; i++)
            len += strlen(argv[i]) + 1;
        code = argc == 3 ? argv[2] : NULL;
        if (argc > 3) {
            joined = heap_alloc(HEAP_LUA, len);
            if (!joined) {
                shell_eprintf(sh, "%s: out of memory\n", l->name);
                shell_job_failed(sh);
                return;
            }
            size_t at = 0;
            for (int i = 2; i < argc; i++)
                at += (size_t)snprintf(joined + at, len - at, "%s%s", i > 2 ? " " : "", argv[i]);
            code = joined;
        }
        if (!code || !*code) {
            heap_release(HEAP_LUA, joined);
            shell_eprintf(sh, "usage: %s " SCRIPT_OPTS_USE " %s <code>\n", l->name, l->code_opt);
            shell_job_misused(sh);
            return;
        }
    } else if (opt) {
#if !SOS_HAVE_FILES // no script file to run: -e and the prompt stay
        host_usage(sh, l);
        return;
#else
        bg = !strcmp(opt, "-b");
        int at = bg ? 2 : 1;
        file = argc > at ? argv[at] : "";
        if (!*file || *file == '-') {               // (`lua ./-x` runs a file called -x)
            if (!bg) {
                host_usage(sh, l);
                return;
            }
            shell_eprintf(sh, "usage: %s " SCRIPT_OPTS_USE " -b <file> [<arg>...]\n", l->name);
            shell_job_misused(sh);
            return;
        }
        nargs = argc - at - 1;
        args = argv + at + 1;
        if (!path_resolve(sh->cwd, file, path, sizeof(path))) {
            shell_eprintf(sh, "%s: path too long\n", l->name);
            shell_job_failed(sh);
            return;
        }
        if (!sdcard_mount(sh))
            return;                             // said why and failed it
        fs_err_t walk = asdir_check(files_cred(sh), sh->cwd, file, path);
        if (walk != FS_OK) {
            shell_eprintf(sh, "%s: %s: %s\n", l->name, file, fs_strerror(walk));
            shell_job_failed(sh);
            return;
        }
#endif
    }
    // A pipe into a script that runs here (not in the background, not the prompt): sos.stdin.
    // The flag is the running job's, so it changes only once this job has started: a rejected
    // second `lua` must not touch the first script's input (#482).
    bool piped = !bg && (code || file) && shell_input_piped(sh);
    job_t *j = NULL;
    err = start_job(l, sh, code, file ? path : NULL, nargs, args, sh->cwd, bg, NULL, NULL, &o, &j);
    heap_release(HEAP_LUA, joined);             // the script has its own
    if (!err && !j)                     // never: a start gives an error or a script
        err = SCRIPT_START_REFUSED;
    if (err) {
        shell_eprintf(sh, "%s: %s\n", l->name, err);
        shell_job_failed(sh);
        return;
    }
    j->stdin_piped = piped;
    if (bg) {
        shell_eprintf(sh, "%s runs in the background; output goes to the log ('dmesg'). "
                      "'ps', 'kill'.\n", j->more->desc);
        return;
    }
    if (j->job->repl) {
        j->repl = true;
        j->repl_more = j->repl_reset_next = false;
        j->repl_hist = heap_alloc(HEAP_LUA, SHELL_HISTORY_BYTES);
        if (j->repl_hist)
            memset(j->repl_hist, 0, SHELL_HISTORY_BYTES);
        shell_printf(sh, "%s on core 1. Ctrl-C interrupts; Ctrl-D or 'exit' leaves.\n", l->release);
        repl_ask(j, sh);
        return;
    }
    shell_run_job(sh, job_step, job_arg(j));
}
