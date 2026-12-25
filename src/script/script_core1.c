// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See script_core1.h. All of it runs on core 1, under the MPU (core/core1_mpu.h).

#include "script/script_core1.h"

#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "core/core1.h"
#include "core/core1_statics.h"
#include "core/core1_wait.h"
#include "script/script_hash.h"
#include "script/script_http_ask.h"
#if SOS_HAVE_FILES && SOS_HAVE_MAIL
#include "script/script_mail_ask.h"
#endif
#include "script/script_screen.h"

CORE1_STATIC_SCRIPT script_left_t script_left;
CORE1_STATIC_SCRIPT script_req_t script_req;
CORE1_STATIC_SCRIPT volatile uint32_t script_out_head;
CORE1_STATIC_SCRIPT static uint32_t out_from;       // where it was when this script started, or last asked
CORE1_STATIC_SCRIPT static bool http_open;      // core 0 holds a request whose body isn't all read

// --- the mailbox -----------------------------------------------------------------------------------------

// Send the filled-in script_req and wait for core 0's answer. Core 0 always answers, so this
// doesn't check for a stop.
static script_result_t request(script_req_type_t type) {
    script_req.type = type;
    __dmb();
    core1_pulse.waits++;
    core1_pulse.waiting = CORE1_WAIT_CORE0;
    script_req.seq++;
    __dmb();                            // the number before the wake: core 0 sees it after its take
    core1_wake();                       // ends core 0's sleep, not only its __wfe() (wake-on-event.md §3.2)
    while (script_ans.seq != script_req.seq)
        __wfe();
    __dmb();
    core1_pulse.waiting = CORE1_WAIT_NONE;
    if (script_ans.result >= 0)
        return SCRIPT_OK;
    return script_ans.result == SCRIPT_REQ_NOT_FOUND ? SCRIPT_NOT_FOUND
           : script_ans.result == SCRIPT_REQ_REFUSED ? SCRIPT_REFUSED : SCRIPT_FAILED;
}

const char *script_error(void) { return script_ans.error; }

static void keep_error(script_fail_t *why) {
    memcpy(why->text, script_ans.error, sizeof(why->text));
}

// The path of the next request: script_path()'s is in place already.
static void set_path(const char *path) {
    if (path != script_req.path)
        memcpy(script_req.path, path, strlen(path) + 1);
}

// ... and its payload, unless it is what the request before gave.
static void set_data(const void *data, size_t len) {
    if (data != script_job.data)
        memcpy(script_job.data, data, len);
    script_req.len = (uint32_t)len;
}

// A text as the payload, cut to `most` bytes.
static void set_text(const char *s, size_t len, size_t most) {
    if (len > most)
        len = most;
    memcpy(script_job.data, s, len);
    script_job.data[len] = '\0';
}

static script_result_t with_payload(script_result_t r, const uint8_t **data, uint32_t *len) {
    *data = script_job.data;
    *len = script_ans.len;
    return r;
}

// --- output, waiting -------------------------------------------------------------------------------------

void script_print(const char *s, size_t len) {
    const char *end = s + len;
    while (s < end) {
        uint32_t used = script_out_head - script_out_tail;
        if (used == SCRIPT_OUT_SIZE) {             // full: core 0 drains (or discards) it
            if (core1_stop_asked()) {
                core1_pulse.waiting = CORE1_WAIT_NONE;
                return;
            }
            core1_pulse.waiting = CORE1_WAIT_OUTPUT;
            __wfe();
            continue;
        }
        core1_pulse.waiting = CORE1_WAIT_NONE;
        size_t n = SCRIPT_OUT_SIZE - used;
        if (n > (size_t)(end - s))
            n = (size_t)(end - s);
        uint32_t was = script_out_head;
        for (size_t i = 0; i < n; i++)
            script_job.out[(was + i) % SCRIPT_OUT_SIZE] = s[i];
        __dmb();
        script_out_head = was + (uint32_t)n;
        __dmb();
        // Core 0 had drained all there was (tail at the old head), or the ring just passed half
        // full: wake its loop. Not on every write, so a print loop doesn't make one pass a
        // print. Core 0's drain stores tail, then reads head again (script_host.c), so with the
        // barriers either it sees these bytes or this sees its tail (wake-on-event.md §3.3).
        if (script_out_tail == was || (used <= SCRIPT_OUT_SIZE / 2 && used + n > SCRIPT_OUT_SIZE / 2))
            core1_wake();
        else
            __sev();
        s += n;
    }
}

script_result_t script_wait_until(uint64_t until) {
    return core1_wait_until(until) ? SCRIPT_OK : SCRIPT_STOPPED;
}

uint64_t script_now_us(void) {
    return core1_now_us();
}

// --- paths -------------------------------------------------------------------------------------------------

// What goes before `p`: nothing for an absolute path, else the working directory and a separator ("/"
// needs none). The whole's length, with its NUL.
static size_t before(const char *p, const char **dir, const char **sep) {
    *dir = p[0] == '/' ? "" : script_job.cwd;
    *sep = (p[0] == '/' || !strcmp(*dir, "/")) ? "" : "/";
    return strlen(*dir) + strlen(*sep) + strlen(p) + 1;
}

bool script_path_fits(const char *p) {
    const char *dir, *sep;
    return before(p, &dir, &sep) <= SCRIPT_REQ_PATH_MAX;
}

bool script_path_to(char out[SCRIPT_REQ_PATH_MAX], const char *p) {
    const char *dir, *sep;
    if (before(p, &dir, &sep) > SCRIPT_REQ_PATH_MAX)
        return false;
    memcpy(out, dir, strlen(dir));
    memcpy(out + strlen(dir), sep, strlen(sep));
    memcpy(out + strlen(dir) + strlen(sep), p, strlen(p) + 1);
    return true;
}

const char *script_path(const char *p) {
    return script_path_to(script_req.path, p) ? script_req.path : NULL;
}

// --- files -------------------------------------------------------------------------------------------------

static const script_file_mark_t no_mark;        // nothing to compare

static script_result_t read_piece(const char *path, uint32_t offset, bool run, const script_file_mark_t *mark,
                                  const uint8_t **data, uint32_t *len) {
    set_path(path);
    script_req.offset = offset;
    script_req.run = run;
    script_req.mark = *mark;
    return with_payload(request(LR_READ), data, len);
}

script_result_t script_read(const char *path, uint32_t offset, const uint8_t **data, uint32_t *len) {
    return read_piece(path, offset, false, &no_mark, data, len);
}

script_result_t script_read_to_run(const char *path, uint32_t offset, script_file_mark_t *mark,
                                   const uint8_t **data, uint32_t *len) {
    script_result_t r = read_piece(path, offset, true, offset ? mark : &no_mark, data, len);
    *mark = script_ans.mark;
    return r;
}

script_result_t script_read_marked(const char *path, uint32_t offset, script_file_mark_t *mark,
                                   const uint8_t **data, uint32_t *len) {
    script_result_t r = read_piece(path, offset, false, mark, data, len);
    if (r == SCRIPT_OK)
        *mark = script_ans.mark;
    return r;
}

// One piece of a write (LR_WRITE_*).
static script_result_t write_piece(const char *path, uint32_t kind, const void *data, size_t len) {
    set_path(path);
    set_data(data, len);
    script_req.offset = kind;
    return request(LR_WRITE);
}

script_result_t script_write(const char *path, bool append, const void *data, size_t len) {
    const char *s = data;
    size_t done = 0;
    do {
        size_t n = len - done < SCRIPT_REQ_DATA ? len - done : SCRIPT_REQ_DATA;
        script_result_t r = write_piece(path, done ? LR_WRITE_MORE : append ? LR_WRITE_APPEND : LR_WRITE_FIRST,
                                        s + done, n);
        if (r != SCRIPT_OK)
            return r;
        done += n;
    } while (done < len);
    return SCRIPT_OK;
}

static script_result_t rename_to(const char *from, const char *to, uint32_t flags) {
    set_path(from);
    memcpy(script_job.data, to, strlen(to) + 1);
    script_req.offset = flags;                  // LR_RENAME_REPLACE, LR_RENAME_FINISH
    return request(LR_RENAME);
}

script_result_t script_rename(const char *from, const char *to, bool replace) {
    return rename_to(from, to, replace ? LR_RENAME_REPLACE : 0);
}

static script_result_t remove_file(const char *path, uint32_t how) {
    set_path(path);
    script_req.offset = how;
    return request(LR_REMOVE);
}

script_result_t script_remove(const char *path) { return remove_file(path, 0); }

script_result_t script_mkdir(const char *path) {
    set_path(path);
    script_req.offset = 0;
    return request(LR_MKDIR);
}

// What the last write made, after a failure: whether it can be removed changes nothing.
static void clean_up(const char *path) {
    remove_file(path, LR_REMOVE_CLEANUP);
}

// Whether both name one entry on the card, as core 0 compares them (samepath.h: the same path, or one
// inode).
static script_result_t same_file(const char *a, const char *b, bool *same) {
    set_path(a);
    memcpy(script_job.data, b, strlen(b) + 1);
    script_result_t r = request(LR_SAME);
    *same = script_ans.result > 0;
    return r;
}

script_result_t script_copy(const char *from, const char *to, uint64_t *size, script_fail_t *why) {
    uint64_t done = 0;
    bool same;
    *size = 0;
    why->writing = why->compared = false;
    script_result_t r = same_file(from, to, &same);
    if (r != SCRIPT_OK) {
        why->compared = true;
        keep_error(why);
        return r;
    }
    if (same)
        return SCRIPT_SAME;
    for (;;) {
        if (core1_stop_asked()) {
            *size = done;
            return SCRIPT_STOPPED;
        }
        const uint8_t *data;
        uint32_t n;
        r = script_read(from, (uint32_t)done, &data, &n);
        if (r != SCRIPT_OK)
            break;
        if (n == 0 && done > 0)
            break;                              // the end (an empty file still gets a write)
        r = write_piece(to, done ? LR_WRITE_MORE : LR_WRITE_FIRST, data, n);
        if (r != SCRIPT_OK) {
            why->writing = true;
            break;
        }
        done += n;
        if (n == 0)
            break;                              // an empty file: copied
        if (done > 0xffffffffu - SCRIPT_REQ_DATA) {
            r = SCRIPT_TOO_LARGE;
            break;
        }
    }
    *size = done;
    if (r != SCRIPT_OK) {
        keep_error(why);
        if (done > 0)
            clean_up(to);
    }
    return r;
}

script_result_t script_stat(const char *path, script_stat_t *st) {
    set_path(path);
    script_result_t r = request(LR_STAT);
    if (r == SCRIPT_OK)
        memcpy(st, script_job.data, sizeof(*st));
    return r;
}

script_result_t script_list(const char *path, uint64_t *place, uint32_t *id, const uint8_t **data,
                            uint32_t *len, int64_t *count) {
    set_path(path);
    script_req.place = *place;
    script_req.arg = *id;
    script_result_t r = with_payload(request(LR_LIST), data, len);
    if (r == SCRIPT_OK) {
        *place = script_ans.place;
        *id = script_ans.arg;
        *count = script_ans.result;
    }
    return r;
}

void script_list_close(const char *path) {
    set_path(path);
    request(LR_DIR_CLOSE);
}

script_result_t script_call(const script_call_t *call, const void *data, size_t len, int32_t *value,
                            const uint8_t **got, uint32_t *got_len) {
    script_req.call = *call;
    set_data(data, len);
    script_result_t r = with_payload(request(LR_FILES), got, got_len);
    *value = r == SCRIPT_OK ? (int32_t)script_ans.result : (int32_t)script_ans.arg;
    return r;
}

bool script_call_at_end(void) { return script_ans.arg == 1; }

// --- web requests ------------------------------------------------------------------------------------------

script_result_t script_http_start(const http_opts_t *o, script_http_answer_t *a) {
    script_req.len = (uint32_t)script_http_pack(script_job.data, SCRIPT_REQ_DATA, o);
    if (!script_req.len)
        return SCRIPT_TOO_LONG;
    script_result_t r = request(LR_HTTP_REQUEST);
    if (core1_stop_asked())
        return SCRIPT_STOPPED;                  // before it counts as open
    if (r != SCRIPT_OK)
        return r;
    http_open = true;
    a->status = (int)script_ans.result;
    a->reason = script_ans.path;
    a->headers = (const char *)script_job.data;
    a->headers_len = script_ans.len;
    a->left_out = script_ans.arg;
    return SCRIPT_OK;
}

script_result_t script_http_next(const uint8_t **data, uint32_t *len, uint64_t room) {
    script_req.offset = room < UINT32_MAX ? (uint32_t)room : UINT32_MAX;
    script_result_t r = with_payload(request(LR_HTTP_READ), data, len);
    if (core1_stop_asked())
        return SCRIPT_STOPPED;                  // still open: the caller closes it
    if (r != SCRIPT_OK || *len == 0)
        http_open = false;                      // core 0 has dropped it
    return r;
}

void script_http_close(void) {
    if (http_open) {
        http_open = false;
        request(LR_HTTP_CLOSE);
    }
}

// Only a whole representation goes to a file (fetch's rule: http_status_complete()).
bool script_http_is_file(int status) { return status == 200 || status == 203; }

script_result_t script_http_to_file(const char *part, uint64_t limit, uint64_t *total, const uint8_t **end,
                                    script_fail_t *why) {
    script_result_t r;
    *total = 0;
    why->writing = why->compared = false;
    for (;;) {
        uint32_t n;
        r = script_http_next(end, &n, limit - *total);
        if (r == SCRIPT_STOPPED || (r == SCRIPT_OK && n == 0))
            return r;
        if (r != SCRIPT_OK)
            break;
        if (*total + n > limit) {
            r = SCRIPT_TOO_LARGE;
            break;
        }
        // The first piece makes the file, and only a new one: a .part already there is someone's and is
        // refused, not truncated (#556).
        r = write_piece(part, *total ? LR_WRITE_MORE : LR_WRITE_NEW, *end, n);
        if (r != SCRIPT_OK)
            break;
        *total += n;
    }
    keep_error(why);
    if (*total)                                 // a file there before, and never touched, stays
        clean_up(part);
    return r;
}

script_result_t script_http_file_done(const char *part, uint64_t total) {
    return total ? SCRIPT_OK : write_piece(part, LR_WRITE_NEW, script_job.data, 0);
}

script_result_t script_http_put_in_place(const char *part, const char *file, script_fail_t *why) {
    why->writing = why->compared = false;
    script_result_t r = rename_to(part, file, LR_RENAME_REPLACE | LR_RENAME_FINISH);
    if (r != SCRIPT_OK)
        keep_error(why);
    if (r != SCRIPT_OK)
        clean_up(part);
    return r;
}

// --- the rest of what core 0 answers -----------------------------------------------------------------------

void script_log(unsigned level, const char *s, size_t len) {
    set_text(s, len, SCRIPT_REQ_DATA - 1);
    script_req.offset = level;
    request(LR_LOG);
}

script_result_t script_wall(const char *s, size_t len, int64_t *shells) {
    set_text(s, len, SCRIPT_REQ_DATA - 1);
    script_result_t r = request(LR_WALL);
    *shells = script_ans.result;
    return r;
}

void script_reboot(const char *why, size_t len) {
    set_text(why, len, SCRIPT_REBOOT_WHY_MAX);
    request(LR_REBOOT);
}

script_result_t script_time(int64_t *t) {
    request(LR_TIME);
    *t = script_ans.result;
    return *t > 0 ? SCRIPT_OK : SCRIPT_FAILED;
}

script_result_t script_time_sync(void) { return request(LR_TIMESYNC); }

script_result_t script_random(void *out, size_t len) {
    for (size_t at = 0; at < len; at += SCRIPT_REQ_DATA) {
        size_t n = len - at < SCRIPT_REQ_DATA ? len - at : SCRIPT_REQ_DATA;
        script_req.offset = (uint32_t)n;
        script_result_t r = request(LR_RANDOM);
        if (r != SCRIPT_OK)
            return r;
        memcpy((uint8_t *)out + at, script_job.data, n);
    }
    return SCRIPT_OK;
}

static script_result_t hash_step(unsigned step, unsigned alg, const void *data, size_t len) {
    script_req.offset = step;
    script_req.arg = alg;
    set_data(data, len);
    return request(LR_HASH);
}

script_result_t script_hash_begin(unsigned alg, const void *key, size_t len) {
    return len > SCRIPT_REQ_DATA ? SCRIPT_TOO_LONG : hash_step(SCRIPT_HASH_BEGIN, alg, key, len);
}

script_result_t script_hash_piece(unsigned alg, const void *data, size_t len) {
    return hash_step(SCRIPT_HASH_UPDATE, alg, data, len);
}

script_result_t script_hash_file_piece(unsigned alg, const char *path, bool *more) {
    set_path(path);
    script_result_t r = hash_step(SCRIPT_HASH_FILE, alg, "", 0);
    *more = script_ans.result > 0;
    return r;
}

script_result_t script_hash_end(const uint8_t **digest, uint32_t *len) {
    return with_payload(hash_step(SCRIPT_HASH_FINAL, 0, "", 0), digest, len);
}

script_result_t script_table(script_health_table_t which, uint32_t arg, const uint8_t **data, uint32_t *len) {
    script_req.offset = (uint32_t)which;
    script_req.arg = arg;
    return with_payload(request(LR_INFO), data, len);
}

static script_result_t net_request(script_req_type_t type, const char *host, uint32_t count,
                                   const uint8_t **data, uint32_t *len) {
    if (strlen(host) >= SCRIPT_REQ_PATH_MAX)
        return SCRIPT_TOO_LONG;
    set_path(host);
    script_req.offset = count;
    return with_payload(request(type), data, len);
}

script_result_t script_scan(const uint8_t **data, uint32_t *len) {
    return net_request(LR_SCAN, "", 0, data, len);
}

script_result_t script_resolve(const char *host, const uint8_t **data, uint32_t *len) {
    return net_request(LR_RESOLVE, host, 0, data, len);
}

script_result_t script_ping(const char *host, uint32_t count, const uint8_t **data, uint32_t *len) {
    return net_request(LR_PING, host, count, data, len);
}

#if SOS_HAVE_FILES && SOS_HAVE_MAIL
script_result_t script_mail_page(const char *path, uint32_t uidvalidity, uint32_t after,
                                 const uint8_t **data, uint32_t *len) {
    set_path(path);
    script_req.offset = after;
    script_req.arg = uidvalidity;
    return with_payload(request(LR_MAIL_LIST), data, len);
}

script_result_t script_mail_move_to(const char *path, uint32_t uidvalidity, uint32_t *uids, uint32_t n,
                                    const char *to, const uint8_t **data, uint32_t *len) {
    size_t size = script_mail_pack(script_job.data, SCRIPT_REQ_DATA, uids, n, to, &script_req.offset);
    if (!size)
        return SCRIPT_TOO_LONG;
    set_path(path);
    script_req.len = (uint32_t)size;
    script_req.arg = uidvalidity;
    return with_payload(request(LR_MAIL_MOVE), data, len);
}
_Static_assert(SCRIPT_MAIL_ASK_MAX <= SCRIPT_REQ_DATA, "a move must fit in a request");
#endif

script_result_t script_stdin(uint32_t most, const uint8_t **data, uint32_t *len) {
    script_req.offset = most;
    return with_payload(request(LR_STDIN), data, len);
}

static script_result_t ask(uint32_t here, const char **line, size_t *len) {
    script_req.arg = here;
    script_result_t r = request(LR_INPUT);
    *line = script_ans.result > 0 ? (const char *)script_job.data : NULL;
    *len = script_ans.len;
    out_from = script_out_head;         // the person's Enter ended the line
    return r;
}

script_result_t script_ask(const char *prompt, const char **line, size_t *len) {
    memcpy(script_job.data, prompt, strlen(prompt) + 1);
    return ask(0, line, len);
}

// In script_job.data, NUL-terminated: what is on the line the script is printing. Nothing, if the shell
// couldn't draw it again: it is too long, or not all text.
static void prompt_from_output(void) {
    char *to = (char *)script_job.data;
    uint32_t head = script_out_head, all = head - out_from, n = 0;
    all = all < SCRIPT_OUT_SIZE ? all : SCRIPT_OUT_SIZE;
    while (n < all && n <= SCRIPT_INPUT_PROMPT_MAX) {
        char c = script_job.out[(head - n - 1) % SCRIPT_OUT_SIZE];
        if (c == '\n')
            break;
        if ((unsigned char)c < 0x20 || c == 0x7f)
            n = SCRIPT_INPUT_PROMPT_MAX;
        n++;
    }
    if (n > SCRIPT_INPUT_PROMPT_MAX)
        n = 0;
    for (uint32_t i = 0; i < n; i++)
        to[i] = script_job.out[(head - n + i) % SCRIPT_OUT_SIZE];
    to[n] = '\0';
}

script_result_t script_ask_here(const char **line, size_t *len) {
    prompt_from_output();
    return ask(1, line, len);
}

static unsigned get16(const uint8_t *p) {
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static script_result_t screen_request(uint32_t op, uint32_t len) {
    script_req.offset = op;
    script_req.len = len;
    return request(LR_SCREEN);
}

static void screen_size(int *rows, int *cols) {
    *rows = (int)get16(script_job.data);
    *cols = (int)get16(script_job.data + 2);
}

script_result_t script_screen_open(int *rows, int *cols) {
    script_result_t r = screen_request(SCRIPT_SCREEN_OPEN, 0);
    if (r == SCRIPT_OK) {
        out_from = script_out_head;     // what was printed before is under the screen
        screen_size(rows, cols);
    }
    return r;
}

script_result_t script_screen_draw(const void *data, size_t len) {
    memcpy(script_job.data, data, len);
    return screen_request(SCRIPT_SCREEN_DRAW, (uint32_t)len);
}
_Static_assert(SCRIPT_SCREEN_DATA <= SCRIPT_REQ_DATA, "a draw must fit in a request");

script_result_t script_screen_key(uint32_t ms, uint32_t *keys, int *n, int *rows, int *cols) {
    script_req.arg = ms;
    script_result_t r = screen_request(SCRIPT_SCREEN_KEY, 0);
    if (r != SCRIPT_OK)
        return r;
    screen_size(rows, cols);
    *n = script_ans.result > SCRIPT_SCREEN_KEYS_MAX ? SCRIPT_SCREEN_KEYS_MAX : (int)script_ans.result;
    memcpy(keys, script_job.data + 4, (size_t)*n * sizeof(uint32_t));
    return SCRIPT_OK;
}
_Static_assert(4 + SCRIPT_SCREEN_KEYS_MAX * 4 <= SCRIPT_REQ_DATA, "a key answer must fit in a request");

void script_screen_close(void) {
    screen_request(SCRIPT_SCREEN_CLOSE, 0);
    out_from = script_out_head;         // what was printed meanwhile was never shown
}

// --- the job ------------------------------------------------------------------------------------------------

void script_job_begin(void) {
    script_left.ok = false;
    script_left.error[0] = '\0';
    http_open = false;
    out_from = script_out_head;
}

char *script_job_error(size_t *cap) {
    *cap = sizeof(script_left.error);
    return script_left.error;
}

void script_job_end(bool ok, uint32_t mem_peak, uint32_t run_ms) {
    script_left.ok = ok;
    script_left.mem_peak = mem_peak;
    script_left.run_ms = run_ms;
}

script_prompt_t script_prompt_next(void) {
    core1_pulse.waiting = CORE1_WAIT_LINE;
    while (!script_repl_busy() && !script_job.repl_quit)
        __wfe();
    __dmb();
    core1_pulse.waiting = CORE1_WAIT_NONE;
    return script_job.repl_quit ? SCRIPT_PROMPT_QUIT
           : script_job.repl_complete ? SCRIPT_PROMPT_TAB : SCRIPT_PROMPT_LINE;
}

char *script_prompt_names(size_t *cap) {
    *cap = SCRIPT_REQ_DATA;
    return (char *)script_job.data;
}

// The line, or the names, before the number that says so, and that before the wake.
static void prompt_done(void) {
    __dmb();
    script_left.repl_done = script_job.repl_seq;
    core1_wake();
}

void script_prompt_done(bool incomplete) {
    script_left.repl_incomplete = incomplete;
    prompt_done();
}

void script_prompt_tab_done(size_t names_len) {
    script_left.repl_names_len = (uint32_t)names_len;
    prompt_done();
}
