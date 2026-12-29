// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/script/script_host.c: when a script's request is let go of, and what one may ask when. The service is
// the real one, with tests/lua_service around it, as in fuzz/fuzz_lua_bridge.c.

#include <stdlib.h>
#include <string.h>

#include "core/core1.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "lua/lua_lang.h"
#include "lua_service/fake_core1.h"
#include "lua_service/service_stubs.h"
#include "script/script_bridge.h"
#include "script/script_host.h"
#include "script/script_http_ask.h"
#include "script/script_mail_ask.h"
#include "test.h"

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
    stub_mail_uid = stub_sh.login_uid;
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
}

static bool answered(void) { return script_ans.seq == script_req.seq; }

// --- the requests that take a while -------------------------------------------------------------------

static const uint8_t KINDS[] = {LR_MAIL_MOVE, LR_HTTP_REQUEST, LR_SCAN, LR_RESOLVE, LR_PING};
#define NKINDS (sizeof(KINDS) / sizeof(KINDS[0]))

// One of them, not answered at once.
static void ask(uint8_t kind) {
    static uint8_t data[SCRIPT_REQ_DATA];
    size_t len = 0;
    uint32_t offset = 1;
    if (kind == LR_MAIL_MOVE) {
        uint32_t uids[] = {3, 5};
        len = script_mail_pack(data, sizeof(data), uids, 2, "Archive", &offset);
    } else if (kind == LR_HTTP_REQUEST) {
        http_opts_t o = {.method = "GET", .url = "https://example.org/"};
        len = script_http_pack(data, sizeof(data), &o);
        stub_http_step = 0;             // connecting
    }
    stub_net_waits = true;
    fake_core1_ask(kind, kind == LR_MAIL_MOVE ? "home" : "example.org", offset, 7, data, (uint32_t)len);
}

static bool held(uint8_t kind) {
    return kind == LR_MAIL_MOVE ? stub_mail_moving() : kind == LR_HTTP_REQUEST ? stub_http_open() : stub_net_busy();
}

static unsigned starts(uint8_t kind) {
    return kind == LR_HTTP_REQUEST ? stub_http_starts : stub_net_starts;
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

// The stub ends the program if a move goes on with another request's messages.
TEST(a_move_with_another_move_in_its_place_starts_again) {
    begin();
    ask(LR_MAIL_MOVE);
    script_host_poll(true);
    CHECK(stub_mail_moving());
    uint8_t data[64];
    uint32_t uid = 9, count;
    size_t len = script_mail_pack(data, sizeof(data), &uid, 1, "Archive", &count);
    fake_core1_ask(LR_MAIL_MOVE, "home", count, 7, data, (uint32_t)len);
    for (int i = 0; i < 2; i++) {
        script_host_poll(true);
        CHECK(stub_mail_moving() && !answered());
    }
    script_host_poll(true);             // its own three passes
    CHECK(answered() && script_ans.result >= 0 && !stub_mail_moving());
    collect();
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
        core1_stop();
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
        core1_stop();                   // Ctrl-C at the prompt, which goes on
        script_host_poll(true);
        CHECK(answered() && !held(KINDS[k]));
        core1_stop_clear();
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

// --- the rest -----------------------------------------------------------------------------------------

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

TEST_MAIN(RUN(one_taken_back_is_let_go_of); RUN(one_with_another_in_its_place_is_let_go_of);
          RUN(a_move_with_another_move_in_its_place_starts_again);
          RUN(one_of_a_script_that_is_over_is_let_go_of); RUN(a_stop_answers_one);
          RUN(a_response_being_read_stays); RUN(the_next_one_waits_after_one_given_up);
          RUN(the_next_one_starts_at_once_after_an_answer_or_a_stop); RUN(the_next_script_starts_at_once);
          RUN(a_time_sync_needs_the_scripts_session); RUN(a_questions_prompt_is_one_line);)
