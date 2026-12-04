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
#include "test.h"

// --- stand-ins -----------------------------------------------------------------------------------

static uint8_t key_byte;            // random_bytes() fills with this
static bool random_fails;
static size_t random_len;

bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    random_len = len;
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

// --- tests (in this order: the key and counter are the module's own state) -----------------------

TEST(no_number_before_the_key) {
    CHECK_EQ(draw(), 0u);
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
    CHECK(net_rand_init());
    CHECK_EQ(random_len, (size_t)32);           // a 256-bit key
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

TEST_MAIN(RUN(no_number_before_the_key); RUN(no_key_when_the_drbg_gives_nothing);
          RUN(the_first_number_is_chacha20_block_zero);
          RUN(each_number_takes_the_counter_with_interrupts_off);
          RUN(lwip_takes_its_numbers_from_here);)
