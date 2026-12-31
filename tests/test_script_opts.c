// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `lua`'s options before a script (src/script/script_opts.c, #1137): -p and -m <size>, shared with cron's
// Lua tasks. The sizes with and without K or M, the range memlimit.h gives (16 KB to 8 MB), either
// order, an option given twice, and the words left for the script.

#include <stdio.h>
#include <string.h>

#include "core/memlimit.h"
#include "script/script_opts.h"
#include "test.h"

static bool says(const char *why, const char *want) {
    return why && strstr(why, want);
}

TEST(sizes_with_and_without_a_unit) {
    uint32_t n = 0;
    CHECK(!script_opts_size("512K", &n));
    CHECK_EQ(n, 512u * 1024u);
    CHECK(!script_opts_size("512k", &n));
    CHECK_EQ(n, 512u * 1024u);
    CHECK(!script_opts_size("2M", &n));
    CHECK_EQ(n, 2u * 1024u * 1024u);
    CHECK(!script_opts_size("8m", &n));
    CHECK_EQ(n, (uint32_t)MEMLIMIT_LUA_MAX);
    CHECK(!script_opts_size("16K", &n));
    CHECK_EQ(n, (uint32_t)MEMLIMIT_LUA_MIN);
    CHECK(!script_opts_size("200000", &n));                    // bytes
    CHECK_EQ(n, 200000u);
}

TEST(sizes_out_of_range_or_not_sizes) {
    uint32_t n = 77;
    CHECK(says(script_opts_size("15K", &n), "from 16K to 8M"));
    CHECK(says(script_opts_size("16383", &n), "from 16K to 8M"));
    CHECK(says(script_opts_size("9M", &n), "from 16K to 8M"));
    CHECK(says(script_opts_size("8193K", &n), "from 16K to 8M"));
    CHECK(says(script_opts_size("0", &n), "from 16K to 8M"));
    CHECK(says(script_opts_size("99999999999999999999M", &n), "from 16K to 8M"));   // no overflow
    CHECK(says(script_opts_size("", &n), "not a size"));
    CHECK(says(script_opts_size("K", &n), "not a size"));
    CHECK(says(script_opts_size("1G", &n), "not a size"));
    CHECK(says(script_opts_size("1KB", &n), "not a size"));
    CHECK(says(script_opts_size("-1M", &n), "not a size"));
    CHECK(says(script_opts_size("1.5M", &n), "not a size"));
    CHECK(says(script_opts_size(" 1M", &n), "not a size"));
    CHECK_EQ(n, 77u);                                       // untouched on a refusal
}

// `line` split at spaces into argv (a copy: the words are writable, as a shell's are), then the
// options taken from argv[1] on; returns NULL or why, with *at past the options.
static char line_copy[128];
static char *argv_of[16];
static const char *take(const char *line, int *at, script_opts_t *o) {
    snprintf(line_copy, sizeof(line_copy), "%s", line);
    int argc = 0;
    for (char *w = strtok(line_copy, " "); w && argc < 15; w = strtok(NULL, " "))
        argv_of[argc++] = w;
    argv_of[argc] = NULL;
    *at = 1;
    return script_opts_take(argc, argv_of, at, o);
}

TEST(the_options_in_either_order_then_the_scripts_words) {
    script_opts_t o;
    int at;
    CHECK(!take("lua -p -m 2M x.lua -m", &at, &o));
    CHECK(o.psram);
    CHECK_EQ(o.limit, 2u * 1024u * 1024u);
    CHECK_EQ(at, 4);                                        // x.lua and its own "-m" stay
    CHECK(!take("lua -m 512K -p -e print(1)", &at, &o));
    CHECK(o.psram);
    CHECK_EQ(o.limit, 512u * 1024u);
    CHECK_EQ(at, 4);
    // without -p
    CHECK(!take("lua -m 1M -b x.lua", &at, &o));
    CHECK(!o.psram);
    CHECK_EQ(o.limit, 1024u * 1024u);
    CHECK_EQ(at, 3);
    // -s: SRAM
    CHECK(!take("lua -s -m 32K x.lua", &at, &o));
    CHECK(o.sram && !o.psram);
    CHECK_EQ(o.limit, 32u * 1024u);
    CHECK_EQ(at, 4);
    // -f: a fast stack, with any of them
    CHECK(!take("lua -f -s -m 32K x.lua -f", &at, &o));
    CHECK(o.fast && o.sram && at == 5);
    CHECK(!take("lua -m 1M -f", &at, &o));
    CHECK(o.fast && !o.sram && at == 4);
    // none: the defaults
    CHECK(!take("lua x.lua", &at, &o));
    CHECK(!o.psram && !o.sram && !o.fast);
    CHECK_EQ(o.limit, 0u);
    CHECK_EQ(at, 1);
    // the prompt, with a limit
    CHECK(!take("lua -m 64K", &at, &o));
    CHECK_EQ(o.limit, 64u * 1024u);
    CHECK_EQ(at, 3);
}

TEST(an_option_twice_or_m_without_a_good_size) {
    script_opts_t o;
    int at;
    CHECK(says(take("lua -p -p x.lua", &at, &o), "-p given twice"));
    CHECK(says(take("lua -s -s x.lua", &at, &o), "-s given twice"));
    CHECK(says(take("lua -f -m 1M -f x.lua", &at, &o), "-f given twice"));
    CHECK(says(take("lua -p -s x.lua", &at, &o), "don't go together"));
    CHECK(says(take("lua -s -m 1M -p x.lua", &at, &o), "don't go together"));
    CHECK(says(take("lua -m 1M -m 2M x.lua", &at, &o), "-m given twice"));
    CHECK(says(take("lua -m", &at, &o), "-m needs a size"));
    // the file isn't a size
    CHECK(says(take("lua -p -m x.lua", &at, &o), "not a size"));
    CHECK(says(take("lua -m 16M x.lua", &at, &o), "from 16K to 8M"));
}

TEST(sizes_as_shown) {
    char t[24];
    CHECK(!strcmp(script_opts_size_text(128u * 1024u, t, sizeof(t)), "128 KB"));
    CHECK(!strcmp(script_opts_size_text(8u * 1024u * 1024u, t, sizeof(t)), "8 MB"));
    CHECK(!strcmp(script_opts_size_text(1536u * 1024u, t, sizeof(t)), "1536 KB"));
    CHECK(!strcmp(script_opts_size_text(200000u, t, sizeof(t)), "200000 bytes"));
}

TEST_MAIN(
    RUN(sizes_with_and_without_a_unit);
    RUN(sizes_out_of_range_or_not_sizes);
    RUN(the_options_in_either_order_then_the_scripts_words);
    RUN(an_option_twice_or_m_without_a_good_size);
    RUN(sizes_as_shown);
)
