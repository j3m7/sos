// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// core/fault_rule.[ch]: which hard faults end only the task on core 1, and their text.

#include "core/fault_rule.h"

#include <string.h>

#include "test.h"

#define CHECK_STR(actual, expected) CHECK(!strcmp(actual, expected))

#define THREAD_MSP 0xfffffff9u
#define THREAD_PSP 0xfffffffdu
#define HANDLER    0xfffffff1u
#define WRITE_FAULT (CFSR_MMARVALID | 2u)

TEST(only_a_boxed_tasks_own_code_is_contained) {
    CHECK(fault_containable(1, THREAD_MSP, WRITE_FAULT, true, false));
    CHECK(fault_containable(1, THREAD_PSP, CFSR_STKOF, true, false));
    CHECK(!fault_containable(0, THREAD_MSP, WRITE_FAULT, true, false));
    // A card job's, say: core 1's MPU is on, but with the table for SOS's own code.
    CHECK(!fault_containable(1, THREAD_MSP, WRITE_FAULT, false, false));
    CHECK(!fault_containable(1, THREAD_MSP, CFSR_IACCVIOL, false, false));
    CHECK(!fault_containable(1, HANDLER, WRITE_FAULT, true, false));
    CHECK(!fault_containable(1, THREAD_MSP, CFSR_IMPRECISERR, true, false));
    CHECK(!fault_containable(1, THREAD_MSP, CFSR_IMPRECISERR | WRITE_FAULT, true, false));
}

// A task that runs an unprivileged program: the program's faults, late ones too, and no other.
TEST(beside_a_program_only_its_own_faults_are_contained) {
    static const uint32_t own[] = {0xfffffffd, 0xffffffed,      // its stack, floating point or not
                                   0xffffffbc, 0xffffffb8};     // Non-secure, either stack
    for (unsigned i = 0; i < 4; i++) {
        CHECK(fault_containable(1, own[i], WRITE_FAULT, true, true));
        CHECK(fault_containable(1, own[i], CFSR_IMPRECISERR, true, true));
        CHECK(!fault_containable(1, own[i], WRITE_FAULT, false, true));     // not its table
        CHECK(!fault_containable(0, own[i], WRITE_FAULT, true, true));
    }
    CHECK(!fault_containable(1, THREAD_MSP, WRITE_FAULT, true, true));      // the runner's
    CHECK(!fault_containable(1, 0xfffffff5, WRITE_FAULT, true, true));      // a handler's
}

TEST(a_frame_is_read_only_where_it_was_pushed) {
    CHECK(fault_frame_ok(WRITE_FAULT, THREAD_MSP, 0x20001000, 0x20001000, 0x20001020));
    CHECK(!fault_frame_ok(WRITE_FAULT, THREAD_MSP, 0x20001004, 0x20001000, 0x20001020));    // its end is outside
    CHECK(!fault_frame_ok(WRITE_FAULT, THREAD_MSP, 0x20000fe0, 0x20001000, 0x20001100));
    CHECK(!fault_frame_ok(WRITE_FAULT, THREAD_MSP, 0x20001100, 0x20001000, 0x20001100));
    CHECK(!fault_frame_ok(WRITE_FAULT, THREAD_MSP, 0x20001002, 0x20001000, 0x20001100));
    CHECK(!fault_frame_ok(CFSR_STKOF, THREAD_MSP, 0x20001000, 0x20001000, 0x20001100));
    CHECK(!fault_frame_ok(CFSR_MSTKERR, THREAD_MSP, 0x20001000, 0x20001000, 0x20001100));
    CHECK(!fault_frame_ok(CFSR_STKERR, THREAD_MSP, 0x20001000, 0x20001000, 0x20001100));
    CHECK(!fault_frame_ok(WRITE_FAULT, THREAD_MSP, 0, 0, 0));
    CHECK(fault_frame_ok(WRITE_FAULT, 0xfffffffd, 0x20001000, 0x20001000, 0x20001020));
    // From the Non-secure state: the same address, and it isn't its frame.
    CHECK(!fault_frame_ok(WRITE_FAULT, 0xffffffbc, 0x20001000, 0x20001000, 0x20001020));
}

TEST(whose_fault_it_is) {
    CHECK(!fault_of_program(THREAD_MSP));
    CHECK(fault_of_program(0xfffffffd));
    CHECK(fault_of_program(0xffffffed));            // with floating point registers
    CHECK(fault_of_program(0xffffffb8));            // Non-secure, whichever stack
    CHECK(fault_of_program(0xffffffbc));
}

static const char *text(fault_info_t f, const char *panic) {
    static char out[128];
    fault_describe(&f, panic, out, sizeof(out));
    return out;
}

TEST(the_text) {
    CHECK_STR(text((fault_info_t){.pc = 0x1006a3c4, .cfsr = WRITE_FAULT, .addr = 0x2003f1a0}, NULL),
              "bad memory access at 0x1006a3c4 (write to 0x2003f1a0)");
    CHECK_STR(text((fault_info_t){.pc = 0x11100040, .cfsr = WRITE_FAULT, .addr = 0x20000000,
                                  .program = true}, NULL),
              "bad memory access at 0x11100040 (address 0x20000000)");
    CHECK_STR(text((fault_info_t){.pc = 0x1006a3c4, .cfsr = CFSR_BFARVALID | 1u << 9,
                                  .addr = 0x50}, NULL),
              "bad memory access at 0x1006a3c4 (address 0x00000050)");
    CHECK_STR(text((fault_info_t){.cfsr = CFSR_STKOF}, NULL), "stack overflow");
    CHECK_STR(text((fault_info_t){.pc = 0x10000100, .cfsr = CFSR_UNDEFINSTR}, NULL),
              "undefined instruction at 0x10000100");
    CHECK_STR(text((fault_info_t){.cfsr = CFSR_UNDEFINSTR, .trap = FAULT_TRAP_PANIC,
                                  .trap_at = 0x10000200}, "two\nlines"),
              "panic at 0x10000200: two lines");
    CHECK_STR(text((fault_info_t){.trap = FAULT_TRAP_PANIC, .trap_at = 0x10000200}, NULL),
              "panic at 0x10000200: (no message)");
    CHECK_STR(text((fault_info_t){.trap = FAULT_TRAP_STACK, .trap_at = 0x10000300}, NULL),
              "stack smashing detected at 0x10000300");
    char small[8];
    fault_describe(&(fault_info_t){.cfsr = CFSR_STKOF}, NULL, small, sizeof(small));
    CHECK_STR(small, "stack o");
}

// Of a fault that reset the board: what the memory protection refused, in its own words.
TEST(the_words_for_a_reset) {
    CHECK_STR(fault_what_reset(CFSR_IACCVIOL), "ran data as code");
    CHECK_STR(fault_what_reset(CFSR_DACCVIOL | CFSR_MMARVALID), "access to protected memory");
    CHECK_STR(fault_what_reset(CFSR_STKOF | CFSR_DACCVIOL), "stack overflow");
    CHECK_STR(fault_what_reset(CFSR_BFARVALID | 1u << 9), "bad memory access");
    CHECK_STR(fault_what_reset(CFSR_UNDEFINSTR), "undefined instruction");
}

// The redundancy coprocessor's: both cores stop, and one may have had no frame to read.
TEST(the_words_for_the_redundancy_coprocessor) {
    char out[128];
    fault_describe_rcp(0x00001234, 0x2000abcd, out, sizeof(out));
    CHECK_STR(out, "redundancy coprocessor fault (RCP/NMI), core 0 at 0x00001234, core 1 at 0x2000abcd");
    fault_describe_rcp(0x10001234, 0, out, sizeof(out));
    CHECK_STR(out, "redundancy coprocessor fault (RCP/NMI), core 0 at 0x10001234, core 1 at ?");
    fault_describe_rcp(0, 0x10001234, out, 40);
    CHECK_STR(out, "redundancy coprocessor fault (RCP/NMI),");
}

TEST_MAIN(
    RUN(only_a_boxed_tasks_own_code_is_contained);
    RUN(beside_a_program_only_its_own_faults_are_contained);
    RUN(a_frame_is_read_only_where_it_was_pushed);
    RUN(whose_fault_it_is);
    RUN(the_text);
    RUN(the_words_for_a_reset);
    RUN(the_words_for_the_redundancy_coprocessor);
)
