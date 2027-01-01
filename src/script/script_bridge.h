// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Shared state between a script on core 1 (src/script/script_core1.c, for its language) and core 0
// (src/script/script_host.c). Core 1 never touches the SD card, the network, the log or the shells: it
// asks core 0 through a single request mailbox and writes script output into a ring buffer that
// core 0 drains into the shell that started the script.
//
// The request payload and the output ring are in the block the runner takes for a script when it
// starts and frees when it has ended (core1_memory_take(), core/core1.h; lua_mem.h lays it out):
// core 0 sets the two pointers before it starts the task and clears them only after the runner has
// marked it over (CORE1_DONE), so core 1 never sees them change. Whether a script runs, the stop asked of it
// (Ctrl-C, `kill`) and its heartbeat are the runner's (core/core1.h).
//
// Hand-over is with counters plus memory barriers (__dmb) and events (__sev/__wfe): one side fills
// the data, then moves its counter; the other side sees that, then reads the data.

#ifndef SOS_SCRIPT_BRIDGE_H
#define SOS_SCRIPT_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/core1_mem.h"

#define SCRIPT_REQ_PATH_MAX   256
#define SCRIPT_HOME_MAX   (sizeof(CARD_HOME "/") + CONFIG_USER_NAME_MAX)   // "/home/<name>" and its NUL
// What core 0 answers every file request with on a board with no card (SOS_HAVE_FILES 0), such
// as `require`'s, sos.copy's and sos.hashfile's (script_host.c).
#define SCRIPT_NO_CARD    "no card on this board"
#define SCRIPT_REQ_DATA   4096         // payload per request (file data, directory entries)
#define SCRIPT_OUT_SIZE   2048         // output ring buffer
#define SCRIPT_LINE_MAX   256          // one line at the interactive prompt (SHELL_LINE_MAX)
#define SCRIPT_INPUT_PROMPT_MAX 80   // a question's prompt: a short line before what is typed
#define SCRIPT_REBOOT_MIN_S 600        // sos.reboot() is refused before the board has been up this long
#define SCRIPT_REBOOT_WHY_MAX 100      // the most of sos.reboot()'s reason that's logged

// Who writes what decides where it is (docs/design/lua-arena.md §5.4). What core 1 writes is in
// script_own_t (below): script_left, script_req, script_out_head, script_out_err. What core 0 writes is in script_told_t,
// which nothing on core 1 can change: script_job, script_ans, script_out_tail. A bug on core 1 can leave anything at all in the first kind and
// in the two buffers, at any moment: core 0 copies what it is about to use once, checks the copy
// and uses only that.

// --- one script at a time -------------------------------------------------------------------

// Core 0's: core 1 only reads it. Set before the start, but for the prompt's (repl_*).
typedef struct {
    const char *code;               // `lua -e` source (core 0 owns it), or NULL: run `path`
    size_t code_len;
    char path[SCRIPT_REQ_PATH_MAX];        // script file (absolute)
    const char *args;               // the words after it (`lua <file> <arg>...`, #1135), packed
    size_t args_len;                // by script_args_pack() (core 0 owns them); NULL, 0: none
    char cwd[SCRIPT_REQ_PATH_MAX];         // working directory for relative paths in the script
    // A user's home ("/home/<name>"), whose lib directory is on the script's package.path
    // (lua_script_path()): the user the script runs as, when the home is theirs. /root for root. Empty:
    // "nobody"'s script, a card with no such home. Set by core 0 at the start.
    char home[SCRIPT_HOME_MAX];
    // The time zone when the script started (os.date, os.time, sos.zone; #240):
    // copied from the configuration here, so a change on core 0 meanwhile can't tear the rule
    // core 1 is reading. Empty: UTC.
    char tz_name[CONFIG_TZ_NAME_MAX + 1];
    char tz_rule[CONFIG_TZ_RULE_MAX + 1];
    uint32_t mem_limit;             // bytes the script may allocate
    bool psram;                     // its state in the PSRAM pool (psram.md §6), else SRAM
    const core1_mem_t *mem;         // the block and the arena (lua_mem_begin())
    uint8_t *data;                  // the requests' payload, SCRIPT_REQ_DATA bytes, and the output
    char *out;                      // ring, SCRIPT_OUT_SIZE: in the block, written by both cores
    bool repl;                      // interactive prompt (`lua` alone) instead of code or path
    // Interactive prompt, one line at a time: core 0 fills repl_line and repl_reset, then adds one
    // to repl_seq; core 1 runs the line, sets script_left's repl_incomplete and then its repl_done to
    // the same number.
    volatile uint32_t repl_seq;
    volatile bool repl_quit;        // leave the prompt (core 1 then ends the job)
    bool repl_reset;                // drop the unfinished statement before this line (Ctrl-C)
    char repl_line[SCRIPT_LINE_MAX + 1];
    // Tab at the prompt (lua/lua_complete.h): with repl_complete set, repl_line is a name being
    // typed, not a line to run. Core 1 writes the names that could finish it into `data` (each
    // ending in NUL: repl_names_len bytes), leaves the statement and everything else alone, and
    // answers as for a line. Core 0 clears repl_complete before it sends a line.
    bool repl_complete;
} script_job_t;

// Core 1's: what the script leaves for core 0.
typedef struct {
    volatile uint32_t repl_done;    // the last repl_seq done
    uint8_t repl_incomplete;        // the statement continues on the next line
    uint32_t repl_names_len;
    volatile uint32_t mem_used[2];  // for `ps` and `time`, kept up to date: bytes it holds, and the most it held; 0: its language doesn't say
    // Set before its task ends:
    uint8_t ok;
    char error[256];
    uint32_t mem_peak;
    uint32_t fp_peak;                   // of what its float conversions have (lua/lua_fp.h)
    uint32_t run_ms;
} script_left_t;

const char *script_host_name(void);     // the kinds' `detail`
// All of these bytes are in one running script's own memory (script_run_owns()).
bool script_host_owns(const void *p, size_t len);

// --- requests: core 1 asks, core 0 answers ----------------------------------------------------

typedef enum {
    LR_LOG,                         // data: message, offset: level (SOS_LOG_ERR ... DEBUG)
    LR_TIME,                        // -> result: seconds since 1970 (0 if the clock isn't set)
    LR_READ,                        // path, offset -> data/len (len 0: end of file)
    LR_WRITE,                       // path, data/len, offset: LR_WRITE_* (below)
    LR_LIST,                        // path, place: the place to go on from (0: the start),
                                    // arg: the directory's identity (0: none) -> data: names,
                                    // result: count, place: the next place, arg: the identity
                                    // (script_held_list(), #990)
    LR_DIR_CLOSE,                   // path: an lfs.dir loop over it has ended: let go of it if
                                    // it is what core 0 holds (nothing else is let go)
    LR_REMOVE,                      // path: the file the last write made, after it failed (below)
    LR_RENAME,                      // path: that file, a download's .part, data: where it goes
                                    // (NUL-terminated), in place of a file already there (below)
    LR_STAT,                        // path -> data: script_stat_t (result SCRIPT_REQ_NOT_FOUND: none)
    LR_SAME,                        // path: from, data: to (NUL-terminated) -> result 1 if they
                                    // name one entry, as the card resolves them (#492), else 0
    LR_HASH,                        // offset: step, arg: algorithm (script_hash.h), data/len: key or
                                    // message -> after the last step, data/len: the digest
    LR_REBOOT,                      // data: why (may be empty) -> restarts the board, or an
                                    // error (up for less than SCRIPT_REBOOT_MIN_S)
    LR_WALL,                        // data: the message -> result: the shells it went to
    LR_TIMESYNC,                    // start an NTS sync (at most one per TIMESYNC_GAP_S)
    LR_RANDOM,                      // offset: bytes wanted (up to SCRIPT_REQ_DATA) -> data/len
    // Like LR_HTTP_*, these take a while and are answered from the main loop once done:
    LR_SCAN,                        // -> data: script_info.h records, a list of {ssid, rssi}
    LR_RESOLVE,                     // path: the name -> data: records {address}
    LR_PING,                        // path: the host, offset: count -> data: records (stats)
    LR_INFO,                        // offset: a script_health_table_t, arg: its argument (sos.dmesg's
                                    // cursor) -> data/len: script_info.h records
    // HTTPS (net/http.h), one request at a time, answered from the main loop once there's
    // something to say, so these can take a while. Ctrl-C answers them at once with an error.
    LR_HTTP_REQUEST,                // data/len: the request (script_http_pack()) -> once the headers are in:
                                    // result: status, path: reason, data/len: headers,
                                    // arg: header lines left out (http_resp_t.left_out)
    LR_HTTP_READ,                   // offset: body bytes still taken -> data/len: body bytes (len 0: the end)
    LR_HTTP_CLOSE,                  // drop the request (the body isn't wanted)
    // What is piped into the script (`<command> | lua <file>`, #336): answered only from the
    // script's job step on core 0, where the shell knows it is the command reading the pipe, so
    // this can wait for the command before to write. Ctrl-C answers it at once with an error.
    LR_STDIN,                       // offset: bytes wanted (1 to SCRIPT_REQ_DATA) -> data/len (len 0:
                                    // the end, or nothing piped in); result < 0: the input failed
    // A line from the person at the script's shell (sos.input, #1138): asked from the script's
    // job step as a question of that shell, and answered when the person does, so this waits as
    // long as they take. Ctrl-C at the question, `kill` and the shell going answer it at
    // once with an error; so does a script with nobody to ask (in the background, in a pipe).
    LR_INPUT,                       // data: the prompt (NUL-terminated, lua_input.h), arg: 1 if it
                                    // is what the script has printed already -> result
                                    // 1: data/len the line; 0: the end of input (Ctrl-D)
    // The script's full screen (sos.screen, edit/taskscreen_abi.h): opened from the script's job step,
    // which becomes a view of the full-screen host while it is open; that view answers the rest.
    // A key waits as long as the script asked, or until Ctrl-C, `kill` or the shell going.
    LR_SCREEN,                      // offset: SOS_CALL_SCREEN_*, arg: a key's wait in ms, data/len:
                                    // a draw -> data: the size (and keys), result: keys
    // A call on the files the script keeps open (files/openfiles.h; script_files.h), its paths absolute.
    LR_FILES,                       // call: number and arguments, data/len: the path or the bytes
                                    // -> result: the call's value, data/len, arg: 1 for a read up to
                                    // the end; result -1: error, and arg: which (SOS_E*)
} script_req_type_t;

// LR_FILES's numbers, which need nothing of openfiles.h here.
typedef struct {
    uint32_t number;                // SOS_CALL_*
    uint32_t arg[4];
} script_call_t;

// LR_WRITE's offset: one write is a first chunk, then continuations, all on core 1 in a row. The
// host takes the card a first chunk lands on, and refuses a continuation once it changed: after a
// card is pulled and one put back, the path names a file on the card mounted then (#446).
#define LR_WRITE_FIRST   0          // create or truncate
#define LR_WRITE_MORE    1          // append: the rest of the same write
#define LR_WRITE_NEW     2          // a new file only, refused if one is there: a download's
                                    // .part, which is never someone else's file (#556)
// The host takes that file's identity too (fs_file_id()): a continuation is refused unless the path
// still names it, and it never creates one.
// LR_REMOVE and LR_RENAME are for the last write's file alone: refused unless the path names it, and once
// the card changed since that write's first chunk, as a continuation is. The path would name a file on
// the card put in since.

// A file as a chunked read's open found it (LR_READ, script_held_read_id(), #698, #1270): the
// next chunk, which may open the file again by name, compares it with this to see a file
// replaced, cut or rewritten in place between the two. 24 bytes; all 0: nothing to
// compare.
typedef struct {
    uint32_t ino, gen;              // fs_file_id(): the inode and generation
    uint32_t size;                  // fs_size(), UINT32_MAX for 4 GiB or more (a chunked read
                                    // stops there)
    uint32_t mtime;                 // fs_stat()'s, folded (mark_stat()): compared for equality
    uint32_t owner;                 // fs_stat()'s uid, and its gid << 16
    uint32_t mode;                  // SCRIPT_MARK_MODE | its permission bits
} script_file_mark_t;
// Set in a mark's `mode`: owner and mode are the file's, to be compared by the next chunk of a
// read to run (a script's own, permissions.md §4): a file given away or unmarked between two
// pieces is not the one that was allowed to run.
#define SCRIPT_MARK_MODE 0x10000u

// What a read is for (LR_READ).
enum {
    SCRIPT_READ_DATA,               // the script's data
    SCRIPT_READ_TO_RUN,             // the script's own file, opened to run: the starter's read and execute
                                    // (permissions.md §4)
    SCRIPT_READ_MODULE,             // a module (Lua's require, Python's import). Root's script gets none that someone
                                    // else can change (permissions.md §8). Said by the script, which is enough: the
                                    // rule is for root's honest script, and a hostile one of root's is root already
};

// Core 1's: the request. The payload is in script_job.data.
typedef struct {
    volatile uint32_t seq;          // one more than the last answer's: a request is waiting
    script_req_type_t type;
    char path[SCRIPT_REQ_PATH_MAX];
    uint32_t offset;
    uint64_t place;                 // LR_LIST: the place to go on from (64 bits: fs_dir_tell(),
                                    // over ext4 a hash key)
    uint32_t arg;                   // LR_INFO: the table's argument
    union {
        script_file_mark_t mark;       // LR_READ: the mark an earlier chunk gave (none: all 0)
        script_call_t call;            // LR_FILES
    };
    uint8_t what_for;               // LR_READ: SCRIPT_READ_*
    uint32_t len;
} script_req_t;

// Core 0's: the answer, which it also works in: the request's fields are copied here once, when it
// is taken up (req_take(), script_host.c), the path terminated, and those with an answer of
// their own (path, place, arg, mark, len) are changed in place.
typedef struct {
    volatile uint32_t seq;          // the last request answered
    script_req_type_t type;
    char path[SCRIPT_REQ_PATH_MAX + 1];    // or the payload's text (req_text()): a message of a line
    uint32_t offset;
    uint64_t place;                 // LR_LIST: the next place
    uint32_t arg;
    union {
        script_file_mark_t mark;       // LR_READ: this chunk's mark (script_held_read_id(), #698)
        script_call_t call;            // LR_FILES
    };
    uint8_t what_for;
    uint32_t len;
    int64_t result;                 // < 0: failed (error has why); SCRIPT_REQ_NOT_FOUND: no such file
    char error[128];                // any message from core 0: see the assert in script_host.c
} script_ans_t;

// LR_READ result when the file or a directory on its path doesn't exist (require tries the next
// path; any other failure, such as no SD card, stops the search).
#define SCRIPT_REQ_NOT_FOUND (-2)

// LR_STAT result when the script's user may not look there.
#define SCRIPT_REQ_REFUSED (-4)

// LR_STAT's answer. time: seconds since 1970 (the card's timestamps are UTC), 0 included;
// dated: there is a time (every file and directory has one; the root, given no stat, none).
typedef struct {
    uint64_t size;
    int64_t time;
    bool dir;
    bool dated;
} script_stat_t;

// LR_LIST packs names into data, each with its NUL; result = count,
// len = bytes used. A listing that doesn't fit continues with the place and arg the last answer
// gave: a place in the directory, not a count, so deleting entries between pages skips none.

// LR_HTTP_REQUEST packs the headers into data as http_resp_t stores them: "name:value\n" each,
// names in lower case.

// The LR_HTTP_READ answer that ends the body (len 0) carries the request's timings in data, then
// (at data + sizeof(script_http_stats_t)) the last hop's URL, NUL-terminated (http_url(): the one
// asked for, or where its redirects led).
typedef struct {
    uint32_t redirects;             // redirects followed
    uint32_t headers_ms;            // request started -> headers in
    uint32_t elapsed_ms;            // request started -> end of the body
    bool decoded;                   // the body came as gzip and was decoded (http_decoded())
    bool tls;                       // the rest is there (a TLS connection was made)
    bool dates_unchecked;           // certificate dates skipped: the clock wasn't set
    bool tls12;                     // TLS 1.2: the server has no TLS 1.3 (tls_stats_t)
    uint32_t handshake_us;          // TCP connected -> TLS handshake done
    uint32_t longest_step_us;       // longest single wolfSSL call
    uint32_t heap_peak;             // most wolfSSL heap in use at once, in bytes
    bool cert;                      // the server's certificate was read (the rest is there)
    int64_t cert_not_before, cert_not_after;    // seconds since 1970, 0 if unreadable
    char cert_subject[64];
    char cert_issuer[128];
} script_http_stats_t;

// --- output: core 1 writes, core 0 reads -------------------------------------------------------

// The ring is script_job.out. How much was put in (out_head, core 1's) and taken out (out_tail, core 0's)
// since the start: bytes, and they wrap.

// --- a script's two parts of its memory (docs/design/scripts-beside-programs.md §3.1) ----------------------

// What the script writes: in its block, beside the payload and the ring.
typedef struct {
    script_left_t left;
    script_req_t req;
    volatile uint32_t out_head;
    volatile uint8_t out_err;       // what is in the ring is messages (stderr); changes only while it is empty
    volatile uint32_t beats;        // the script's progress, its own count: the Lua hook's calls, Python's steps
} script_own_t;

// What core 0 tells it: a part of its own, which it reads and can't write.
typedef struct {
    script_job_t job;
    script_ans_t ans;
    volatile uint32_t out_tail;
    volatile bool stop;             // the script is asked to stop (SCRIPT_IN_PIECE; else core1_stop_asked())
    script_own_t *own;
    core1_mem_t mem;                // where its memory is, for `job.mem`: core 0's own record of it is closed to the script
} script_told_t;

// On the Plus 2 W, and in the host's tests, both parts are in the piece of memory the runner takes for the
// script (script_mem_want()). On the Pico 2 W, where a script runs with privilege, they are statics.
// (A test of the Pico 2 W's form sets SCRIPT_IN_PIECE itself.)
#ifndef SCRIPT_IN_PIECE
#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE && !(defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2)
#define SCRIPT_IN_PIECE 0
#else
#define SCRIPT_IN_PIECE 1
#endif
#endif

// A language's kind (core/core1.h) on the Pico 2 W, where a script is core 1's only task, on core 0: in script_host.c.
// The Plus 2 W has none of them, as there "the script" is any of several: script_run.c asks for the one of each place (script_host.h).
#if SCRIPT_IN_PIECE
#define SCRIPT_KIND_CORE0
#else
struct core1_row;
void script_kind_cut(const char *why);
bool script_kind_row(unsigned i, struct core1_row *r);
const char *script_kind_kill(uint32_t id);
bool script_kind_at_prompt(void);
#define SCRIPT_KIND_CORE0 .cut = script_kind_cut, .row = script_kind_row, .kill = script_kind_kill, .at_prompt = script_kind_at_prompt,
#endif

#if !SCRIPT_IN_PIECE
extern script_told_t script_told_static;
extern script_own_t script_own_static;
#define script_me (&script_told_static)
#define script_mine (&script_own_static)
#else
// For the script's own code only: it is one of the script's statics, so the script can make it point
// anywhere. Code with privilege, on either core, finds a script's memory through its own record of it
// (script_host.c's job_t, the runner's core1_mem_t) and never through this; a check after every link
// (cmake/core1-reads.cmake) refuses the name there.
extern script_told_t *script_me;        // script_core1.c
#define script_mine (script_me->own)
#endif

// Where the variable script_me is, for core 0 to set the script's own value of it before the start.
const void *script_core1_me(void);

// The names the script's side uses (script_core1.c, a language's files).
#define script_job      (script_me->job)
#define script_ans      (script_me->ans)
#define script_out_tail (script_me->out_tail)
#define script_left     (script_mine->left)
#define script_req      (script_mine->req)
#define script_out_head (script_mine->out_head)
#define script_out_err  (script_mine->out_err)

// The prompt's line, or its Tab, is with core 1.
static inline bool script_repl_busy(void) {
    return script_job.repl_seq != script_left.repl_done;
}

#endif
