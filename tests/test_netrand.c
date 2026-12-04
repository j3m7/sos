// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/netrand.c: lwIP's random numbers, a ChaCha20 keystream (wolfCrypt's,
// built for the host) under a key from core/random.h. Stand-ins: random_bytes() (a key the test
// chooses, or a failure), the SDK's interrupt switch (counted) and panic() (back to the test).

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>

#include "core/random.h"
#include "hardware/sync.h"
#include "lwipopts.h"
#include "net/netrand.h"
#include "pico/platform.h"
#include "pico/time.h"
#include "test.h"

// --- stand-ins -----------------------------------------------------------------------------------

static uint8_t key_byte;            // random_bytes() fills with this
static bool random_fails;
static size_t random_len;
static int random_calls;

bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    random_len = len;
    random_calls++;
    if (random_fails)
        return false;
    memset(out, key_byte, len);
    return true;
}

static int irq_off, irq_on;

uint32_t save_and_disable_interrupts(void) {
    irq_off++;
    return 0x5a;
}

void restore_interrupts(uint32_t status) {
    CHECK_EQ(status, 0x5au);
    irq_on++;
}

static uint64_t now_us;

uint64_t time_us_64(void) {
    return now_us;
}

static jmp_buf panic_jump;
static char panic_text[128];

void panic(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(panic_text, sizeof(panic_text), fmt, ap);
    va_end(ap);
    longjmp(panic_jump, 1);
}

// sos_net_rand(), or 0 with panic_text set if it panicked.
static unsigned int draw(void) {
    panic_text[0] = 0;
    if (setjmp(panic_jump))
        return 0;
    return sos_net_rand();
}

// sos_tcp_isn(), or 0 with panic_text set if it panicked.
static unsigned int isn(unsigned int lip, unsigned short lport, unsigned int rip,
                        unsigned short rport) {
    panic_text[0] = 0;
    if (setjmp(panic_jump))
        return 0;
    return sos_tcp_isn(lip, lport, rip, rport);
}

// --- tests (in this order: the key and counter are the module's own state) -----------------------

TEST(no_number_before_the_key) {
    CHECK_EQ(draw(), 0u);
    CHECK(strstr(panic_text, "before their key was drawn") != NULL);
    CHECK_EQ(isn(1, 2, 3, 4), 0u);
    CHECK(strstr(panic_text, "before their key was drawn") != NULL);
}

TEST(no_key_when_the_drbg_gives_nothing) {
    random_fails = true;
    CHECK(!net_rand_init());
    random_fails = false;
    CHECK_EQ(draw(), 0u);
    CHECK(strstr(panic_text, "before their key was drawn") != NULL);
}

// RFC 8439 A.1, test vector #1: all-zero key and nonce, block 0, whose keystream begins
// 76 b8 e0 ad a0 f1 3d 90. The first number is that block's first 4 bytes, little-endian; the
// second is block 0 under nonce 1 (the counter is the nonce), so it differs.
TEST(the_first_number_is_chacha20_block_zero) {
    key_byte = 0;
    random_calls = 0;
    CHECK(net_rand_init());
    CHECK_EQ(random_calls, 2);                  // two keys: the numbers' and the ISNs'
    CHECK_EQ(random_len, (size_t)32);           // 256 bits each
    CHECK_EQ(draw(), 0xade0b876u);
    CHECK_EQ(panic_text[0], 0);
    unsigned int second = draw();
    CHECK(second != 0xade0b876u);
}

// Each number takes the next counter value, with interrupts off while it does (lwIP asks in its
// interrupt context too), and they don't repeat.
TEST(each_number_takes_the_counter_with_interrupts_off) {
    key_byte = 0x42;
    CHECK(net_rand_init());
    int off = irq_off, on = irq_on;
    enum { N = 2000 };
    static unsigned int seen[N];
    for (int i = 0; i < N; i++)
        seen[i] = draw();
    CHECK_EQ(irq_off - off, N);
    CHECK_EQ(irq_on - on, N);
    int repeats = 0;
    for (int i = 0; i < N; i++)
        for (int j = i + 1; j < N; j++)
            repeats += seen[i] == seen[j];
    CHECK(repeats <= 1);                        // 2000 32-bit values: a repeat is ~0.05% likely
}

// lwIP takes its numbers through LWIP_RAND (config/lwipopts.h).
TEST(lwip_takes_its_numbers_from_here) {
    key_byte = 7;
    CHECK(net_rand_init());
    int off = irq_off;
    (void)LWIP_RAND();
    CHECK_EQ(irq_off - off, 1);                 // one sos_net_rand() call
}

// RFC 6528: ISN = M + F(addresses and ports, key). With both keys zero, the clock at 0 and every
// address and port 0, F's nonce is all zero too: RFC 8439 A.1's block again.
TEST(an_isn_is_rfc_8439s_block_at_time_zero) {
    key_byte = 0;
    CHECK(net_rand_init());
    now_us = 0;
    CHECK_EQ(isn(0, 0, 0, 0), 0xade0b876u);
    CHECK_EQ(panic_text[0], 0);
}

// The same connection's ISN rises with the 4 us clock, by exactly the ticks; F stays the same.
TEST(an_isn_rises_with_the_clock) {
    key_byte = 0x11;
    CHECK(net_rand_init());
    now_us = 5000000;
    unsigned int a = isn(0x0201a8c0, 0x1600, 0x3201a8c0, 0x409c);
    now_us += 1000000;                          // one second: 250000 ticks
    unsigned int b = isn(0x0201a8c0, 0x1600, 0x3201a8c0, 0x409c);
    CHECK_EQ(b - a, 250000u);
    now_us += 4;
    CHECK_EQ(isn(0x0201a8c0, 0x1600, 0x3201a8c0, 0x409c) - b, 1u);
}

// Another connection (any one of the four values different) gets an unrelated ISN, and taking
// one draws nothing from sos_net_rand()'s counter.
TEST(each_connection_has_its_own_isn) {
    key_byte = 0x22;
    CHECK(net_rand_init());
    now_us = 123456789;
    int off = irq_off;
    unsigned int base = isn(0x0201a8c0, 0x1600, 0x3201a8c0, 0x409c);
    unsigned int other[4] = {
        isn(0x0301a8c0, 0x1600, 0x3201a8c0, 0x409c), isn(0x0201a8c0, 0x1700, 0x3201a8c0, 0x409c),
        isn(0x0201a8c0, 0x1600, 0x3301a8c0, 0x409c), isn(0x0201a8c0, 0x1600, 0x3201a8c0, 0x419c),
    };
    for (int i = 0; i < 4; i++)
        CHECK(other[i] != base);
    CHECK_EQ(irq_off, off);                     // no counter: nothing to take with interrupts off
    // A new key (a new boot) gives the same connection another ISN.
    key_byte = 0x23;
    CHECK(net_rand_init());
    CHECK(isn(0x0201a8c0, 0x1600, 0x3201a8c0, 0x409c) != base);
}

TEST_MAIN(RUN(no_number_before_the_key); RUN(no_key_when_the_drbg_gives_nothing);
          RUN(the_first_number_is_chacha20_block_zero);
          RUN(each_number_takes_the_counter_with_interrupts_off);
          RUN(lwip_takes_its_numbers_from_here); RUN(an_isn_is_rfc_8439s_block_at_time_zero);
          RUN(an_isn_rises_with_the_clock); RUN(each_connection_has_its_own_isn);)
