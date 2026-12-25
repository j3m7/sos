// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a script on core 1, whatever its language (script_lang.h): the shell command, and the requests the script on core 1 makes
// (files on the SD card, log, time, HTTPS). Requests are answered from the main loop, one per
// pass, each a bounded amount of work, so the watchdog, SSH and the console keep going whatever
// the script does. The script's output goes to the shell that started it, as fast as that
// shell's channel takes it.

#include "script/script_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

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
#include "core/settings.h"
#include "core/wdog.h"
#include "edit/fshost.h"
#include "files/path.h"
#if SOS_HAVE_FILES                      // the card's files (serve_file()); autorun.lua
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
#if SOS_HAVE_FILES && SOS_HAVE_MAIL
#include "script/script_mail.h"
#define SCRIPT_MAIL 1                   // sos.mail
#else
#define SCRIPT_MAIL 0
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
#include "script/script_screen.h"
#include "script/script_screen_view.h"
#include "shell/words.h"
#include "time/timesync.h"

CORE1_READS script_job_t script_job;          // core 0's (script_bridge.h), which core 1 reads
CORE1_READS script_ans_t script_ans;
CORE1_READS volatile uint32_t script_out_tail;

// The language of the script that runs, or ran last; NULL before the first. Changed only in
// start_job(), once no script runs.
static const script_lang_t *lang;
static shell_t *owner;                  // shell that started the script; NULL once it's gone
// The words after a script's name, core 0's own copy for `core1`, freed when the script ends. What the
// script reads (script_job.args, and script_job.code) is another copy, in its own block: it may write
// there, so core 0 doesn't read that one again.
static char *owner_args;
static bool background;                 // started with `-b` or at boot: output to the log
// Who started the running script (permissions.md §8, §10), recorded at its start: `core1 stop` and
// the path and arguments `core1` shows are for them and root. The uid is kept, since `owner`
// goes with its shell; the name is what `core1` says. A script of cron's or the boot's is
// "nobody"'s. `sched_started` is "started by root's schedule or the boot": the only scripts
// that may call sos.reboot and sos.dmesg.
static uint16_t starter_uid;
static char starter_name[SHELL_USER_MAX + 1];
static bool sched_started;
// Whose a background script is that no shell started (cron's Lua tasks, script_host_start_bg()): an
// ordinary user's task has its user's uid and name, and is not "started by root's schedule". Else
// (root's task, the boot's autorun) "nobody", and it is. Set around start_job() only.
static uint16_t bg_uid = SHELL_UID_NOBODY;
static const char *bg_name = "";
#if SOS_HAVE_FILES
// Who the running script is to the file layer (permissions.md §8): its starter's record, with
// root's turned into "nobody" (script_uid()), taken from files_cred_own() at the start and
// kept with the job, since a `lua -b` script outlives its shell. A fixed record (files.c): `user
// del` turns a removed user's into "nobody"'s. Every file call a script's request makes (core 1
// asks, core 0 serves here, docs/design/ext4.md §4.6 rule 9) is as this one.
static const fs_cred_t *script_cred = &FS_USER;
#endif
static bool stdin_piped;                // a pipe comes into the script (`<command> | lua f`):
                                        // sos.stdin reads it from job_step(); else it's empty
// sos.input (#1138): the script's question is with its shell (shell_ask_eof()) and no step of
// the script's job runs until the answer starts one again (input_answer()). The prompt is the
// shell's to redraw until then, so it is kept here.
static bool input_asked;
static bool input_over_told;    // the script has had nil because the shell's input is over (#1155)
static char input_prompt[SCRIPT_INPUT_PROMPT_MAX + 1];
static void input_answer(shell_t *sh, char *answer, void *arg);
static const char *input_nobody(void);
static const char *at_prompt(const char *what);
static bool screen_view_open(void);
static char job_desc[48];               // what's running, for `core1` and its start and end
// What the job's own log lines are tagged with: the script's path, or "lua -e" for code given
// on the command line (its code would make a long, noisy prefix on every line).
static char job_tag[48];

// What a script puts in the log (sos.log, and a background script's output) goes in at most
// SCRIPT_LOG_PER_SEC lines a second; beyond that lines are counted and dropped, so a script
// logging in a loop doesn't push everything else (failed logins, warnings) out of the log
// history. Always the user facility, tagged with the script.
#define SCRIPT_LOG_PER_SEC 10

// A network request not answered yet is served again after this at the latest: its answer wakes
// the loop (WAKE_NET), its timeouts don't.
#define SCRIPT_NET_POLL_US 100000u
static log_quota_t script_quota;

#if SOS_HAVE_FILES
// A user's scheduled script (script_host_start_bg() with a user): what it prints and logs goes to
// the cron.log of their home, as them, not to the board's log (permissions.md §8.1). If that
// can't be written it is said once in the log, and the lines go nowhere.
static bool job_to_file;
static bool job_file_failed;
static const fs_cred_t *job_file_cred;
static char job_file_home[SHELL_PATH_MAX];

static void job_file_line(const char *text) {
    char line[LOG_LINE_MAX + 64];
    snprintf(line, sizeof(line), "%s: %s", job_tag, text);
    const char *why = cron_port_user_log(job_file_cred, job_file_home, line);
    if (why && !job_file_failed) {
        job_file_failed = true;
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "%s: its output can't go to %s/" CRON_USER_LOG ": "
                "%s", job_tag, job_file_home, why);
    }
}
#endif

// One line of the script's, at `level`: the log's, or the user's file.
static void job_line(int level, const char *text) {
#if SOS_HAVE_FILES
    if (job_to_file) {
        job_file_line(text);
        return;
    }
#endif
    log_msg(SOS_LOG_USER | level, "%s: %s", job_tag, text);
}

static void script_log_dropped(void) {
    unsigned n = log_quota_dropped(&script_quota);
    if (n) {
        char text[64];
        snprintf(text, sizeof(text), "... %u lines dropped (more than %d a second)", n,
                 SCRIPT_LOG_PER_SEC);
        job_line(SOS_LOG_INFO, text);
    }
}

// One line from the script, if the rate limit lets it through.
static void script_log(int level, const char *text) {
    if (!log_quota_take(&script_quota, SCRIPT_LOG_PER_SEC))
        return;
    script_log_dropped();
    job_line(level, text);
}
static uint64_t job_start_us;
// Each job's number (script_host_start_bg()'s handle), and how the last background job ended.
static uint32_t job_gen;
// Read only by script_host_bg_state() (cron's, card-only): with no card, GCC drops both (#1097).
static uint32_t done_gen;
static script_bg_state_t done_state;

// Where the script is: CORE1_IDLE while core 1 holds no script of ours; else the runner's state
// (core/core1.h), from its start until finish() ends it. While files it left open are being closed it
// still runs, as far as anybody else is concerned.
static int job_state(void) {
    if (!lang || core1_kind() != lang->kind)
        return CORE1_IDLE;
#if SCRIPT_FILES
    if (core1_task.state == CORE1_DONE && script_files_left())
        return CORE1_RUNNING;
#endif
    return core1_task.state;
}

// The script's shell jobs carry its number (job_gen) as their argument. `core1 stop` can free the
// script while the shell's output is stalled and none of its jobs run (stop_release(), #1046): a
// job that then goes on must not take the next script, perhaps the same shell's, for its own.
#define JOB_ARG ((void *)(uintptr_t)job_gen)

static bool job_gone(const void *arg) {
    return (uint32_t)(uintptr_t)arg != job_gen || job_state() == CORE1_IDLE;
}

// Such a job's end: said to its shell, unless it is being cancelled. Without the language's name: `lang`
// may be the next script's by now.
static bool job_gone_say(shell_t *sh, const char *what, bool cancel) {
    if (!cancel) {
        shell_eprintf(sh, "the %s was stopped ('core1 stop')\n", what);
        shell_job_failed(sh);
    }
    return false;
}

// Ask our script to stop (Ctrl-C, its shell gone, `core1 stop`); nothing if core 1 runs none.
static void job_stop(void) {
    if (job_state() != CORE1_IDLE)
        core1_stop();
}

// `core1 stop` (or its user's removal) was asked: once core 1 is done, what the script printed has
// this long to go out, then the script is freed without it (stop_release()).
#define STOP_OUTPUT_US 1000000u
static bool stop_elsewhere;             // asked, until finish()
static uint64_t stop_free_at;           // when the script is freed; 0: core 1 isn't done yet

static void job_stop_elsewhere(void) {
    stop_elsewhere = true;
    job_stop();
}

// The script may still act: its shell is there, or it runs in the background. A script whose
// shell has gone has been stopped and changes nothing more.
static bool script_alive(void) {
    return owner || background;
}

// --- answering requests ----------------------------------------------------------------------

// Core 0's messages reach the script whole (#220). The longest are http_error()'s, bounded by
// HTTP_ERROR_MAX; the rest (the file layer's, paths, "interrupted") are shorter.
_Static_assert(sizeof(script_ans.error) >= HTTP_ERROR_MAX, "script_ans.error must hold any HTTP error");

static uint32_t taken;                  // the request in script_ans: its number
static void mail_drop(void);

// Is a request waiting? Its fields are core 0's own from the first look on (script_bridge.h).
static bool req_take(void) {
    uint32_t seq = script_req.seq;
    if (seq == script_ans.seq || core1_task.state == CORE1_DONE)
        return false;                   // (a script that is over waits for no answer)
    if (seq == taken)
        return true;                    // taken up in an earlier pass
    __dmb();                            // the fields after their number, as core 1 wrote them (#518)
    script_ans.type = script_req.type;
    memcpy(script_ans.path, script_req.path, sizeof(script_req.path));
    script_ans.path[sizeof(script_req.path) - 1] = '\0';
    script_ans.offset = script_req.offset;
    script_ans.place = script_req.place;
    script_ans.arg = script_req.arg;
    script_ans.mark = script_req.mark;     // or the call, which is smaller
    script_ans.run = script_req.run;
    script_ans.len = script_req.len;
    taken = seq;
    mail_drop();                        // a move whose request core 1 replaced before its answer
    return true;
}

// It is answered: core 1 goes on.
static void req_done(void) {
    __dmb();
    script_ans.seq = taken;
    __sev();
}

// The payload as a string of core 0's own, in place of the path, which the caller has used: up to
// SCRIPT_REQ_PATH_MAX bytes, as much as any request's text is used of.
_Static_assert(SCRIPT_REQ_PATH_MAX >= SHELL_LINE_MAX && SCRIPT_REQ_PATH_MAX > LOG_LINE_MAX &&
               SCRIPT_REQ_PATH_MAX > SCRIPT_REBOOT_WHY_MAX, "req_text() holds a message, a line or a reason");
static const char *req_text(void) {
    memcpy(script_ans.path, script_job.data, sizeof(script_ans.path) - 1);
    script_ans.path[sizeof(script_ans.path) - 1] = '\0';
    return script_ans.path;
}

// Bytes in the output ring. Never more than it holds: after a head that can't be, its last bytes.
static uint32_t out_waiting(void) {
    uint32_t head = script_out_head, n = head - script_out_tail;
    if (n > SCRIPT_OUT_SIZE) {
        script_out_tail = head - SCRIPT_OUT_SIZE;
        n = SCRIPT_OUT_SIZE;
    }
    return n;
}

static void out_drop(void) {
    script_out_tail = script_out_head;
}

// For the kind's `cut` (core/core1.h): core 1 was reset under the script. Its statics are core 0's now, and hold
// whatever it had written: they get the answer a script that failed leaves.
void script_host_cut(const char *why) {
    script_ans.seq = taken = script_req.seq;          // no request of its is answered any more
    script_left.ok = false;
    script_left.mem_peak = 0;
    script_left.repl_done = script_job.repl_seq;
    script_left.repl_incomplete = 0;
    script_left.repl_names_len = 0;
    snprintf(script_left.error, sizeof(script_left.error), "%s", why);
}

// Why the script failed, once core 1 is done with it.
static const char *left_error(void) {
    script_left.error[sizeof(script_left.error) - 1] = '\0';
    return script_left.error;
}

static bool req_error(const char *msg) {
    snprintf(script_ans.error, sizeof(script_ans.error), "%s", msg);
    script_ans.result = -1;
    return false;
}

#if SOS_HAVE_FILES
// --- the card's files: sos.read and the rest, sos.hashfile, sos.http.download's file ----------

// Normalize the request's path and make sure the card is there.
static bool req_path(char *out) {
    if (!path_resolve("/", script_ans.path, out, SCRIPT_REQ_PATH_MAX))
        return req_error("path too long");
    if (!sdcard_mount(NULL))
        return req_error("no SD card");
    return true;
}

static bool req_may_write(const char *path) {
    // A script never has root's rights, even when root started it: the console's extra rights are
    // for what the person there types, not for code they run. So every file layer call a script's
    // request makes is as script_cred, whose owners and modes the layer tests (permissions.md §8).
    (void)path;
    if (!script_alive())
        return req_error("not allowed to change this path");
    return true;
}

// The file or directory the script is reading, held open from one request to the next
// (script_held.h, #517); let go by any other request and by finish().
static script_held_t held;

// A read or stat failure that means nothing is there: sos.read and sos.stat give
// SCRIPT_REQ_NOT_FOUND for it (a missing entry, a missing or file directory on the way, a name no
// card can hold).
static bool not_found(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR || err == FS_INVAL ||
           err == FS_NAMETOOLONG;
}

static void serve_read(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    size_t n = 0;
    if (!req_path(path)) {
        script_held_release(&held);
        return;
    }
    held.run = script_ans.run;                     // the script's own file is read to run (§4)
    int r = script_held_read_id(&held, path, script_ans.offset, files_card(), time_us_64(),
                             &script_ans.mark, script_job.data, SCRIPT_REQ_DATA, &n, &script_ans.mark);
    held.run = false;
    if (r == SCRIPT_HELD_CARD_CHANGED || r == FS_STALE) {     // the held handle's card, gone
        req_error(FILES_CARD_CHANGED);
        return;
    }
    if (r == SCRIPT_HELD_FILE_CHANGED) {
        req_error("the file was replaced or cut while being read");
        return;
    }
    if (r != FS_OK) {
        req_error(fs_strerror((fs_err_t)r));
        if (not_found((fs_err_t)r))
            script_ans.result = SCRIPT_REQ_NOT_FOUND;
        return;
    }
    script_ans.len = (uint32_t)n;
    script_ans.result = (int64_t)n;
}

// The card a write's first chunk landed on (script_bridge.h, LR_WRITE_*). Not a Lua permission
// (#415): the host's file service keeping one write on one card (#446).
static files_card_t write_card;

static void serve_write(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    fs_file_t f;
    if (!req_path(path) || !req_may_write(path))
        return;
    if (script_ans.len > SCRIPT_REQ_DATA) {
        req_error("too long");
        return;
    }
    // Not locked against its own script; and a file made in the held directory is let go of too
    // (#990: an open FatFs DIR didn't see its directory grow past the size it opened with).
    if ((held.kind != SCRIPT_HELD_NONE && !strcmp(held.path, path)) || script_held_is_child(&held, path))
        script_held_release(&held);
    if (script_ans.offset == LR_WRITE_MORE) {
        if (files_card_changed(write_card)) {
            req_error(FILES_CARD_CHANGED);
            return;
        }
    } else {
        write_card = files_card();
    }
    // A download's .part (LR_WRITE_NEW) is private until it takes its mode at the finish's rename
    // (permissions.md §5).
    unsigned mode = FS_O_WRITE | FS_O_CREATE |
                    (script_ans.offset == LR_WRITE_FIRST ? FS_O_TRUNC
                     : script_ans.offset == LR_WRITE_NEW ? FS_O_EXCL | FS_O_PRIVATE : FS_O_APPEND);
    fs_err_t err = fs_open(&f, script_cred, path, mode);
    if (err == FS_EXIST) {
        req_error("exists (move or remove it)");
        return;
    }
    size_t n = 0;
    if (err == FS_OK) {
        fs_err_t we = fs_write(&f, script_job.data, script_ans.len, &n);
        fs_err_t ce = fs_close(&f);
        // A short write (FS_NOSPC) is said after the close's own result, as before.
        err = we == FS_NOSPC ? FS_OK : we;
        if (err == FS_OK)
            err = ce;
        if (err == FS_OK && n != script_ans.len)
            err = FS_NOSPC;                     // card full
    }
    if (err != FS_OK) {
        req_error(fs_strerror(err));
        return;
    }
    script_ans.result = (int64_t)n;
}

static void serve_list(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (!req_path(path)) {
        script_held_release(&held);
        return;
    }
    uint32_t used = 0;
    int64_t count = 0;
    int r = script_held_list(&held, path, &script_ans.place, &script_ans.arg, files_card(),
                          time_us_64(), script_job.data, SCRIPT_REQ_DATA, &used, &count);
    if (r == SCRIPT_HELD_CARD_CHANGED || r == FS_STALE) {     // the held handle's card, gone
        req_error(FILES_CARD_CHANGED);
        return;
    }
    if (r == SCRIPT_HELD_FILE_CHANGED) {
        req_error("the directory was replaced while being read");
        return;
    }
    if (r != FS_OK) {
        req_error(fs_strerror((fs_err_t)r));
        return;
    }
    script_ans.len = used;
    script_ans.result = count;
}

// The pending LR_REMOVE names an entry of the directory held (script_held_is_child()).
static bool removes_held_child(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    return path_resolve("/", script_ans.path, path, sizeof(path)) && script_held_is_child(&held, path);
}

// An entry of the held directory was removed: the entry read for its next page may be it.
static void removed_held_child(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (path_resolve("/", script_ans.path, path, sizeof(path)))
        script_held_removed(&held, path);
}

// sos.dir's loop ended (a break, an error, Ctrl-C): let go of its directory now, not after
// SCRIPT_HELD_IDLE_US, so the script can remove or rename it. Anything else held stays (a file an
// outer sos.lines loop reads).
static void serve_dir_close(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (held.kind == SCRIPT_HELD_DIR && path_resolve("/", script_ans.path, path, sizeof(path)) &&
        !strcmp(path, held.path))
        script_held_release(&held);
}

// sos.remove and sos.mkdir: fs_remove() or fs_mkdir(), as the script.
static void serve_change(fs_err_t (*op)(const fs_cred_t *, const char *)) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (!req_path(path) || !req_may_write(path))
        return;
    fs_err_t err = op(script_cred, path);
    if (err != FS_OK)
        req_error(fs_strerror(err));
}

// What is at `path`, looked up as `who`: its size, time and kind in *st, or why not. Not inlined: the fs_stat_t
// (288 bytes) is in this frame only, not in serve_rename()'s or serve_stat()'s under their own
// work, nor in autorun_check()'s under the job's start.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  script_stat_t *st) {
    fs_stat_t fst;
    fs_err_t err = fs_stat(who, path, &fst);
    if (err == FS_OK)
        *st = (script_stat_t){ .size = fst.size, .time = fst.mtime, .dir = fst.kind == FS_KIND_DIR,
                            .dated = true };
    return err;
}

// sos.rename: both paths must be ones a script may change. With offset 1, a file at `to` is
// removed first (not a directory), so the rename replaces it; there's a moment with only `from`.
static void serve_rename(void) {
    char from[SCRIPT_REQ_PATH_MAX], to[SCRIPT_REQ_PATH_MAX];
    if (!req_path(from) || !req_may_write(from))
        return;
    if (!path_resolve("/", req_text(), to, sizeof(to))) {
        req_error("path too long");
        return;
    }
    if (!req_may_write(to))
        return;
    // One entry (the same path, or one inode under two names): with replace, the unlink would
    // delete it. A directory into itself (#492).
    samepath_t same = samepath_move(script_cred, from, to);
    const char *refused = samepath_refusal(same);
    if (refused) {
        req_error(refused);
        return;
    }
    // A download's .part put in place: only on the card its pieces went to (#446).
    if ((script_ans.offset & LR_RENAME_FINISH) && files_card_changed(write_card)) {
        req_error(FILES_CARD_CHANGED);
        return;
    }
    // The root is never in the way: f_stat() refused it, where fs_stat() gives a directory, and
    // the rename then says why it can't be done, as before.
    // The finished .part takes the mode of the file it replaces, or a new file's, before that file
    // goes (fs_take_mode()). Failing, the file at `to` stays and nothing is renamed: the script
    // gets the error. As the script, as every call here.
    if (script_ans.offset & LR_RENAME_FINISH) {
        fs_err_t err = fs_take_mode(script_cred, from, to, FS_MODE_FILE);
        if (err != FS_OK) {
            req_error(fs_strerror(err));
            return;
        }
    }
    script_stat_t ts;
    bool replace = script_ans.offset & LR_RENAME_REPLACE;
    if (replace && strcmp(to, "/") && stat_at(script_cred, to, &ts) == FS_OK && ts.dir) {
        req_error("a directory is in the way");
        return;
    }
    // In one step: whatever fails, the file at `to` stays.
    fs_err_t err = fs_rename(script_cred, from, to, replace ? FS_RENAME_REPLACE : 0);
    if (err != FS_OK)
        req_error(fs_strerror(err));
}

// sos.copy's first question: do `from` and `to` name one entry (samepath.h)?
// Copying a file onto itself would truncate it (the first write creates `to` anew).
static void serve_same(void) {
    char from[SCRIPT_REQ_PATH_MAX], to[SCRIPT_REQ_PATH_MAX];
    if (!req_path(from))
        return;
    if (!path_resolve("/", req_text(), to, sizeof(to))) {
        req_error("path too long");
        return;
    }
    samepath_t same = samepath_move(script_cred, from, to);
    if (same == SAMEPATH_TOO_LONG) {
        req_error("path too long");
        return;
    }
    script_ans.result = same == SAMEPATH_SAME;
}

// sos.stat: size, kind and time; SCRIPT_REQ_NOT_FOUND if there's nothing at the path.
static void serve_stat(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    if (!req_path(path))
        return;
    script_stat_t st = {0};
    if (!strcmp(path, "/")) {                   // the root: a directory, no size or time
        st.dir = true;
    } else {
        // A directory's size and time as the card has them; a time of 0 is a date, 1970-01-01.
        fs_err_t err = stat_at(script_cred, path, &st);
        if (err != FS_OK) {
            req_error(fs_strerror(err));
            if (not_found(err))
                script_ans.result = SCRIPT_REQ_NOT_FOUND;
            else if (err == FS_ACCES)
                script_ans.result = SCRIPT_REQ_REFUSED;
            return;
        }
    }
    memcpy(script_job.data, &st, sizeof(st));
    script_ans.len = sizeof(st);
}

// sos.hashfile: one request reads and hashes for at most this long (sums.c's STEP_US).
#define HASH_FILE_STEP_US 20000

// sos.hashfile's step (SCRIPT_HASH_FILE): result the bytes hashed, 0 at the end.
static void serve_hash_file(void) {
    char path[SCRIPT_REQ_PATH_MAX];
    uint64_t got;
    if (!req_path(path)) {
        script_hash_drop();
        return;
    }
    const char *err = script_hash_file(script_cred, path, script_job.data, SCRIPT_REQ_DATA, HASH_FILE_STEP_US, &got);
    if (err)
        req_error(err);
    else
        script_ans.result = (int64_t)got;
}

// Before any request: the script has moved on from what it read, so what is held is let go of,
// except for:
// - LR_READ, LR_LIST: the reads that use it (another path lets go in script_held.c);
// - LR_WRITE: sos.copy writes each chunk it reads, and the file it reads stays held across
//   them; a write to that file, or one that makes an entry in the held directory, lets go
//   first, in serve_write();
// - LR_REMOVE of an entry of the held directory: a sos.dir loop that deletes what it is given
//   keeps its directory open (#990); removing never grows a directory;
// - LR_DIR_CLOSE, which lets go only of its own directory.
// Everything else lets go, so nothing that can make or grow an entry in a held directory
// runs while it is open (LR_MKDIR, LR_RENAME either side, and the rest), as an open exFAT DIR
// didn't see entries past the size it opened with (#990). Kept over ext4, whose listing in hash
// order may or may not show an entry made during it. True if an LR_REMOVE keeps it.
static bool held_before(void) {
    bool kept_for_remove = script_ans.type == LR_REMOVE && removes_held_child();
    if (script_ans.type != LR_READ && script_ans.type != LR_LIST && script_ans.type != LR_WRITE &&
        script_ans.type != LR_DIR_CLOSE && !kept_for_remove)
        script_held_release(&held);
    return kept_for_remove;
}

static void held_drop(void) { script_held_release(&held); }
// No script: the next one's credential is set at its start (start_job()).
static void cred_drop(void) {
    script_cred = &FS_USER;
    held.who = NULL;
}
static void held_idle(void) { script_held_idle(&held, time_us_64()); }

#if SCRIPT_FILES
_Static_assert(SCRIPT_REQ_DATA == SOS_IO_MAX && sizeof(script_call_t) <= sizeof(script_file_mark_t),
               "a call's data is a request's, and req_take() copies all of it");

// LR_FILES. What the script was reading has been let go of (held_before()), so a file of its own isn't
// in the way. False: not finished.
static bool serve_call(void) {
    openfiles_req_t q = { .number = script_ans.call.number, .len = script_ans.len };
    memcpy(q.arg, script_ans.call.arg, sizeof(q.arg));
    // As req_may_write(): nothing is changed once nobody is there. The script is being stopped.
    if (!script_alive()) {
        req_error("interrupted");
        return true;
    }
    openfiles_ans_t a;
    const char *why;
    if (!script_files_serve(script_cred, &q, script_job.data, &a, &why))
        return false;
    script_ans.len = a.len;
    if (a.value < 0) {
        req_error(why);
        script_ans.arg = (uint32_t)-a.value;
    } else {
        script_ans.result = a.value;
        script_ans.arg = a.end;
    }
    return true;
}

// Core 1 is done: what the script left open is closed, one a pass, before anybody hears of the end. A
// close that fails is the script's failure.
static void files_end(void) {
    if (!lang || core1_kind() != lang->kind || core1_task.state != CORE1_DONE || !script_files_left())
        return;
    const char *why;
    if (script_files_close_one(&why))
        loop_due_now();
    if (why && script_left.ok) {
        script_left.ok = false;
        snprintf(script_left.error, sizeof(script_left.error), "a file it left open: %s", why);
    }
}
#else
static bool serve_call(void) {
    req_error("unknown request");
    return true;
}

static void files_end(void) {}
#endif

// A request about the card's files: answered, and true; false if it isn't one.
static bool serve_file(bool kept_for_remove) {
    switch (script_ans.type) {
    case LR_READ:   serve_read(); break;
    case LR_WRITE:  serve_write(); break;
    case LR_LIST:   serve_list(); break;
    case LR_DIR_CLOSE: serve_dir_close(); break;
    case LR_REMOVE:
        if (script_ans.offset == LR_REMOVE_CLEANUP && files_card_changed(write_card))
            req_error(FILES_CARD_CHANGED);  // the name is another card's now (#446)
        else
            serve_change(fs_remove);
        if (kept_for_remove && !script_ans.error[0])
            removed_held_child();
        break;
    case LR_MKDIR:  serve_change(fs_mkdir); break;
    case LR_RENAME: serve_rename(); break;
    case LR_STAT:   serve_stat(); break;
    case LR_SAME:   serve_same(); break;
    default:        return false;
    }
    return true;
}
#else
// No card on this board (build-targets.md §3): the file functions stay in the sos table, and
// each answers nil, SCRIPT_NO_CARD, as they do with a card taken out, so a script that checks
// runs unchanged. sos.features().FILES says so up front.
static void serve_hash_file(void) {
    script_hash_drop();
    req_error(SCRIPT_NO_CARD);
}

static bool held_before(void) { return false; }
static void held_drop(void) {}
static void cred_drop(void) {}
static void held_idle(void) {}
static void files_end(void) {}
static bool serve_call(void) {
    req_error(SCRIPT_NO_CARD);
    return true;
}

static bool serve_file(bool kept_for_remove) {
    (void)kept_for_remove;
    switch (script_ans.type) {
    case LR_READ: case LR_WRITE: case LR_LIST: case LR_DIR_CLOSE: case LR_REMOVE:
    case LR_MKDIR: case LR_RENAME: case LR_STAT: case LR_SAME:
        req_error(SCRIPT_NO_CARD);
        return true;
    default:
        return false;
    }
}
#endif

// sos.reboot([why]). Refused in the first SCRIPT_REBOOT_MIN_S after boot: a normal restart runs
// /var/lua/autorun.lua again (only a crash or watchdog reset skips it), so a script that
// reboots at once would otherwise loop. A script whose shell has gone changes nothing more, this included.
static void serve_reboot(void) {
    uint64_t up_s = time_us_64() / 1000000;
    if (!script_alive()) {
        req_error("the script's session has ended");
        return;
    }
    if (!sched_started) {
        req_error("not allowed: only a script started by root's schedule or the boot may reboot");
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "%s asked for a reboot: refused, not started by "
                "root's schedule or the boot", job_tag);
        return;
    }
    if (up_s < SCRIPT_REBOOT_MIN_S) {
        char msg[sizeof(script_ans.error)];
        snprintf(msg, sizeof(msg), "refused: up %u s, reboot needs %u", (unsigned)up_s,
                 (unsigned)SCRIPT_REBOOT_MIN_S);
        req_error(msg);
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "%s asked for a reboot after %u s up: refused",
                job_tag, (unsigned)up_s);
        return;
    }
    const char *why = req_text();
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "reboot (from %s script %s%s%s)", lang->title, job_tag,
            *why ? ": " : "", why);
    wdog_reboot();
}

// sos.hash, sos.hmac, sos.hashfile: one step (script_hash.c).
static void serve_hash(void) {
    if (script_ans.offset == SCRIPT_HASH_FILE) {
        serve_hash_file();
        return;
    }
    if (script_ans.len > SCRIPT_REQ_DATA) {
        req_error("too long");
        return;
    }
    size_t n = 0;
    uint8_t digest[SCRIPT_HASH_MAX];
    const char *err = script_hash_step(script_ans.offset, script_ans.arg, script_job.data, script_ans.len,
                                    digest, &n);
    if (err) {
        req_error(err);
        return;
    }
    memcpy(script_job.data, digest, n);
    script_ans.len = (uint32_t)n;
}

// sos.wall(msg): to every shell, from the script (its tag as the sender). It shares the log's
// limit of SCRIPT_LOG_PER_SEC, and never waits: a full ring of unread messages is an error.
static void serve_wall(void) {
    if (!script_alive()) {
        req_error("the script's session has ended");
        return;
    }
    if (!log_quota_take(&script_quota, SCRIPT_LOG_PER_SEC)) {
        req_error("more than 10 messages a second");
        return;
    }
    int n = chat_wall_from(job_tag, req_text());
    if (n == -2)
        req_error("not enough free memory for the messages");
    else if (n < 0)
        req_error("other shells haven't read the last messages yet: try again");
    else
        script_ans.result = n;
}

// sos.clock_sync(): as `timectl sync` (which any shell may run), but at most one started by scripts
// every SCRIPT_TIMESYNC_MIN_S, so a script in a loop can't hammer the NTS server.
static void serve_timesync(void) {
    static uint64_t last_us;
    static bool started;
    uint64_t now = time_us_64();
    if (started && now - last_us < (uint64_t)SCRIPT_TIMESYNC_MIN_S * 1000000) {
        char msg[sizeof(script_ans.error)];
        snprintf(msg, sizeof(msg), "a script started one %u s ago (at most one per %u s)",
                 (unsigned)((now - last_us) / 1000000), (unsigned)SCRIPT_TIMESYNC_MIN_S);
        req_error(msg);
        return;
    }
    if (!timesync_request_nts()) {
        req_error("a sync is already running");
        return;
    }
    started = true;
    last_us = now;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "%s started a time sync", job_tag);
}

// sos.random(n): bytes from wolfCrypt's DRBG, seeded by the chip's TRNG (core/random.h).
static void serve_random(void) {
    uint32_t n = script_ans.offset;
    if (n > SCRIPT_REQ_DATA || !random_bytes(NULL, script_job.data, n)) {
        req_error("no random bytes");
        return;
    }
    script_ans.len = n;
}

// sos.sensors, sos.mem, ...: a read-only table (script_health.c).
static void serve_info(void) {
    if (script_ans.offset == LH_DMESG && !sched_started) {     // the log is root's (permissions.md §10)
        req_error("not allowed: only a script started by root's schedule or the boot may read "
                  "the log");
        return;
    }
    size_t n = script_ans.offset < LH_TABLES
        ? script_health_fill((script_health_table_t)script_ans.offset, script_ans.arg, script_job.data,
                          SCRIPT_REQ_DATA) : 0;
    if (!n)
        req_error("no such table, or it didn't fit");
    script_ans.len = (uint32_t)n;
}

// --- HTTPS (sos.http) ----------------------------------------------------------------------------
//
// The script's request (one at a time) belongs to core 0; core 1 sees only what the answers copy
// out. HTTPS requests are answered from the main loop only (script_host_poll(true)), never from
// inside a shell job: the TLS handshake needs stack, and an SSH session's job runs deep inside
// sshd_poll().

static http_req_t *http;                // the script's request, if any
static bool http_started;               // the pending LR_HTTP_REQUEST has been started
static uint32_t http_held;              // body bytes in the payload, of a piece not yet given

static void http_drop(void) {
    http_close(http);
    http = NULL;
    http_started = false;
    http_held = 0;
}

_Static_assert(HTTP_HEADERS_MAX <= SCRIPT_REQ_DATA, "the headers must fit in one answer");
_Static_assert(HTTP_REASON_MAX < SCRIPT_REQ_PATH_MAX, "the reason must fit in script_ans.path");

// The request the script packed (script_http_ask.h), unpacked from a copy; its body, which may be too
// large for the payload, is only copied from where the script has it.
static http_req_t *start_http(const char **err) {
    size_t len = script_ans.len;
    http_opts_t o;
    // the caller's headers: secret (psram.md §3.3)
    script_http_ask_t *ask = len <= SCRIPT_REQ_DATA
        ? heap_alloc_in(HEAP_HTTP, HEAP_INTERNAL, sizeof(*ask) + len) : NULL;
    if (!ask) {
        *err = "out of memory";
        return NULL;
    }
    memcpy(ask->packed, script_job.data, len);
    http_req_t *r = NULL;
    if (!script_http_unpack(ask, len, &o) || !core1_owns(o.body, o.body_len))
        *err = "not a request";
    else
        r = http_start(&o, err);
    heap_release(HEAP_HTTP, ask);
    return r;
}

// Answer LR_HTTP_REQUEST once the headers are in.
static bool serve_http_request(void) {
    if (!http_started) {
        const char *err;
        http_drop();                            // one left over from a request the script abandoned
        http = start_http(&err);
        if (!http)
            return !req_error(err);
        http_started = true;
    }
    http_state_t st = http_poll(http);
    if (st == HTTP_FAILED) {
        req_error(http_error(http));
        http_drop();
        return true;
    }
    if (st < HTTP_BODY)
        return false;
    const http_resp_t *p = http_response(http);
    snprintf(script_ans.path, sizeof(script_ans.path), "%s", p->reason);
    memcpy(script_job.data, p->hdr, p->hdr_len);
    script_ans.len = (uint32_t)p->hdr_len;
    script_ans.arg = p->left_out;
    script_ans.result = p->status;
    return true;
}

_Static_assert(sizeof(script_http_stats_t) + HTTP_URL_MAX + 1 <= SCRIPT_REQ_DATA,
               "the timings and the URL must fit in one answer");

static uint32_t clamp_u32(uint64_t v) {
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

// The finished request's timings and last URL, into the answer that ends its body (the handshake
// is truncated to whole milliseconds on core 1, as the `http` command prints it).
static void http_stats(void) {
    script_http_stats_t s = {
        .redirects = http_redirects(http),
        .headers_ms = http_headers_ms(http),
        .elapsed_ms = http_elapsed_ms(http),
        .decoded = http_decoded(http),
    };
    const tls_stats_t *ts = http_tls_stats(http);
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
    memcpy(script_job.data, &s, sizeof(s));
    snprintf((char *)script_job.data + sizeof(s), HTTP_URL_MAX + 1, "%s", http_url(http));
}

static int read_body(void *from, void *buf, size_t len) { return http_read(from, buf, len); }

// Answer LR_HTTP_READ with the body's next piece: a full answer, what is left at its end, or more
// than the script still takes (its offset; script_http_piece()). One that is partly filled stays
// in the payload, which is this request's until its answer, and is filled further each pass: the
// timeouts are http_read()'s as before, and a stop is seen first in every pass (serve_http()).
static bool serve_http_read(void) {
    if (!http)
        return !req_error("no request");
    script_http_piece_t piece = script_http_piece(read_body, http, script_job.data, SCRIPT_REQ_DATA,
                                                  script_ans.offset, &http_held);
    if (piece == SCRIPT_HTTP_PIECE_WAIT && http_held)
        return false;                           // held until it is whole, or the body ends
    uint32_t got = http_held;
    http_held = 0;
    if (!got) {
        http_state_t st = http_poll(http);
        if (st == HTTP_FAILED) {                // cut short, or timed out
            req_error(http_error(http));
            http_drop();
            return true;
        }
        if (st != HTTP_DONE)
            return false;                       // nothing yet
        http_stats();
        http_drop();                            // the end: len 0, and the timings
    }
    script_ans.len = got;
    script_ans.result = got;
    return true;
}

// Returns true once the request is answered.
static bool serve_http(void) {
    if (core1_stop_asked() || !script_alive()) {
        http_drop();
        return !req_error("interrupted");
    }
    switch (script_ans.type) {
    case LR_HTTP_REQUEST: return serve_http_request();
    case LR_HTTP_READ:    return serve_http_read();
    default:              http_drop(); return true;     // LR_HTTP_CLOSE
    }
}

// sos.wifi.scan, sos.net.resolve, sos.ping (script_net.c): true once answered.
static bool serve_net(void) {
    if (core1_stop_asked() || !script_alive()) {
        script_net_drop();
        return !req_error("interrupted");
    }
    size_t len;
    const char *err;
    if (!script_net_serve((int)script_ans.type, script_ans.path, script_ans.offset, script_job.data, SCRIPT_REQ_DATA,
                       &len, &err))
        return false;
    if (err)
        req_error(err);
    else
        script_ans.len = (uint32_t)len;
    return true;
}

#if SCRIPT_MAIL
// sos.mail (script_mail.c): true once answered. A move goes on from pass to pass; one whose script
// is stopped is let go of (what it leaves: script_mail_drop()).
static bool serve_mail(void) {
    if (core1_stop_asked() || !script_alive()) {
        script_mail_drop();
        return !req_error("interrupted");
    }
    // As script_cred, like the script's file calls: a user removed meanwhile is "nobody".
    script_mail_req_t q = {.uid = script_cred->uid, .path = script_ans.path, .uidvalidity = script_ans.arg};
    size_t len = 0;
    const char *err = NULL;
    if (script_ans.type == LR_MAIL_LIST) {
        q.after = script_ans.offset;
        len = script_mail_list(&q, script_job.data, SCRIPT_REQ_DATA, &err);
    } else {
        q.count = script_ans.offset;
        q.data = script_job.data;
        q.len = script_ans.len;
        if (!script_mail_move(&q, script_job.data, SCRIPT_REQ_DATA, &len, &err))
            return false;
    }
    if (err)
        req_error(err);
    script_ans.len = (uint32_t)len;
    return true;
}

static void mail_drop(void) { script_mail_drop(); }
#else
static void mail_drop(void) {}
#endif

// Answer the pending request, if it can be answered here and now.
static void serve(bool main_loop) {
    bool kept_for_remove = held_before();       // what the script read is let go of, mostly
    if (script_ans.type == LR_STDIN) {
        // Answered from job_step(), the script's own step, which can read the pipe; here only
        // when there is nothing to wait for: no pipe (the end), or the script is stopping.
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        script_ans.len = 0;
        if (stdin_piped && !core1_stop_asked() && script_alive())
            return;
        if (core1_stop_asked() || !script_alive())
            req_error("interrupted");
    } else if (script_ans.type == LR_INPUT) {
        // Asked from job_step() (serve_input()) and answered by the person (input_answer());
        // here only when the script is stopping or has nobody to ask.
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        script_ans.len = 0;
        if (core1_stop_asked() || !script_alive())
            req_error("interrupted");
        else if (input_nobody())
            req_error(input_nobody());
        else if (screen_view_open())    // its question would be under the screen
            req_error("the screen is open: read keys with s:key(), or close it first");
        else
            return;
    } else if (script_ans.type == LR_SCREEN) {
        // Opened from job_step() (serve_screen_open()) and answered by the screen's view after;
        // here only when the script is stopping, has no terminal, or no screen is open.
        // Nothing of the request is touched until it is answered here: a draw's length is
        // the view's to read.
        bool stopping = core1_stop_asked() || !script_alive();
        if (!stopping && (screen_view_open() ||
                          (script_ans.offset == SCRIPT_SCREEN_OPEN && !input_nobody())))
            return;
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        script_ans.len = 0;
        if (stopping)
            req_error("interrupted");
        else if (script_ans.offset == SCRIPT_SCREEN_OPEN)
            req_error(background ? "no screen: the script runs in the background"
                                 : at_prompt("no screen"));
        else if (script_ans.offset != SCRIPT_SCREEN_CLOSE)    // (a close of a closed screen is done)
            req_error("the screen isn't open");
    } else if (script_ans.type == LR_HTTP_REQUEST || script_ans.type == LR_HTTP_READ ||
               script_ans.type == LR_HTTP_CLOSE) {
        if (!main_loop)
            return;
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        if (!serve_http()) {                    // not yet: again next pass, which its data
            loop_due(time_us_64() + SCRIPT_NET_POLL_US);   // wakes (WAKE_NET); its timeouts don't
            return;
        }
        http_started = false;
    } else if (script_ans.type == LR_SCAN || script_ans.type == LR_RESOLVE ||
               script_ans.type == LR_PING) {
        if (!main_loop)
            return;
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        if (!serve_net()) {                     // as above
            loop_due(time_us_64() + SCRIPT_NET_POLL_US);
            return;
        }
#if SCRIPT_MAIL
    } else if (script_ans.type == LR_MAIL_LIST || script_ans.type == LR_MAIL_MOVE) {
        if (!main_loop)
            return;
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        if (!serve_mail()) {                    // a file a pass: the next one at once
            loop_due_now();
            return;
        }
#endif
    } else if (script_ans.type == LR_FILES) {
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        if (!serve_call()) {                    // a write behind a gap: some of it a pass
            loop_due_now();
            return;
        }
    } else {
        script_ans.result = 0;
        script_ans.error[0] = '\0';
        switch (script_ans.type) {
        case LR_LOG: {
            int level = (int)script_ans.offset;    // checked by sos.log on core 1; checked again
            if (level < SOS_LOG_ERR || level > SOS_LOG_DEBUG)
                level = SOS_LOG_NOTICE;
            script_log(level, req_text());
            break;
        }
        case LR_TIME: {
            struct timeval tv;
            gettimeofday(&tv, NULL);
            if (tv.tv_sec < 1704067200)         // before 2024: not set
                req_error("the clock isn't set");
            else
                script_ans.result = tv.tv_sec;
            break;
        }
        case LR_INFO:   serve_info(); break;
        case LR_WALL:   serve_wall(); break;
        case LR_TIMESYNC: serve_timesync(); break;
        case LR_RANDOM: serve_random(); break;
        case LR_REBOOT: serve_reboot(); break;
        case LR_HASH:   serve_hash(); break;
        default:
            if (!serve_file(kept_for_remove))   // the card's files
                req_error("unknown request");
            break;
        }
    }
    req_done();
}

// --- the running script ----------------------------------------------------------------------

static bool repl;                       // the owner is at the prompt (`lua` alone)

// "<what> at the lua prompt: ...", until the next call.
static const char *at_prompt(const char *what) {
    static char why[80];
    snprintf(why, sizeof(why), "%s at the %s prompt: it reads the keyboard itself", what, lang->name);
    return why;
}

// Why sos.input has nobody to ask, whatever the shell is doing: NULL when the script runs in a
// shell's foreground (serve_input() then looks at the line it is part of).
#define INPUT_NO_TERMINAL "nobody to ask: the script runs in a pipe or a shell script"
static const char *input_nobody(void) {
    if (background)
        return "nobody to ask: the script runs in the background";
    if (repl)
        return at_prompt("not");
    return NULL;
}
static void repl_answer(shell_t *sh, char *answer, void *arg);
static bool repl_step(shell_t *sh, void *arg, bool cancel);
static bool repl_quit_step(shell_t *sh, void *arg, bool cancel);

// The prompt's shell runs one of its jobs (a line, or the quitting), in the foreground or as a
// background job (shell/shell.h: Ctrl-Z, `lua &`). A job left of an earlier prompt isn't (#1046).
static bool repl_job_runs(const shell_t *sh) {
    return shell_job_is(sh, repl_step, JOB_ARG) || shell_job_is(sh, repl_quit_step, JOB_ARG);
}
// The prompt's own Up/Down and Ctrl-R history (shell_ask_history, #669): there while the prompt
// is, wiped and freed with it in finish(); NULL if it couldn't be had (no history then).
static char *repl_hist;

static void repl_hist_free(void) {
    if (!repl_hist)
        return;
    volatile char *v = repl_hist;
    for (size_t i = 0; i < SHELL_HISTORY_BYTES; i++)
        v[i] = 0;
    heap_release(HEAP_LUA, repl_hist);
    repl_hist = NULL;
}

// The script's memory (the language's `want`): the request payload, the output ring and, on the Plus 2 W,
// its arena. The runner holds it from start_job() until core1_end(), in finish(); core 1 uses it
// only between CORE1_START and CORE1_DONE. NULL when it can't be had.
//
// `line` more bytes come after the language's own in the SRAM block, at *at: for the command line's
// code or arguments, which the script must be able to read where nothing else of core 0's is
// (docs/design/script-box.md §4).
static const core1_mem_t *take_memory(uint32_t limit, bool psram, size_t line, char **at) {
    core1_mem_want_t want = lang->want(limit, psram);
    size_t own = want.block;
    want.block += line;
    const core1_mem_t *mem = core1_memory_take(&want);
    if (!mem)
        return NULL;
    script_job.data = lang->req_data(mem);
    script_job.out = lang->out_buf(mem);
    *at = (char *)mem->block + own;
    return mem;
}

// Before the runner frees it: nothing left to drain from a buffer that is going.
static void drop_memory(void) {
    out_drop();
    script_ans.seq = taken = script_req.seq;      // and nothing left to answer
    script_job.data = NULL;
    script_job.out = NULL;
    script_job.mem = NULL;
}

// A start that didn't happen after all: the runner frees core 1's stack too if it was taken for it.
static void give_memory(void) {
    drop_memory();
    core1_memory_give();
}

static void finish(void) {
    held_drop();
    cred_drop();
    script_log_dropped();
#if SOS_HAVE_FILES
    job_to_file = false;
#endif
    http_drop();
    http_started = false;
    script_net_drop();                     // a scan, lookup or ping the script didn't wait out
    mail_drop();                           // a move, with the mail lock
    script_hash_drop();                    // one the script didn't finish
    script_job.code = NULL;
    heap_release(HEAP_LUA, owner_args);
    owner_args = NULL;
    if (input_asked && owner)           // (every path ends the question first: a guard)
        shell_question_drop(owner, input_answer);
    input_asked = false;
    input_over_told = false;
    script_job.args = NULL;
    script_job.args_len = 0;
    drop_memory();                      // core1_end() frees it, below
    if (repl && owner)                  // (every path ends the question first: a guard), here
        shell_question_drop(owner, repl_answer);    // or in a stopped background job
    repl_hist_free();
    owner = NULL;
    stop_elsewhere = false;
    stop_free_at = 0;
    repl = false;
    background = false;
    stdin_piped = false;
    __dmb();
    core1_end();                        // core 1 is free; the runner parks it later (core1.h)
}

// --- background scripts --------------------------------------------------------------------------
//
// `lua -b <file>`, or /var/lua/autorun.lua at boot: no shell, so the output goes to the log, a
// line at a time (INFO, so it's in `dmesg` but not on the console), and the end is logged too.

// Lines reach the log through script_log(), so they share sos.log's rate limit.

static char bg_line[LOG_LINE_MAX + 1];
static size_t bg_len;

// Room for a line's text in one log message, after the "<script>: " prefix.
static size_t bg_room(void) {
    size_t prefix = strlen(job_tag) + 2;
    return prefix + 40 < LOG_LINE_MAX ? LOG_LINE_MAX - prefix : 40;
}

static void bg_flush_line(void) {
    if (!bg_len)
        return;
    bg_line[bg_len] = '\0';
    script_log(SOS_LOG_INFO, bg_line);
    bg_len = 0;
}

// Move what core 1 has written so far into the log. Only what was there on entry: core 1
// refills the buffer as it's drained, so "until it's empty" could go on forever.
static void bg_drain(void) {
    __dmb();
    size_t room = bg_room();
    for (uint32_t n = out_waiting(); n; n--) {
        char c = script_job.out[script_out_tail % SCRIPT_OUT_SIZE];
        __dmb();
        script_out_tail++;
        if (c == '\n' || bg_len == room) {     // a long line continues on the next one
            bg_flush_line();
            if (c == '\n')
                continue;
        }
        bg_line[bg_len++] = ((unsigned char)c < 0x20 && c != '\t') || c == 0x7f ? '.' : c;
    }
    __sev();                                    // core 1 may be waiting for room
    // Core 1 wrote while this drained: it saw the ring not empty, so it didn't wake the loop
    // (sos_lua_write()). The rest goes at the next pass, at once (wake-on-event.md §3.3).
    __dmb();
    if (out_waiting())
        loop_due_now();
}

// The error on its own line (WARNING); its traceback, if any, a line at a time (INFO).
static void bg_log_error(unsigned secs) {
    const char *e = left_error(), *nl = strchr(e, '\n');
    log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "%s: %s failed after %u s: %.*s", lang->name, job_desc, secs,
            nl ? (int)(nl - e) : (int)strlen(e), e);
    while (nl) {
        e = nl + 1;
        nl = strchr(e, '\n');
        int len = nl ? (int)(nl - e) : (int)strlen(e);
        while (len && (*e == '\t' || *e == ' '))
            e++, len--;
        if (len) {
            char text[LOG_LINE_MAX + 8];
            snprintf(text, sizeof(text), "  %.*s", len, e);
            job_line(SOS_LOG_INFO, text);
        }
    }
}

static void bg_poll(void) {
    bg_drain();
    if (job_state() != CORE1_DONE || out_waiting())
        return;
    bg_flush_line();
    script_log_dropped();
    unsigned s = (unsigned)((time_us_64() - job_start_us) / 1000000);
    done_gen = job_gen;
    done_state = script_left.ok ? SCRIPT_BG_OK : core1_stop_asked() ? SCRIPT_BG_STOPPED : SCRIPT_BG_FAILED;
    if (script_left.ok)
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s: %s finished after %u s", lang->name, job_desc, s);
    else if (core1_stop_asked())
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s: %s stopped after %u s", lang->name, job_desc, s);
    else
        bg_log_error(s);
    finish();
}

#if SOS_HAVE_FILES
static void autorun_check(void);
static uint64_t autorun_due(void);
#endif

static void screen_forget(void);

// A stopped script is freed by its shell's job once its output is out. A shell whose client has
// stopped reading (or whose job is paused) doesn't get there, and would hold the one script slot
// until its connection ends: free the script here instead, its last output lost (#1046). The
// shell's job says so when it goes on (job_gone()).
static void stop_release(void) {
    if (!stop_elsewhere || !owner || job_state() != CORE1_DONE)
        return;
    uint64_t now = time_us_64();
    if (!stop_free_at)
        stop_free_at = now + STOP_OUTPUT_US;
    if (now < stop_free_at) {
        loop_due(stop_free_at);
        return;
    }
    out_drop();
    screen_forget();
    finish();
}

void script_host_poll(bool main_loop) {
#if SOS_HAVE_FILES
    autorun_check();                            // the card's autorun.lua (Lua's)
    loop_due(autorun_due());
#endif
    files_end();
    held_idle();                                // not left locked while the script waits
#if SOS_HAVE_FILES
    if (held.open)
        loop_due(held.used_us + SCRIPT_HELD_IDLE_US);
#endif
    if (req_take()) {
        serve(main_loop);
    }
    // At the prompt, the owner's shell is always either answering our question or running one of
    // our jobs (in the foreground or in the background). If it's doing neither, its session ended
    // (shell_end() cancelled the question, or shell_init() dropped it): close the prompt.
    if (repl && owner && job_state() != CORE1_IDLE && !repl_job_runs(owner) &&
        !shell_question_pending(owner, repl_answer)) {
        owner = NULL;
        script_job.repl_quit = true;
        job_stop();
    }
    // The prompt ended while its shell waited for a line: stopped from elsewhere (`core1 stop`).
    // Nothing on that shell would notice, so close it here and give the shell back.
    if (repl && owner && job_state() == CORE1_DONE && !repl_job_runs(owner)) {
        shell_t *sh = owner;
        out_drop();
        shell_hide_input(sh);
        shell_question_drop(sh, repl_answer);
        if (script_left.ok)
            shell_eprintf(sh, "%s: the prompt was stopped ('core1 stop')\n", lang->name);
        else                                    // cut off (script_host_cut()): why
            shell_eprintf(sh, "%s: %s\n", lang->name, left_error());
        shell_show_input(sh);
        finish();
        return;
    }
    // sos.input's question (#1138) is with the owner's shell. Gone from there unanswered (the
    // session ended, or the shell dropped it with the line it was part of): nobody will answer,
    // and the script stops as it does when its shell goes while it runs.
    if (input_asked && owner && !shell_question_pending(owner, input_answer)) {
        input_asked = false;
        owner = NULL;
        job_stop();
    }
    // The script ended while its shell waited for the answer: stopped from elsewhere (`core1
    // stop`). Nothing on that shell would notice, so take the question back and say so.
    if (input_asked && owner && job_state() == CORE1_DONE) {
        shell_t *sh = owner;
        out_drop();
        shell_hide_input(sh);
        shell_question_drop(sh, input_answer);
        input_asked = false;
        shell_eprintf(sh, "%s: the script was stopped ('core1 stop')\n", lang->name);
        shell_show_input(sh);
        finish();
        return;
    }
    if (main_loop)                              // never under the shell's job, which goes on after
        stop_release();
    if (background && job_state() != CORE1_IDLE) {
        bg_poll();
    } else if (!owner && job_state() != CORE1_IDLE) {
        out_drop();            // nobody to show it to
        __sev();
        if (job_state() == CORE1_DONE)
            finish();
    }
}

// Copy the script's output to the shell, as much as its channel takes now. Only what was there on
// entry, as in bg_drain().
static void drain(shell_t *sh) {
    __dmb();
    uint32_t left = out_waiting();
    while (left) {
        int space = shell_write_space(sh) / 2;  // room for "\n" -> "\r\n"
        if (space <= 0)
            return;
        uint32_t start = script_out_tail % SCRIPT_OUT_SIZE;
        uint32_t n = left;
        if (n > SCRIPT_OUT_SIZE - start)
            n = SCRIPT_OUT_SIZE - start;           // up to the end of the ring
        if (n > (uint32_t)space)
            n = (uint32_t)space;
        shell_write(sh, script_job.out + start, n);
        __dmb();
        script_out_tail += n;
        left -= n;
        __sev();                                // core 1 may be waiting for room
    }
    __dmb();
    if (out_waiting())                          // written meanwhile: the next pass, at once
        loop_due_now();
}

// sos.stdin's request, from the script's own step: the shell then knows the script is the command
// reading the pipe (shell_read_in()). Nothing there yet: the request waits for the next pass.
static void serve_stdin(shell_t *sh) {
    if (!req_take())
        return;
    if (script_ans.type != LR_STDIN || !stdin_piped)
        return;
    uint32_t want = script_ans.offset;
    if (want == 0 || want > SCRIPT_REQ_DATA)
        want = SCRIPT_REQ_DATA;
    int n = shell_read_in(sh, script_job.data, want);
    if (n == 0)
        return;
    script_ans.error[0] = '\0';
    if (n == SHELL_IN_END) {
        script_ans.len = 0;
        script_ans.result = 0;
    } else if (n < 0) {
        script_ans.len = 0;
        req_error("input failed");          // SHELL_IN_FAILED: what came is incomplete
    } else {
        script_ans.len = (uint32_t)n;
        script_ans.result = n;
    }
    req_done();
}

static bool job_step(shell_t *sh, void *arg, bool cancel);

// sos.input's request (#1138), from the script's own step, once everything the script printed
// before it is out: the question becomes the shell's (true: the step ends, and the answer
// starts the job again). A script in a pipe, or run as a line of a shell script, has no
// terminal of its own to ask at: it is told so.
static bool serve_input(shell_t *sh) {
    if (!req_take())
        return false;
    if (script_ans.type != LR_INPUT || core1_stop_asked() || out_waiting())
        return false;                   // (a stopping script's is answered by serve())
    if (stdin_piped || shell_output_piped(sh)) {
        script_ans.len = 0;
        req_error(INPUT_NO_TERMINAL);
        req_done();
        return false;
    }
    snprintf(input_prompt, sizeof(input_prompt), "%.*s", SCRIPT_INPUT_PROMPT_MAX, req_text());
    input_asked = true;
    bool here = script_ans.arg == 1, person = shell_has_terminal(sh) || shell_in_background(sh);
    if (here && !person)
        input_prompt[0] = '\0';
    shell_ask_eof(sh, input_prompt, input_answer, NULL);
    if (here && (input_prompt[0] || !person))
        shell_ask_here(sh);             // io.read(): its text is on the screen
    return true;
}

// The person's answer: a line, Ctrl-D on an empty line (SHELL_EOF: the end of input, nil for the
// script), or NULL for Ctrl-C at the question, which stops the script as it does while it runs.
// When the input itself is over (sh->input_over: a piped `ssh -T`), the first question gets nil
// and a script that asks again is stopped: it could go on asking for ever (#1155).
static void input_answer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    input_asked = false;
    if (owner != sh || job_state() == CORE1_IDLE)
        return;                         // (the script has gone: a guard)
    if (answer == SHELL_EOF && sh->input_over) {
        if (input_over_told) {
            shell_eprintf(sh, "%s: the script was stopped (it asked again after the input "
                          "ended)\n", lang->name);
            shell_job_failed(sh);
            answer = NULL;
        }
        input_over_told = true;
    }
    if (!answer) {
        job_stop();
        owner = NULL;                   // script_host_poll() answers the request and finishes up
        return;
    }
    if (req_take() && script_ans.type == LR_INPUT) {
        script_ans.error[0] = '\0';
        if (answer == SHELL_EOF) {
            script_ans.len = 0;
            script_ans.result = 0;
        } else {
            size_t n = strlen(answer);  // a shell line: at most SHELL_LINE_MAX bytes
            memcpy(script_job.data, answer, n);
            script_ans.len = (uint32_t)n;
            script_ans.result = 1;
        }
        req_done();
    }
    shell_run_job(sh, job_step, JOB_ARG);
}

// Shell job: show the script's output; when it's done, say how it ended.
// --- sos.screen: the script's full screen (script_screen.h) -----------------------------------------
//
// sos.screen.open() turns the script's job into the one view of a full-screen host (fshost.h):
// its step answers the script's requests as job_step() does, its screen draws the rows the
// script sent (script_screen_view.h), and its keys wait for s:key(). The last close, the script's
// or its end, gives the terminal back and job_step() goes on as the job (fshost_then()). What the
// script prints meanwhile would land in the middle of the screen: it is dropped, and counted.

// The first answer waits this long for the terminal's size, after which it is the screen's
// default (24 x 80); fsterm.c draws its first frame by then too.
#define SCREEN_SIZE_WAIT_US 600000u

typedef struct {
    screen_t scr;
    lsv_t v;
    void *job;                          // its script's JOB_ARG (job_gone())
    const char *lang;                   // ... and language: `lang` may be the next script's by the end
    bool sized;                         // the terminal has said its size
    bool opened;                        // the open has been answered
    uint64_t open_by;                   // ... at the latest then
    bool key_asked;                     // a key request is waiting, until key_until (0: no limit)
    uint64_t key_until;
    bool closing;                       // the script closed it, or it ended
    uint32_t dropped;                   // bytes printed while it was open
} lscr_t;

static lscr_t *lscr;                    // the open screen's view; NULL when none
static bool screen_interrupted;         // Ctrl-C on it: the script ends as a Ctrl-C ends one

static bool screen_view_open(void) {
    return lscr != NULL;
}

// The script is freed under an open screen: the view belongs to its shell, which closes it when
// it goes on (lscr_step()); the next script may open its own.
static void screen_forget(void) {
    lscr = NULL;
}

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

static void screen_answer(int64_t result) {
    script_ans.result = result;
    req_done();
}

// The size as the script gets it, at data[0..3].
static void screen_size_out(const lscr_t *s) {
    put16(script_job.data, (unsigned)s->scr.rows);
    put16(script_job.data + 2, (unsigned)s->scr.cols);
    script_ans.len = 4;
}

static void lscr_begin(void *ctx) {
    (void)ctx;
}

static size_t lscr_render(void *ctx, int r, char *out) {
    lscr_t *s = ctx;
    return lsv_render(&s->v, r, s->scr.cols, out);
}

static void lscr_cursor(void *ctx, int *row, int *col, bool *shown) {
    lscr_t *s = ctx;
    *row = s->v.crow + 1;
    *col = s->v.ccol + 1;
    *shown = s->v.cshown && s->v.crow < s->scr.rows && s->v.ccol < s->scr.cols;
    if (!*shown)
        *row = *col = 1;
}

static void lscr_key(fshost_t *h, void *self, int key) {
    lscr_t *s = self;
    if (key == 0x03) {                  // Ctrl-C: the script stops, as anywhere else
        if (!job_gone(s->job))
            screen_interrupted = true;
        fshost_close(h, 0);
        return;
    }
    if (key == 0x0c) {                  // Ctrl-L: drawn again, the size asked again
        screen_invalidate(&s->scr);
        fshost_ask_size(h);
        return;
    }
    lsv_key(&s->v, key);
}

static void lscr_resize(void *self, int rows, int cols) {
    lscr_t *s = self;
    int was_rows = s->scr.rows, was_cols = s->scr.cols;
    screen_resize(&s->scr, rows, cols);
    // Once the script has a size (the open's answer, perhaps the default before the terminal
    // said its own), a different one is a key.
    if (s->opened && (s->scr.rows != was_rows || s->scr.cols != was_cols))
        lsv_resized(&s->v);
    s->sized = true;
}

// The script's request to the open screen, if one waits. Returns when the step is next due.
static uint64_t lscr_serve(fshost_t *h, lscr_t *s, uint64_t now) {
    if (!req_take())
        return FSHOST_NOW;
    if (script_ans.type != LR_SCREEN)
        return FSHOST_NOW;              // (served by script_host_poll(), or not yet)
    uint32_t len = script_ans.len < SCRIPT_REQ_DATA ? script_ans.len : SCRIPT_REQ_DATA;
    script_ans.error[0] = '\0';
    script_ans.len = 0;
    const char *why;
    bool end;
    switch (script_ans.offset) {
    case SCRIPT_SCREEN_DRAW:
        if (!lsv_draw(&s->v, script_job.data, len, s->scr.rows, s->scr.cols, &end, &why)) {
            req_error(why);
            screen_answer(-1);
            break;
        }
        if (end)
            screen_changed(&s->scr);
        screen_answer(0);
        break;
    case SCRIPT_SCREEN_KEY: {
        uint32_t ms = script_ans.arg;
        if (!s->key_asked) {
            s->key_asked = true;
            s->key_until = ms == SCRIPT_SCREEN_FOREVER ? 0 : now + (uint64_t)ms * 1000u;
        }
        bool due = s->key_until && now >= s->key_until;
        if (!lsv_has_keys(&s->v) && !due && ms != 0)
            return s->key_until ? s->key_until : FSHOST_NONE;
        s->key_asked = false;
        uint32_t keys[SCRIPT_SCREEN_KEYS_MAX];
        int n = lsv_take(&s->v, keys, SCRIPT_SCREEN_KEYS_MAX);
        screen_size_out(s);
        memcpy(script_job.data + 4, keys, (size_t)n * sizeof(uint32_t));
        script_ans.len = 4 + (uint32_t)n * 4;
        screen_answer(n);
        break;
    }
    case SCRIPT_SCREEN_CLOSE:
        s->closing = true;
        fshost_close(h, 0);
        screen_answer(0);
        break;
    case SCRIPT_SCREEN_OPEN:
        if (s->closing)
            return FSHOST_NOW;          // another, once this one has gone: job_step()'s
        req_error("a screen is already open");
        screen_answer(-1);
        break;
    default:
        req_error("unknown request");
        screen_answer(-1);
        break;
    }
    return FSHOST_NOW;
}

static uint64_t lscr_step(fshost_t *h, void *self) {
    lscr_t *s = self;
    if (job_gone(s->job)) {             // freed by `core1 stop`: screen_then() says so
        s->closing = true;
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    script_host_poll(false);               // the script's other requests (its files, the time)
    __dmb();
    uint32_t printed = out_waiting();
    if (printed) {                      // while the screen is open: nowhere to go
        s->dropped += printed;
        script_out_tail += printed;
        __sev();                        // core 1 may be waiting for room
    }
    if (!owner || job_state() == CORE1_DONE || job_state() == CORE1_IDLE) {
        s->closing = true;              // the script ended (or was stopped): job_step() says how
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    if (s->closing)
        return FSHOST_NOW;
    uint64_t now = time_us_64();
    if (!s->opened) {
        if (!s->sized && now < s->open_by)
            return s->open_by;
        s->opened = true;
        if (req_take() && script_ans.type == LR_SCREEN &&
            script_ans.offset == SCRIPT_SCREEN_OPEN) {
            script_ans.error[0] = '\0';
            screen_size_out(s);
            screen_answer(0);
        }
        return FSHOST_NOW;
    }
    return lscr_serve(h, s, now);
}

static void lscr_stop(fshost_t *h, void *self, bool cancel) {
    lscr_t *s = self;
    if (s->dropped && !cancel && !screen_interrupted)
        fshost_say(h, false, "%s: %lu bytes printed while the screen was open were dropped",
                   s->lang, (unsigned long)s->dropped);
}

static void lscr_free(void *self) {
    lscr_t *s = self;
    lsv_free(&s->v);
    heap_release(HEAP_EDIT, s);
    if (lscr == s)
        lscr = NULL;
}

static const fsview_ops_t lscr_ops = {
    .key = lscr_key,
    .step = lscr_step,
    .resize = lscr_resize,
    .stop = lscr_stop,
    .free = lscr_free,
};

// The screen has closed: the script's own job again; or the session ended, and it stops.
static bool screen_then(shell_t *sh, void *arg, bool cancel) {
    if (job_gone(arg))
        return job_gone_say(sh, "script", cancel);
    bool interrupted = screen_interrupted;
    screen_interrupted = false;
    if (cancel || interrupted) {
        if (interrupted)
            shell_printf(sh, "^C\n");
        job_step(sh, arg, true);
        return false;
    }
    shell_run_job(sh, job_step, JOB_ARG);
    return true;
}

// sos.screen.open()'s request, from the script's own step once everything it printed before is
// out: the job becomes the screen's view (true). Refused for a script with no terminal of its
// own (a pipe, a shell script's line, the background).
static bool serve_screen_open(shell_t *sh) {
    if (!req_take())
        return false;
    if (script_ans.type != LR_SCREEN || script_ans.offset != SCRIPT_SCREEN_OPEN || core1_stop_asked() ||
        out_waiting() || lscr)
        return false;                   // (a stopping script's is answered by serve())
    script_ans.error[0] = '\0';
    script_ans.len = 0;
    if (stdin_piped || shell_output_piped(sh) || shell_in_background(sh)) {
        req_error(shell_in_background(sh) ? "no screen: the script runs in the background"
                                          : "no screen: the script runs in a pipe or a shell "
                                            "script");
        screen_answer(-1);
        return false;
    }
    fshost_t *h = fshost_new();
    lscr_t *s = h ? heap_zalloc(HEAP_EDIT, sizeof(*s)) : NULL;
    if (!s) {
        fshost_discard(h);
        req_error("not enough memory for the screen");
        screen_answer(-1);
        return false;
    }
    screen_init(&s->scr, lscr_begin, lscr_render, lscr_cursor, s);
    s->job = JOB_ARG;
    s->lang = lang->name;
    s->open_by = time_us_64() + SCREEN_SIZE_WAIT_US;
    lscr = s;
    screen_interrupted = false;
    fshost_then(h, screen_then, JOB_ARG);
    fshost_run(h, sh, &lscr_ops, s, &s->scr, NULL);
    return true;
}

static bool job_step(shell_t *sh, void *arg, bool cancel) {
    if (job_gone(arg))
        return job_gone_say(sh, "script", cancel);
    if (cancel) {                               // Ctrl-C, or the session ended
        job_stop();
        owner = NULL;                           // script_host_poll() finishes up
        return false;
    }
    serve_stdin(sh);                            // sos.stdin: the pipe is read from here
    script_host_poll(false);                       // answer a request without waiting a pass
    drain(sh);
    if (serve_screen_open(sh))                  // sos.screen: the job is the screen's view now,
        return true;                            // and this job again once it closes
    if (serve_input(sh))                        // sos.input: the shell asks; input_answer()
        return false;                           // starts this job again
    if (job_state() != CORE1_DONE || out_waiting())
        return true;
    if (!script_left.ok) {                          // the script's error: a message, and what it
        shell_eprintf(sh, "%s: %s\n", lang->name, left_error());     // printed is incomplete
        shell_job_failed(sh);
    }
    finish();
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

static char repl_pending[SCRIPT_LINE_MAX + 1];    // the line to hand over
static bool repl_sent;                          // ...handed over to core 1
static bool repl_reset_next;                    // drop the unfinished statement with the next line
static bool repl_more;                          // the statement continues: ">> "

// Tab at the prompt: core 1, waiting for the next line, lists the names that could finish the
// one being typed (lua/lua_complete.h: raw table access only, so none of the script's code
// runs). It takes microseconds; if core 1 hasn't answered within REPL_TAB_WAIT_US (or is still
// busy with an earlier Tab, or stopping a line), nothing is offered this time, and the next
// line waits for it as it waits for a line interrupted with Ctrl-C (repl_step).
#define REPL_TAB_WAIT_US 20000

static bool repl_tab(shell_t *sh, shell_value_fn fn, void *arg) {
    if (owner != sh || !repl || job_state() != CORE1_RUNNING || script_repl_busy() || !script_job.data)
        return false;
    size_t s = sh->le.cursor;               // the name before the cursor (shell line editing)
    while (s > 0 && strchr(lang->name_chars, sh->le.text[s - 1]))
        s--;
    size_t n = sh->le.cursor - s;           // <= SHELL_LINE_MAX <= SCRIPT_LINE_MAX
    memcpy(script_job.repl_line, sh->le.text + s, n);
    script_job.repl_line[n] = '\0';
    script_job.repl_complete = true;
    __dmb();
    script_job.repl_seq++;
    __sev();
    uint64_t until = time_us_64() + REPL_TAB_WAIT_US;
    while (script_repl_busy() && time_us_64() < until)
        tight_loop_contents();
    if (script_repl_busy())
        return false;
    __dmb();
    script_job.repl_complete = false;
    // Each name copied before it is used (script_bridge.h), into the answer's path: no request waits at
    // the prompt. A name too long for a line is of no use there.
    uint32_t len = script_left.repl_names_len;
    const char *p = (const char *)script_job.data, *end = p + (len < SCRIPT_REQ_DATA ? len : SCRIPT_REQ_DATA);
    while (p < end) {
        size_t n_name = 0;
        bool whole = true;
        while (p < end) {
            char ch = *p++;
            if (!ch)
                break;
            whole = n_name < sizeof(script_ans.path) - 1;
            if (whole)
                script_ans.path[n_name++] = ch;
        }
        script_ans.path[n_name] = '\0';
        if (whole)
            fn(script_ans.path, NULL, arg);
    }
    return false;
}

static void repl_ask(shell_t *sh) {
    shell_ask_eof(sh, repl_more ? ">> " : "> ", repl_answer, NULL);
    shell_ask_complete_chars(sh, repl_tab, lang->name_chars);
    shell_ask_history(sh, repl_hist, repl_hist ? SHELL_HISTORY_BYTES : 0);
}

// Core 0's own knowledge that the script is where a line is waited for: the question repl_ask()
// put to the owner's shell is still there, or its answer is a line core 0 hasn't handed over yet
// (repl_step() waits for the line before to end). Not once the prompt is to be left (a stop from
// elsewhere, Ctrl-D): then the script is one that should end. While a line runs, a Tab is
// answered or the prompt is being left it isn't, whatever core 1 says of itself.
bool script_host_at_prompt(void) {
    if (!repl || !owner || script_job.repl_quit)
        return false;
    return shell_question_pending(owner, repl_answer) ||
           (!repl_sent && shell_job_is(owner, repl_step, JOB_ARG));
}

// Core 1 has ended the session (it couldn't start, or after exit): report and finish.
static bool repl_ended(shell_t *sh) {
    drain(sh);
    if (out_waiting())
        return true;
    if (!script_left.ok) {                          // the script's error: a message, and what it
        shell_eprintf(sh, "%s: %s\n", lang->name, left_error());     // printed is incomplete
        shell_job_failed(sh);
    }
    finish();
    return false;
}

// Shell job: run one line on core 1 and show its output.
static bool repl_step(shell_t *sh, void *arg, bool cancel) {
    if (job_gone(arg))
        return job_gone_say(sh, "prompt", cancel);
    // The prompt is to be left (`core1 stop`, its user's removal): no further line, and the stop
    // that was asked stays asked.
    if (script_job.repl_quit)
        return repl_quit_step(sh, arg, cancel);
    if (cancel) {           // Ctrl-C (or the session ended: then script_host_poll() closes the prompt)
        job_stop();
        repl_reset_next = true;
        repl_more = false;
        repl_ask(sh);
        return false;
    }
    script_host_poll(false);
    if (job_state() == CORE1_DONE)
        return repl_ended(sh);
    if (!repl_sent) {
        if (script_repl_busy())
            return true;                        // still stopping a line interrupted with Ctrl-C
        out_drop();            // what that line printed after Ctrl-C
        core1_stop_clear();
        memcpy(script_job.repl_line, repl_pending, sizeof(script_job.repl_line));
        script_job.repl_complete = false;          // a line, even after a Tab that timed out
        script_job.repl_reset = repl_reset_next;
        repl_reset_next = false;
        __dmb();
        script_job.repl_seq++;
        __sev();
        repl_sent = true;
        return true;
    }
    drain(sh);
    __dmb();
    if (script_repl_busy() || out_waiting())
        return true;
    http_drop();                                // one that an error in the line left open
    script_hash_drop();                            // and a hash (sos.hashfile's file) it left
    repl_more = script_left.repl_incomplete;
    repl_ask(sh);
    return false;
}

// Shell job: wait for core 1 to close the session.
static bool repl_quit_step(shell_t *sh, void *arg, bool cancel) {
    if (job_gone(arg))
        return job_gone_say(sh, "prompt", cancel);
    if (cancel) {
        owner = NULL;                           // script_host_poll() finishes up
        return false;
    }
    script_host_poll(false);
    if (job_state() != CORE1_DONE) {
        drain(sh);
        return true;
    }
    return repl_ended(sh);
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
    (void)arg;
    if (owner != sh || !repl || job_state() == CORE1_IDLE)
        return;                         // (the prompt has gone: a guard)
    // Leaving: asked here, or already from elsewhere (`core1 stop`, its user's removal). Then whatever
    // is typed runs nothing and takes no stop back.
    if (script_job.repl_quit || answer == SHELL_EOF || (answer && !repl_more && is_exit(answer))) {
        script_job.repl_quit = true;
        job_stop();                     // in case a line is still stopping
        __sev();
        shell_run_job(sh, repl_quit_step, JOB_ARG);
        return;
    }
    if (!answer) {                              // Ctrl-C at the prompt
        repl_reset_next = true;
        repl_more = false;
        repl_ask(sh);
        return;
    }
    snprintf(repl_pending, sizeof(repl_pending), "%s", answer);
    repl_sent = false;
    shell_run_job(sh, repl_step, JOB_ARG);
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
// gate is the file /sys/bin/<its name>, tested with the STARTER's credential, never the script's (root's
// script runs as "nobody", and root starts it): the shell's, a user's task's, or root's for a start
// that has no shell and no user (root's schedule, the boot script). Where there is no gate to
// read (no card, one not adopted, the file missing, a read error) the
// language is closed to all but root. Kept out of start_job()'s frame: the shell's stack is tight.
static __attribute__((noinline)) const char *gate_refusal(const script_lang_t *l, const shell_t *sh) {
    static char why[96];
    const fs_cred_t *starter = files_cred_of(script_gate_uid(sh, bg_uid));
    const stage_gate_t *g = stage_gate_find(l->name);
    fs_err_t err = FS_OK;
    if (!g)                             // not in stage.c's table: closed to everyone, never open
        return "this language has no gate: it can't be started";
    if (stage_gate_allows(starter, g, &err))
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
// search of `bin` ask). Empty for root's scripts and "nobody"'s (the boot script, root's schedule,
// a shell with no channel), and for a user with no home of their own. A shell's start is its user's
// (sh->user); a task's is the entry's (bg_name). Its own frame: the card's answer.
static __attribute__((noinline)) void job_home(char *out, size_t cap, const shell_t *sh) {
    uint16_t uid = sh ? script_uid(sh) : script_uid_of(bg_uid);
    const char *name = sh ? sh->user : bg_name;
    char home[SCRIPT_HOME_MAX];
    out[0] = '\0';
    if (uid == SHELL_UID_NOBODY || !name[0])        // (root's script runs as nobody)
        return;
    files_home_dir(uid, name, home, sizeof(home));
    if (home[1])                        // "/": none
        snprintf(out, cap, "%s", home);
}
#endif

// Start a script on core 1: code (`lua -e`), a file, or the prompt (both NULL). Returns NULL, or
// why it couldn't start.
// nargs, args: the words after a file's name, for the script (#1135); copied here.
// tag: the log lines' tag in place of the path's (cron's "cron 3"), set before core 1 starts.
// opts: where its state goes and the most it may allocate (script_opts.h); all zero: PSRAM on a board
// that has it, else SRAM (docs/design/lua-arena.md §5.2), and that pool's default limit.
static const char *start_job(const script_lang_t *l, shell_t *sh, const char *code, const char *path, int nargs,
                             char *const *args, const char *cwd, bool bg, const char *tag,
                             const script_opts_t *opts) {
#if SOS_HAVE_FILES
    // First, for every form (-e, a file, the prompt, a task, the boot's script): the one place
    // every start goes through.
    const char *no_gate = gate_refusal(l, sh);
    if (no_gate)
        return no_gate;
#endif
    if (job_state() != CORE1_IDLE)
        return "a script is already running (one at a time; see 'core1')";
    bool psram = !opts->sram && heap_pool_ready(HEAP_POOL_PSRAM);
    // -p asked for the pool: no silent SRAM.
    if (opts->psram && !psram)
        return "-p needs PSRAM, and this board has none";
    // `lua -m`'s for this run (#1137), else the pool's default: 128 KB in SRAM (64 KB on the Plus
    // 2 W), 2 MB in PSRAM (#1169; `mem limit lua` / `lua-psram` in a test build).
    uint32_t limit = opts->limit ? opts->limit
                                 : memlimit_get(psram ? l->limit_psram : l->limit);
    if (core1_kind())                   // another kind's task: say whose
        return core1_start(l->kind, NULL);
#if SOS_HAVE_FILES
    // Its starter's credential, kept with the job (script_cred). None for this uid (the table is
    // full, permissions.md §8): refused, never run as someone else, "nobody" included.
    const fs_cred_t *cred = files_cred_own(sh ? script_uid(sh) : script_uid_of(bg_uid));
    if (!cred)
        return "no credential record for this user: the board needs a restart";
    // A script file needs the execute flag for the credential it will run as (§3): said here, at
    // the command, or in the log for a task or the boot script.
    if (path) {
        const char *no_run = may_run(cred, path);
        if (no_run)
            return no_run;
        // A root shell's `lua <file>` or `lua -b <file>`: say so if the file isn't root's alone
        // to change (it runs as "nobody", but it is what root typed).
        if (sh)
            files_warn_untrusted(sh, l->name, path);
    }
#endif
    lang = l;
    // Nothing of the last script's, on either side.
    core1_statics_clear(__core1_script_start, __core1_script_end);
    core1_statics_clear(l->statics, l->statics_end);
    memset(&script_job, 0, sizeof(script_job));
    memset(&script_ans, 0, sizeof(script_ans));     // the last script's answer: a path, a message, an error
    taken = 0;
    script_out_tail = 0;
    // Core 1's stack (if parked), then the script's memory, above the reserve (#710): in that order,
    // so that what is said to fit is what is left beside the stack.
    if (!core1_stack_take())
        return SCRIPT_START_REFUSED;
    const char *no_room = l->admit(limit, psram);
    size_t code_len = code ? strlen(code) : 0;
    size_t args_len = !code && path ? script_args_pack(NULL, nargs, args) : 0;
    char *line = NULL;
    const core1_mem_t *mem =
        no_room ? NULL : take_memory(limit, psram, code ? code_len + 1 : args_len, &line);
    if (!mem) {
        give_memory();
        return no_room ? no_room : psram ? SCRIPT_START_REFUSED_PSRAM : SCRIPT_START_REFUSED;
    }
    if (code) {
        memcpy(line, code, code_len + 1);
        script_job.code = line;
        script_job.code_len = code_len;
        snprintf(job_desc, sizeof(job_desc), "%s %s %s", l->name, l->code_opt, code);
        snprintf(job_tag, sizeof(job_tag), "%s %s", l->name, l->code_opt);
    } else if (path) {
        if (args_len) {
            owner_args = heap_alloc(HEAP_LUA, args_len);
            if (!owner_args) {
                give_memory();
                return "out of memory";
            }
            script_args_pack(owner_args, nargs, args);
            memcpy(line, owner_args, args_len);
            script_job.args = line;
            script_job.args_len = args_len;
        }
        snprintf(script_job.path, sizeof(script_job.path), "%s", path);
        snprintf(job_desc, sizeof(job_desc), "%s", path);
        snprintf(job_tag, sizeof(job_tag), "%s", tag ? tag : path);
    } else {
        script_job.repl = true;
        snprintf(job_desc, sizeof(job_desc), "the prompt");
        snprintf(job_tag, sizeof(job_tag), "%s prompt", l->name);
    }
    snprintf(script_job.cwd, sizeof(script_job.cwd), "%s", cwd);
#if SOS_HAVE_FILES
    job_home(script_job.home, sizeof(script_job.home), sh);
#endif
    snprintf(script_job.tz_name, sizeof(script_job.tz_name), "%s", settings()->tz_name);
    snprintf(script_job.tz_rule, sizeof(script_job.tz_rule), "%s", settings()->tz_rule);
    script_job.mem_limit = limit;
    script_job.psram = psram;
    script_job.mem = mem;
    owner = bg ? NULL : sh;
    background = bg;
    starter_uid = sh ? sh->uid : bg_uid;
    snprintf(starter_name, sizeof(starter_name), "%s", sh ? sh->user : bg_name);
    sched_started = sh ? script_started_by_schedule_or_boot(sh) : bg_uid == SHELL_UID_NOBODY;
#if SOS_HAVE_FILES
    script_cred = cred;
    held.who = cred;
#endif
    bg_len = 0;
    script_quota = (log_quota_t){0};
    job_start_us = time_us_64();
    if (!++job_gen)
        ++job_gen;
    const char *why = core1_start(l->kind, NULL);
    if (why) {
        script_job.code = NULL;
        heap_release(HEAP_LUA, owner_args);
        owner_args = NULL;
        script_job.args = NULL;
        owner = NULL;
        background = false;
        cred_drop();
        give_memory();
        return why;
    }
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
    fs_err_t found = stat_at(&FS_USER, AUTORUN_PATH, &st);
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
    // The defaults (#1137: autorun takes no options). As "nobody": the boot's.
    const char *err = start_job(&lua_lang, NULL, NULL, AUTORUN_PATH, 0, NULL, "/", true, NULL,
                                &(script_opts_t){0});
    if (err)
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "lua: %s not started: %s", AUTORUN_PATH, err);
    else
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "lua: running %s in the background", AUTORUN_PATH);
}

// --- what only the card's code asks for: cron's background scripts (script_host.h), and the
// script's directory for rm's check of the directories in use (files/rm_cwd.c) -------------

const char *script_host_cwd(const shell_t **sh) {
    *sh = owner;
    int state = job_state();
    if ((state != CORE1_START && state != CORE1_RUNNING) || !script_job.cwd[0])
        return NULL;
    return script_job.cwd;
}

const char *script_host_start_bg(const script_lang_t *l, const char *path, const char *tag,
                                 const script_opts_t *opts, uint16_t uid, const char *name, uint32_t *handle) {
    // An ordinary user's task is that user's (§8.1), and starts in their home; root's is
    // "nobody"'s, as the boot's script.
    char home[SHELL_PATH_MAX] = "/";
    if (!shell_user_is_root(uid) && uid != SHELL_UID_NOBODY) {
        bg_uid = uid;
        bg_name = name;
        files_home_dir(uid, name, home, sizeof(home));
    }
    const char *err = start_job(l, NULL, NULL, path, 0, NULL, home, true, tag, opts);
    bool user_task = bg_uid != SHELL_UID_NOBODY;
    bg_uid = SHELL_UID_NOBODY;
    bg_name = "";
    if (err)
        return err;
    // A user's script writes to their cron.log (§8.1); nothing it prints reaches the board's log.
    job_to_file = user_task;
    job_file_failed = false;
    if (user_task) {
        job_file_cred = script_cred;
        snprintf(job_file_home, sizeof(job_file_home), "%s", home);
    }
    *handle = job_gen;
    log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%s: running %s in the background (%s)", lang->name, job_desc,
            job_tag);
    return NULL;
}

script_bg_state_t script_host_bg_state(uint32_t handle) {
    if (handle == job_gen && job_state() != CORE1_IDLE)
        return SCRIPT_BG_RUNNING;
    if (handle == done_gen)
        return done_state;
    return SCRIPT_BG_FAILED;                       // not a background job's handle, or long gone
}

void script_host_bg_stop(uint32_t handle) {
    if (handle != job_gen || job_state() == CORE1_IDLE || !background)
        return;
    job_stop();
}
#endif // SOS_HAVE_FILES

// --- the command ---------------------------------------------------------------------------

bool script_host_running(void) {
    return job_state() != CORE1_IDLE;
}

uint32_t script_host_job_seconds(void) {
    return job_state() == CORE1_IDLE ? 0 : (uint32_t)((time_us_64() - job_start_us) / 1000000);
}

bool script_host_in_psram(void) {
    return job_state() != CORE1_IDLE && script_job.psram;
}

void script_host_forget(shell_t *sh) {
    if (!sh || owner != sh)
        return;
    owner = NULL;                               // script_host_poll() finishes up
    if (input_asked) {                          // sos.input: its question went with the shell,
        input_asked = false;                    // and the script stops as with a running job
        job_stop();
    }
    if (repl && job_state() != CORE1_IDLE) {     // the prompt: its question was dropped
        script_job.repl_quit = true;
        job_stop();
    }
}

// Whose the running script is, as `core1` and `core1 stop` say it.
static const char *starter_text(void) {
    return starter_name[0] ? starter_name : shell_user_is_root(starter_uid) ? "root" : "nobody";
}

#define PS_ARGS_MAX 61                  // `core1` shows this much of a script's arguments: a
                                        // space and 60 characters

void script_host_show(shell_t *sh) {
    unsigned s = (unsigned)((time_us_64() - job_start_us) / 1000000);
    const char *where = background ? "in the background" : owner ? owner->io->name : "stopping";
    // The script's words after its name, single-spaced and cut to fit (#1135).
    char words[PS_ARGS_MAX + 4] = "";
    size_t n = 0;
    for (size_t at = 0; at < script_job.args_len && n <= PS_ARGS_MAX;
         at += strlen(owner_args + at) + 1)
        n = n == PS_ARGS_MAX ? n + 1            // full, and another word: cut
                             : n + (size_t)snprintf(words + n, PS_ARGS_MAX + 1 - n, " %s",
                                                    owner_args + at);
    if (n > PS_ARGS_MAX)
        strcpy(words + PS_ARGS_MAX, "...");
    char limit[24];
    const char *whose = starter_text();
    if (!script_may_control(sh, starter_uid)) {    // another user's: that one runs, and whose
        shell_printf(sh, "a script is running, started by %s, for %u s\n", whose, s);
        return;
    }
    shell_printf(sh, "%s%s: started by %s, %s, %s, for %u s, state in %s, limit %s\n",
                 job_desc, words, whose, where,
                 core1_stop_asked() ? "stopping"
                 : input_asked      ? "waiting for an answer"
                                    : "running",
                 s, script_job.psram ? "PSRAM" : "SRAM",
                 script_opts_size_text(script_job.mem_limit, limit, sizeof(limit)));
}

void script_host_stop(shell_t *sh) {
    if (!script_may_control(sh, starter_uid)) {
        shell_eprintf(sh, "core1 stop: the script was started by %s: only they and root may stop "
                          "it\n", starter_text());
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "stopping %s\n", job_desc);
    if (repl)
        script_job.repl_quit = true;               // the prompt: leave it, not just the line
    job_stop_elsewhere();
}

bool script_host_user_running(uint16_t uid) {
    return job_state() != CORE1_IDLE && starter_uid == uid && !shell_user_is_root(uid) &&
           uid != SHELL_UID_NOBODY;
}

bool script_host_stop_user(uint16_t uid) {
    if (!script_host_user_running(uid))
        return false;
    if (repl)
        script_job.repl_quit = true;               // the prompt: leave it, not just the line
    job_stop_elsewhere();
    return true;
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
    shell_job_failed(sh);
}

void script_host_command(shell_t *sh, int argc, char **argv, const script_lang_t *l) {
    // The options first, with any form that starts a script (script_opts.h): -p or -s, where its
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
    if (opt && !strcmp(opt, l->code_opt)) {
        // The code is free text: the words after -e, single-spaced (`lua -e print(1 +  1)`), or
        // one quoted word kept as it is (`lua -e 'print("a  b")'`).
        code = words_join(argc - 1, argv + 1);
        if (!code) {
            shell_eprintf(sh, "usage: %s " SCRIPT_OPTS_USE " %s <code>\n", l->name, l->code_opt);
            shell_job_failed(sh);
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
            shell_job_failed(sh);
            return;
        }
        nargs = argc - at - 1;
        args = argv + at + 1;
        if (!path_resolve(sh->cwd, file, path, sizeof(path))) {
            shell_eprintf(sh, "%s: path too long\n", l->name);
            shell_job_failed(sh);
            return;
        }
#endif
    }
    // A pipe into a script that runs here (not in the background, not the prompt): sos.stdin.
    // The flag is the running job's, so it changes only once this job has started: a rejected
    // second `lua` must not touch the first script's input (#482).
    bool piped = !bg && (code || file) && shell_input_piped(sh);
    err = start_job(l, sh, code, file ? path : NULL, nargs, args, sh->cwd, bg, NULL, &o);
    if (err) {
        shell_eprintf(sh, "%s: %s\n", l->name, err);
        shell_job_failed(sh);
        return;
    }
    stdin_piped = piped;
    if (bg) {
        shell_eprintf(sh, "%s runs in the background; output goes to the log ('dmesg'). "
                      "'core1', 'core1 stop'.\n", job_desc);
        return;
    }
    if (script_job.repl) {
        repl = true;
        repl_more = repl_reset_next = false;
        repl_hist = heap_alloc(HEAP_LUA, SHELL_HISTORY_BYTES);
        if (repl_hist)
            memset(repl_hist, 0, SHELL_HISTORY_BYTES);
        shell_printf(sh, "%s on core 1. Ctrl-C interrupts; Ctrl-D or 'exit' leaves.\n", l->release);
        repl_ask(sh);
        return;
    }
    shell_run_job(sh, job_step, JOB_ARG);
}
