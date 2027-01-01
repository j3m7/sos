// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/script/script_host.c: when a script's request is let go of, what one may ask when, and that a write of
// more than one piece stays with the file it made. The service is the real one, with tests/lua_service
// around it, as in fuzz/fuzz_lua_bridge.c. Built over the layer's card in memory and over ext4 (its twin).

#include <stdlib.h>
#include <string.h>

#include "core/core1.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "lua/lua_lang.h"
#include "lua_service/fake_core1.h"
#include "lua_service/service_stubs.h"
#include "script/script_bridge.h"
#include "script/script_host.h"
#include "script/script_hash.h"
#include "script/script_health.h"
#include "script/script_mem.h"
#include "script/script_opts.h"
#include "script/script_run.h"
#include "script/script_http_ask.h"
#include "test.h"
#include <setjmp.h>
#include <sys/wait.h>
#include <unistd.h>

static bool zeros(uint8_t *out, size_t n) {
    memset(out, 0, n);
    return true;
}

static void start(void) {
    char lua[] = "lua", e[] = "-e", x[] = "x", *argv[] = {lua, e, x};
    lua_command(&stub_sh, 3, argv);
    CHECK(script_host_running());
}

static void begin(void) {
    stub_reset();
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fake_core1_reset(zeros);
    start();
}

static void collect(void) {
    stub_room = 512;
    fake_core1_end();
    for (int i = 0; i < 20 && (script_host_running() || stub_held()); i++) {
        stub_shell_step();
        script_host_poll(true);
    }
    CHECK(!script_host_running());
    CHECK_EQ(stub_held(), 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);       // nothing is kept for a place without a script
}

#if SCRIPT_IN_PIECE
#define script_me fake_core1_told()     // the one that fake_core1_who() is about
#endif
static bool answered(void) { return script_ans.seq == script_req.seq; }

// --- the requests that take a while -------------------------------------------------------------------

static const uint8_t KINDS[] = {LR_HTTP_REQUEST, LR_SCAN, LR_RESOLVE, LR_PING};
#define NKINDS (sizeof(KINDS) / sizeof(KINDS[0]))

// One of them, not answered at once.
static void ask(uint8_t kind) {
    static uint8_t data[SCRIPT_REQ_DATA];
    size_t len = 0;
    uint32_t offset = 1;
    if (kind == LR_HTTP_REQUEST) {
        http_opts_t o = {.method = "GET", .url = "https://example.org/"};
        len = script_http_pack(data, sizeof(data), &o);
        stub_http_step = 0;             // connecting
    }
    stub_net_waits = true;
    fake_core1_ask(kind, "example.org", offset, 7, data, (uint32_t)len);
}

static bool held(uint8_t kind) {
    return kind == LR_HTTP_REQUEST ? stub_http_open() : stub_net_busy() > 0;
}

static unsigned starts(uint8_t kind) {
    return kind == LR_HTTP_REQUEST ? stub_http_starts : stub_net_starts;
}

// Whose a request is: the starter's, as core 0 has it.
TEST(roots_requests) {
    for (int root = 0; root < 2; root++) {
        begin();
        collect();
        stub_sh.login_uid = root ? 0 : 1000;
        start();
        ask(LR_HTTP_REQUEST);
        script_host_poll(true);
        CHECK(stub_http_starts == 1 && stub_http_root == root);
        collect();
    }
}

TEST(one_taken_back_is_let_go_of) {
    for (size_t k = 0; k < NKINDS; k++) {
        begin();
        ask(KINDS[k]);
        script_host_poll(true);
        CHECK(held(KINDS[k]) && !answered());
        fake_core1_unask();
        script_host_poll(true);
        CHECK(!held(KINDS[k]));
        script_host_poll(true);         // again: nothing to let go of
        CHECK(!held(KINDS[k]));
        collect();
    }
}

TEST(one_with_another_in_its_place_is_let_go_of) {
    for (size_t k = 0; k < NKINDS; k++) {
        for (size_t other = 0; other <= NKINDS; other++) {
            if (other == k)
                continue;               // (its own kind: below)
            begin();
            ask(KINDS[k]);
            script_host_poll(true);
            CHECK(held(KINDS[k]));
            if (other == NKINDS)
                fake_core1_ask(LR_TIME, "", 0, 0, NULL, 0);
            else
                ask(KINDS[other]);
            script_host_poll(true);
            CHECK(!held(KINDS[k]));
            collect();
        }
    }
}

TEST(one_of_a_script_that_is_over_is_let_go_of) {
    for (int cut = 0; cut < 2; cut++) {
        for (size_t k = 0; k < NKINDS; k++) {
            begin();
            stub_room = 0;              // its output waits, and the script with it
            fake_core1_print(100);
            ask(KINDS[k]);
            script_host_poll(true);
            CHECK(held(KINDS[k]));
            if (cut)
                fake_core1_cut("stopped: core 1 was reset");
            else
                fake_core1_end();
            script_host_poll(true);
            CHECK(script_host_running() && !held(KINDS[k]));
            collect();
        }
    }
}

TEST(a_stop_answers_one) {
    for (size_t k = 0; k < NKINDS; k++) {
        begin();
        ask(KINDS[k]);
        script_host_poll(true);
        CHECK(held(KINDS[k]));
        fake_core1_stop(true);
        script_host_poll(true);
        CHECK(answered() && script_ans.result < 0 && !strcmp(script_ans.error, "interrupted"));
        CHECK(!held(KINDS[k]));
        collect();
    }
}

TEST(a_response_being_read_stays) {
    begin();
    ask(LR_HTTP_REQUEST);
    stub_http_step = 2;                 // its headers are in
    script_host_poll(true);
    CHECK(answered() && stub_http_open() == 1);
    fake_core1_ask(LR_TIME, "", 0, 0, NULL, 0);
    script_host_poll(true);
    CHECK(answered() && stub_http_open() == 1);
    fake_core1_ask(LR_HTTP_CLOSE, "", 0, 0, NULL, 0);
    script_host_poll(true);
    CHECK(answered() && stub_http_open() == 0);
    collect();
}

// --- how soon the next one starts ---------------------------------------------------------------------

TEST(the_next_one_waits_after_one_given_up) {
    for (size_t k = 1; k < NKINDS; k++) {
        for (int back = 0; back < 2; back++) {
            begin();
            ask(KINDS[k]);
            script_host_poll(true);
            CHECK_EQ(starts(KINDS[k]), 1);
            if (back) {
                fake_core1_unask();
                script_host_poll(true);
            }
            ask(KINDS[k]);
            for (int i = 0; i < 4; i++) {
                script_host_poll(true);
                CHECK_EQ(starts(KINDS[k]), 1);
                CHECK(!held(KINDS[k]) && !answered());
                stub_pass_us(1000000);
            }
            fake_core1_ask(LR_TIME, "", 0, 0, NULL, 0);     // the others don't wait
            script_host_poll(true);
            CHECK(answered());
            ask(KINDS[k]);
            stub_pass_us(1100000);
            script_host_poll(true);
            CHECK_EQ(starts(KINDS[k]), 2);
            CHECK(held(KINDS[k]));
            collect();
        }
    }
}

TEST(the_next_one_starts_at_once_after_an_answer_or_a_stop) {
    for (size_t k = 1; k < NKINDS; k++) {
        begin();
        ask(KINDS[k]);
        script_host_poll(true);
        stub_net_waits = false;
        stub_http_step = 1;             // failed: an answer too
        script_host_poll(true);
        CHECK(answered());
        ask(KINDS[k]);
        script_host_poll(true);
        CHECK_EQ(starts(KINDS[k]), 2);
        fake_core1_stop(true);                   // Ctrl-C at the prompt, which goes on
        script_host_poll(true);
        CHECK(answered() && !held(KINDS[k]));
        fake_core1_stop(false);
        ask(KINDS[k]);
        script_host_poll(true);
        CHECK_EQ(starts(KINDS[k]), 3);
        collect();
    }
}

// However the last script ended, and whatever it gave up.
TEST(the_next_script_starts_at_once) {
    for (size_t k = 1; k < NKINDS; k++) {
        for (int how = 0; how < 4; how++) {
            begin();
            ask(KINDS[k]);
            script_host_poll(true);
            switch (how) {
            case 0: break;                                              // ends in the middle
            case 1: fake_core1_cut("stopped: core 1 was reset"); break;
            case 2: stub_shell_cancel(); script_host_poll(true); break;  // Ctrl-C
            default: fake_core1_unask(); script_host_poll(true); break;
            }
            collect();
            start();
            ask(KINDS[k]);
            script_host_poll(true);
            CHECK_EQ(starts(KINDS[k]), 2);
            CHECK(held(KINDS[k]));
            collect();
        }
    }
}

// --- a write of more than one piece -------------------------------------------------------------------

// One request about files, answered in one pass. `data`: LR_WRITE's piece, or LR_RENAME's target.
static bool file_ask(uint8_t kind, const char *path, uint32_t offset, const char *data) {
    size_t len = data ? strlen(data) + (kind == LR_RENAME) : 0;
    fake_core1_ask(kind, path, offset, 0, data, (uint32_t)len);
    script_host_poll(true);
    CHECK(answered());
    return script_ans.result >= 0;
}

static void a_dir(const char *path) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, 0777), FS_OK);
}

static void a_file(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, 1000, 1000), FS_OK);    // the script's own (stub_sh's user)
}

static bool holds(const char *path, const char *text) {
    char got[64];
    size_t n = 0;
    fs_file_t f;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) != FS_OK)
        return false;
    CHECK_EQ(fs_read(&f, got, sizeof(got), &n), FS_OK);
    fs_close(&f);
    return n == strlen(text) && !memcmp(got, text, n);
}

static bool absent(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_NOENT;
}

// The two writes that make a file: a download's and a copy's.
static const uint32_t MAKES[] = {LR_WRITE_NEW, LR_WRITE_FIRST};

// A script's first piece is in /a/b/f.part. Then /a is renamed to /moved and made again, with another
// file at the same path (`other`), or none.
static void moved_under_a_write(uint32_t make, bool other) {
    begin();
    a_dir("/a");
    a_dir("/a/b");
    CHECK(file_ask(LR_WRITE, "/a/b/f.part", make, "one "));
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/a", "/moved", 0), FS_OK);
    a_dir("/a");
    a_dir("/a/b");
    if (other)
        a_file("/a/b/f.part", "other");
}

TEST(a_continuation_is_for_the_file_the_write_made) {
    for (size_t m = 0; m < 2; m++) {
        for (int other = 0; other < 2; other++) {
            moved_under_a_write(MAKES[m], other);
            CHECK(!file_ask(LR_WRITE, "/a/b/f.part", LR_WRITE_MORE, "two"));
            CHECK(other ? holds("/a/b/f.part", "other") : absent("/a/b/f.part"));
            CHECK(holds("/moved/b/f.part", "one "));
            collect();
        }
    }
}

TEST(a_download_puts_in_place_the_file_it_made) {
    for (int other = 0; other < 2; other++) {
        moved_under_a_write(LR_WRITE_NEW, other);
        a_file("/a/b/f", "old");
        CHECK(!file_ask(LR_RENAME, "/a/b/f.part", 0, "/a/b/f"));
        CHECK(!strcmp(script_ans.error, other ? "another file is in the temporary file's place"
                                              : "the temporary file is gone"));
        CHECK(holds("/a/b/f", "old"));
        CHECK(other ? holds("/a/b/f.part", "other") : absent("/a/b/f.part"));
        CHECK(holds("/moved/b/f.part", "one "));
        collect();
    }
}

TEST(a_failed_write_removes_the_file_it_made) {
    for (size_t m = 0; m < 2; m++) {
        moved_under_a_write(MAKES[m], true);
        CHECK(!file_ask(LR_REMOVE, "/a/b/f.part", 0, NULL));
        CHECK(holds("/a/b/f.part", "other"));
        CHECK(holds("/moved/b/f.part", "one "));
        collect();
    }
}

// The file is the same one once its directory has its name again, or when it is named where it went.
TEST(a_write_goes_on_with_its_file) {
    for (size_t m = 0; m < 2; m++) {
        moved_under_a_write(MAKES[m], false);
        CHECK_EQ(fs_remove(&FS_SYSTEM, "/a/b"), FS_OK);
        CHECK_EQ(fs_remove(&FS_SYSTEM, "/a"), FS_OK);
        CHECK_EQ(fs_rename(&FS_SYSTEM, "/moved", "/a", 0), FS_OK);
        CHECK(file_ask(LR_WRITE, "/a/b/f.part", LR_WRITE_MORE, "two"));
        CHECK(holds("/a/b/f.part", "one two"));
        CHECK(file_ask(LR_RENAME, "/a/b/f.part", 0, "/a/b/f"));
        CHECK(holds("/a/b/f", "one two") && absent("/a/b/f.part"));
        CHECK(file_ask(LR_WRITE, "/a/b/g", MAKES[m], "three"));
        CHECK(file_ask(LR_REMOVE, "/a/b/g", 0, NULL));
        CHECK(absent("/a/b/g"));
        collect();
    }
}

// --- the rest -----------------------------------------------------------------------------------------

// How a script that failed leaves its line: an error of its own came after all it printed; one that was killed
// or cut off had more to print.
TEST(a_failed_scripts_output_is_whole_unless_it_was_stopped) {
    for (int how = 0; how < 3; how++) {
        begin();
        stub_failed = stub_failed_whole = false;
        if (how == 1)
            fake_core1_kill();
        if (how == 2) {
            fake_core1_cut("stopped: core 1 was reset");
        } else {
            script_left.ok = false;
            snprintf(script_left.error, sizeof(script_left.error), "x:1: an error");
            fake_core1_end();
        }
        stub_room = 512;
        for (int i = 0; i < 20 && script_host_running(); i++)
            stub_shell_step();
        CHECK_EQ(stub_failed_whole, how == 0);
        CHECK(stub_failed);
        collect();
    }
}

TEST(a_time_sync_needs_the_scripts_session) {
    begin();
    stub_shell_gone();
    fake_core1_ask(LR_TIMESYNC, "", 0, 0, NULL, 0);
    script_host_poll(true);
    CHECK(answered() && script_ans.result < 0);
    CHECK_EQ(stub_syncs, 0);
    collect();
    start();
    fake_core1_ask(LR_TIMESYNC, "", 0, 0, NULL, 0);
    script_host_poll(true);
    CHECK(answered() && script_ans.result >= 0);
    CHECK_EQ(stub_syncs, 1);
    collect();
}

TEST(a_questions_prompt_is_one_line) {
    begin();
    static const char prompt[] = "na\nme\t: ";
    fake_core1_ask(LR_INPUT, "", 0, 0, prompt, sizeof(prompt));
    stub_shell_step();
    CHECK(stub_shell_question());
    CHECK(!strcmp(stub_asked, "na.me\t: "));      // (a tab stays)
    stub_shell_answer(SHELL_EOF);
    collect();
}

// As a part of `a && b &` (shell_part_asks()) it asks, though its output isn't the terminal's; in a shell script's
// line and in a pipe it can't.
TEST(a_part_of_a_background_list_may_ask) {
    static const char prompt[] = "name: ";
    static pipe_stage_t stage;
    for (int i = 0; i < 4; i++) {           // as a part; a script's line; before a filter; into a file
        shell_sub_t line = {.asks = i != 1};
        begin();
        stub_piped_out = true;
        stub_sh.job.route = &line;
        stub_sh.job.pipe.first = i == 2 ? &stage : NULL;
        stub_sh.job.pipe.to_file = i == 3;
        fake_core1_ask(LR_INPUT, "", 0, 0, prompt, sizeof(prompt));
        stub_shell_step();
        if (i) {
            CHECK(!stub_shell_question() && answered() && strstr((const char *)script_ans.error, "nobody to ask"));
        } else {
            CHECK(stub_shell_question());
            CHECK(!strcmp(stub_asked, prompt));
            stub_shell_answer(SHELL_EOF);
        }
        stub_sh.job.route = NULL;
        stub_sh.job.pipe.first = NULL;
        stub_sh.job.pipe.to_file = false;
        stub_piped_out = false;
        collect();
    }
}

// sos.screen in a script that cron runs, or a command given to ssh: nobody's terminal, so none opens.
TEST(no_screen_without_a_terminal) {
    static const shell_io_t unattended = {.name = "cron", .unattended = true};
    for (int i = 0; i < 2; i++) {
        begin();
        if (i)
            stub_sh.io = &unattended;
        fake_core1_ask(LR_SCREEN, "", SOS_CALL_SCREEN_OPEN, 0, NULL, 0);
        stub_shell_step();
        CHECK_EQ(answered(), i);        // at a terminal: once the screen is there
        CHECK(!i || !strcmp((const char *)script_ans.error, "no screen: the script has no terminal"));
        collect();
    }
}

// What others see of a script's row: its file's name, without the directories and the arguments. A path that is cut
// before its last part gives no name, and not a directory's.
TEST(the_name_in_a_scripts_row) {
#define D50 "private-private-private-private-private-private-xx"
    static const struct { const char *path; int at, len; } S[] = {
        {"/d/f.lua", 3, 5}, {"/" D50 "/f.lua", 52, 5}, {"/" D50 "/" D50 "/f.lua", 95, 0},
    };
    begin();
    collect();
    CHECK(fs_mkdir(&FS_SYSTEM, "/d") == FS_OK && fs_mkdir(&FS_SYSTEM, "/" D50) == FS_OK &&
          fs_mkdir(&FS_SYSTEM, "/" D50 "/" D50) == FS_OK);
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        char lua[] = "lua", path[128], word[] = "secret", *argv[] = {lua, path, word, NULL};
        snprintf(path, sizeof path, "%s", S[i].path);
        CHECK_EQ(fs_mem_put(path, "x", 1), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, 0777), FS_OK);
        lua_command(&stub_sh, 3, argv);
        core1_row_t r = {0};
        CHECK(fake_core1_row(&r) && strstr(r.what, " secret") && r.name_at == S[i].at && r.name_len == S[i].len);
        collect();
    }
}

static const script_by_t ANN = {SCRIPT_BY_USERS_ENTRY, 1000, "ann"}, ROOTS = {SCRIPT_BY_ROOTS_SCHEDULE, SHELL_UID_ROOT, "root"};

// `ps`: a script's own part of its row.
TEST(a_scripts_row) {
    begin();
    core1_row_t r = {.state = CORE1_ROW_RUNS};
    CHECK(fake_core1_row(&r) && r.shell == &stub_sh && r.line && !r.cron && r.state == CORE1_ROW_RUNS);
    CHECK(r.mem_bytes && !r.used_bytes && !strcmp(r.what, "lua -e x"));
    fake_core1_uses(5000, 7000);
    CHECK(fake_core1_row(&r) && r.used_bytes == 5000);
    fake_core1_uses(0xffffffff, 7000);
    CHECK(fake_core1_row(&r) && r.used_bytes == r.mem_bytes);
    stub_used_most = (meter_memory_t){0};
    CHECK(!r.name_at && r.name_len == 6);                       // others see "lua -e", not the code
    static const char prompt[] = "name: ";
    fake_core1_ask(LR_INPUT, "", 0, 0, prompt, sizeof(prompt));
    stub_shell_step();
    CHECK(fake_core1_row(&r) && r.state == CORE1_ROW_ASKS);
    r.state = CORE1_ROW_STOPPING;       // that comes first
    CHECK(fake_core1_row(&r) && r.state == CORE1_ROW_STOPPING);
    stub_shell_answer(SHELL_EOF);
    collect();
    CHECK(stub_used_most.most == 7000 && stub_used_most.given == r.mem_bytes && !strcmp(stub_used_most.name, "lua -e"));
    CHECK(!stub_used_most.heap && !stub_used_most.stack);
    start();                            // the next one has said nothing
    CHECK(fake_core1_row(&r) && !r.used_bytes);
    stub_used_most = (meter_memory_t){0};
    collect();
    CHECK(!stub_used_most.most);
    start();                            // Ctrl-C: said while its line is there, and not once more to whoever has the number then
    fake_core1_uses(300, 400);
    stub_shell_cancel();
    CHECK_EQ(stub_used_most.most, 400);
    stub_used_most = (meter_memory_t){0};
    collect();
    CHECK(!stub_used_most.most);

    uint32_t handle;                    // cron's: no shell
    CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
    CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, &ANN, &handle));
    r = (core1_row_t){0};
    CHECK(fake_core1_row(&r) && r.cron && !r.shell && !r.line && r.uid == 1000 && !strcmp(r.user, "ann"));
    CHECK(!strcmp(r.what, "/f.lua") && r.name_at == 1 && r.name_len == 5);
    collect();
    start();                            // the next one isn't cron's
    CHECK(fake_core1_row(&r) && !r.cron && r.shell == &stub_sh);
    collect();
}

// A start with no shell names whose it is, and what was never set is no one's: not root's, and not "nobody"'s.
TEST(a_start_without_a_shell_says_whose_it_is) {
    begin();
    collect();
    CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
    static const script_by_t no[] = {
        {0}, {SCRIPT_BY_NOBODY, 0, "root"}, {SCRIPT_BY_NOBODY, 1000, "ann"}, {SCRIPT_BY_USERS_ENTRY, 0, "root"},
        {SCRIPT_BY_USERS_ENTRY, SHELL_UID_NOBODY, "nobody"}, {SCRIPT_BY_USERS_ENTRY, 1009, "gone"},
        {SCRIPT_BY_ROOTS_SCHEDULE, 1000, "ann"}, {SCRIPT_BY_ROOTS_SCHEDULE, SHELL_UID_NOBODY, ""}, {SCRIPT_BY_BOOT, 1000, "ann"},
        {99, 0, "root"},
    };
    const unsigned before = fake_core1_starts;
    uint32_t handle = 77;
    for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        const char *why = script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, &no[i], &handle);
        CHECK(why && strstr(why, "nobody who may") && handle == 77 && !script_host_running());
    }
    CHECK_EQ(fake_core1_starts, before);
}

// The boot script, root's task, and a `lua` line in an `sh` script of root's schedule run with nobody at them: the script's own
// file must be root's alone, also if that changes after the start. A user's task and a script typed by hand needn't be.
static void root_types(char *path) {
    char lua[] = "lua", *argv[] = {lua, path};
    stub_sh.login_uid = 0;
    stub_failed = false;
    lua_command(&stub_sh, 2, argv);
}

static void roots_dir(const char *path) {
    if (path[1])
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, 0755), FS_OK);
}

static const char *reads_itself(void) {
    fake_core1_ask(LR_READ, "/f.lua", 0, 0, NULL, 0);
    script_req.what_for = SCRIPT_READ_TO_RUN;
    script_host_poll(true);
    CHECK(answered());
    return script_ans.result < 0 ? script_ans.error : NULL;
}

// The boot, which comes once in a process: one for each way its script can be. Before anything else has run.
#define AUTORUN "/var/lua/autorun.lua"
static void boot(int how) {
    stub_reset();
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fake_core1_reset(zeros);
    roots_dir("/"), roots_dir("/var"), roots_dir("/var/lua");
    if (how != 1) {
        CHECK_EQ(fs_mem_put(AUTORUN, "x", 1), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, AUTORUN, how == 2 ? 1000 : 0, 0), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, AUTORUN, how == 4 ? 0644 : 0755), FS_OK);
    }
    if (how == 3)
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/lua", 0775), FS_OK);
    char todo[SCRIPT_BOOT_TODO] = "";
    if (how == 2 || how == 3) {                     // it or its directory can't be looked at: no chown or chmod is the answer
        fs_mem_fail(FS_MEM_STAT, (unsigned)how, FS_IO);
        const char *why = script_host_boot_refused(todo, sizeof(todo));
        fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
        CHECK(why && strstr(why, "can't be looked at") && !strcmp(todo, "look for the card's errors in the log ('dmesg')"));
    }
    CHECK(!!script_host_boot_refused(todo, sizeof(todo)) == (how > 1));
    for (int i = 0; i < 3; i++)
        script_host_poll(true), stub_pass_us(2000000);
    CHECK(script_host_running() == !how);
    CHECK(!!strstr(stub_log_end, "not started") == (how > 1));
    CHECK(how != 2 || strstr(stub_log_end, "lua: " AUTORUN " not started: it isn't root's, or group or others can write it\n"
                                           "lua: first 'chown root' and 'chmod go-w' " AUTORUN "\n"));
    CHECK(how != 3 || strstr(stub_log_end, "not started: it is in a directory that isn't root's alone\n"
                                           "lua: first 'chown root' and 'chmod go-w' /var/lua\n"));
    CHECK(how != 4 || strstr(stub_log_end, "not started: it isn't marked to run\nlua: first look at it and at what it loads, then 'chmod +x' it\n"));
    if (!how) {
        fake_core1_ask(LR_READ, AUTORUN, 0, 0, NULL, 0);
        script_req.what_for = SCRIPT_READ_TO_RUN;
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, AUTORUN, 0777), FS_OK);        // since it was looked at
        script_host_poll(true);
        CHECK(script_ans.result < 0 && strstr(script_ans.error, "isn't root's"));
    }
}

TEST(the_boot_script_is_roots_alone) {
    // As it should be, none there, somebody's, in a directory of a group's, switched off (`sd adopt`, owners.c).
    for (int how = 0; how < 5; how++) {
        fflush(NULL);
        pid_t child = fork();
        if (!child) {
            int before = test_failures;
            boot(how);
            fflush(NULL);
            _exit(test_failures != before);
        }
        int status = 1;
        CHECK(child > 0 && waitpid(child, &status, 0) == child);
        CHECK_EQ(status, 0);
    }
}

TEST(what_runs_unattended_as_root_is_roots_alone) {
    begin();
    collect();
    roots_dir("/");
    char line[] = "/f.lua";
    for (int who = 0; who < 4; who++) {             // root's task, ann's, a line of root's `sh` script, root's own shell
        for (int open = 0; open < 2; open++) {
            CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
            CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/f.lua", 0, 0), FS_OK);
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0755), FS_OK);
            uint32_t handle;
            stub_runner = who == 2;
            if (who < 2)
                CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, who ? &ANN : &ROOTS, &handle));
            else
                root_types(line);
            CHECK(script_host_running());
            if (open)
                CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
            const char *no = reads_itself();
            CHECK(!!no == (open && (who == 0 || who == 2)));
            CHECK(!no || strstr(no, "isn't root's, or group or others can write it"));
            collect();
            stub_runner = false;
        }
    }
    stub_runner = true;                             // refused by the schedule before it starts
    stub_refuses = "/f.lua";
    const unsigned before = fake_core1_starts;
    root_types(line);
    CHECK(fake_core1_starts == before && stub_failed && !script_host_running());
    stub_runner = false;
    stub_refuses = NULL;
}

// `kill`: the script is asked to stop, and its shell says who did it.
TEST(a_killed_script) {
    begin();
    CHECK(!fake_core1_stopping());
    fake_core1_kill();
    CHECK(fake_core1_stopping() && !script_job.repl_quit);
    collect();
    CHECK(!script_host_running());
}

// --- several at once ------------------------------------------------------------------------------------

#define SEVERAL (SCRIPT_RUNS >= 4)      // the Pico 2 W has one at a time

static const char *start_task(uint16_t uid, const char *name, uint32_t *handle) {
    CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
    return script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, &(script_by_t){SCRIPT_BY_USERS_ENTRY, uid, name}, handle);
}

static const char *start_task_of(const script_by_t *by, uint32_t *handle) {
    return script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, by, handle);
}

static size_t sram = 400 * 1024;        // the fake heap's figure (weak in heaptag.c)
extern bool fake_core1_stack;
size_t heap_free(void) { return sram - (fake_core1_stack ? 12 * 1024 : 0); }
size_t heap_largest_free(void) { return heap_free(); }

static void end_all(void) {
    for (unsigned i = 0; i < SCRIPT_RUNS; i++) {
        fake_core1_who(i);
        fake_core1_end();
    }
    collect();
}

// --- whose rights a script has (permissions.md §8) ---

// One request of the current script: NULL, or what core 0 says against it.
static const char *asks(uint8_t type, const char *path, uint32_t offset, const char *data) {
    fake_core1_ask(type, path, offset, 0, data, data ? (uint32_t)strlen(data) : 0);
    script_host_poll(true);
    CHECK(answered());
    return script_ans.result < 0 ? script_ans.error : NULL;
}

static void put_file(const char *path, uint16_t uid, uint16_t mode) {
    CHECK_EQ(fs_mem_put(path, "x", 1), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, uid, uid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, mode), FS_OK);
}

// What each has of root's: a file only root reads, one only root changes, the log and a restart.
static void has_rights(bool root, bool own) {
    const char *no = asks(LR_READ, "/roots", 0, NULL);
    CHECK(root ? !no : no && strstr(no, "permission denied"));
    no = asks(LR_WRITE, "/roots", LR_WRITE_FIRST, "y");
    CHECK(root ? !no : no && strstr(no, "permission denied"));
    CHECK(!asks(LR_READ, "/anns", 0, NULL) == (root || own));
    no = asks(LR_INFO, "", LH_DMESG, NULL);
    CHECK(!no == root || (root && !strstr(no, "not allowed")));
    stub_no_restart = "not now";                // who may restart the board hears this instead
    no = asks(LR_REBOOT, "", 0, "");
    CHECK(no && !strcmp(no, root ? "not now" : "not allowed: only a script of root's may reboot"));
    stub_no_restart = NULL;
    fs_stat_t st;
    no = asks(LR_WRITE, "/open/new", LR_WRITE_NEW, "z");
    CHECK(!no && fs_stat(&FS_SYSTEM, "/open/new", &st) == FS_OK);
    CHECK_EQ(st.uid, root ? 0 : own ? 1000 : FS_UID_NOBODY);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/open/new"), FS_OK);
}

static void rights_card(void) {
    begin();
    collect();
    roots_dir("/"), roots_dir("/open");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/open", 01777), FS_OK);
    put_file("/f.lua", 0, 0755);
    put_file("/roots", 0, 0600);
    put_file("/anns", 1000, 0600);
}

TEST(a_script_has_its_starters_rights) {
    rights_card();
    static char file[] = "/f.lua";
    for (int round = 0; round < 2; round++)             // in turns, each in the place of the one before
        for (int who = 0; who < 7; who++) {
            uint32_t handle;
            stub_sh.login_uid = 1000;
            stub_sh.job.elevated = 0;
            char lua[] = "lua", bg[] = "-b", *argv[] = {lua, file}, *bg_argv[] = {lua, bg, file};
            switch (who) {
            case 0: root_types(file); break;
            case 1: lua_command(&stub_sh, 2, argv); break;
            case 2: stub_sh.job.elevated = SHELL_ELEVATED; lua_command(&stub_sh, 2, argv); break;     // ann's sudo
            case 3: CHECK(!script_host_start_bg(&lua_lang, file, "cron 3", &(script_opts_t){0}, &ROOTS, &handle)); break;
            case 4: CHECK(!script_host_start_bg(&lua_lang, file, "cron 3", &(script_opts_t){0}, &ANN, &handle)); break;
            case 5: stub_sh.login_uid = SHELL_UID_NOBODY; lua_command(&stub_sh, 2, argv); break;
            case 6: stub_sh.job.elevated = SHELL_ELEVATED; lua_command(&stub_sh, 3, bg_argv); break;
            }
            CHECK(script_host_running());
            stub_sh.job.elevated = 0;                   // the line's: what has started keeps what it has
            core1_row_t r = {0};
            const bool root = who % 3 == 0 || who == 2;
            CHECK(fake_core1_row(&r) && r.uid == (root ? 0 : who == 5 ? SHELL_UID_NOBODY : 1000));
            CHECK(!strcmp(fake_core1_job()->home, root ? "/root" : who == 5 ? "" : "/home/ann"));
            CHECK(!strcmp(fake_core1_job()->cwd, who == 3 ? "/root" : who == 4 ? "/home/ann" : "/"));
            has_rights(root, who == 1 || who == 4);
            CHECK(!script_host_stop_user(0) && !script_host_stop_user(SHELL_UID_NOBODY) && !fake_core1_stopping());
            collect();
        }
}

// The user is deleted while their task runs: it goes on with nobody's rights, never more, and none of theirs start again.
TEST(a_deleted_users_script_is_nobodys) {
    rights_card();
    uint32_t handle;
    CHECK(!start_task_of(&ANN, &handle));
    has_rights(false, true);
    stub_user_deleted(1000);
    has_rights(false, false);
    if (SEVERAL) {                                      // one of root's beside it changes nothing for it
        CHECK(!start_task_of(&ROOTS, &handle));
        has_rights(true, false);
        fake_core1_who(0);
        has_rights(false, false);
    }
    end_all();
    const char *why = start_task_of(&ANN, &handle);
    CHECK(why && strstr(why, "no credential record"));
    CHECK(!script_host_running());
}

// What a script of root's asked for as it ended, or was cut, isn't done for the next one in its place.
TEST(a_request_left_by_roots_script_is_nobodys) {
    for (int cut = 0; cut < 2; cut++) {
        rights_card();
        uint32_t handle;
        CHECK(!start_task_of(&ROOTS, &handle));
        const unsigned place = fake_core1_current();
        fake_core1_ask(LR_WRITE, "/left", LR_WRITE_FIRST, 0, "y", 1);
        if (cut)
            fake_core1_cut("stopped: core 1 was reset");
        else
            fake_core1_end();
        for (int i = 0; i < 20 && script_host_running(); i++)
            script_host_poll(true);
        CHECK(!script_host_running());
        fs_stat_t st;
        if (fs_stat(&FS_SYSTEM, "/left", &st) == FS_OK)         // done as root's own while it ended: that is no leftover
            CHECK_EQ(fs_remove(&FS_SYSTEM, "/left"), FS_OK);
        CHECK(!start_task_of(&ANN, &handle));
        CHECK_EQ(fake_core1_current(), place);
        for (int i = 0; i < 3; i++)
            script_host_poll(true);
        CHECK_EQ(fs_stat(&FS_SYSTEM, "/left", &st), FS_NOENT);
        has_rights(false, true);
        collect();
    }
}

// Root's prompt shows that it is root's, and a session that is dropped takes it along; `sudo lua`'s too.
TEST(roots_prompt_shows_it_and_ends_with_its_session) {
    for (int who = 0; who < 3; who++) {                 // ann, root, ann's sudo
        begin();
        collect();
        stub_sh.login_uid = who == 1 ? 0 : 1000;
        stub_sh.job.elevated = who == 2 ? SHELL_ELEVATED : 0;
        char lua[] = "lua", *argv[] = {lua}, line[] = "x = 1";
        lua_command(&stub_sh, 1, argv);
        stub_sh.job.elevated = 0;
        CHECK(stub_shell_question() && !strcmp(stub_asked, who ? "# " : "> "));
        stub_shell_answer(line);
        stub_shell_step();
        CHECK(!stub_shell_question() && !strcmp((const char *)fake_core1_job()->repl_line, "x = 1"));
        stub_shell_gone();
        script_host_poll(true);
        CHECK(fake_core1_stopping() || fake_core1_job()->repl_quit);
        fake_core1_end();
        for (int i = 0; i < 4; i++)
            script_host_poll(true);
        CHECK(!script_host_running());
    }
}

// A statement that goes on has the language's own text in front of its next line, root's too; Ctrl-C drops it.
TEST(a_prompts_further_lines_are_shown_as_the_languages) {
    static const char *const more[] = {">> ", "... "};
    for (int i = 0; i < 2; i++) {
        begin();
        collect();
        stub_sh.login_uid = i ? 0 : 1000;
        script_lang_t l = lua_lang;
        l.more = i ? more[i] : l.more;
        char lua[] = "lua", *argv[] = {lua}, line[] = "if x";
        script_host_command(&stub_sh, 1, argv, &l);
        stub_shell_answer(line);
        stub_shell_step();
        script_left.repl_incomplete = true;         // (fake_core1_line_done() would draw it)
        script_left.repl_done = fake_core1_job()->repl_seq;
        stub_shell_step();
        CHECK(stub_shell_question() && !strcmp(stub_asked, more[i]));
        stub_shell_answer(NULL);
        CHECK(stub_shell_question() && !strcmp(stub_asked, i ? "# " : "> "));
        end_all();
    }
}

// What root's script changes in the system's directories is in the log, as what root's commands change: the first path, and
// once that there are more. Nothing of other places, and nothing of another user's script.
TEST(the_log_has_what_roots_script_changes) {
    static const script_by_t *const by[] = {&ROOTS, &ANN};
    for (int who = 0; who < 2; who++) {
        rights_card();
        roots_dir("/var"), roots_dir("/var/conf");
        uint32_t handle;
        CHECK(!start_task_of(by[who], &handle));
        (void)asks(LR_WRITE, "/open/a", LR_WRITE_FIRST, "y");
        CHECK_EQ(stub_changes, 0);
        (void)asks(LR_WRITE, "/var/conf/a", LR_WRITE_FIRST, "y");
        CHECK_EQ(stub_changes, who ? 0 : 1);
        CHECK(who || !strcmp(stub_change, "none 0: cron 3: asks to change /var/conf/a"));
        (void)asks(LR_WRITE, "/var/conf/a", LR_WRITE_MORE, "y");
        CHECK_EQ(stub_changes, who ? 0 : 1);
        fake_core1_ask(LR_FILES, "", 0, 0, "/var/conf/b", 11);
        script_req.call = (script_call_t){.number = SOS_CALL_UNLINK};
        script_host_poll(true);
        CHECK_EQ(stub_changes, who ? 0 : 2);
        CHECK(who || !strcmp(stub_change, "none 0: cron 3: asks to change more protected paths: /var/conf/b"));
        (void)asks(LR_WRITE, "/var/conf/c", LR_WRITE_FIRST, "y");
        CHECK_EQ(stub_changes, who ? 0 : 2);
        collect();
    }
}

TEST(as_many_as_there_are_places) {
    begin();
    uint32_t handle[SCRIPT_RUNS];
    for (unsigned i = 1; i < SCRIPT_RUNS; i++)
        CHECK(!start_task(1000, "ann", &handle[i]) && fake_core1_current() == i);
    uint32_t more = 0;
    CHECK(start_task(1000, "ann", &more) && !more);
    for (unsigned i = 1; i < SCRIPT_RUNS; i++) {
        CHECK_EQ(script_host_bg_state(handle[i]), SCRIPT_BG_RUNNING);
        for (unsigned k = 1; k < i; k++)
            CHECK(handle[k] != handle[i]);
    }
    if (SEVERAL) {                      // one ends, badly, and another has its place; each is known by its number
        fake_core1_who(2);
        script_left.ok = false;
        fake_core1_cut("stopped: core 1 was reset");
        script_host_poll(true);
        for (unsigned i = 0; i < SCRIPT_RUNS; i++) {    // the others hear nothing of it
            fake_core1_who(i);
            CHECK(i == 2 || !script_left.error[0]);
        }
        script_host_poll(true);
        CHECK_EQ(script_host_bg_state(handle[2]), SCRIPT_BG_FAILED);
        CHECK(!start_task(1000, "ann", &more) && fake_core1_current() == 2);
        CHECK_EQ(script_host_bg_state(handle[2]), SCRIPT_BG_FAILED);
        CHECK_EQ(script_host_bg_state(more), SCRIPT_BG_RUNNING);
        CHECK_EQ(script_host_bg_state(handle[1]), SCRIPT_BG_RUNNING);
    }
    end_all();
}

// `-f`: a stack in SRAM or no start, for a second script as for the first, and what was taken for it is given back.
TEST(a_fast_stack_or_no_start) {
    begin();
    static uint64_t region[3 * 1024 * 1024 / sizeof(uint64_t)];
    psheap_reset_for_test();
    CHECK(psheap_init(region, sizeof(region)));
    CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
    const script_opts_t slow_too = {.limit = 256 * 1024}, fast = {.limit = 256 * 1024, .fast = true};
    const script_opts_t fast_in_sram = {.sram = true, .limit = 16 * 1024, .fast = true};
    uint32_t h = 0;
    CHECK((script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &fast, &ANN, &h) == NULL) == SEVERAL);     // there is room
    size_t before = heap_tag_used(HEAP_LUA), pool = psheap_free_bytes();
    unsigned at = fake_core1_current();
    sram = heap_reserve() + SCRIPT_STACK_SPARE + (21 + 12) * 1024;
    const char *why = script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &fast, &ANN, &h);
    if (SEVERAL) {
        CHECK(why && !strncmp(why, "no fast stack (-f): ", 20) && strstr(why, " KB of SRAM needed in one piece, 21 KB free beside the reserve"));
        CHECK(heap_tag_used(HEAP_LUA) == before && psheap_free_bytes() == pool);
        CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &slow_too, &ANN, &h));
        CHECK(fake_core1_current() != at);              // the place wasn't lost
        CHECK(script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &fast_in_sram, &ANN, &h));     // -s: nor from there
        end_all();
        fake_core1_stack = false;                       // core 1 is parked: its stack is taken for the start and given back,
        why = script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &fast, &ANN, &h);
        CHECK(why && strstr(why, " 21 KB free") && !fake_core1_stack);      // and isn't said to be free
        sram = 400 * 1024;
        for (unsigned i = 0; i < SCRIPT_RUNS; i++)      // every place can still be had
            CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", i % 2 ? &fast : &fast_in_sram, &ANN, &h));
    } else {
        CHECK(why && !strstr(why, "-f"));               // one at a time; and then no stack is slow
        end_all();
        CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &fast, &ANN, &h));
    }
    end_all();
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    sram = 400 * 1024;
    psheap_reset_for_test();
}

// Each has its own requests: that one waits is nothing to the others, and an answer goes to the one that asked.
TEST(each_has_its_own_requests) {
    if (!SEVERAL)
        return;
    for (size_t k = 0; k < NKINDS; k++) {
        begin();
        uint32_t handle;
        CHECK(!start_task(1000, "ann", &handle) && !start_task(1000, "ann", &handle));
        for (unsigned i = 0; i < 3; i++) {
            fake_core1_who(i);
            if (i < 2)
                ask(KINDS[k]);
        }
        script_host_poll(true);
        CHECK_EQ(KINDS[k] == LR_HTTP_REQUEST ? stub_http_open() : (int)stub_net_busy(), 2);
        fake_core1_who(2);
        for (int n = 0; n < 3; n++) {
            fake_core1_ask(LR_TIME, "", 0, 0, NULL, 0);
            script_host_poll(true);
            CHECK(answered());
        }
        fake_core1_who(1);
        CHECK(!answered());
        fake_core1_kill();              // the second is stopped: only its request is over
        script_host_poll(true);
        CHECK(answered() && script_ans.result < 0);
        fake_core1_who(0);
        CHECK(!answered() && !fake_core1_stopping());
        CHECK_EQ(KINDS[k] == LR_HTTP_REQUEST ? stub_http_open() : (int)stub_net_busy(), 1);
        fake_core1_who(2);
        CHECK(!fake_core1_stopping());
        end_all();
    }
}

// What core 0 keeps for a script is that script's: the file it reads on in and the hash it computes, asked in turns.
TEST(each_has_its_own_file_and_hash) {
    if (!SEVERAL)
        return;
    begin();
    uint32_t handle;
    CHECK(!start_task(1000, "ann", &handle));
    static uint8_t text[2][2 * SCRIPT_REQ_DATA];
    static const char *const names[] = {"/a", "/b"};
    for (unsigned i = 0; i < 2; i++) {
        for (size_t n = 0; n < sizeof(text[i]); n++)
            text[i][n] = (uint8_t)(n / 7 + 100 * i);
        CHECK_EQ(fs_mem_put(names[i], text[i], sizeof(text[i])), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, names[i], 0644), FS_OK);
    }
    script_file_mark_t mark[2];
    for (unsigned part = 0; part < 2; part++) {
        for (unsigned i = 0; i < 2; i++) {
            fake_core1_who(i);
            fake_core1_ask(LR_READ, names[i], part * SCRIPT_REQ_DATA, 0, NULL, 0);
            if (part)
                script_req.mark = mark[i];
        }
        script_host_poll(true);
        for (unsigned i = 0; i < 2; i++) {
            fake_core1_who(i);
            CHECK(answered() && script_ans.result == SCRIPT_REQ_DATA);
            CHECK(!memcmp(fake_core1_job()->data, text[i] + part * SCRIPT_REQ_DATA, SCRIPT_REQ_DATA));
            mark[i] = script_ans.mark;
        }
    }
    uint8_t whole[2][SCRIPT_HASH_MAX];
    for (int turns = 0; turns < 2; turns++) {   // one after the other, then in turns: the same digests
        for (unsigned n = 0; n < 6; n++) {
            unsigned i = turns ? n % 2 : n / 3, step = turns ? n / 2 : n % 3;
            fake_core1_who(i);
            fake_core1_ask(LR_HASH, "", step, SCRIPT_HASH_SHA256, names[i], step == SCRIPT_HASH_UPDATE ? 2 : 0);
            script_host_poll(true);
            CHECK(answered() && !script_ans.error[0]);
            if (step == SCRIPT_HASH_FINAL && turns)
                CHECK(!memcmp(whole[i], fake_core1_job()->data, 32));
            else if (step == SCRIPT_HASH_FINAL)
                memcpy(whole[i], fake_core1_job()->data, 32);
        }
    }
    CHECK(memcmp(whole[0], whole[1], 32));
    end_all();
}

// A script stopped from elsewhere while its question is open, and one whose session ends there: the question goes before
// its text does, and another script goes on.
TEST(a_question_goes_with_its_script) {
    for (int gone = 0; gone < 2; gone++) {
        begin();
        uint32_t handle = 0;
        if (SEVERAL)
            CHECK(!start_task(1000, "ann", &handle));
        fake_core1_who(0);
        fake_core1_ask(LR_INPUT, "", 0, 0, "name? ", 7);
        stub_shell_step();
        CHECK(stub_shell_question() && !strcmp(stub_asked, "name? "));
        if (gone)
            stub_shell_gone();
        else
            fake_core1_kill();
        CHECK(fake_core1_stopping());
        script_host_poll(true);
        CHECK(answered());
        fake_core1_end();
        for (int i = 0; i < 4; i++) {
            script_host_poll(true);
            stub_pass_us(1000000);
        }
        CHECK(!fake_core1_alive() && !stub_shell_question());
        if (SEVERAL) {
            CHECK_EQ(script_host_bg_state(handle), SCRIPT_BG_RUNNING);
            fake_core1_who(1);
            CHECK(!fake_core1_stopping());
        }
        end_all();
    }
}

// The session of several scripts ends: all of its own, and not the schedule's.
TEST(a_sessions_end_ends_all_of_its_own) {
    if (!SEVERAL)
        return;
    begin();
    char lua[] = "lua", e[] = "-e", x[] = "x", *argv[] = {lua, e, x};
    stub_line = 1;
    lua_command(&stub_sh, 3, argv);
    stub_line = 2;
    lua_command(&stub_sh, 1, argv);             // the prompt
    CHECK(stub_shell_question());
    uint32_t handle;
    CHECK(!start_task(1000, "ann", &handle));
    stub_shell_gone();
    script_host_poll(true);
    for (unsigned i = 0; i < 4; i++) {
        fake_core1_who(i);
        if (i < 3)
            fake_core1_end();
    }
    for (int i = 0; i < 4; i++)
        script_host_poll(true);
    for (unsigned i = 0; i < 4; i++) {
        fake_core1_who(i);
        CHECK(fake_core1_alive() == (i == 3));
    }
    CHECK_EQ(script_host_bg_state(handle), SCRIPT_BG_RUNNING);
    end_all();
}

// A shell's job serves its own script and leaves the others to the main loop's pass.
TEST(a_shells_job_serves_its_own) {
    if (!SEVERAL)
        return;
    begin();
    uint32_t handle;
    CHECK(!start_task(1000, "ann", &handle));
    for (unsigned i = 0; i < 2; i++) {
        fake_core1_who(i);
        fake_core1_ask(LR_TIME, "", 0, 0, NULL, 0);
    }
    stub_shell_step();
    fake_core1_who(0);
    CHECK(answered());
    fake_core1_who(1);
    CHECK(!answered());
    script_host_poll(true);
    CHECK(answered());
    end_all();
}

// A web answer it was still reading as well, though its shell's job doesn't come to its end (Ctrl-Z, a client that doesn't read).
TEST(one_that_is_over_keeps_no_connection) {
    begin();
    ask(LR_HTTP_REQUEST);
    stub_http_step = 2;                 // its headers are in, and nothing is asked
    script_host_poll(true);
    CHECK(answered() && stub_http_open() == 1);
    fake_core1_end();
    script_host_poll(true);
    CHECK(script_host_running() && !stub_http_open());
    collect();
}

// Ten messages a second to every shell, for all scripts together.
TEST(messages_to_all_have_one_limit) {
    begin();
    unsigned sent = 0;
    for (int i = 0; i < 12; i++) {
        if (i == 6) {
            fake_core1_end();
            collect();
            start();
        }
        fake_core1_ask(LR_WALL, "", 0, 0, "hello", 6);
        script_host_poll(true);
        CHECK(answered());
        sent += script_ans.result >= 0;
    }
    CHECK_EQ(sent, 10);
    collect();
}

// A user who is removed takes their scripts along and nobody else's; `ps` has each with its own user.
TEST(each_has_its_own_user) {
    if (!SEVERAL)
        return;
    begin();
    collect();
    stub_sh.login_uid = 1002;           // (stub_reset() takes it back)
    start();
    uint32_t handle;
    CHECK(!start_task(1000, "ann", &handle) && !start_task(1001, "bob", &handle) && !start_task(1000, "ann", &handle));
    static const char *const names[] = {NULL, "ann", "bob", "ann"};
    for (unsigned i = 1; i < 4; i++) {
        core1_row_t r = {0};
        fake_core1_who(i);
        CHECK(fake_core1_row(&r) && !strcmp(r.user, names[i]) && r.uid == (i == 2 ? 1001 : 1000) && r.cron);
    }
    CHECK(script_host_user_running(1000) && script_host_user_running(1001) && script_host_user_running(1002) &&
          !script_host_user_running(1003));
    CHECK(script_host_stop_user(1000));
    for (unsigned i = 0; i < 4; i++) {
        fake_core1_who(i);
        CHECK(fake_core1_stopping() == (i % 2 == 1));
    }
    const shell_t *sh;
    unsigned n = 0;
    while (script_host_cwd(n, &sh)) {
        CHECK(n ? !sh : sh == &stub_sh);
        n++;
    }
    CHECK_EQ(n, 4);
    end_all();
}

// `lua a &`, `lua b &`, `lua c`: one session's, each of a line of its own.
TEST(a_session_has_several) {
    if (!SEVERAL)
        return;
    begin();
    char lua[] = "lua", e[] = "-e", x[] = "x", *argv[] = {lua, e, x};
    for (unsigned n = 1; n < 4; n++) {
        stub_line = n;
        stub_failed = false;
        lua_command(&stub_sh, 3, argv);
        CHECK(!stub_failed && fake_core1_current() == n && !fake_core1_stopping());
    }
    script_host_poll(true);
    const void *line[4];
    for (unsigned i = 0; i < 4; i++) {
        core1_row_t r = {0};
        fake_core1_who(i);
        CHECK(fake_core1_row(&r));
        line[i] = r.line;               // `ps` and `jobs` know them apart
        for (unsigned k = 0; k < i; k++)
            CHECK(line[k] != line[i]);
    }
    end_all();
}

// `lua a | lua b`: the second is refused, and the first goes on.
TEST(a_script_does_not_read_another) {
    begin();
    unsigned starts_before = fake_core1_starts;
    char lua[] = "lua", e[] = "-e", x[] = "x", *argv[] = {lua, e, x};
    stub_failed = false;
    stub_piped_in = true;
    lua_command(&stub_sh, 3, argv);
    stub_piped_in = false;
    CHECK(stub_failed && fake_core1_starts == starts_before && script_host_running() && !fake_core1_stopping());
    collect();
}

// `sos.reboot`: what refuses `reboot` refuses it too, in the same words.
static jmp_buf rebooted;
static void reboots(void) { longjmp(rebooted, 1); }
TEST(a_reboot_that_might_find_no_image) {
    begin();
    collect();
    uint32_t handle;
    CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
    CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, &ROOTS, &handle));
    volatile bool did = false;
    stub_reboot = reboots;
    stub_no_restart = "the update isn't confirmed";
    if (setjmp(rebooted))
        did = true;
    else
        fake_core1_ask(LR_REBOOT, "", 0, 0, "why", 4), script_host_poll(true);
    CHECK(!did && answered() && !strcmp(script_ans.error, "the update isn't confirmed"));
    stub_no_restart = NULL;
    if (setjmp(rebooted))
        did = true;
    else
        fake_core1_ask(LR_REBOOT, "", 0, 0, "why", 4), script_host_poll(true);
    CHECK(did);
    fake_core1_forget_request();
    collect();
}

// Who may not reboot the board can't fill the log by asking: ten lines a second, and each gets its answer.
TEST(refused_reboots_have_the_scripts_limit) {
    begin();
    for (int second = 0; second < 2; second++) {
        const unsigned before = stub_logged;
        for (int i = 0; i < 100; i++) {
            fake_core1_ask(LR_REBOOT, "", 0, 0, "", 1);
            script_host_poll(true);
            CHECK(answered() && strstr(script_ans.error, "not allowed"));
        }
        CHECK_EQ(stub_logged - before, 10);
        stub_pass_us(1000000);
    }
    collect();
}

// An error of many lines: its first, ten more, and how many were left out. One of a few is whole, also after
// a script that logged all it may.
TEST(an_errors_lines_have_a_limit) {
    static const struct { const char *error; unsigned lines, logs; } S[] = {
        {"boom", 0, 0}, {"boom\nstack traceback:\n\tone\n\ttwo", 3, 12}, {NULL, 11, 0},
    };
    char many[201];
    for (int i = 0; i < 200; i += 2)
        memcpy(many + i, "x\n", 3);
    for (unsigned k = 0; k < 3; k++) {
        begin();
        collect();
        uint32_t handle;
        CHECK_EQ(fs_mem_put("/f.lua", "x", 1), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f.lua", 0777), FS_OK);
        CHECK(!script_host_start_bg(&lua_lang, "/f.lua", "cron 3", &(script_opts_t){0}, &ROOTS, &handle));
        for (unsigned i = 0; i < S[k].logs; i++) {
            fake_core1_ask(LR_LOG, "", SOS_LOG_INFO, 0, "hello", 6);
            script_host_poll(true);
        }
        const unsigned before = stub_logged;
        fake_core1_fail(S[k].error ? S[k].error : many);
        for (int i = 0; i < 20 && script_host_running(); i++)
            script_host_poll(true);
        CHECK(!script_host_running());
        CHECK_EQ(stub_logged - before, 1 + S[k].lines + (S[k].logs > 10));
    }
}

// --- several at once: the screen, open files, the prompt ---

// Script `who` opens `name`, or reads its file `arg` if `name` is NULL: the answer's result.
static int64_t file_call(unsigned who, const char *name, uint32_t arg) {
    fake_core1_who(who);
    script_call_t c = {.number = name ? SOS_CALL_OPEN : SOS_CALL_READ, .arg = {name ? SOS_O_RDONLY : arg, name ? 0 : 8}};
    fake_core1_ask(LR_FILES, "", 0, 0, name, name ? (uint32_t)strlen(name) : 0);
    script_req.call = c;
    script_host_poll(true);
    CHECK(answered() && !script_ans.error[0]);
    return script_ans.result;
}

// A script's end closes the files it left open, one a pass. Meanwhile another one ends too, and a third reads on in
// its own, which has the same number.
TEST(an_end_while_anothers_files_are_closed) {
    if (!SEVERAL)
        return;
    begin();
    uint32_t handle[4] = {0};
    static const char *const names[] = {"/zero", "/one", "/two", "/three"};
    for (unsigned i = 1; i < 4; i++)
        CHECK(!start_task(1000, "ann", &handle[i]));
    for (unsigned i = 1; i < 4; i++) {
        CHECK_EQ(fs_mem_put(names[i], names[i], strlen(names[i])), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, names[i], 0644), FS_OK);
        for (unsigned n = 0; n < 3; n++)
            CHECK_EQ(file_call(i, names[i], 0), SOS_FD_FIRST + n);
    }
    fake_core1_who(1);
    fake_core1_end();
    script_host_poll(true);
    script_host_poll(true);
    CHECK_EQ(script_host_bg_state(handle[1]), SCRIPT_BG_RUNNING);   // nobody hears of it before the last one is closed
    fake_core1_who(2);
    fake_core1_end();
    int64_t got = file_call(3, NULL, SOS_FD_FIRST);
    CHECK(got == 6 && !memcmp(fake_core1_job()->data, "/three", 6));
    CHECK_EQ(script_host_bg_state(handle[2]), SCRIPT_BG_RUNNING);
    for (int i = 0; i < 8; i++)
        script_host_poll(true);
    CHECK(script_host_bg_state(handle[1]) != SCRIPT_BG_RUNNING);
    CHECK(script_host_bg_state(handle[2]) != SCRIPT_BG_RUNNING);
    CHECK_EQ(script_host_bg_state(handle[3]), SCRIPT_BG_RUNNING);
    got = file_call(3, NULL, SOS_FD_FIRST + 1);
    CHECK(got == 6 && !memcmp(fake_core1_job()->data, "/three", 6));
    end_all();
}

static void screen_ask(uint32_t op, uint32_t ms) {
    fake_core1_ask(LR_SCREEN, "", op, ms, NULL, 0);
    script_req.len = op == SOS_CALL_SCREEN_KEY ? SOS_SCREEN_DATA : 0;
}

// The screen is one script's: its keys go to that one, another one is served beside it and has none, and its end leaves the screen.
TEST(a_screen_is_one_scripts) {
    if (!SEVERAL)
        return;
    begin();
    uint32_t handle;
    CHECK(!start_task(1000, "ann", &handle));
    fake_core1_who(0);
    screen_ask(SOS_CALL_SCREEN_OPEN, 0);
    stub_shell_step();
    stub_screen_size(24, 80);
    for (int i = 0; i < 3; i++)
        stub_shell_step();
    CHECK(answered() && !script_ans.error[0]);
    screen_ask(SOS_CALL_SCREEN_KEY, SOS_SCREEN_FOREVER);
    stub_shell_step();
    CHECK(!answered());

    fake_core1_who(1);
    screen_ask(SOS_CALL_SCREEN_KEY, SOS_SCREEN_FOREVER);
    script_host_poll(true);
    CHECK(answered() && !strcmp((const char *)script_ans.error, "the screen isn't open"));
    screen_ask(SOS_CALL_SCREEN_OPEN, 0);
    script_host_poll(true);
    CHECK(answered() && strstr((const char *)script_ans.error, "no screen"));
    fake_core1_ask(LR_TIME, "", 0, 0, NULL, 0);
    script_host_poll(true);
    CHECK(answered() && !script_ans.error[0]);
    fake_core1_end();
    for (int i = 0; i < 3; i++)
        script_host_poll(true);
    CHECK(script_host_bg_state(handle) != SCRIPT_BG_RUNNING);

    fake_core1_who(0);
    CHECK(!answered() && !fake_core1_stopping());
    stub_screen_key('k');
    stub_shell_step();
    CHECK(answered() && script_ans.result == 1);
    CHECK_EQ(fake_core1_job()->data[4], 'k');       // behind the size
    screen_ask(SOS_CALL_SCREEN_CLOSE, 0);
    stub_shell_step();
    CHECK(answered() && !script_ans.error[0]);
    end_all();
}

// Two prompts in one session, the first with a line that still runs (Ctrl-Z): Tab is for the one that asks, and stopping
// the first leaves the question of the second, which gets the next line.
TEST(two_prompts_in_one_session) {
    if (!SEVERAL)
        return;
    begin();
    collect();
    char lua[] = "lua", *argv[] = {lua}, one[] = "one()", two[] = "two()";
    unsigned who[2];
    for (unsigned i = 0; i < 2; i++) {
        stub_line = i + 1;
        lua_command(&stub_sh, 1, argv);
        who[i] = fake_core1_current();
        CHECK(stub_shell_question() && fake_core1_at_prompt());
        if (!i) {
            stub_shell_answer(one);
            stub_shell_step();
            CHECK(!strcmp((const char *)fake_core1_job()->repl_line, "one()") && !fake_core1_at_prompt());
        }
    }
    CHECK(who[0] != who[1]);
    fake_core1_who(who[0]);
    CHECK(!fake_core1_at_prompt());             // the question is the other one's
    const uint32_t seq = fake_core1_job()->repl_seq;
    fake_core1_who(who[1]);
    const uint32_t before = fake_core1_job()->repl_seq;
    stub_shell_tab();
    CHECK(fake_core1_job()->repl_seq == before + 1 && fake_core1_job()->repl_complete);
    fake_core1_line_done();
    fake_core1_who(who[0]);
    CHECK(fake_core1_job()->repl_seq == seq && !fake_core1_job()->repl_complete);

    fake_core1_kill();
    CHECK(fake_core1_stopping());
    fake_core1_end();
    for (int i = 0; i < 4; i++) {
        stub_shell_step();
        script_host_poll(true);
    }
    core1_row_t r;
    CHECK(!fake_core1_row(&r));                 // it is gone
    fake_core1_who(who[1]);
    CHECK(fake_core1_alive() && !fake_core1_stopping() && stub_shell_question() && fake_core1_at_prompt());
    stub_shell_answer(two);
    stub_shell_step();
    CHECK(!strcmp((const char *)fake_core1_job()->repl_line, "two()"));
    end_all();
}

TEST_MAIN(RUN(the_boot_script_is_roots_alone);          // first: the boot comes once
          RUN(refused_reboots_have_the_scripts_limit); RUN(an_errors_lines_have_a_limit);
          RUN(a_continuation_is_for_the_file_the_write_made); RUN(a_download_puts_in_place_the_file_it_made);
          RUN(a_failed_write_removes_the_file_it_made); RUN(a_write_goes_on_with_its_file);
          RUN(a_reboot_that_might_find_no_image); RUN(no_screen_without_a_terminal); RUN(a_scripts_row); RUN(the_name_in_a_scripts_row); RUN(a_killed_script); RUN(a_script_has_its_starters_rights); RUN(a_deleted_users_script_is_nobodys);
          RUN(a_request_left_by_roots_script_is_nobodys); RUN(roots_prompt_shows_it_and_ends_with_its_session); RUN(a_prompts_further_lines_are_shown_as_the_languages); RUN(the_log_has_what_roots_script_changes);
          RUN(a_start_without_a_shell_says_whose_it_is); RUN(what_runs_unattended_as_root_is_roots_alone); RUN(roots_requests); RUN(as_many_as_there_are_places); RUN(a_fast_stack_or_no_start); RUN(each_has_its_own_requests);
          RUN(each_has_its_own_file_and_hash); RUN(a_question_goes_with_its_script); RUN(a_sessions_end_ends_all_of_its_own);
          RUN(a_shells_job_serves_its_own); RUN(one_that_is_over_keeps_no_connection); RUN(messages_to_all_have_one_limit);
          RUN(each_has_its_own_user); RUN(a_session_has_several); RUN(a_script_does_not_read_another); RUN(an_end_while_anothers_files_are_closed); RUN(a_screen_is_one_scripts); RUN(two_prompts_in_one_session); RUN(one_taken_back_is_let_go_of); RUN(one_with_another_in_its_place_is_let_go_of);
          RUN(one_of_a_script_that_is_over_is_let_go_of); RUN(a_stop_answers_one);
          RUN(a_response_being_read_stays); RUN(the_next_one_waits_after_one_given_up);
          RUN(the_next_one_starts_at_once_after_an_answer_or_a_stop); RUN(the_next_script_starts_at_once);
          RUN(a_failed_scripts_output_is_whole_unless_it_was_stopped);
          RUN(a_time_sync_needs_the_scripts_session); RUN(a_questions_prompt_is_one_line);
          RUN(a_part_of_a_background_list_may_ask);)
