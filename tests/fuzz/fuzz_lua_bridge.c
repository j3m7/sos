// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a running Lua script (src/script/script_host.c) against a core 1 that writes anything, at
// any moment: requests of every type with hostile fields, payloads and numbers, output indexes that
// can't be, and bytes changed under core 0 at each barrier it passes. Everything the service itself is
// made of is real, over the file layer's card in memory; tests/lua_service has the rest.
//
// The input picks a way to start a script, then steps: what core 1 writes, what the shell and the main
// loop do, in any order. Whatever happened, once core 1 is done the service must collect the script
// and hold nothing of it any more.

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/core1.h"
#include "core/heaptag.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "lua/lua_lang.h"
#include "lua/lua_mem.h"
#include "script/script_bridge.h"
#include "script/script_host.h"
#include "script/script_run.h"

#include "files/openfiles.h"
#include "fuzz.h"
#include "lua_service/fake_core1.h"
#include "lua_service/service_stubs.h"

extern int stub_holders;                    // stub_sdcard_gen.c: files held

static const uint8_t *in;
static size_t in_left;

static uint8_t next(void) { return fuzz_byte(&in, &in_left); }

static bool source(uint8_t *out, size_t n) {
    bool any = in_left;
    for (size_t i = 0; i < n && in_left; i++)
        out[i] = next();
    return any;
}

static void must(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "fuzz_lua_bridge: %s\n", what);
        abort();
    }
}

static bool scheduled[SCRIPT_RUNS]; // the script is root's schedule's: it may reboot the board
static jmp_buf rebooted;

static void reboot(void) {
    bool may = false;
    for (unsigned i = 0; i < SCRIPT_RUNS; i++)
        may |= scheduled[i];
    must(may, "a reboot for a script that may not");
    longjmp(rebooted, 1);
}

static void put_file(const char *path, size_t n) {
    static const char text[] = "print('hello')\nreturn 1\n";
    fs_file_t f;
    size_t put;
    must(fs_open(&f, &FS_SYSTEM, path, FS_O_WRITE | FS_O_CREATE) == FS_OK, "no file");
    for (; n; n -= n < sizeof(text) ? n : sizeof(text))
        fs_write(&f, text, n < sizeof(text) ? n : sizeof(text), &put);
    fs_close(&f);
    must(fs_set_mode(&FS_SYSTEM, path, 0777) == FS_OK, "no mode");
}

static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(1u << 20);
    fs_init(&fs_mem_backend);
    fs_mkdir(&FS_SYSTEM, "/d");
    fs_set_mode(&FS_SYSTEM, "/d", 0777);
    fs_set_mode(&FS_SYSTEM, "/", 0777);
    put_file("/f.lua", 9000);
    put_file("/d/a", 10);
    put_file("/d/b", 10);
}

static void command(const char *line) {
    char words[64], *argv[8];
    int argc = 0;
    snprintf(words, sizeof(words), "%s", line);
    for (char *w = strtok(words, " "); w; w = strtok(NULL, " "))
        argv[argc++] = w;
    lua_command(&stub_sh, argc, argv);
}

// What core 0 told the script this is about (fake_core1_who()); all zero when it has none.
static const script_job_t *job_now(void) {
    static const script_job_t none;
    const script_job_t *job = fake_core1_job();
    return job ? job : &none;
}

static void choose(unsigned i);
static void start(uint8_t how) {
    bool idle = !script_host_running();
    unsigned before = fake_core1_starts;
    static const char *const lines[] = {"lua -e x", "lua /f.lua a b", "lua", "lua -b /f.lua", "lua -s -m 64K /f.lua"};
    stub_piped_in = how & 0x40;
    stub_piped_out = how & 0x80;
    if (idle) {
        // A shell's script: its user's, but root's (how & 0x20) is "nobody"'s, as is root's schedule's.
        stub_sh.login_uid = how & 0x20 ? SHELL_UID_ROOT : 1000;
    }
    if (how % 6 < 5) {
        command(lines[how % 6]);
        // What a script reads of its command line is a copy in its own block, after the language's part.
        if (fake_core1_starts != before && how % 6 < 2) {
            const core1_mem_t *mem = job_now()->mem;
            const char *line = how % 6 ? job_now()->args : job_now()->code;
            size_t len = how % 6 ? job_now()->args_len : job_now()->code_len + 1;
            must(line && len == (how % 6 ? 4 : 2) && !memcmp(line, how % 6 ? "a\0b" : "x", len),
                 "a script's command line isn't what was typed");
            must((const uint8_t *)line >= (const uint8_t *)lua_mem_out_buf(mem) + SCRIPT_OUT_SIZE &&
                 (const uint8_t *)line + len <= mem->block + mem->block_len,
                 "a script's command line isn't in its block");
        }
    } else {
        uint32_t handle;
        script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0},
                             how & 8 ? &(script_by_t){SCRIPT_BY_USERS_ENTRY, 1000, "ann"}
                                     : &(script_by_t){SCRIPT_BY_ROOTS_SCHEDULE, SHELL_UID_ROOT, "root"}, &handle);
    }
    if (fake_core1_starts != before) {
        choose(fake_core1_current());
        scheduled[fake_core1_current()] = how % 6 == 5 && !(how & 8);
    }
}

static void answer(uint8_t how) {
    char line[SHELL_LINE_MAX + 1] = "print(1)";
    if (how & 4) {
        memset(line, 'x', SHELL_LINE_MAX);
        line[SHELL_LINE_MAX] = '\0';
    }
    stub_shell_answer(how % 4 == 0 ? NULL : how % 4 == 1 ? SHELL_EOF : line);
}

// The prompt was to be left with the stop asked, and the script runs.
static bool left_at[SCRIPT_RUNS];
static unsigned who;                    // the script that the steps are about

static void choose(unsigned i) {
    who = i % SCRIPT_RUNS;
    fake_core1_who(who);
}

// What came with protected mode, files kept open, and requests taken back.
static void newer(void) {
    uint8_t b = next();
    if (b >= 0xe0) {
        choose(b);
        return;
    }
    switch (b % 8) {
    case 0:  fake_core1_unask(); break;
    case 1:  stub_net_waits = b & 8; break;
    case 2:  fake_core1_not_waiting = b & 8; break;
    case 3:  stub_pass_us(6000000); break;
    default: fake_core1_files(); break;
    }
}

static void step(void) {
    uint8_t what = next();
    uint32_t line = job_now()->repl_seq;
    bool no_line = fake_core1_job() && fake_core1_not_waiting && what % 24 != 19;     // (19: Tab)
    switch (what % 24) {
    case 0: case 1: script_host_poll(true); break;
    case 2:  script_host_poll(false); break;
    case 3: case 4: stub_shell_step(); break;
    case 5: case 6: case 7: case 8: fake_core1_request(next() % 30); break;
    case 9:  fake_core1_http(); break;
    case 10: fake_core1_print(next() * 16u); break;
    case 11: {
        uint32_t w = 0;
        source((uint8_t *)&w, sizeof(w));
        if (what & 0x80)
            fake_core1_out_head(w);
        else
            fake_core1_request_number(w);
        break;
    }
    case 12: fake_core1_scribble(); break;
    case 13: fake_core1_scribble_at_barriers(next() % 8); break;
    case 14: fake_core1_line_done(); break;
    case 15: fake_core1_end(); break;
    case 16: fake_core1_cut("stopped: core 1 was reset"); break;
    case 17: stub_shell_cancel(); break;
    case 18: answer(next()); break;
    case 19: stub_shell_tab(); break;
    case 20: {
        uint8_t b = next();
        if (b & 0x80)
            stub_screen_size(1 + b % 60, 1 + next());
        else
            stub_screen_key(b);
        break;
    }
    case 21: stub_http_step = next(); break;
    case 22: {
        uint8_t b = next();
        if (b < 64)
            stub_room = b * 8;
        else if (b < 128)
            stub_pass_us(b * 50000u);
        else if (b < 160)
            stub_card = b % 3;                      // 0: taken out
        else if (b < 192 && script_host_running()) {    // `ps`, `kill`, the user's removal
            if (b & 1)
                (void)fake_core1_row(&(core1_row_t){0});
            else if (b & 2)
                fake_core1_kill();
            else
                script_host_stop_user(stub_sh.login_uid);
        }
        else if (b < 200)
            stub_shell_gone();
        else
            start(next());                          // one more, or the next
        break;
    }
    default: newer(); break;
    }
    // (One that has ended meanwhile, before core 0 knows it, reads none.)
    if (no_line && fake_core1_alive() && fake_core1_not_waiting)
        must(job_now()->repl_seq == line, "a line for a script that isn't in its wait for one");
    // With no request waiting nothing of one is still worked on.
    if (what % 24 < 2 && fake_core1_quiet())
        must(!stub_net_busy() && !stub_http_connecting(), "a request nobody waits for goes on");
    int scripts = 0;
    for (unsigned i = 0; i < SCRIPT_RUNS; i++) {
        fake_core1_who(i);
        scripts += fake_core1_job() != NULL;
    }
    fake_core1_who(who);
    must(stub_holders <= scripts * (OPENFILES_FILES + OPENFILES_DIRS + 2), "scripts hold more files than they may");
    // "At the prompt" is core 0's own: only with a script running and a question open in the shell,
    // whatever core 1 has written (the stop rule, core/core1_stoprule.h, goes by it).
    must(!fake_core1_at_prompt() ||
         (script_host_running() && !job_now()->repl_quit && (stub_shell_question() || stub_shell_job())),
         "at the prompt with no prompt open, or with one that is to be left");
    // A stop from elsewhere at the prompt (repl_quit) is never taken back, whatever is typed after it.
    for (unsigned i = 0; i < SCRIPT_RUNS; i++) {
        fake_core1_who(i);
        must(!left_at[i] || !fake_core1_job() || fake_core1_stopping(), "a stop from elsewhere was taken back");
        left_at[i] = fake_core1_job() && ((job_now()->repl_quit && fake_core1_stopping()) || left_at[i]);
    }
    fake_core1_who(who);
}

// Core 1 is done with it, and the shell and the main loop go on as they do.
static void finish(void) {
    fake_core1_scribble_at_barriers(0);
    for (unsigned i = 0; i < SCRIPT_RUNS; i++) {
        fake_core1_who(i);
        fake_core1_end();
    }
    fake_core1_not_waiting = stub_net_waits = false;
    stub_piped_in = false;
    stub_room = 512;
    stub_card = stub_card ? stub_card : 1;
    for (int i = 0; i < 200 && (script_host_running() || stub_held()); i++) {
        if (stub_shell_question())
            stub_shell_answer(SHELL_EOF);
        stub_shell_step();
        script_host_poll(true);
        stub_pass_us(50000);
    }
    must(!script_host_running(), "a script that ended isn't collected");
    must(stub_held() == 0, "something of an ended script is still held");
    must(stub_holders == 0, "a file is still held");
    must(heap_tag_used(HEAP_LUA) == 0 && heap_tag_used(HEAP_HTTP) == 0 && heap_tag_used(HEAP_EDIT) == 0,
         "memory of an ended script is still held");
}

// A language with no gate of its own can't be started, by anybody (groups.md §5).
static void no_gate_no_start(void) {
    script_lang_t other = lua_lang;
    other.name = "other";
    uint32_t handle;
    must(script_host_start_bg(&other, "/f.lua", "cron 3", &(script_opts_t){0}, &(script_by_t){SCRIPT_BY_ROOTS_SCHEDULE, SHELL_UID_ROOT, "root"},
                              &handle) != NULL && !script_host_running(), "a language with no gate started");
}

// At an open prompt somebody else's stop ends the script, whatever core 1 says and whatever its
// owner types then: the prompt is no prompt any more for the stop rule, no line is handed over and
// the stop stays asked (docs/design/script-box.md §3).
static void a_stop_from_elsewhere_at_the_prompt(void) {
    stub_sh.login_uid = 1000;
    command("lua");
    if (!script_host_running())
        return;                         // (no room: the input's own start says more)
    for (int i = 0; i < 4; i++) {
        stub_shell_step();
        script_host_poll(true);
    }
    must(stub_shell_question() && fake_core1_at_prompt(), "an open prompt isn't one");
    uint32_t line = job_now()->repl_seq;
    fake_core1_kill();
    must(job_now()->repl_quit && fake_core1_stopping() && !fake_core1_at_prompt(), "a prompt to be left is still one");
    char typed[] = "print(1)";
    for (int i = 0; i < 6; i++) {
        if (i == 1 && stub_shell_question())
            stub_shell_answer(typed);
        fake_core1_line_done();         // core 1 says, each time, that no line is running
        stub_shell_step();
        script_host_poll(true);
        must(!script_host_running() || (fake_core1_stopping() && job_now()->repl_seq == line && !fake_core1_at_prompt()),
             "a line typed after a stop from elsewhere took the stop back");
    }
    fake_core1_end();
    for (int i = 0; i < 200 && script_host_running(); i++) {
        if (stub_shell_question())
            stub_shell_answer(SHELL_EOF);
        stub_shell_step();
        script_host_poll(true);
        stub_pass_us(50000);
    }
    must(!script_host_running(), "the stopped prompt isn't collected");
}

// One without a prompt: its command alone, a pipe before it or not, says so and starts nothing.
static void no_prompt_no_start(void) {
    script_lang_t other = lua_lang;
    other.release = other.name_chars = NULL;
    char name[] = "lua", opt[] = "-s", *argv[] = {name, opt};
    for (int i = 0; i < 4; i++) {
        stub_piped_in = i & 1;
        stub_failed = false;
        script_host_command(&stub_sh, 1 + i / 2, argv, &other);
        must(stub_failed && !script_host_running() && !stub_shell_question(), "a prompt that isn't there started");
    }
    stub_piped_in = false;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    in = data;
    in_left = size;
    memset(left_at, 0, sizeof(left_at));
    who = 0;
    stub_reset();
    card();
    fake_core1_reset(source);
    fake_core1_leave_garbage();
    stub_reboot = reboot;
    if (setjmp(rebooted)) {
        fake_core1_forget_request();
    } else {
        no_gate_no_start();
        no_prompt_no_start();
        a_stop_from_elsewhere_at_the_prompt();
        start(next());
        for (int i = 0; i < 400 && in_left; i++)
            step();
    }
    finish();
    return 0;
}
