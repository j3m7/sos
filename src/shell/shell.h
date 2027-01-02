// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SHELL_H
#define SOS_SHELL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/log.h"
#include "core/meter.h"
#include "shell/holdbuf.h"
#include "shell/keys.h"
#include "shell/byname.h"
#include "shell/lineedit.h"
#include "shell/pipe.h"
#include "shell/termtext.h"
#include "ssh/ssh_limits.h"

// Minimal line-oriented shell. Each instance has its own line buffer and talks to one channel
// (the USB/UART console, an SSH session, ...) through a shell_io_t, so sessions don't share
// input or output.

#define SHELL_LINE_MAX 256     // fits a pasted authorized_keys line (ECDSA P-256 is ~200)
#define SHELL_PATH_MAX 128     // working directory of the file commands
#define SHELL_SEARCH_MAX 64        // bytes of a Ctrl-R query (docs/design/line-editing-2.md §4)
#define SHELL_HISTORY_BYTES 1024    // recent commands per session, for Up/Down (in RAM only)

typedef struct shell shell_t;

typedef struct {
    const char *name;                                   // channel name, e.g. "console", "ssh"
    int (*read)(void *ctx, char *buf, int len);         // non-blocking; bytes read, 0 if none
    void (*write)(void *ctx, const char *buf, int len);
    void (*write_err)(void *ctx, const char *buf, int len);     // the same for messages, where they go apart; NULL: with the rest
    void (*logout)(void *ctx);                          // end the session; NULL if not possible
    bool crlf;                                          // translate "\n" to "\r\n" on output
    bool console;                                       // the serial console (a fact about the channel)
    // Bytes write() can take now without waiting; NULL if it never waits for long.
    int (*write_space)(void *ctx);
    // The most write_space() ever says, where that is less than SHELL_ROOM_MAX (cron's log): a job
    // that wants more room goes on at this much (shell_has_room()). 0: SHELL_ROOM_MAX or more.
    int space_max;
    // Output is still queued beyond what one step of a job may print, and going out: the
    // foreground job's next step waits (as input does), so a job that keeps printing doesn't
    // fill the channel's buffer and leave a write to wait under it. NULL: never.
    bool (*out_backlog)(void *ctx);
    // More is queued than leaves room for a long answer printed in one go (`help`), and going out: the
    // next line waits. True whenever out_backlog is. NULL: never.
    bool (*line_waits)(void *ctx);
    // read(), but not held back while output is queued: for the Ctrl-C behind a line that waits. NULL: read().
    int (*read_ahead)(void *ctx, char *buf, int len);
    // If `c` waits in the input the channel holds: drop everything up to and including its last one and
    // say so. For a Ctrl-C further back than the type-ahead has room for. NULL: that one waits its turn.
    bool (*drop_to)(void *ctx, char c);
    // The wake classes (core/loopwake.h) that come when write_space() has more room: an SSH
    // session's WAKE_SSH_ROOM(slot). NULL: none, so a job short of room waits SHELL_ROOM_WAIT_US.
    uint32_t (*room_wake)(void *ctx);
    // The terminal's width in columns, for line editing (docs/design/line-editing.md §3): > 0
    // the width, 0 a terminal of unknown width (80 is assumed), -1 not a terminal (an SSH
    // session without a pty: no cursor editing). NULL: the console, whose width the shell asks
    // the terminal for itself, once, when a line nears 80 columns.
    int (*columns)(void *ctx);
    int (*rows)(void *ctx);     // its height, 0 if unknown; NULL: as columns
    // A detached SSH shell's channel (ssh/detach.c): nobody sees it. Finished background jobs'
    // notices wait for `attach` instead of going into its ring (docs/design/jobs.md §3.4).
    bool detached;
    // Who is at the other end, for the record of changes (shell_log_change()): "(SHA256:... laptop)
    // from 192.168.1.5", the login's key (its fingerprint, and its comment if it has one) and
    // address, in printable ASCII. NULL: nothing to add (the console: "on the console").
    void (*identity)(const shell_t *sh, char *out, size_t len);
    // Nobody is ever at the other end (cron's runner): a question it asks stops its task, and it
    // never takes over another shell's question (docs/design/permissions.md §8.1), whoever's
    // entry it runs.
    bool unattended;
    // One line's output and nothing else (`ssh board <command>`, docs/design/ssh-exec.md §4): no prompt, every byte as
    // it is, no screen, and a line that asks a question ends. Its line comes from shell_exec(), never from read().
    bool plain;
    // May this session's login use `sudo`, by its key, now (docs/design/sudo.md §4.1)? NULL: never.
    bool (*may_sudo)(const shell_t *sh);
} shell_io_t;

// A shell's user (docs/design/users.md §6.1): root is uid 0, a shell with no user (Lua's, or one
// no login has bound) has SHELL_UID_NOBODY and no name; cron's runner has its entry's user. SHELL_USER_MAX is config.h's CONFIG_USER_NAME_MAX.
#define SHELL_USER_MAX 16
#define SHELL_UID_ROOT 0
#define SHELL_ELEVATED 1        // shell_job_t.elevated, shell_question_t.elevated
#define SHELL_ELEVATED_LEFT 2   // its connection has gone: it may not ask, nor have the screen (§5.3)
#define SHELL_UID_NOBODY 65534

// --- commands --------------------------------------------------------------------------------
// The command module keeps its commands in tables: shell_execute() looks a command up by name
// there, and Tab completes the name and the subcommand words from them (shell/complete.h).

#define SHELL_ROOT   0x01      // offered by Tab only to a root shell (the command checks too)
#define SHELL_HIDDEN 0x02      // never offered by Tab (an alias, a testing command)
#define SHELL_PATH   0x04      // the words after it are paths on the SD card: Tab completes them
#define SHELL_DIR    0x08      // with SHELL_PATH: paths of directories (Tab offers only those)
#define SHELL_STDIN  0x10      // a command that reads a pipe: it may follow a '|'
                               // (shell_read_in(), docs/design/binary-pipes.md)
#define SHELL_NOSPACE  0x20    // a word Tab ends with nothing, not a space ("https://")
#define SHELL_VALUES   0x40    // marks a shell_values_t (below); not for other entries
#define SHELL_SCREEN   0x80    // runs only in the foreground: a full-screen command (watch),
                               // chat, logout, attach, the job commands. Refused with `&`,
                               // and not stopped by Ctrl-Z (docs/design/jobs.md §3.1, §3.4)
#define SHELL_GLOB     0x100   // its argument words are paths: a pattern that can't be looked up
                               // refuses the line. In any other command it stays as typed then
                               // (docs/design/globbing.md §3.1)
#define SHELL_GLOB_DEST 0x200  // with SHELL_GLOB: its last path word is a destination that must
                               // match one name: cp and mv (globbing.md §3.1)
#define SHELL_PREFIX   0x400   // a word in front of a command line, not a command: `time` (#1001).
                               // Typed unquoted as the line's first word, the shell drops it and
                               // runs the rest as the line; Tab completes the next word as a
                               // command. Its handler runs only for a quoted or lone word.
#define SHELL_CONSOLE  0x800   // offered by Tab only on the serial console (the command checks
                               // too): what sets a board up or brings it back (users.md §8.2)

#define SHELL_SAVES    0x1000  // it can't work if the settings can't be saved: it asks for something
                               // first, or does more than save (a home on the card, a gid). When
                               // it is run, the shell refuses it with settings_may_save()'s reason.
                               // Not for a word that also shows, or that only saves: it is refused
                               // by settings_change() (tests/test_gates.c lists those)

#define SHELL_KEEPS    0x2000  // its words are a command line it runs later (cron add): a bare ~
                               // stays as typed (shell_args_line()), and is looked up at each run

// A word that may follow a command or another word, e.g. "sync" after "timectl". `words` are the
// words that may follow this one (NULL: none, or free text Tab can't guess). Arrays of them end
// with an entry whose name is NULL.
typedef struct shell_word {
    const char *name;
    const struct shell_word *words;
    unsigned flags;            // SHELL_ROOT, SHELL_CONSOLE, SHELL_HIDDEN, SHELL_PATH, SHELL_DIR, SHELL_NOSPACE
} shell_word_t;

// Values a word takes that only the running board knows (key numbers, saved networks, hosts).
// `fn` is called with each value and a note to show beside it in Tab's list (NULL for none);
// both are copied before `fn` returns, so they may live in a buffer of the caller's.
typedef void (*shell_value_fn)(const char *value, const char *note, void *arg);
typedef void (*shell_values_fn)(shell_t *sh, shell_value_fn fn, void *arg);

// Point a `words` field at a shell_values_t's `mark` (SHELL_VALUES_OF) to have Tab ask `list`
// for those words. `mark` is an empty word list flagged SHELL_VALUES, so code that only knows
// word lists sees no words.
typedef struct {
    shell_word_t mark;          // {NULL, NULL, SHELL_VALUES}
    shell_values_fn list;
} shell_values_t;

_Static_assert(offsetof(shell_values_t, mark) == 0, "SHELL_VALUES_OF() is cast back to the struct");
#define SHELL_VALUES_INIT(fn) {{NULL, NULL, SHELL_VALUES}, (fn)}
#define SHELL_VALUES_OF(v) (&(v).mark)

// Tab at a question (shell_ask_complete): like shell_values_fn, returning true while the list
// may still grow (a scan still running, say).
typedef bool (*shell_ask_complete_fn)(shell_t *sh, shell_value_fn fn, void *arg);

// A command, with one of two handlers (docs/design/shell-quoting.md §4):
// - `run` gets the words after the name joined with single spaces (quoted spaces kept:
//   `echo "a  b"` passes "a  b"), or NULL without any: for free text, and for commands not yet
//   moved to `runv`;
// - `runv` gets the words themselves, as words_split() left them: argv[0] is the name, argv[argc]
//   is NULL. A word may hold spaces (`cat 'my file'`), or be empty (`cat ''`).
// A table that shell_execute() dispatches from sets exactly one of them in every entry, and
// `runv` in every entry flagged SHELL_PATH or SHELL_GLOB (shell_tables_check()): expanded words
// aren't in the line's buffer, so words_join() can't join them. SHELL_GLOB_DEST needs SHELL_GLOB. Tables only Tab reads (the
// pipeline stages, pipe_stage_table) set neither. Tables end with an entry whose name is NULL.
typedef struct {
    const char *name;
    void (*run)(shell_t *sh, char *args);
    void (*runv)(shell_t *sh, int argc, char **argv);
    const shell_word_t *words; // words that may follow the name, for Tab
    unsigned flags;            // SHELL_ROOT, SHELL_CONSOLE, SHELL_HIDDEN, SHELL_PATH, SHELL_DIR, ...
} shell_cmd_t;

// The first entry of the NULL-terminated `tables` that breaks the rule above (neither handler
// or both, SHELL_PATH or SHELL_GLOB without `runv`, SHELL_GLOB_DEST without SHELL_GLOB), or NULL
// if none does. shell.c checks its tables with it at startup in debug builds; tests/test_files.c checks files_commands.
const shell_cmd_t *shell_tables_check(const shell_cmd_t *const *tables);

// Receives the next line typed after shell_ask(): as typed (not trimmed), or NULL if the
// question was cancelled with Ctrl-C.
typedef void (*shell_answer_fn)(shell_t *sh, char *answer, void *arg);

// One step of a long-running command (shell_run_job). Do a bounded amount of work and return
// true to be called again, or false when finished. With `cancel` (Ctrl-C, or the session ended),
// clean up, free `arg` if needed and return false.
typedef bool (*shell_job_fn)(shell_t *sh, void *arg, bool cancel);

// One key for a job in raw input mode (shell_run_raw): a byte (0x00-0xff, Ctrl-C included) or a
// KEY_* code from keys.h. Enter is always '\r'. For KEY_CURSOR_POS, the row and column are in
// sh->in.keys.param[0] and [1]. It must not end the job itself (shell_end): let its step return
// false instead.
typedef void (*shell_key_fn)(shell_t *sh, int key, void *arg);

// --- jobs (docs/design/jobs.md) ------------------------------------------------------------------
// One job at most is in the foreground: it owns the input and the terminal, as every job did
// before. `<line> &` starts a line in the background: it is stepped once every few passes (one
// background step per shell per pass), and what it would print on the terminal is held in a ring
// until it is shown (the done notice, `jobs -o`). Caps (§3.2): SHELL_JOBS_MAX per shell, the
// foreground included, and SOS_JOBS_BG_MAX on the board; a job counts until it is free again
// (running, or finished with its notice not yet shown). Held output: SHELL_JOB_RING per job and
// SHELL_HELD_MAX on the board, past which a job pauses (no write space) until output is shown.
#define SHELL_JOBS_MAX 4
#define SHELL_BG_MAX (SHELL_JOBS_MAX - 1)  // background entries in a shell
#define SOS_JOBS_BG_MAX 6
#define SHELL_JOB_RING 4096
#define SHELL_HELD_MAX (16 * 1024)
#define SHELL_JOB_LINE 48                   // the command line kept for `jobs` and notices

// What a job's last step said about its next (shell_job_ready(), shell_job_wait_*()): not stepped
// before `at` (0: no wait) unless a wake of a class in `on` came in a pass after `pass`
// (loop_woken_since()); `ready` beats any wait.
typedef struct {
    uint64_t at;
    uint32_t on;
    uint32_t pass;
    bool ready;
} shell_wait_t;

// How a line went, as sh's $? has it: that of its last command, or of the last filter behind it.
enum {
    SHELL_OK = 0,
    SHELL_FAILED = 1,           // shell_job_failed()
    SHELL_MISUSED = 2,          // shell_job_misused(), or a line that is wrong as typed
    SHELL_NO_COMMAND = 127,     // there is no such command
};

// What a line owns while it runs (shell_run_job): the foreground's is shell_t's own (`job`); a
// background job's is parked in its entry and swapped in around its steps, so that inside a step
// every shell call means what it always did (§3.1); a script's line parks the outer job's
// (shell_sub_t). Ctrl-Z and `fg` move it whole, its owner too. Moved by assignment, the pipeline
// by pipe_move() (its stages point back at it).
typedef struct {
    shell_job_fn fn;            // the job's step; NULL: no job runs (the prompt, or a question)
    void *arg;
    shell_key_fn key;           // raw input mode (shell_run_raw): every key goes to the job
    shell_key_fn bytes;         // the same as key: it reads its input itself (shell_run_bytes)
    // `<command> | grep x | more`: the filters the command's output goes through, and the sink
    // (the terminal, or the capture for the pager), see pipe.h.
    pipeline_t pipe;
    // A line with more than one command (`fetch <url> - | tar x`): the commands, the filters
    // between them and the rings that join them (shell_core.c). NULL otherwise.
    struct chain *chain;
    bool failed;                // it called shell_job_failed()
    bool whole;                 // ... from shell_job_failed_whole(), now
    bool misused;               // ... from shell_job_misused()
    unsigned char status;       // SHELL_OK and its like: what && and || go by
    unsigned char before;       // $?: the status of the part or line before this one (`false ; exit`)
    bool cut;                   // a command of the line ended before its output's end (pipe.broken, which
                                // is gone with the line's stages)
    // `time <line>` (#1001): report how long it took when it ends, from time_from_us;
    // time_cancel: Ctrl-C stopped it (the foreground's only: never parked).
    bool timed, time_cancel;
    meter_id_t meter;           // what the timed line uses (core/meter.h); 0: none
    uint64_t time_from_us;      // shell_now_us() when the timed line started
    // It runs as a script's line (shell_sub_start()): what it would print on the terminal goes
    // where the script's own output goes (route->outer), and it has no terminal. NULL else.
    struct shell_sub *route;
    uint32_t owner;             // the line's identity for what it holds board-wide (bigjob,
                                // shell_job_owner()); 0: not yet
    shell_wait_t wait;          // what its last step waits for (shell_job_wait_until() etc.)
    bool ctrl_c_first;          // shell_raw_ctrl_c_first()
    char end_key;               // shell_raw_end_key()
    uint8_t elevated;           // the line acts as root, whoever logged in (docs/design/sudo.md §5.1):
                                // shell_uid(). It goes with the line, never to the next one. 0: no;
                                // else SHELL_ELEVATED or SHELL_ELEVATED_LEFT
} shell_job_t;

typedef enum { SHELL_BG_RUNNING = 1, SHELL_BG_STOPPED, SHELL_BG_DONE } shell_bg_state_t;

// A question (shell_ask() and the calls that follow it). The one at the prompt is shell_t's own
// (`ask`): the next line goes to `fn` instead of a command. One a background job asked is kept in
// its entry until `fg` poses it (jobs.md §3.4). Moved by assignment.
typedef struct {
    shell_answer_fn fn;         // NULL: none
    void *arg;
    const char *prompt;
    bool secret;                // don't echo the answer (passwords)
    bool eof;                   // Ctrl-D on an empty line answers SHELL_EOF (shell_ask_eof)
    bool here;                  // its text is on the cursor's row already (shell_ask_here); until posed
    shell_ask_complete_fn complete;     // Tab's answers to it (shell_ask_complete); NULL: none
    bool words;                 // ...for its last word only (shell_ask_complete_words)
    const char *chars;          // ...a word of these characters (shell_ask_complete_chars)
    char *hist;                 // its own Up/Down/Ctrl-R history (shell_ask_history); NULL: none
    size_t hist_size;
    uint64_t started_us;        // shell_now_us() when its flow's first question was posed: one
                                // asked by the answer to another keeps that one's
    uint8_t elevated;           // an elevated line asked: so is what its answer does
} shell_question_t;

// A background job's entry: allocated (HEAP_SHELL) when a line goes to the background (`&`, Ctrl-Z)
// and released with its notice, or when `fg` takes the job: a shell without one holds none.
typedef struct {
    unsigned char id;           // %n: 1, 2, 3 (the smallest free)
    unsigned char state;        // shell_bg_state_t
    unsigned char showing;      // its held output is on the screen now: SHOW_* (shell_core.c)
    bool failed;                // it called shell_job_failed(), or was ended (why)
    bool told;                  // STOPPED: its "[n] stopped" line has been shown
    bool paused;                // its last step saw (almost) no room for its output and wrote
                                // none: it waits for its held output to be shown (not "busy")
    bool low_room;              // this step was offered less than a ring step (shell_core.c)
    bool wrote;                 // this step wrote output (to its pipeline or its ring)
    bool replay;                // `attach`: its held output is shown at the next prompt
    bool kept;                  // DONE: Ctrl-C cut its notice: the rest waits for `jobs -o`
    const char *why;            // "killed"; while STOPPED, why: "asks a question", "needs the
                                // screen", NULL for Ctrl-Z
    shell_job_t job;            // its context, parked while another job is stepped
    shell_question_t ask;       // the question it asked, posed by `fg`
    holdbuf_t held;             // its terminal output not yet shown; buf NULL until the first byte
    uint64_t started_us;
    bool timed;                 // DONE, and it was a `time` line: took_us goes with its notice
    meter_id_t meter;           // ...and what it used; dropped with the notice, or the entry
    uint64_t took_us;
    uint32_t touched;           // when last started or stopped (a count): `fg` and `bg` take the
                                // latest
    char line[SHELL_JOB_LINE];  // its command line, cut to fit
} shell_bg_t;

// Key decoding on the channel: what shell_rebind() resets when a shell moves to another channel
// (the half character in `pend` stays: it is the line's, not the channel's).
typedef struct {
    keys_t keys;                // escape sequence state (arrow keys etc.), see keys.h
    unsigned char pend[4];      // a UTF-8 character still arriving, byte by byte
    unsigned char pend_len;
    bool last_was_cr;
    bool tab_pressed;           // the last key was a Tab that couldn't complete: the next lists
    bool fresh;                 // this pass's input is dropped (shell_input_fresh())
    bool cut;                   // and the next one's: this one couldn't read it all
    bool dropped;               // some was: more of it may follow, until none has come for a while
    uint32_t dropped_us;        // the last of it, shell_now_us()
    bool rest;                  // shell_input_drop(): all input is dropped
    uint32_t rest_us, rest_n;   // ... the last of it, and how much; n stays until it is said
    char typed[6];              // a key that ended it, to be read next
    unsigned char typed_n;
    bool rest_some;             // something was read and dropped, and nothing read since
    bool beheaded;              // the line that began soon after that may not be whole: it won't run
} shell_decode_t;

// What the screen shows of the line (docs/design/line-editing.md §2, §4): the renderer's
// "before". Rows count from the prompt's first row; drawn with this width and prompt.
typedef struct {
    char buf[SHELL_LINE_MAX];
    size_t len, cursor;
    unsigned row, width, prompt_cols;
} shell_shown_t;

// Input typed while a job ran, processed when it ends.
typedef struct {
    char buf[SHELL_LINE_MAX];
    size_t len;
    // Input that arrived with `buf` full was dropped, after buf[0..lost_at): when the job ends,
    // the line open at that point is refused, not run without its middle (#1067).
    bool lost;
    size_t lost_at;
} shell_ahead_t;

// Command history for Up/Down: the commands run in this session, oldest first, each ending in
// '\0'. Only commands: never answers to questions (passwords). Wiped when a session starts
// (shell_bind) or ends (shell_end), when the console locks itself (shell_discard_input) or is
// logged out of (`logout`), and at login (shell_clear_history from login.c, which also covers
// lines the gate refused while locked).
typedef struct {
    char buf[SHELL_HISTORY_BYTES];
    size_t len;
    int pos;                    // entry shown, counted back from the newest (0); -1 = none
    char draft[SHELL_LINE_MAX + 1];     // the line being typed before Up, for Down to give back
    size_t draft_len;
    // Ctrl-R, reverse incremental search (docs/design/line-editing-2.md §4). While `on`, the
    // line editor holds the matched entry with the cursor at the match, and `draft` the line
    // typed before (as before Up). `q` is wiped whenever a search ends; `last` (for Ctrl-R
    // Ctrl-R) with the history. Only at the command prompt, never at a question or a secret
    // prompt.
    struct {
        bool on;
        bool failed;            // the query matches nothing older: the last match stays shown
        bool dirty;             // the search prompt changed: edit_flush() draws it again
        unsigned char q_len, last_len;
        int entry;              // the entry matched, counted back from the newest; -1 none
        int before_pos;         // `pos` when the search started (Ctrl-G)
        size_t before_cursor;   // the line's cursor then
        char q[SHELL_SEARCH_MAX];
        char last[SHELL_SEARCH_MAX];
    } search;
} shell_history_t;

// Background jobs (docs/design/jobs.md). While one is stepped, `cur` is its entry and `fg`
// points at the foreground's context, set aside (shell_t's `job` is the entry's then).
typedef struct {
    shell_bg_t *tab[SHELL_BG_MAX];  // NULL: free
    shell_bg_t *cur;
    shell_job_t *fg;
    unsigned char turn;         // the entry the next background step starts looking at
    bool msg_aside;             // shell_hide_input() during a background step: to the terminal
    unsigned warned;            // shell_t's `lines` when warned_by last refused for background jobs
    const char *warned_by;      // the command that refused (shell_jobs_warn()); NULL none
} shell_jobs_t;

// The terminal: its width, the output filter's state, Ctrl-L.
typedef struct {
    // The console's width (io->columns NULL): asked once, when a line nears 80 columns
    // (docs/design/line-editing.md §3).
    unsigned char width_query;  // 0 not asked, 1 asked (waiting), 2 answered or given up
    unsigned cols;              // 0: not known (80 assumed)
    uint64_t width_asked_us;    // when the query went out (shell_now_us())
    // Ctrl-L (docs/design/line-editing-2.md §2): `redraw` asks edit_flush() to clear the screen
    // and draw the prompt and line again; on the console `redraw_held` holds that drawing until
    // the width question is answered or given up.
    bool redraw;
    bool redraw_held;
    bool at_line_start;         // last output ended with a newline
    termtext_t tt;              // the terminal filter's state: half a UTF-8 character held
} shell_term_t;

struct shell {
    // The channel.
    const shell_io_t *io;
    void *ctx;
    shell_decode_t in;          // keys arriving on the channel
    shell_term_t term;          // what is known of the terminal behind it
    // The line being typed, with its cursor and kill buffer (shell/lineedit.h); `line` holds it,
    // NUL-terminated, once entered, for the command or the question's answer.
    lineedit_t le;
    char line[SHELL_LINE_MAX + 1];
    // The expanded words of the line typed last (docs/design/globbing.md §4.4), when it had a
    // pattern or a ~: kept as long as `line` holds its words, until the next line (released at once
    // when the line left no job), and the same for watch's captured line. NULL: none.
    void *glob_line;
    void *glob_capture;
    // The words of the line whose command is starting, while its handler runs (shell_args_line()),
    // else NULL: they die with the line.
    const words_t *words;
    shell_shown_t shown;        // what the screen shows of the line
    bool by_name;               // the `native` being run now was made of a program's name (byname_run()); native_command() takes it away
    bool one_line;              // it runs one line and ends (`ssh -t board <command>`): no prompt, no other line
    bool raw_full;              // shell_raw_pass_full(): no more keys for the job in this pass
    shell_ahead_t ahead;        // input typed while a job ran
    shell_history_t hist;       // the session's commands, for Up/Down and Ctrl-R
    // The line running now (shell_run_job): its job, stepped by shell_poll with no prompt or
    // command input meanwhile, its pipeline and chain, what it is timed and owned as.
    shell_job_t job;
    bool ending;                // shell_end() is cancelling the job (shell_ending())
    // A line that a program runs is being started, stepped or ended (shell_program_line_start()), and everything that it
    // does on this shell happens meanwhile, whatever context it has made for itself: it hasn't the console's rights.
    bool program_line;
    bool program_screen;        // ... and the screen is that program's, or one's around it: nothing is said on it
    bool program_through;       // ... or its output goes through (shell_through_start()): no such line in such a line
    char *program_says;         // ... and there goes what would be said on the terminal: `program_room` bytes, the first line
    size_t program_room;
    const char *end_why;        // and why, if not the session's end (shell_end_because())
    const char *stop_why;       // why the job being cancelled stops, when not Ctrl-C (`kill`)
    shell_question_t ask;       // the pending question (shell_ask); ask.fn NULL: none
    uint64_t answering_us;      // while an answer is being given: its question's started_us, or 0
    char *root_line;            // shell_run_elevated()'s, until the next pass runs it (HEAP_SHELL)
    struct shell_list *list;    // the rest of a line of several parts (`a && b`), or NULL
    bool input_over;            // the answer being given is shell_input_ended()'s, not typed
    shell_jobs_t jobs;          // the background jobs
    // The session.
    char cwd[SHELL_PATH_MAX];   // working directory for file commands ("/" after init)
    uint64_t last_input_us;     // shell_now_us() when something was last read from the channel or
                                // a question was posed: the idle clock of a question (question.c)
    unsigned lines;             // lines run (and Ctrl-Ds), for "again, in a row" (logout, attach)
    // The record of a root shell's file commands (files_note_change(), files.c): the line that
    // last recorded a change of a protected path (a value of `lines`, 0: none yet), a short hash
    // of its path, and whether "and more" was said, so a line is recorded once.
    char question_cmd[24];      // the command that last went on to ask a one-at-a-time question
                                // (shell_question_taken() said no): named when it is taken over
    unsigned rec_line;
    uint16_t rec_hash;
    bool rec_more;
    // Who logged in (docs/design/users.md §6.1), set when it is bound: root on the console, the
    // session's user over SSH (shell_set_user()), nobody until then. It stays
    // with the shell when it moves to another channel (shell_rebind()). Read through shell_uid() or
    // shell_login_uid(), and shell_user() or shell_login_user(), never here: they say which is meant.
    uint16_t login_uid;
    // The console password was right here: until when `sudo` doesn't ask again (shell_now_us()), and
    // sudocheck_stamp() then (sudo.c). In no job or question, so nothing that runs has it.
    uint64_t sudo_until_us;             // 0: it asks
    uint64_t sudo_stamp;
    char login_user[SHELL_USER_MAX + 1];
    // The SSH session slot it is served on, from 1 (set by sshd.c); 0 on the console, for a
    // detached shell and for shells that aren't sessions. Only for naming it (shell_who()).
    uint8_t slot;
};

// Whose a shell is: two questions (docs/design/sudo.md §5.2), with two answers while an elevated line
// runs (shell_job_t.elevated).
// Who logged in, which never changes: the sessions, their names, the chat, `attach`, the key.
static inline uint16_t shell_login_uid(const shell_t *sh) {
    return sh->login_uid;
}
static inline const char *shell_login_user(const shell_t *sh) {
    return sh->login_user;
}
// Whom the line that runs now acts as: its rights, its files, its accounts. Only for the shell whose
// own line is running: of another shell it depends on which of its jobs is in place at that moment.
// What is asked later, or by another shell, keeps the answer from when it started.
static inline uint16_t shell_uid(const shell_t *sh) {
    return sh->job.elevated ? SHELL_UID_ROOT : shell_login_uid(sh);
}
static inline const char *shell_user(const shell_t *sh) {
    return sh->job.elevated ? "root" : shell_login_user(sh);
}

// Who may run what (docs/design/users.md §6.1). Two questions that were one bit: is this shell
// root, a fact about its user; and is it on the serial console, a fact about its channel.
// Rights go through these two and never read shell_io_t.console directly; only the channel's
// own business (the console's lock, the log held for a full-screen program, logout with
// background jobs, cron's session name) reads that field.
//
// Where root may act is decided in shell_user_is_root() alone, for the shells' commands
// (shell_is_root()) and for the file layer's credential (files_cred(), files_cred_of(): a shell's
// and SFTP's, which has no shell). Root is uid 0 on any channel: the console's shell and an SSH
// login as root alike (users.md §8.1, decision 6). What stays on the console only (§8.2) goes
// through shell_is_console() and shell_require_console(). Privilege is this answer, never
// `uid == 0` written out elsewhere. What root starts, scripts and programs too, has root's (program_uid()).
static inline bool shell_user_is_root(uint16_t uid) {
    return uid == SHELL_UID_ROOT;
}
static inline bool shell_is_console(const shell_t *sh) {
    return sh && sh->io && sh->io->console && !sh->program_line;      // (a program's line: never, also for root there)
}
// A shell with no channel is no one's (a zeroed shell_t has uid 0).
static inline bool shell_is_root(const shell_t *sh) {
    return sh && sh->io && shell_user_is_root(shell_uid(sh));
}
// The SHELL_ROOT and SHELL_CONSOLE bits of the words this shell may run, for Tab and the
// script check (complete_src_t.granted, shell_sub_check_as()).
static inline unsigned shell_rights(const shell_t *sh) {
    return (shell_is_root(sh) ? SHELL_ROOT : 0u) | (shell_is_console(sh) ? SHELL_CONSOLE : 0u);
}
// The command prompt (a question replaces it): `root@sos# ` in a root shell, `alice@sos> ` in any
// other: the shell's user, and the hostname as it is now (docs/design/users.md, decision 12). A
// shell without a user has the hostname alone. Returns buf.
#define SHELL_PROMPT_MAX (SHELL_USER_MAX + 1 + 32 + 2 + 1)  // user@hostname, "> ", the end
const char *shell_prompt(const shell_t *sh, char buf[SHELL_PROMPT_MAX]);

#define SHELL_PIPE_MAX (32 * 1024)  // the capture for `| more` takes this much at most
#define SHELL_FILE_SPACE 4096       // shell_write_space() when the line ends in `> path`

// Bind a shell to a channel and print the greeting and first prompt.
void shell_init(shell_t *sh, const shell_io_t *io, void *ctx);

// The two halves, for a channel that must show nothing until someone has logged in (the
// console, shell/login.h): bind without printing anything; and the greeting, which names the
// firmware version. Follow with shell_show_input() for the prompt.
void shell_bind(shell_t *sh, const shell_io_t *io, void *ctx);
void shell_greet(shell_t *sh);

// A channel's only line, as if it had been typed; at a terminal, set one_line first. shell_exec_over(): it has ended, and *status is SHELL_OK or
// its like.
void shell_exec(shell_t *sh, const char *line);
void shell_exec_refuse(shell_t *sh, const char *why);
bool shell_exec_over(const shell_t *sh, unsigned *status);

// Who the bound shell is: an SSH session's user, after shell_bind() (which makes the console's
// shell root and any other nobody). `name` is cut to SHELL_USER_MAX characters.
void shell_set_user(shell_t *sh, uint16_t uid, const char *name);

// Move a shell to another channel (a detached SSH shell, docs/design/ssh-detach.md): only the
// old channel's input decoding is reset; the job, a question, typed-ahead input, the line being
// typed and the history stay. Unlike shell_bind(), which starts a session afresh.
void shell_rebind(shell_t *sh, const shell_io_t *io, void *ctx);

// Something would be lost if the session ended now: a job runs, input typed ahead waits, or a
// question is open.
bool shell_worth_keeping(const shell_t *sh);

// A detached shell has been attached again (ssh/detach.c), after its detach ring was replayed:
// at the next prompt each running background job's held output is shown, with the done and
// stopped notices, lowest job number first (docs/design/jobs.md §3.4).
void shell_attached(shell_t *sh);

// The newest command in the history ("" if none), e.g. what a job runs, for listings.
const char *shell_last_command(const shell_t *sh);

// Process any input waiting on the channel, or run the next step of a job. Never blocks; call
// regularly from the main loop.
void shell_poll(shell_t *sh);

// printf-style output to the shell's channel. At most 255 bytes a call (shell_eprintf() too):
// longer output is cut, still ending in a newline, and logged at debug level once per format.
// Print one line a call; tools/lint-printf.py flags format literals over 200 bytes (#650).
void shell_printf(shell_t *sh, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Raw output (any bytes, any length). Into a pipeline or a file it goes as it is; on the
// terminal it shows as text, with the channel's newline translation: controls, escape
// sequences, invisible and invalid characters show as '.' (termtext.h). shell_printf() too.
void shell_write(shell_t *sh, const char *buf, size_t len);

// A file form's producer (files.c's `cat-files`, fileform.h): the file `name` starts, or (NULL)
// ends, in the pipeline shell_write() writes into now (pipe_file()); nothing when the output
// goes to the terminal. shell_file_skip(): that pipeline's first stage wants no more of the
// file (head has its lines), so the producer goes on to the next.
void shell_file_mark(shell_t *sh, const char *name, bool many);
bool shell_file_skip(shell_t *sh);

// Control bytes sent on purpose (a progress line's "\r\x1b[K", the bell, "\b \b"): straight to
// the terminal, unfiltered. Nothing when the output goes into a pipeline or a file: a control
// sequence has no place there. Pass constants, never text from outside.
void shell_term_ctl(shell_t *sh, const char *seq);

// End the text sent to the terminal: half a UTF-8 character held by the filter shows as '.'.
// For code that writes to the channel directly (a full-screen program taking the screen).
void shell_term_flush(shell_t *sh);

// End the session through io->logout, or say that this channel can't be ended.
void shell_logout(shell_t *sh);
// A command that ends this shell (logout, attach) while it has background jobs: the first time
// it says so ("`who`: <n> background jobs ('jobs'): `who` again to end them<rest>") and returns
// true, failing the line; the same command on the very next line returns false: go on, the jobs
// end with the shell. False too with no jobs.
bool shell_jobs_warn(shell_t *sh, const char *who, const char *rest);

// Run one command: its words (argc >= 1, argv[0] the name, argv[argc] NULL), as words_split()
// left them in the line buffer (words.h), in line order and without operators; the line's
// stages, if any, are set up already. A `runv` handler gets the words as they are; for a `run`
// handler they are joined in place (words_join()), which clobbers them. False, with nothing
// printed, when there is no command of that name: the caller tears the line's stages down and
// says so on the terminal (a wrong argument count is the handler's to say: true). Implemented by
// the command module (shell.c); shell_core.c (line editing) calls it.
bool shell_execute(shell_t *sh, int argc, char **argv);
// shell_execute()'s lookup, with the gate on the SHELL_ROOT / SHELL_CONSOLE flags of the command and
// its subcommand words (shell_core.c): refuses a shell without the rights, as the bodies' own checks
// do. True if the command exists, whether it ran or was refused.
bool shell_dispatch(shell_t *sh, const shell_cmd_t *const *tables, int argc, char **argv);
// The command was found and may run: opens its line's `> file` first. False if that failed (said and
// marked): it doesn't run. Of a chain, the first command's to do, which starts last.
bool shell_redirect_open(shell_t *sh);

// Running a script by its name (shell/byname.h, docs/design/run-by-name.md): what `word`, a first
// word no command table knows, names for this shell: a script or a native program found in its user's
// `bin` and /var/bin (or the file a word with '/' names), its absolute path in `path` (`psize`
// bytes, BYNAME_PATH_MAX is enough), or BYNAME_REFUSED with `msg` (`msize` bytes) saying why.
// *opts (NULL: not wanted) gets the options a Lua script's first line gives `lua`.
// `nwords` is the number of words after the name. BYNAME_NOT with no card, a card that isn't
// adopted, and a word that can't be a name (which leaves the card alone). Implemented by
// files/byname_fs.c; shell_core.c has a weak default, always BYNAME_NOT, for builds without files.
byname_kind_t shell_byname(shell_t *sh, const char *word, int nwords, char *path, size_t psize,
                           script_opts_t *opts, char *msg, size_t msize);

// What `which` says of a word no command table knows (byname_which(): "/var/bin/plot (lua)",
// "not found"...), for this shell, in `out` (`size` bytes, BYNAME_WHICH_MAX is enough); true when a
// file was found. The same lookup as shell_byname(), and as it never mounts a card. Implemented by
// files/byname_fs.c; shell_core.c has a weak default, always "not found".
bool shell_byname_which(shell_t *sh, const char *word, char *out, size_t size);

// Is `word` (a name, or a path) an app (Lua's or a native program) that this shell would start by that name: Tab completes
// what the file beside it says (shell/tabfile.h), or file names. For an app `use` is called, once, with that file's text, which is
// gone when it returns, and the uid whose folders it means; NULL when there is none, or `word` is a path. `root`: the line is
// `sudo <line>`, so the name is looked for where root's shell does. Same implementation and default.
typedef void (*shell_tab_fn)(const char *text, size_t len, unsigned uid, void *arg);
bool shell_byname_app(shell_t *sh, const char *word, bool root, shell_tab_fn use, void *arg);

// The home a bare ~ on the shell's line means (#1771): that of the user `uid`, `user`, in `out`.
// NULL, or why there is none, for the line that is refused then; "" when that was said already.
// With `mount`, a card that isn't mounted is mounted first. files/files.c; the default (a build with
// no card) knows no home.
const char *shell_home(shell_t *sh, uint16_t uid, const char *user, bool mount, char *out,
                       size_t cap);

// The names this shell's user may run, from its `bin` and /var/bin, that start with `prefix`
// (byname_names(): Tab and `help`); `fn` gets each; `limit` the most names looked at in all (0: the
// most of a directory, BYNAME_TAB_MAX). *more: some limit cut the list short. Same implementation and
// default (none).
size_t shell_byname_names(shell_t *sh, const char *prefix, size_t limit, byname_name_fn fn, void *arg,
                          bool *more);

// `which <name>...` and the apps `help` ends with (docs/design/run-by-name.md §8): files/byname_fs.c.
void shell_which(shell_t *sh, int argc, char **argv);
void shell_apps_help(shell_t *sh);

// Is `name` a command of the tables, the first word that always runs a built-in whatever is on the
// card (every table, whatever the console's lock or the shell's rights: they refuse, not the card's
// file run in their place). shell_core.c.
bool shell_is_builtin(const char *name);

// Show `len` bytes of `text`, a HEAP_EDIT block that the callee owns from here on, in the pager
// under `name` (`<command> | more`). Implemented by the command module (shell.c); shell_core.c
// calls it with a command's captured output.
void shell_page(shell_t *sh, const char *name, char *text, size_t len);

// The same while the command still runs (`cat big.log | more`, `ping host | more`): the
// command became a job, and the pager starts on its first output instead of waiting for its end.
// `text` and `len` are the output so far; the block stays the shell's (it grows and moves) until
// shell_pipe_feed() says the command has finished. The pager steps the command itself through
// shell_pipe_feed(), once per pass. False if the pager can't start (after saying why): the line
// is then paged with shell_page() when the command ends. Implemented by the command module
// (shell.c).
bool shell_page_growing(shell_t *sh, const char *name, char *text, size_t len);

// A capture: a full-screen job (watch, the mail reader) runs work of the shell's with its output
// kept in a block, the job drawing it. Two ways to start the work, one machinery behind both:
//
// `watch` (#718, docs/design/jobs.md §5): run `line` with its output captured into a block of
// `cap` bytes while the caller, a raw-mode job, keeps the screen. The line is split and run as
// typed (its stages too; `| more` and a line of several commands are refused), its command's
// own output and messages all going to the capture; nothing reaches the terminal. If the command
// becomes a job it is kept aside and stepped by shell_capture_feed(). Refused, with nothing left
// running: a full-screen program (it is ended at once), a command that asks a question, a stage
// that doesn't parse, a line ending in a word `&` (no background here), no memory for the
// capture. NULL when it runs, else why not. `line`
// (`size` bytes) is split in place.
const char *shell_capture_start(shell_t *sh, char *line, size_t size, size_t cap);

// The work of a capture that is a C function, not a command line (the mail reader's sync, its
// render: a folder name with a space in it is a word here, not something to quote).
typedef void (*shell_capture_fn)(shell_t *sh, void *arg);

// As shell_capture_start() for `fn(sh, arg)`: it starts the work (it may print, fail with
// shell_job_failed(), or call shell_run_job() once) and everything it and its job print goes
// to the capture. Refused as the line is: if `fn` takes the screen (shell_run_raw()) or asks a
// question it is ended at once, and the result says why. Also refused: a capture is already
// running ("the shell's line is busy"), `fn` is NULL ("nothing to run"), or no memory for the
// block. The caller's own job is not
// touched, whatever `fn` starts. NULL when it runs (or has finished: the first
// shell_capture_feed() says so), else why not; nothing is left running then.
const char *shell_capture_call(shell_t *sh, shell_capture_fn fn, void *arg, size_t cap);

// Is the output being captured for a view by shell_capture_call()? True from the call until the
// capture ends (shell_capture_feed() said DONE or GONE, or it was cancelled): in `fn`, in the
// job it starts and in every job handed over to. False in every other state: no capture, a
// `watch` line (shell_capture_start()), a real line. The mail commands need it where
// shell_output_piped() is true for a capture too: that means "a line with stages" to them (no
// editor, text to the output), and the reader's own captured run is not that. It is also true
// between the feeds, when nothing is being captured (the view's own key handler runs then, and
// what it prints goes to the terminal): read it from inside the captured work, never alone as
// "my output is captured now".
bool shell_captured_for_view(const shell_t *sh);

// Whether a typed line asks for the background: its text (trailing spaces aside) ends in a word
// '&' of its own, " &" or the whole line "&". A quoted or escaped '&' (`say '&'`, `say \&`) is a
// word like any other. A bare '&' anywhere else the split refuses (words_unsupported()).
bool shell_line_amp(const char *text);

// Whether watch may run a line (shell_capture_start() asks too): NULL, or why not. Refused, as
// `&` refuses them: a command that runs only at the prompt (SHELL_SCREEN: the job commands, the
// editor, logout, attach, chat). Not refused: `more` and `man`, which print their text when it
// is captured, and a plain `jobs`, which only reads the table.
const char *shell_capture_refused(shell_t *sh, const words_t *w);

// The arguments argv[0 .. argc) of the command now starting, as one line that splits back into
// the same words (watch's line, #970, and cron's): words_unsplit() on each, with how it was typed. A
// *, ? or ~ typed bare stays bare, so a pattern is a pattern again when the line is run, and a ~ is
// the home of whoever runs it then. Only during a handler's synchronous start, from its argv: never
// from a job's later step, when the line's words are gone (every word is then taken as quoted).
// False if the line doesn't fit in `size`.
bool shell_args_line(shell_t *sh, int argc, char **argv, char *out, size_t size);

typedef enum {
    SHELL_CAPTURE_MORE,         // the command still runs
    SHELL_CAPTURE_DONE,         // it has finished: *text (a HEAP_EDIT block, the caller's) and
                                // *len are its output, *failed whether it said it failed
    SHELL_CAPTURE_GONE,         // it was ended (cancel), or it asked a question (*why says so):
                                // nothing to show
} shell_capture_t;

// Once a pass while a capture runs: a step of its job (or, with `cancel`, its end, silently: the
// job's step is called with cancel=true once, and a job it starts is ended too, never kept).
// Also returns DONE at once for a command that finished in shell_capture_start() or
// shell_capture_call().
//
// A job may start a second job (render, then a quote step, then an editor; build, a question,
// then a send): whenever sh->job.fn is set after a step, whatever the step
// returned, that job is the captured one and is stepped from the next pass (a step that replaced
// itself returns true, as the rule is: it is not called again). The caller sees
// MORE all the while, and its own job (sh->job: step, key, failed, wait) is put aside around
// every step and never replaced. A job's failure (shell_job_failed()) is *failed of the capture,
// never the host's. A raw-mode job or a question started at any step of any job is refused as at
// the start: the capture ends, GONE, *why says "it takes the whole screen" or "it asks a
// question" (a question is told it was cancelled, as at the start). A job handed over to once the
// block is full never runs: it is ended, and the capture is DONE.
shell_capture_t shell_capture_feed(shell_t *sh, bool cancel, char **text, size_t *len,
                                   bool *failed, const char **why);

// The same two for a line that a program runs (native/progrun.h). It has the rights of the job in whose step they are called,
// but never the console's (shell_is_console()), and `sudo` is refused as in any captured line. Nothing of it reaches the
// terminal: the first line of what the shell says beside its output goes to `says` (`room` bytes, "" when there was nothing).
const char *shell_program_line_start(shell_t *sh, char *line, size_t size, size_t cap, char *says, size_t room);
shell_capture_t shell_program_line_feed(shell_t *sh, bool cancel, char **text, size_t *len, bool *failed, const char **why);
// A program's line whose output isn't kept is shell_through_start()'s, below.
// What shell_capture_start() answers, this very text, when there was no memory: another try may have some.
extern const char shell_capture_no_memory[];

// What shell_pipe_feed() does to the command under the pager.
typedef enum {
    SHELL_FEED_STEP,            // run one step of it, its output going to the capture
    SHELL_FEED_STOP,            // end it now, silently, and keep the text (Ctrl-C in the pager)
    SHELL_FEED_CANCEL,          // end it and drop the text (the session ended)
    SHELL_FEED_QUIT,            // q: as CANCEL, except that with a tee before the pager (or a
                                // file earlier in the line) the command runs on to its end into
                                // the file, as the shell's job, once the pager has left
                                // (binary-pipes.md §6, #364 §7)
} shell_feed_t;

// What came of it.
typedef enum {
    SHELL_FED_MORE,             // it still runs: *text and *len are the text so far, still the
                                // shell's block, which moves as it grows (point the pager at
                                // *text again after every call)
    SHELL_FED_DONE,             // it has finished (or was stopped, or the capture is full: the
                                // note is appended): the complete text, the caller's HEAP_EDIT
                                // block from here on
    SHELL_FED_GONE,             // nothing left for the pager, which leaves at once: the text was
                                // dropped (cancel), or the command asked a question, and the
                                // shell shows the text and the question when the pager's job ends
} shell_fed_t;

// For the pager started by shell_page_growing(), once per pass before it draws: one step of the
// command (or its end, `how`) with the shell's output captured around that call only, so that
// the pager's own output, before and after, goes to the terminal. A head or a full capture
// ends the command silently, as on any `| more` line. Implemented by shell_core.c.
shell_fed_t shell_pipe_feed(shell_t *sh, shell_feed_t how, char **text, size_t *len);

// The command tables Tab completes from, NULL-terminated; NULL when this shell takes no command
// now (the console is locked). Implemented by the command module (shell.c).
const shell_cmd_t *const *shell_command_tables(const shell_t *sh);

// All the command tables, NULL-terminated, whatever the console's lock: what shell_execute()
// dispatches from (a script's check, shell_sub_check(), must see what will run). Implemented by
// the command module (shell.c); a weak default in shell_core.c returns
// shell_command_tables(NULL) for test builds that have no lock.
const shell_cmd_t *const *shell_all_tables(void);

// Start the console on a shell that was bound with shell_bind(): ask for
// the console password, or open it if none is set (shell/login.h). Implemented by shell.c.
void shell_console_start(shell_t *console);

// Ask a question: `prompt` replaces the command prompt and the next line typed is passed to `answer`
// instead of being run as a command. With `secret`, the answer isn't echoed. Never blocks: call
// it from a command (or from an answer callback, to chain questions) and return. `prompt` is
// kept, not copied (it's redrawn around log lines), so it must stay valid until answered: use a
// string literal or a static buffer.
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg);

// Let Tab complete the answer to the question just asked from `complete`: the whole answer, as
// one value (an SSID may hold spaces), offered when it passes the same check as a file name but
// with single spaces between other characters allowed (complete.h); a double Tab lists them
// with their notes. Refused for a secret question: nothing typed at a password prompt is ever
// completed, listed or rung at. Ends with the question (answered, cancelled, or another asked).
void shell_ask_complete(shell_t *sh, shell_ask_complete_fn complete);

// The same for a question whose answer is free text (a chat line): Tab completes its last word
// from `complete`'s values, which must be single words, and adds a space after one, as on the
// command line.
void shell_ask_complete_words(shell_t *sh, shell_ask_complete_fn complete);

// The same where a word isn't between spaces (a line of code): the word Tab completes is the
// run of `chars` (kept, not copied) just before the cursor, and nothing is added after one.
void shell_ask_complete_chars(shell_t *sh, shell_ask_complete_fn complete, const char *chars);

// Give the question just asked its own history (#669): Up/Down and Ctrl-R recall from `buf`
// (`size` bytes, all zero when first given) and each non-empty answer is added to it, not
// SHELL_EOF or a Ctrl-C; the oldest entries make room, as in the command history. `buf` is the
// caller's, kept and not copied, and never mixes with the command history. Refused for a secret
// question; with no terminal there's no Up/Down or Ctrl-R anyway. Ends with the question
// (answered, cancelled, or another asked): the caller frees `buf` only after that.
void shell_ask_history(shell_t *sh, char *buf, size_t size);

// Like shell_ask (echoed), for questions that take a stream of lines, such as an interactive
// prompt: Ctrl-D on an empty line answers SHELL_EOF ("end of input") instead of logging out.
// Compare the answer's pointer with SHELL_EOF; it reads as "".
void shell_ask_eof(shell_t *sh, const char *prompt, shell_answer_fn answer, void *arg);

// The question just asked is on the screen already: the command printed `prompt` itself, as the start of
// the cursor's row, and the answer is typed right behind it. No new line is started for it, and the
// shell prints `prompt` only when it has to draw the row again. With no terminal nothing is ever drawn:
// there `prompt` may be "" whatever stands on the row. When something else was printed since (the cursor
// is at a line's start), it is asked as any other. A background job's is posed by `fg`, behind the output
// that `fg` shows.
void shell_ask_here(shell_t *sh);
extern char shell_eof[];
#define SHELL_EOF shell_eof

// Throw away what has been typed: the line being edited, input typed ahead during a job (it
// may be a password) and the command history, all wiped. For when the person at the channel is
// no longer the one who typed it (the console locking itself, shell/login.h).
void shell_discard_input(shell_t *sh);

// Drop only the input typed ahead during a job, wiped, with the note that some of it was lost.
// For a job about to ask: what was typed before the question isn't its answer.
void shell_ahead_drop(shell_t *sh);

// Wipe the command history only (from login.c: `logout` on the console, and at login).
void shell_clear_history(shell_t *sh);

// A question another root shell holds, taken from it (question.c): `sh`'s question `fn`, open and
// idle, is cancelled as Ctrl-C would (the callback hears NULL), `note` is shown on its terminal
// as one line, and its prompt is drawn again. False when sh holds no such question.
bool shell_question_cancel(shell_t *sh, shell_answer_fn fn, const char *note);

// Drop a pending question without answering it (its owner has gone away); the next line is a
// command again. For output around it, use shell_hide_input() / shell_show_input().
void shell_cancel_question(shell_t *sh);

// For output that isn't the shell's own (log messages): clear the line being typed, and
// afterwards redraw the prompt and the typed text (except a secret answer).
void shell_hide_input(shell_t *sh);
void shell_show_input(shell_t *sh);

// Run a long command in steps instead of blocking the main loop: `step` is called from
// shell_poll until it returns false; then the prompt is shown. Call it from a command. Input
// typed meanwhile is kept and processed afterwards (like a terminal's type-ahead); Ctrl-C
// cancels the job and drops it.
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg);
// The end of a command that asked for a restart (core/restart.h): no prompt, and no further line of
// this shell, before the board restarts.
void shell_wait_restart(shell_t *sh);
// What a step about to return true (more to do) may say about its next step
// (docs/design/wake-on-event.md §3.4). Without a call, the job is stepped again within 5 ms in
// the foreground, and its turn in the background comes as soon, as the loop's old sleep paced it. Several calls in one step combine: ready
// beats every wait; of the times, the earliest wins; an event wait with a time ends at either.
// The wait lives in the job (it moves with it to and from the background) and is cleared at the
// start of each step. Input ends any wait: Ctrl-C and Ctrl-Z, and every key of a raw-mode job.
// Every cancel gets its step. A pipeline waits only while each of its running commands waits (a
// command reading an empty ring waits on the one before it); a script's line passes its wait on to
// the script. Cron steps its task every pass, wait or not, and its passes come as the wait says.
//
// Work is ready now: card or CPU work (the next entries of a directory, the next block of a file),
// so the main loop skips this pass's sleep and the job isn't paced by it (#1079). Never from a step
// that waits for something (a network read with nothing yet, keys, a timer, output room): that
// would spin the loop for nothing. It calls loop_due_now() (core/loopwake.h).
void shell_job_ready(shell_t *sh);
// Don't step it before `at_us` (shell_now_us()'s clock): `tail -f`'s next look, `watch`'s next run.
void shell_job_wait_until(shell_t *sh, uint64_t at_us);
// Its output has no room: the shell picks the wait from where the output goes. None into a
// pipeline's ring (the next command, stepped in the same job, empties it), a file or a capture;
// else until the channel's room wake (shell_io_t.room_wake: an SSH session's ACKs; a background
// job's ring shown or freed) or `until_us`, and SHELL_ROOM_WAIT_US at most where nothing wakes
// for the room (the console).
#define SHELL_ROOM_WAIT_US 1000u
void shell_job_wait_room(shell_t *sh, uint64_t until_us);
// The longest wait without a timeout of the job's own (decision 7).
#define SHELL_WAIT_MAX_US 1000000u
// Room for `need` bytes, or as much of it as the output offers when nothing waits in it: a need
// above SHELL_ROOM_MAX, or above the channel's space_max, would never be met, and the job would
// wait for ever (#1377). Every output offers SHELL_ROOM_MAX when empty, unless its space_max says
// less.
#define SHELL_ROOM_MAX 1024
bool shell_has_room(shell_t *sh, int need);
// shell_has_room(), and if there is none the job waits for room (shell_job_wait_room(), up to
// SHELL_WAIT_MAX_US) and the step returns true: `if (!shell_job_room(sh, LINE)) return true;`.
bool shell_job_room(shell_t *sh, int need);
// Until a wake of one of `classes` (core/loopwake.h's WAKE_*) comes, or `until_us`. The time is
// required: the job's own timeout if it has one, else at most 1 s from now (decision 7), so a
// lost or unlisted wake costs at most that.
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us);
// After stepping a job outside the shell's own polls (cron's task): tell the loop when its next
// step is due, as the step's wait says.
void shell_job_due(shell_t *sh);
bool shell_job_running(const shell_t *sh);
// A raw-mode job (shell_run_raw) owns the screen: nothing else should write to this shell.
bool shell_raw_mode(const shell_t *sh);
// Is what the running command prints going into a pipeline (through filters, or to the `| more`
// capture)? A command that would draw its own screen (man, more <file>) prints plain text
// instead when this is true, as Unix's would. False when the line has no stages, once the line
// has ended, and for the pager's own output while it shows a producer that still runs: that is
// the screen, not the pipeline. Meant to be asked from the command and from its job's steps.
bool shell_output_piped(const shell_t *sh);

// Do this command's messages go into a file or nowhere (`2> f`, `2>/dev/null`)? Then no progress line.
bool shell_errors_kept(shell_t *sh);

// Reading a pipe (docs/design/binary-pipes.md §2), for commands flagged SHELL_STDIN that follow
// a '|' in a line (`cat f | sha256sum`). Up to `len` bytes of what the command before wrote, into
// `buf`: > 0, the bytes; 0, none yet (return from the job's step and read again next pass, never
// wait in a loop); SHELL_IN_END, the input ended cleanly; SHELL_IN_FAILED, the command before
// failed or was stopped, so what came is incomplete (§6). SHELL_IN_END when nothing is piped in.
#define SHELL_IN_END    PIPE_IN_END
#define SHELL_IN_FAILED PIPE_IN_FAILED
int shell_read_in(shell_t *sh, void *buf, size_t len);
// Is a pipe coming into the command that runs now? The counterpart of shell_output_piped(). The
// keyboard is never an input: a command reading stdin without a pipe says its usage.
bool shell_input_piped(const shell_t *sh);
// Would shell_read_in() give something now: bytes, the end or the failure? Once it has ended, always.
bool shell_input_ready(const shell_t *sh);

// The last command of a line may take the whole screen (a program's, edit/taskscreen.h) while those before it go on. In its
// step, before it starts the screen's job with shell_run_raw(): shell_line_screen(true), or false again if that came to
// nothing. From then on that job is the shell's, and steps the others: each of its steps calls shell_line_feed(), which gives
// the time of the next one (0: at once) and adds to *wake_on what may bring it earlier. shell_read_in() and
// shell_input_ready() are the last command's there. What the others say is held until the screen has gone. Then
// shell_line_goes_on(): the line is the shell's job again, or, with `cancel`, all of it ends. Its result is what the
// screen's last step returns.
void shell_line_screen(shell_t *sh, bool on);
bool shell_line_has_screen(const shell_t *sh);
uint64_t shell_line_feed(shell_t *sh, uint32_t *wake_on);
bool shell_line_goes_on(shell_t *sh, bool cancel);

// Messages, not output (a stderr, binary-pipes.md §5): to the terminal (filtered, as all
// terminal output), or into the pager's text under `| more`, but never down the line's pipe or
// into a `>` file, where they would corrupt the data. Without a pipeline, as shell_printf().
void shell_eprintf(shell_t *sh, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void shell_ewrite(shell_t *sh, const char *buf, size_t len);

// The command running now has failed (said why): in a line, the commands before it are stopped
// and the ones after it read SHELL_IN_FAILED; a `tee` or `>` file of the line says it is
// incomplete (binary-pipes.md §6). Call from the command or its job's step, before it ends.
void shell_job_failed(shell_t *sh);

// After shell_job_failed(), for a job that ran a line of its own (`sh x.sh`): $? is what that line's was.
void shell_job_failed_as(shell_t *sh, unsigned status);
// The same for a command that did its work to the end, with a bad result (`sha256sum -c` and a file
// that differs, `cat` and one of its files missing): the line fails, but all it had to write is
// written. So the commands after it read a normal end and a file of the line isn't said to be cut.
// One whose input was cut counts as cut too. After a shell_job_failed() of the same command it changes
// nothing.
static inline void shell_job_failed_whole(shell_t *sh) {
    sh->job.whole = true;
    shell_job_failed(sh);
    sh->job.whole = false;
}
// The same for a line typed wrong for SOS, whose command did nothing: an option it doesn't have, a word
// too many or missing, a value that isn't one. Not for a file that isn't there, no permission, memory or
// card: those ran and failed. The command has said it and its usage (shell_eprintf()).
static inline void shell_job_misused(shell_t *sh) {
    sh->job.misused = true;
    shell_job_failed(sh);
}
// The screen isn't for messages now: a full-screen program owns it (raw mode), or a command's
// output is being captured for the pager (`| more`). Messages from other shells wait.
bool shell_screen_held(const shell_t *sh);

// Like shell_run_job, in raw input mode, for full-screen programs: every key typed goes to `key`
// as it arrives, decoded (keys.h), instead of being kept for afterwards. Ctrl-C is a key like
// any other and doesn't cancel the job, so the program needs its own way out (its step returns
// false); the session ending still cancels it. `key` is called before `step` in the same pass,
// for about 256 input bytes a pass at most, and may be called before the first step (keys typed
// with the command), so the program's state must be ready when shell_run_raw() returns. Keys that
// arrive in the same pass after the program decided to finish still go to `key`: ignore them.
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg);
// As shell_run_raw(), for a job that wants what is typed as it is: each step takes it with
// shell_read_bytes(), and is called at every pass, whatever it waits for. key() gets only what the
// shell itself tells it (KEY_ATTACHED, KEY_LOCKED, KEY_RESIZED). An ordinary job may call it from its step.
void shell_run_bytes(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg);
// Up to `len` of the bytes typed, those typed ahead of the job first; 0: none now.
int shell_read_bytes(shell_t *sh, void *buf, size_t len);
// A job is running or typed-ahead input is waiting to run: the foreground's, or a background job
// that can go on (not one paused at its held-output limit). What keeps a detached shell alive.
bool shell_busy(const shell_t *sh);
// From a full-screen program's key handler: it has done a pass's work. The keys not yet given to it
// wait for the next pass, which comes at once, in the order typed. From its step: the next pass
// gives it none before the step. A pass that has given keys for 100 ms ends so by itself.
void shell_raw_pass_full(shell_t *sh);
// For the running full-screen program: Ctrl-C ends it or what it does, so one typed behind keys that
// still wait is given to it at once, and they are dropped. Off when it starts.
void shell_raw_ctrl_c_first(shell_t *sh, bool on);
// The same for another key than Ctrl-C (Ctrl-\, where Ctrl-C is the program's own); 0: none.
void shell_raw_end_key(shell_t *sh, char c);
// The running part of a typed line was ended by the person: the parts behind it don't run, as after a Ctrl-C.
void shell_drop_rest(shell_t *sh);
// Give a full-screen program (shell_run_raw) a key that didn't come from the channel, such as
// KEY_ATTACHED or KEY_RESIZED. Nothing happens if no full-screen program runs.
void shell_raw_key(shell_t *sh, int key);

// Bytes of output the channel takes now without waiting (jobs size their output by it); a fixed
// SHELL_FILE_SPACE when the line ends in `> path`, since nothing then goes to the channel.
// The terminal's width in columns as the line editor uses it (80 when not known, or with no
// terminal): for text that must lay out by rows (chat messages, #538).
unsigned shell_width(shell_t *sh);
// Is someone at a terminal: the console, or an SSH session with a pty? False for `ssh -T` and
// while the shell is detached (its io says -1). For output drawn in place (shell/progline.h) or
// said only to a person watching; it says nothing about pipes (shell_output_piped()).
bool shell_has_terminal(shell_t *sh);
// The same of the session a background job belongs to: can `fg` bring the job before a person?
bool shell_session_terminal(shell_t *sh);
int shell_write_space(shell_t *sh);
// The same for messages (shell_ewrite()): the terminal's room though the output goes into a pipe or a file.
int shell_ewrite_space(shell_t *sh);
// The same for text that isn't the command's, between shell_hide_input() and shell_show_input(): the
// room of the terminal itself, also while a job writes into a file, a pipe or a script.
int shell_message_space(shell_t *sh);

// For commands outside shell.c: true for a root shell (shell_require_root()) or on the serial
// console (shell_require_console(); only what sets a board up or brings it back, §8.2), else
// false after saying why.
bool shell_require_root(shell_t *sh);
bool shell_require_console(shell_t *sh);
// The refusals themselves, for a command that checks with shell_is_root() or shell_is_console()
// and has more to do than refuse: "<what>: needs root: ..." and "<what>: only on the serial
// console ...", each saying what would work (users.md §12), and failing the job. `what` is the
// command or form refused (NULL: none named).
void shell_refuse_root(shell_t *sh, const char *what);
void shell_refuse_console(shell_t *sh, const char *what);

// The record of changes (docs/design/users.md §8.4, decision 9): a change only root may make is
// logged to the auth facility, noted at the log's NOTICE level, ending with who made it, in the
// same words wherever it is made: ", by root on the console", or ", by alice (SHA256:... laptop)
// from 192.168.1.5" over SSH (the user, the login's key and the address; the key's comment is
// left out if it has none; never the key's number). A message too long for the log is cut in
// its body, never in this tail. Never pass a password or a secret key to it. `fmt` is the
// message without the tail, as "config: wifi country DE".
void shell_log_change(const shell_t *sh, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
// The tail alone ("root on the console", "alice (SHA256:... laptop) from 192.168.1.5", "a script").
void shell_by(const shell_t *sh, char *out, size_t len);
// Both for what comes after the line that did it, or from outside it: as whom it acted, kept from then
// (shell_uid()).
void shell_by_as(const shell_t *sh, uint16_t uid, char *out, size_t len);
void shell_log_change_as(const shell_t *sh, uint16_t uid, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
// What settings_change() or settings_set() returned: false if NULL. Else true, after saying why
// nothing was changed and failing the job.
bool shell_change_failed(shell_t *sh, const char *why);
// What settings_take_away() returned: true if the change holds, after saying so if it comes back
// with a restart (the job fails then too); false if it was refused, after saying why.
bool shell_taken_away(shell_t *sh, const char *why, bool held);
// New firmware is on trial (core/flashop.h): true after saying that `what` waits for its end, and
// failing the job. For a command that changes more than the settings, which can't be saved then:
// after a restart they would be back, and the rest not.
bool shell_refused_on_trial(shell_t *sh, const char *what);

// The channel is gone (session ended): cancel a running job so it frees its resources, answer
// an open question with NULL (cancelled: its callback frees what it holds; one that asks again
// is dropped after a few tries), and wipe the command history. The shell stays in shell_nth()'s list (the console ends its session
// when it locks itself, and keeps its working directory): shell_forget() takes it out.
void shell_end(shell_t *sh);

// shell_end(), with the reason the job is told (shell_stop_reason()): "the console locked", say.
void shell_end_because(shell_t *sh, const char *why);

// In a job's step called with `cancel`: true when the cancel is shell_end()'s (the session ended
// or its detached shell was freed), false for a Ctrl-C.
static inline bool shell_ending(const shell_t *sh) {
    return sh->ending;
}

// For a job's step called with cancel: why it is ending, for its "stopped: <why>" line. "Ctrl-C"
// when it was pressed, else "the session ended", or the reason given to shell_end_because().
static inline const char *shell_stop_reason(const shell_t *sh) {
    return sh->stop_why ? sh->stop_why
           : !sh->ending ? "Ctrl-C" : sh->end_why ? sh->end_why : "the session ended";
}

// Run `line` as root's line (docs/design/sudo.md §5): its stages, redirect, `&` and `time` too. For
// `sudo`, which has asked for the password. At the shell's next pass, when nothing runs or asks: the
// job that calls it has ended by then. The line after it is the login's again. `line` is a block of
// HEAP_SHELL, the shell's from here on. It doesn't go into the history.
void shell_run_elevated(shell_t *sh, char *line);
// The question just asked is answered by what is typed from now on: what has arrived already (the rest
// of a pasted block) is dropped.
void shell_input_fresh(shell_t *sh);
// From a full-screen program that ends in the middle of a paste: what is behind it is typed nowhere, whatever runs next,
// until nothing has come for 300 ms or a key comes by itself. The shell then says how much it was, with `n` that the program
// knows of.
void shell_input_drop(shell_t *sh, uint32_t n);
// Only that: so much was lost, before now.
void shell_input_lost(shell_t *sh, uint32_t n);
// The shell's connection has gone, or someone else's takes it over: its root questions and full-screen
// programs end, and so does a password being asked for or checked. Root jobs that run go on, and end if
// they ask or want the screen later (§5.3).
void shell_left(shell_t *sh);
// The next `sudo` asks for the password again (sudo.c).
static inline void shell_sudo_forget(shell_t *sh) { sh->sudo_until_us = sh->sudo_stamp = 0; }
// Is anything in this shell elevated: a job, a question, a line about to run?
bool shell_any_elevated(const shell_t *sh);

// `jobs [-o [%]<n>]`, `kill %<n>`, `fg [[%]<n>]` and `bg [[%]<n>]` (docs/design/jobs.md
// §3.4): the commands, for shell.c's table.
void shell_jobs_command(shell_t *sh, int argc, char **argv);
// The number `ps` gives what this job of `sh` runs on core 1; 0: nothing there.
uint32_t shell_job_runid(const shell_t *sh, unsigned job);
void shell_kill_command(shell_t *sh, int argc, char **argv);
void shell_fg_command(shell_t *sh, int argc, char **argv);
void shell_bg_command(shell_t *sh, int argc, char **argv);

// For a module that keeps state behind a question or a job of a shell (Lua's prompt): the
// question may wait in the foreground or in a stopped background job (jobs.md §3.4), the job may
// run in either. True if `fn` is a question this shell waits on.
bool shell_question_pending(const shell_t *sh, shell_answer_fn fn);
// When the flow of that question, pending in this shell, posed its first (shell_question_t).
uint64_t shell_question_started_us(const shell_t *sh, shell_answer_fn fn);
// Is that question root's: root's own shell asked it, or an elevated line? It is the question's own
// answer, for another shell to ask: shell_is_root() is about the line that runs now.
bool shell_question_is_root(const shell_t *sh, shell_answer_fn fn);
// Drop that question, not answered, wherever it waits (its owner has gone): the foreground's as
// shell_cancel_question() does, and with it what was typed of an answer, which must not become
// a command line; a stopped job's, which then ends if it has no job left.
void shell_question_drop(shell_t *sh, shell_answer_fn fn);
// The same two for one of several jobs that ask with the same `fn`: only the question asked with `arg`.
bool shell_question_pending_by(const shell_t *sh, shell_answer_fn fn, const void *arg);
void shell_question_drop_by(shell_t *sh, shell_answer_fn fn, const void *arg);
// What the question that is typed at was asked with, one of a part of a line too; NULL: it is another `fn`'s, or there is none.
void *shell_question_arg(const shell_t *sh, shell_answer_fn fn);
// Is it the one on screen, not a stopped job's?
bool shell_question_shown(const shell_t *sh, shell_answer_fn fn);
// True if `fn`, started with `arg`, runs as a job of this shell: the foreground's, or a background
// one, stopped too.
bool shell_job_is(const shell_t *sh, shell_job_fn fn, const void *arg);

// One question at a time (docs/design/users.md §8.1). A command whose question keeps its state in
// one place (a static form, a prompt buffer, what is being asked about) used to have one asker,
// the console; with two root shells a second would overwrite the first's state and the first's
// answer would act on it. So it asks first, and refuses to start while another is open:
//
//     static const shell_answer_fn steps[] = {got_host, got_port, ...};
//     if (shell_question_taken(sh, "mail add", SHELL_QUESTIONS(steps)))
//         return;
//
// The question is open while its shell waits on one of `fns`: a shell that has ended, or dropped
// the question (Ctrl-C, the console's lock), holds nothing, so there is no state to keep in step.
// True, after saying who has it and failing the job, if one is open: it is named as `who` and
// the chat name sessions (shell_who()). When the holder is this very shell the message says that
// instead (see question.c for how that can happen). Nothing is logged. Main loop only.
#define SHELL_QUESTIONS(v) (v), (unsigned)(sizeof(v) / sizeof((v)[0]))
bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n);
// The shell that waits on one of them, or NULL: for what asks later, after a job (`tls roots
// add` asks when its proof is done).
const shell_t *shell_question_holder(const shell_answer_fn *fns, unsigned n);

// A session's name as `who`, the chat and the log show it (users.md §6.3): "console", "alice/2"
// (alice on session 2), "alice" when it is detached, "a script" for a shell with no user.
void shell_who(const shell_t *sh, char *out, size_t len);

// Does what the running command prints now go into its background job's held output (not a
// pipe, a file or a script's)? There the newest pushes out the oldest (docs/design/jobs.md
// §3.3), so a command that follows something (dmesg -w) may print whatever the room.
bool shell_output_held(shell_t *sh);

// Is the command running now a background job (`<line> &`)?
static inline bool shell_in_background(const shell_t *sh) {
    return sh->jobs.cur != NULL;
}

// The owner of what the running command holds board-wide (files/bigjob.h): the identity of its
// line, given when the line starts and never reused, which moves with the job (Ctrl-Z, `bg`,
// `fg`). The commands of one line share it; a background job and the foreground of one shell, or
// two lines one after the other, are two owners.
const void *shell_job_owner(shell_t *sh);
// Which background job of the shell the line with that identity is; 0: none, as for the one in the foreground.
unsigned shell_job_number(const shell_t *sh, const void *line);

// The refusal of a big job (bigjob_try_begin() named `other`): "<prefix>busy: <other> is running
// in job %n" when this shell's background job holds the slot, "... in the foreground" when its
// foreground does, else "... in another shell".
void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other);

// The console locks itself with nothing to hold (shell/login.h): end the foreground as
// shell_end_because() does, but leave the background jobs running behind the lock (§3.7).
void shell_end_foreground_because(shell_t *sh, const char *why);

// shell_busy() without the background: a foreground job runs, or input typed ahead waits. What
// an SSH client's EOF waits for (sshd.c): background jobs are ended then, not waited for.
bool shell_fg_busy(const shell_t *sh);

// No more input will come (an SSH client's EOF) and all of it has been read: an open question is
// answered as from the keyboard, with SHELL_EOF if it takes one (shell_ask_eof()), else cancelled
// as Ctrl-C does. A line cut short by the end is dropped, not used. `input_over` is set while the
// answer's callback runs. False: nothing was asked, or a command still runs or has input waiting.
// The callback may ask again: call it on each pass.
bool shell_input_ended(shell_t *sh);

// End this shell's background jobs (cancelled, their held output dropped), logged with `why`:
// the second logout in a row, an SSH client's EOF. Not from inside a background step.
void shell_end_background(shell_t *sh, const char *why);

// --- a line run inside a job (shell scripts, src/shell/script.h) --------------------------------
// A job that runs command lines of its own (`sh <file>`) runs each one as an inner line: parsed
// and started as a typed line is (pipes, redirects, several commands), but without the history,
// the console's lock gate or `&`, and stepped by the outer job's own steps. While it runs, its
// context is shell_t's and the outer job's is parked in `outer`; between steps the line's is
// parked in `inner`. What the line prints for the terminal goes where the outer job's output goes
// (its pipeline, `> file`, a background ring), and the line has no terminal: no progress lines,
// no control sequences (shell_has_terminal() false, shell_output_piped() true). A line that asks
// a question or turns raw (a full-screen program) is ended at once: nothing typed reaches it.
typedef struct shell_sub {
    shell_job_t outer;          // the outer job's context while the line runs
    shell_job_t inner;          // the line's between steps
    unsigned depth;             // scripts around the line, this one included (1 at the prompt)
    char line[SHELL_LINE_MAX + 1];  // the line's words (its commands may keep pointers into it)
    void *glob;                 // its expanded words while it runs (globbing.md §4.4), or NULL
    struct shell_list *list;    // what of `a && b; c` is left (its parts run one after another), or NULL
    char part[24];              // the command of the part that runs, or ran last, for messages
    bool typed;                 // the caller's: someone typed the line, so a ~ in it is their home, `sudo` or not
    bool log_names;             // the caller's: what a pattern of `sudo`'s part named goes to the log
    unsigned char last;         // $? for the next part or line: how the last one went; the caller may set it
    bool goes_on;               // the caller's: a part that failed before a ';' doesn't end the line
    bool asks;                  // the caller's: a part that asks as it ends waits (SHELL_SUB_WAITS)
    bool wrote;                 // some of the line's output went where the outer job's goes
    bool cut;                   // ... and the line ended before that output's end
} shell_sub_t;

typedef enum {
    SHELL_SUB_RUNS,             // its command is a job that still runs: step it again
    SHELL_SUB_DONE,             // it has ended, and didn't fail
    SHELL_SUB_FAILED,           // it failed (said why), or didn't start (an unknown command)
    SHELL_SUB_ASKED,            // it asked a question: the question was dropped, the line ended
    SHELL_SUB_SCREEN,           // it wanted the screen (raw mode): ended
    SHELL_SUB_WAITS,            // it asked, and the question is where it asked it: only with shell_sub_t.asks
} shell_sub_result_t;

// Check a line, all its parts (`a && b; c`), before it is run as an inner line: it splits (quotes),
// doesn't end in `&`, has a command, and each command in it is known, may run without a terminal (not SHELL_SCREEN, no
// `| more`) and isn't flagged SHELL_ROOT or SHELL_CONSOLE unless the shell may run those (nor
// are any of its words). NULL when it passes, else why, in `why` (`size` bytes) or a static text. The commands'
// own checks at run time still apply (the tables' flags only see the words they list). A word that
// names a script (run-by-name.md §5) is looked up as `sh`'s user, from `sh`'s working directory;
// with `cwd_unsure` a relative path (a word with a '/' not starting with one) isn't looked up and
// passes: a script that has changed directory can't be checked for it before it runs (script.c).
const char *shell_sub_check(shell_t *sh, const char *line, bool cwd_unsure, char *why,
                            size_t size);
// The same check against the rights given, not a shell's: `cron add` on the console checks what
// will run on cron's runner, which has no rights (docs/design/cron.md §3.2), without touching its
// own shell. `granted` is the SHELL_ROOT and SHELL_CONSOLE bits the line may use (0: neither).
const char *shell_sub_check_as(unsigned granted, const char *line, char *why, size_t size);
// How many words of `line`, each a part's first or after a `|` (run-by-name.md §5), no command table and no pipe filter knows, a
// path /var/bin/<name> aside; the first of them is copied into `word` (`size` bytes). A pattern and a `$?` count: what they name is
// known only when the line starts. 0 also for a line that doesn't split.
// Only the words are read, never the card. `cron add` asks it, to refuse a line that would run a script by its name.
unsigned shell_line_unknown_words(const char *line, char *word, size_t size);

// Does a part of the line change the directory (`cd`)? Then a path in a later one can't be looked at yet.
bool shell_line_cd(const char *line);

// Start `line` as an inner line of the running job (from its step or its command). s->depth and
// s->goes_on are the caller's to set. The line is copied. One of several parts (`a && b; c`) RUNS until
// its last part has ended: each starts in a step of its own, as a line of its own.
shell_sub_result_t shell_sub_start(shell_t *sh, shell_sub_t *s, const char *line);

// One step of the inner line while it RUNS; with `cancel`, end it (Ctrl-C, kill, the session's
// end): its job hears the cancel and the result is SHELL_SUB_FAILED.
shell_sub_result_t shell_sub_step(shell_t *sh, shell_sub_t *s, bool cancel);

// Is it a part of `a && b &`, which may ask though it runs inside another job: `fg` poses its question? Not where
// its output goes into a pipe or a file, nor on a channel with nobody to ask (`ssh -T`).
static inline bool shell_part_asks(const shell_t *sh) {
    const pipeline_t *p = &sh->job.pipe;
    return sh->job.route && sh->job.route->asks && !sh->job.chain && !p->first && !p->to_file &&
           p->sink == PIPE_SINK_TERMINAL && !(sh->io && sh->io->plain);
}

// The depth of the script whose line runs now: 0 at the prompt.
static inline unsigned shell_sub_depth(const shell_t *sh) {
    return sh->job.route ? sh->job.route->depth : 0;
}

// A native program's line whose output isn't kept (native/progrun.h, docs/design/program-lines.md): an inner line of the program's job,
// with a working directory of its own, where `rm -r` leaves it alone while the line runs (list_cwd_nth()). Under program_line's rule.
// `line` is refused before any of it runs if a part can't run (shell_sub_check()), in such a line itself, or too deep in scripts: false
// and *why, which is good until the next one. Else what shell_sub_start() says. Started, stepped and ended only in a step of that job.
typedef struct shell_through {
    shell_sub_t sub;
    struct shell_through *next;         // those that run now
    const shell_t *owner;
    char cwd[SHELL_PATH_MAX];           // the line's; while it is stepped the shell's own
} shell_through_t;

bool shell_through_start(shell_t *sh, shell_through_t *t, const char *line, const char *cwd, shell_sub_result_t *r, const char **why);
shell_sub_result_t shell_through_step(shell_t *sh, shell_through_t *t, bool cancel);
// Its shell has gone, and the job with it: no step, only out of the list.
void shell_through_forget(shell_through_t *t);

// Is this shell the console, locked (shell/login.h)? Nothing of it is shown then, background
// jobs' notices included. login.c's; a weak default returning false in shell_core.c for builds
// without it.
bool shell_locked(const shell_t *sh);

// Microseconds since boot, for how long a job has run (`jobs`). The board's clock (shell.c); a
// weak default returning 0 in shell_core.c for host tests that don't care.
uint64_t shell_now_us(void);

// The shells in use, attached or detached (the console, SSH sessions): from shell_bind() to
// shell_forget(). i from 0; NULL past the last. For commands that must not pull a directory from
// under another session (`rm -r`, #675). Main loop only. SHELL_MAX_SHELLS holds the console and
// every SSH shell, live or detached (sshd.c checks it at compile time).
#define SHELL_MAX_SHELLS (5 + SOS_SSH_MAX_SHELLS)
shell_t *shell_nth(unsigned i);

// The shell's memory is about to be freed (after shell_end()): it leaves shell_nth()'s list.
void shell_forget(shell_t *sh);

#endif
