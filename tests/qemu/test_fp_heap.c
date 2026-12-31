// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/lua/lua_fp_heap.c with the board's C library: float conversions whose allocations fail, each
// in its turn. Every such conversion must end in lua_fp_no_memory() with no block left, and the next
// one must be right.

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "lua/lua_fp.h"
#include "lua/lua_fp_pool.h"
#include "machine.h"

void agent(void) {}

static uint8_t heap[24 * 1024] __attribute__((aligned(8)));
static lua_fp_pool_t pool;
static int held, asked, fails_at;       // blocks; allocations since the last begin(); the one that fails, 0: none
static jmp_buf script;                  // Lua's error, as lua_core1.c would raise it
static int bad;

#define CHECK(c, ...) do { if (!(c)) { say("FAILED: " #c ": " __VA_ARGS__); say("\n"); bad++; } } while (0)

void *heap_alloc(heap_tag_t tag, size_t n) {
    if (tag != HEAP_LUA || ++asked == fails_at)
        return NULL;
    void *p = lua_fp_pool_alloc(&pool, n);
    held += p != NULL;
    return p;
}
void heap_release(heap_tag_t tag, void *p) {
    CHECK(tag == HEAP_LUA && p, "a release of nothing");
    memset(p, 0xa5, lua_fp_pool_usable(p));
    lua_fp_pool_free(&pool, p);
    held--;
}
void lua_fp_no_memory(void) { longjmp(script, 1); }

typedef struct { const char *fmt; double v; const char *text; } write_t;
static const write_t writes[] = {
    {"%.15g", 1.5, "1.5"},
    {"%.17g", 0.1, "0.10000000000000001"},
    {"%.17g", 1e300, "1.0000000000000001e+300"},
    {"%.17g", 2.2250738585072014e-308, "2.2250738585072014e-308"},
    {"%.60f", 1e-5, "0.000010000000000000000818030539140313095458623138256371021271"},
    {"%.99e", 1.7976931348623157e308, NULL},
    {"%.99f", 1.7976931348623157e308, NULL},
};
static const char *const reads[] = {"1.5", "3.141592653589793", "1e300", "4.9406564584124654e-324", "0x1.8p1",
    "179769313486231580793728971405303415079934132710037826936173778980444968292764750946649017977587207096330286416"
    "692887910946555547851940402630657488671505820681908902000708383676e60"};
#define WRITES (sizeof writes / sizeof *writes)
#define READS (sizeof reads / sizeof *reads)

static uint64_t fp_state[128];
static char text[512], first_text[WRITES][512];
static double first_value[READS];

// The conversion, whole. False: there was no memory for it.
static bool convert(size_t i, double *value) {
    if (setjmp(script))
        return false;
    if (i < WRITES)
        sos_lua_snprintf(text, sizeof text, writes[i].fmt, writes[i].v);
    else
        *value = sos_lua_fp_strtod(reads[i - WRITES], NULL);
    return true;
}

static void right(size_t i, double value) {
    if (i < WRITES)
        CHECK(!strcmp(text, first_text[i]), "%u: %.40s", (unsigned)i, text);
    else
        CHECK(!memcmp(&value, &first_value[i - WRITES], sizeof value), "%u", (unsigned)i);
}

int tests(void) {
    CHECK(lua_fp_size() <= sizeof fp_state, "%u bytes", (unsigned)lua_fp_size());
    lua_fp_pool_init(&pool, heap, sizeof heap);
    int most = 0, failures = 0;
    for (size_t i = 0; i < WRITES + READS; i++) {
        double value = 0;
        asked = fails_at = 0;
        lua_fp_begin(fp_state);
        CHECK(convert(i, &value), "%u", (unsigned)i);
        if (i < WRITES) {
            strcpy(first_text[i], text);
            CHECK(!writes[i].text || !strcmp(text, writes[i].text), "%s", text);
        } else {
            first_value[i - WRITES] = value;
        }
        int needs = asked;
        most = needs > most ? needs : most;
        CHECK(i == WRITES || (needs && held), "%u allocates nothing", (unsigned)i);     // reading 1.5 needs none
        lua_fp_end();
        CHECK(!held, "%d blocks left at the end", held);
        for (int n = 1; n <= needs; n++) {
            lua_fp_begin(fp_state);
            // As the first conversion of a script, then as a later one, with blocks kept from others.
            for (int later = 0; later < 2; later++) {
                if (later)
                    for (size_t k = 0; k < WRITES + READS; k += 3)
                        CHECK(convert(k, &value), "%u", (unsigned)k);
                asked = 0, fails_at = n;
                bool ok = convert(i, &value);
                CHECK(later || !ok, "%u: %d of %d didn't fail", (unsigned)i, n, needs);
                CHECK(ok || !held, "%u: %d blocks left after %d failed", (unsigned)i, held, n);
                failures += !ok;
                fails_at = 0;
                CHECK(convert(i, &value), "%u", (unsigned)i);
                right(i, value);
            }
            lua_fp_end();
            CHECK(!held, "%d blocks left at the end", held);
        }
    }
    // A width of its own can ask for more than a script may hold at once, however much the heap has.
    asked = fails_at = 0;
    lua_fp_begin(fp_state);
    if (!setjmp(script)) {
        sos_lua_snprintf(text, sizeof text, "%.9000f", 1e300);
        CHECK(false, "9,000 digits were converted");
    }
    CHECK(!held, "%d blocks left after too much", held);
    double value = 0;
    CHECK(convert(2, &value), "after too much");
    right(2, value);
    lua_fp_end();
    CHECK(pool.used == 0, "%u bytes left", (unsigned)pool.used);
    say("fp_heap: %d conversions without memory, up to %d allocations each, %u bytes at most, state %u bytes: %s\n", failures,
        most, (unsigned)pool.peak, (unsigned)lua_fp_size(), bad ? "FAILED" : "ok");
    return bad;
}
