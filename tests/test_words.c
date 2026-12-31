// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/words.c: the shell's tokenizer and the join for flat-string handlers.

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

#include "shell/words.h"
#include "test.h"

// The words of `line` as "[word]" each, operators as "<|>", "<>>", "<>>>"; or "!" and the error.
static const char *split(const char *line) {
    static char buf[300], out[1024];
    snprintf(buf, sizeof(buf), "%s", line);
    words_t w;
    const char *why = words_split(buf, &w);
    if (why) {
        snprintf(out, sizeof(out), "!%s", why);
        return out;
    }
    size_t n = 0;
    out[0] = '\0';
    CHECK(w.n >= 0 && w.n <= SHELL_WORDS_MAX && w.v[w.n] == NULL);
    for (int i = 0; i < w.n; i++) {
        static const char *const ops[] = {NULL, "|", ">", ">>", "2>", "2>>", "2>&1"};
        const char *op = ops[word_kind(&w, i)];
        CHECK((op == NULL) == (w.v[i] != NULL));
        CHECK(!w.v[i] || (w.v[i] >= buf && w.v[i] + strlen(w.v[i]) < buf + strlen(line) + 1));
        n += (size_t)snprintf(out + n, sizeof(out) - n, op ? "<%s>" : "[%s]", op ? op : w.v[i]);
    }
    return out;
}

// sh's operators that this shell doesn't have refuse the line where sh would see one, and only there.
TEST(refuses_the_operators_it_doesnt_have) {
    static const struct { const char *line, *op; } bad[] = {
        {"rm old && cp new dest", "&&"}, {"a&&b", "&&"}, {"a &&", "&&"}, {"&& a", "&&"},
        {"a || b", "||"}, {"a||b", "||"}, {"a | b || c", "||"},
        {"rm a; rm b", ";"}, {"a;b", ";"}, {"a ;", ";"}, {";", ";"}, {"'a';b", ";"}, {"a \\;;", ";"},
        {"wc < f", "<"}, {"wc <f", "<"}, {"a<<b", "<"}, {"i <3 you", "<"},
        {"a 12>>f", "the only number"}, {"a 1>f", "the only number"}, {"a 3>&1", "the only number"},
        {"a 2>&2", "the only number"}, {"a 2>&-", "the only number"}, {"a 2>&12", "the only number"},
        {"a 2>&", "the only number"}, {"a 22>f", "the only number"},
        {"a >&2", ">&"}, {"a>&f", ">&"}, {"a >>&f", ">&"},
        {"rm a & cp b c", "& "}, {"rm a& cp b", "& "}, {"rm a &cp b", "& "}, {"a&", "& "}, {"a&b", "& "},
        {"a & ", "& "}, {"a &>f", "& "}, {"a |& b", "& "}, {"a >f&", "& "}, {"a\\ &", "& "},
        {"a '&'&", "& "}, {"say \"x\\\"\"; b", ";"}, {"say 'x\\'; b", ";"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const char *got = split(bad[i].line);
        if (got[0] != '!' || strncmp(got + 1, bad[i].op, strlen(bad[i].op)) || !strstr(got, "quote it")) {
            fprintf(stderr, "  %s\n    got: %s\n", bad[i].line, got);
            CHECK(false);
        }
    }
    static const struct { const char *line, *want; } good[] = {
        {"a &", "[a][&]"}, {"&", "[&]"}, {"a > f &", "[a]<>>[f][&]"},
        {"say 'a && b; c < d 2>&1 || e & f'", "[say][a && b; c < d 2>&1 || e & f]"},
        {"say \"a; \\\" & <\"", "[say][a; \" & <]"},
        {"say \\; \\& \\&\\& \\< \\|\\|", "[say][;][&][&&][<][||]"},
        {"echo a2 >f", "[echo][a2]<>>[f]"}, {"echo a2>f", "[echo][a2]<>>[f]"},
        {"echo 2 >f", "[echo][2]<>>[f]"}, {"echo '2'>f", "[echo][2]<>>[f]"},
        {"echo 2a>f", "[echo][2a]<>>[f]"}, {"echo \\2>f", "[echo][2]<>>[f]"},
        {"a 2>/dev/null", "[a]<2>>[/dev/null]"}, {"a 2>>f", "[a]<2>>>[f]"}, {"a 2>&1", "[a]<2>&1>"},
        {"2>f", "<2>>[f]"}, {"a|2>f", "[a]<|><2>>[f]"}, {"a 2>f>g", "[a]<2>>[f]<>>[g]"},
        {"a >f 2>&1", "[a]<>>[f]<2>&1>"}, {"a 2>&1|b", "[a]<2>&1><|>[b]"}, {"a 2>&1 &", "[a]<2>&1>[&]"},
        {"a 2>&1>f", "[a]<2>&1><>>[f]"}, {"a \"2>f\" '2>&1'", "[a][2>f][2>&1]"}, {"a 2\\>f", "[a][2>f]"},
        {"a 2 2>f", "[a][2]<2>>[f]"}, {"a b2>f", "[a][b2]<>>[f]"},
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        const char *got = split(good[i].line);
        if (strcmp(got, good[i].want)) {
            fprintf(stderr, "  %s\n    got: %s\n", good[i].line, got);
            CHECK(false);
        }
    }
    char line[] = "get a;b x&y";                // `sftp>`: no shell
    words_t w;
    CHECK(words_split_any(line, &w) == NULL && w.n == 3 && !strcmp(w.v[1], "a;b"));
}

// The words of `line`, put back into a line: `want`, which splits into the same words again.
TEST(puts_words_back_into_a_line) {
    static const struct { const char *line, *want; } cases[] = {
        {"rm 'report*'", "rm 'report*'"}, {"rm report\\*", "rm 'report*'"}, {"rm report* b?", "rm report* b?"},
        {"rm a*'*'", "rm 'a**'"}, {"ls ~ ~/x '~' '~/y' ~bob a~", "ls ~ ~/x '~' '~/y' ~bob a~"},
        {"ls ~/'a b' ~/*", "ls ~/'a b' ~/*"},
        {"ls 'my dir'/*.txt", "ls 'my dir/'*'.txt'"}, {"ls *' '?", "ls *' '?"}, {"ls ~/' '*", "ls ~/' '*"},
        {"say 'a;b' 'c&&d' '<' 'x|y' '>f' '&'", "say 'a;b' 'c&&d' '<' 'x|y' '>f' '&'"},
        {"say '' \"it's\" \\\\", "say '' 'it'\\''s' '\\'"}, {"say $x #y 2", "say $x '#y' 2"}, {"a   b", "a b"},
        {"grep -v '#' f", "grep -v '#' f"}, {"say '#1' a#b", "say '#1' a#b"}, {"say '(done)' a')'", "say '(done)' 'a)'"},
        {"say '#'* x", "say '#'* x"}, {"'test' if", "'test' if"}, {"\\! a", "'!' a"}, {"'if'", "'if'"}, {"tests", "tests"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char buf[300], line[300], first[1024];
        snprintf(buf, sizeof(buf), "%s", cases[i].line);
        words_t w;
        size_t n = 0;
        CHECK(words_split(buf, &w) == NULL);
        for (int k = 0; k < w.n; k++)
            CHECK(words_unsplit(line, sizeof(line), &n, w.v[k], w.kind[k]));
        CHECK_EQ(n, strlen(line));
        snprintf(first, sizeof(first), "%s", split(cases[i].line));
        if (strcmp(line, cases[i].want) || strcmp(first, split(line))) {
            fprintf(stderr, "  %s\n    got: %s\n", cases[i].line, line);
            CHECK(false);
        }
    }
    char small[8] = "";
    size_t n = 0;
    CHECK(words_unsplit(small, sizeof(small), &n, "a", WORD_PLAIN));
    CHECK(!words_unsplit(small, sizeof(small), &n, "b cde", WORD_PLAIN));    // 1 + 1 + 7 + the NUL
    CHECK(n == 1 && !strcmp(small, "a"));
    CHECK(words_unsplit(small, sizeof(small), &n, "b c", WORD_PLAIN) && !strcmp(small, "a 'b c'"));
    CHECK(!words_unsplit(small, sizeof(small), &n, "", WORD_PLAIN) && n == 7);
}

TEST(splits_every_rule) {
    static const struct {
        const char *line, *want;
    } cases[] = {
        // Spaces separate words; runs of them count once.
        {"", ""},
        {"   ", ""},
        {"ls", "[ls]"},
        {"echo a   b", "[echo][a][b]"},
        {"  cat  x  ", "[cat][x]"},
        // '...': everything literal up to the next '.
        {"echo 'a   b'", "[echo][a   b]"},
        {"echo 'x|y'", "[echo][x|y]"},
        {"echo 'a>b' '>>'", "[echo][a>b][>>]"},
        {"echo 'say \"hi\"' 'a\\b'", "[echo][say \"hi\"][a\\b]"},
        // "...": literal but \" and \; any other backslash is kept.
        {"echo \"a   b\"", "[echo][a   b]"},
        {"echo \"it's\"", "[echo][it's]"},
        {"echo \"a\\\"b\"", "[echo][a\"b]"},
        {"echo \"a\\\\b\"", "[echo][a\\b]"},
        {"echo \"a\\nb\"", "[echo][a\\nb]"},
        {"echo \"x|y > z\"", "[echo][x|y > z]"},
        // \x outside quotes: x literal.
        {"echo a\\ b", "[echo][a b]"},
        {"echo \\'x\\\"", "[echo]['x\"]"},
        {"echo a\\|b a\\>b \\\\", "[echo][a|b][a>b][\\]"},
        // Operators, with or without spaces.
        {"a|b", "[a]<|>[b]"},
        {"a | b", "[a]<|>[b]"},
        {"a>f", "[a]<>>[f]"},
        {"a>>f", "[a]<>>>[f]"},
        {"a >>> f", "[a]<>>><>>[f]"},
        {"a> >f", "[a]<>><>>[f]"},
        {"| grep x", "<|>[grep][x]"},
        {"> f", "<>>[f]"},
        {"a |", "[a]<|>"},
        {"a| |b", "[a]<|><|>[b]"},
        {"dmesg | grep -i 'no route' | head 3 >> /d.txt",
         "[dmesg]<|>[grep][-i][no route]<|>[head][3]<>>>[/d.txt]"},
        // Quotes open and close inside a word; "" and '' are empty words.
        {"a\"b c\"d", "[ab cd]"},
        {"'a'\"b\"c\\ d", "[abc d]"},
        {"echo \"\" ''", "[echo][][]"},
        {"\"\"", "[]"},
        {"x''|''y", "[x]<|>[y]"},
        // Nothing else is special.
        {"echo $HOME ~ * # `x` $(y)", "[echo][$HOME][~][*][#][`x`][$(y)]"},
        {"lua -e 'print(\"hi\")'", "[lua][-e][print(\"hi\")]"},
        {"wall \"don't\"", "[wall][don't]"},
        // Errors.
        {"wall don't", "!unmatched quote"},
        {"echo \"abc", "!unmatched quote"},
        {"echo 'abc\"", "!unmatched quote"},
        {"echo \"a\\\"", "!unmatched quote"},
        {"echo a\\", "!line ends in \\"},
        {"\\", "!line ends in \\"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *got = split(cases[i].line);
        if (strcmp(got, cases[i].want)) {
            fprintf(stderr, "  %s\n    got:      %s\n    expected: %s\n", cases[i].line, got,
                    cases[i].want);
            CHECK(false);
        }
    }
}

TEST(thirty_two_words_and_no_more) {
    char line[200] = "";
    for (int i = 0; i < SHELL_WORDS_MAX; i++)
        strcat(line, "w ");
    CHECK(split(line)[0] == '[');
    strcat(line, "x");
    CHECK(!strcmp(split(line), "!too many words"));
    line[0] = '\0';                                 // the 33rd an operator, no spaces
    for (int i = 0; i < SHELL_WORDS_MAX; i++)
        strcat(line, i ? "|w" : "w");               // 63 words
    CHECK(!strcmp(split(line), "!too many words"));
    line[0] = '\0';
    for (int i = 0; i < SHELL_WORDS_MAX / 2; i++)
        strcat(line, "w|");                         // exactly 32, the last a '|'
    CHECK(strcmp(split(line), "!too many words") != 0);
    strcat(line, "w");
    CHECK(!strcmp(split(line), "!too many words"));
}

// Each plain word's wildcard marks: WORD_GLOB for an unquoted, unescaped * or ?, which leaves the
// word's text as it is; WORD_GLOB_QUOTED for one inside quotes or after \. "G" is WORD_GLOB,
// "Q" WORD_GLOB_QUOTED, "-" neither, one letter per word; operators are "|" and ">".
static const char *marks(const char *line) {
    static char buf[300], out[64];
    snprintf(buf, sizeof(buf), "%s", line);
    words_t w;
    if (words_split(buf, &w))
        return "!";
    int n = 0;
    for (int i = 0; i < w.n; i++) {
        unsigned char k = w.kind[i];
        if (word_kind(&w, i) != WORD_PLAIN) {
            CHECK(!(k & ~WORD_KIND_MASK));          // operators carry no marks
            out[n++] = word_kind(&w, i) == WORD_PIPE ? '|' : '>';
            continue;
        }
        bool g = k & WORD_GLOB, q = k & WORD_GLOB_QUOTED;
        out[n++] = g && q ? 'B' : g ? 'G' : q ? 'Q' : '-';
    }
    out[n] = '\0';
    return out;
}

TEST(wildcards_are_marked) {
    static const struct {
        const char *line, *want, *words;
    } cases[] = {
        {"cat *.log", "-G", "[cat][*.log]"},
        {"ls b?t x", "-G-", "[ls][b?t][x]"},
        {"cat '*.log'", "-Q", "[cat][*.log]"},
        {"cat \"a?\"", "-Q", "[cat][a?]"},
        {"cat a\\*", "-Q", "[cat][a*]"},
        {"echo \"*\"*", "-B", "[echo][**]"},        // both: the expander refuses it (§3.4)
        {"cat a*'b c'", "-G", "[cat][a*b c]"},      // quotes elsewhere in the word don't matter
        {"cat \"a\\\\\"*", "-G", "[cat][a\\*]"},  // "a\\" then *: an unquoted *
        {"a*|grep b?", "G|-G", "[a*]<|>[grep][b?]"}, // marked everywhere; the expander decides
        {"x > *.txt", "->G", "[x]<>>[*.txt]"},
        {"echo plain", "--", "[echo][plain]"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *got = marks(cases[i].line);
        if (strcmp(got, cases[i].want))
            printf("  %s: %s, wanted %s\n", cases[i].line, got, cases[i].want);
        CHECK(!strcmp(got, cases[i].want));
        CHECK(!strcmp(split(cases[i].line), cases[i].words));
    }
}

// WORD_HOME: a bare ~ that is the whole word or has a bare / after it, and no other. The text keeps
// its ~, and Tab's view of a last word (words_at()) says the same.
TEST(the_home_is_marked) {
    static const struct {
        const char *line, *word;
        bool home;
    } cases[] = {
        {"~", "~", true},
        {"~/", "~/", true},
        {"~/a b", "~/a", true},
        {"~/'a b'", "~/a b", true},         // quotes after the / don't matter
        {"~/*.txt", "~/*.txt", true},
        {"~|wc", "~", true},
        {"~>f", "~", true},
        {"'~'", "~", false},
        {"\"~/x\"", "~/x", false},
        {"\\~/x", "~/x", false},
        {"~\"/x\"", "~/x", false},           // as in sh: the / is quoted
        {"~\\/x", "~/x", false},
        {"~''", "~", false},
        {"''~", "~", false},
        {"./~", "./~", false},
        {"a~", "a~", false},
        {"x/~", "x/~", false},
        {"~bob/x", "~bob/x", false},
        {"~~", "~~", false},
        {"~5", "~5", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char buf[64], text[64];
        snprintf(buf, sizeof(buf), "%s", cases[i].line);
        words_t w;
        CHECK(words_split(buf, &w) == NULL);
        if (!!(w.kind[0] & WORD_HOME) != cases[i].home)
            printf("  %s\n", cases[i].line);
        CHECK(!!(w.kind[0] & WORD_HOME) == cases[i].home);
        CHECK(word_kind(&w, 0) == WORD_PLAIN && !strcmp(w.v[0], cases[i].word));
        if (strpbrk(cases[i].line, "|>") || w.n != 1)
            continue;
        word_at_t at;
        words_at(cases[i].line, strlen(cases[i].line), text, &at);
        CHECK(at.home == cases[i].home && !strcmp(text, cases[i].word));
    }
    char buf[] = "cp ~/a ~ > ~/b", text[32];    // every word of the line
    words_t w;
    CHECK(words_split(buf, &w) == NULL && w.n == 5);
    CHECK(!(w.kind[0] & WORD_HOME) && (w.kind[1] & WORD_HOME) && (w.kind[2] & WORD_HOME));
    CHECK(w.kind[3] == WORD_REDIRECT && (w.kind[4] & WORD_HOME));
    word_at_t at;
    words_at("ls ~ ", 5, text, &at);            // after the space: a new, empty word
    CHECK(!at.home);
}

// words_split() gives the words its own storage, and room for SHELL_WORDS_MAX of them.
TEST(storage_and_capacity) {
    char line[] = "a b | c";
    words_t w;
    CHECK(words_split(line, &w) == NULL);
    CHECK(w.v == w.own_v && w.kind == w.own_kind && w.cap == SHELL_WORDS_MAX);
    CHECK(w.n == 4 && w.v[4] == NULL);
}

// The output is written over the input and is never longer.
TEST(splits_in_place) {
    char line[] = "x \"a b\"|y";
    words_t w;
    CHECK(words_split(line, &w) == NULL);
    CHECK_EQ(w.n, 4);
    CHECK(w.v[0] == line && w.v[1] == line + 2);
    CHECK(!strcmp(w.v[1], "a b") && !strcmp(w.v[3], "y"));
    CHECK(w.v[2] == NULL && w.kind[2] == WORD_PIPE && w.v[4] == NULL);
}

static const char *join(const char *line) {
    static char buf[300];
    snprintf(buf, sizeof(buf), "%s", line);
    words_t w;
    CHECK(words_split(buf, &w) == NULL);
    int n = 0;
    while (n < w.n && w.v[n])
        n++;
    const char *got = words_join(n, w.v);
    return got ? got : "(null)";
}

TEST(join_gives_the_arguments_single_spaced) {
    CHECK(!strcmp(join("echo"), "(null)"));             // no argument
    CHECK(!strcmp(join("echo \"\""), "(null)"));        // only an empty one
    CHECK(!strcmp(join("echo \"\" \"\""), " "));        // two: the space between them
    CHECK(!strcmp(join("echo a   b"), "a b"));
    CHECK(!strcmp(join("echo \"a   b\""), "a   b"));
    CHECK(!strcmp(join("echo 'x|y'  z"), "x|y z"));
    CHECK(!strcmp(join("wall \"don't\" panic"), "don't panic"));
    CHECK(!strcmp(join("lua -e 'print(\"hi\")'"), "-e print(\"hi\")"));
    CHECK(!strcmp(join("echo a b | grep a"), "a b"));   // the command's words only
    CHECK(words_join(0, NULL) == NULL);
    // In place, starting at argv[1]; argv[0] is left alone.
    char line[] = "say \"one\"  'two'  three";
    words_t w;
    CHECK(words_split(line, &w) == NULL);
    char *args = words_join(w.n, w.v);
    CHECK(args == w.v[1] && !strcmp(args, "one two three") && !strcmp(w.v[0], "say"));
}

// words_at() on `line` as "start [text] quote escape after": quote '-' for none, escape 1 or 0,
// after one of ^ (nothing) w (a word) | (a pipe) > (a redirect).
static const char *at(const char *line) {
    static char out[600];
    char text[300];
    memset(text, 'X', sizeof(text));
    word_at_t a;
    size_t len = strlen(line);
    words_at(line, len, text, &a);
    CHECK(a.start <= len && a.len <= len - a.start && text[a.len] == '\0');
    snprintf(out, sizeof(out), "%zu [%s] %c %d %c", a.start, text, a.quote ? a.quote : '-',
             a.escape, "^w|>"[a.after]);
    return out;
}

TEST(at_reports_the_word_at_the_cursor) {
    static const struct {
        const char *line, *want;
    } cases[] = {
        {"", "0 [] - 0 ^"},
        {"  ", "2 [] - 0 ^"},
        {"ca", "0 [ca] - 0 ^"},
        {"  ca", "2 [ca] - 0 ^"},
        {"cat ", "4 [] - 0 w"},
        {"cat my", "4 [my] - 0 w"},
        // Quotes and backslashes: de-quoted, the open quote said.
        {"cat 'my f", "4 [my f] ' 0 w"},
        {"cat \"my f", "4 [my f] \" 0 w"},
        {"cat my\\ f", "4 [my f] - 0 w"},
        {"cat my\\", "4 [my] - 1 w"},
        {"cat \\", "4 [] - 1 w"},
        {"cat a'b c'd", "4 [ab cd] - 0 w"},
        {"cat 'it'\\''s", "4 [it's] ' 0 w"},
        {"cat \"a\\\"b\\\\c", "4 [a\"b\\c] \" 0 w"},
        {"cat \"a\\", "4 [a\\] \" 0 w"},       // inside "...": literal for now
        {"cat 'a\\", "4 [a\\] ' 0 w"},
        {"cat ''", "4 [] - 0 w"},
        {"cat '", "4 [] ' 0 w"},
        // Operators: unquoted ones end the word and say what the next one is.
        {"ls | gr", "5 [gr] - 0 |"},
        {"ls|gr", "3 [gr] - 0 |"},
        {"ls |", "4 [] - 0 |"},
        {"ls | grep x", "10 [x] - 0 w"},
        {"echo hi > do", "10 [do] - 0 >"},
        {"echo hi >> do", "11 [do] - 0 >"},
        {"echo hi>do", "8 [do] - 0 >"},
        {"echo hi >", "9 [] - 0 >"},
        {"echo hi > f x", "12 [x] - 0 w"},
        // Quoted or escaped operators are text.
        {"echo \"a>b\" > do", "13 [do] - 0 >"},
        {"echo \"a>b\" do", "11 [do] - 0 w"},
        {"echo 'a|b' | gr", "13 [gr] - 0 |"},
        {"echo 'a|b' gr", "11 [gr] - 0 w"},
        {"echo 'a > b", "5 [a > b] ' 0 w"},
        {"echo a\\>b", "5 [a>b] - 0 w"},
        {"echo a\\|b", "5 [a|b] - 0 w"},
        {"echo \"x | y", "5 [x | y] \" 0 w"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *got = at(cases[i].line);
        if (strcmp(got, cases[i].want)) {
            fprintf(stderr, "  %s\n    got:      %s\n    expected: %s\n", cases[i].line, got,
                    cases[i].want);
            CHECK(false);
        }
    }
}

// Nothing at the cursor or behind it counts: a byte there that would end an escape is not looked at.
TEST(at_reads_no_byte_behind_the_cursor) {
    static const struct { const char *line; size_t len; const char *text; } cases[] = {
        {"\"a\\$?", 4, "a\\$"}, {"\"a\\$?", 5, "a$?"}, {"\"a\\\"", 3, "a\\"}, {"\"a\\\\", 3, "a\\"}, {"\"a\\$?", 3, "a\\"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char text[16];
        word_at_t a;
        words_at(cases[i].line, cases[i].len, text, &a);
        CHECK(!strcmp(text, cases[i].text));
        char *exact = malloc(cases[i].len);         // the sanitizer sees a read past it
        CHECK(exact);
        memcpy(exact, cases[i].line, cases[i].len);
        words_at(exact, cases[i].len, text, &a);
        CHECK(!strcmp(text, cases[i].text));
        free(exact);
    }
}

// The words before the cursor's word are whole: words_split() takes them, and the word, its
// quote closed, is what words_split() makes of it.
TEST(at_agrees_with_split) {
    static const char *const lines[] = {
        "cat 'my f", "cat \"a\\\"b", "x | y 'a b", "a\"b c\"d", "echo \"a>b\" > 'do", "w  ",
        "e a\\ b",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        char text[300], buf[300];
        word_at_t a;
        size_t len = strlen(lines[i]);
        words_at(lines[i], len, text, &a);
        memcpy(buf, lines[i], a.start);
        buf[a.start] = '\0';
        words_t w;
        CHECK(words_split(buf, &w) == NULL);
        char close[2] = {a.quote, '\0'};
        snprintf(buf, sizeof(buf), "%s%s", lines[i] + a.start, close);
        CHECK(words_split(buf, &w) == NULL);
        CHECK(w.n == (a.len || a.start < len ? 1 : 0));
        CHECK(!w.n || !strcmp(w.v[0], text));
    }
}

// The parts of `line`, joined as [part]op[part]...
static const char *parts(const char *line) {
    static char out[400];
    static const char *const ops[] = {"", ";", "&&", "||"};
    size_t at = 0, end, next, n = 0;
    words_op_t op;
    do {
        op = words_part(line, at, &end, &next);
        n += (size_t)snprintf(out + n, sizeof(out) - n, "[%.*s]%s", (int)(end - at), line + at, ops[op]);
        at = next;
    } while (op != WORDS_LAST);
    return out;
}

TEST(a_line_falls_into_its_parts) {
    static const char *const t[][2] = {
        {"a", "[a]"}, {"a;b", "[a];[b]"}, {"a && b||c ;", "[a ]&&[ b]||[c ];[]"}, {"a|b&&c", "[a|b]&&[c]"},
        {"a ';' b", "[a ';' b]"}, {"a \";&&\" b; c", "[a \";&&\" b];[ c]"}, {"a \\; b", "[a \\; b]"},
        {"a \"\\\";\";b", "[a \"\\\";\"];[b]"}, {"a &", "[a &]"}, {"a 'open; b", "[a 'open; b]"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(!strcmp(parts(t[i][0]), t[i][1]));
}

TEST(a_comment_starts_at_a_word) {
    static const struct { const char *line; size_t at; } t[] = {
        {"# all", 0}, {"a # b", 2}, {"a#b", 3}, {"a;#b", 2}, {"a '#' b", 7}, {"a \\# b", 6}, {"a ''# b", 7},
        {"a \"x\"#y #z", 8}, {"", 0},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK_EQ(words_comment(t[i].line), t[i].at);
}

TEST(what_a_list_may_be) {
    static const char *const good[] = {
        "", "a", "a;", "a && b", "a||b", "a; b &", "a | b && c > d", "a > b; c", "echo '(' \\) \"if\"", "echo if ! {",
        "a &", "&", "iffy; testing; !x", "a '&& ||' b", "a \"it\\\"s\"; b", "a 2 > b", "echo done; ls",
        "a 2>&1; b", "a 2>&1&& b", "a 2>f || b", "a 2>/dev/null | b 2>>f && c",
    };
    static const struct { const char *line, *why; } bad[] = {
        {";", "; needs"}, {"a ;; b", "; needs"}, {"; a", "; needs"}, {"a &&", "each side"}, {"&& a", "each side"},
        {"a || ; b", "; needs"}, {"a || && b", "each side"}, {"a |||b", "| needs"}, {"a | && b", "after it"},
        {"a >; b", "after it"}, {"a > && b", "after it"}, {"(a; b)", "( and )"}, {"echo x (y)", "( and )"},
        {"a & b", "only at the end"}, {"a&", "only at the end"},
        {"if a; then b", "if, for"}, {"a || { b; }", "if, for"}, {"! a", "if, for"}, {"a; [ -f x ]", "if, for"},
        {"a; test -f x", "if, for"}, {"a < b", "< isn't"}, {"a 3> b", "the only number"}, {"a 2>; b", "after it"}, {"a 2>&2", "the only number"}, {"a >&2", ">& isn't"},
        {"a 'b", "unmatched"}, {"a \"b\\\"", "unmatched"}, {"a; b '", "unmatched"}, {"a \\", "ends in"},
        {"a | &", "after it"},
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        const char *why = words_list_check(good[i]);
        if (why)
            fprintf(stderr, "  %s: %s\n", good[i], why);
        CHECK(!why);
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const char *why = words_list_check(bad[i].line);
        if (!why || !strstr(why, bad[i].why))
            fprintf(stderr, "  %s: %s\n", bad[i].line, why ? why : "(taken)");
        CHECK(why && strstr(why, bad[i].why));
    }
}

TEST(puts_the_status_in_a_line) {
    static const struct { const char *line, *with; } t[] = {
        {"echo $?", "echo 7"}, {"$?", "7"}, {"echo a$?b $?", "echo a7b 7"}, {"echo \"was $?.\"", "echo \"was 7.\""},
        {"echo '$?'", "echo '$?'"}, {"echo \\$?", "echo \\$?"}, {"echo \"\\$?\"", "echo \"\\$?\""},
        {"echo \\\\$?", "echo \\\\7"}, {"echo \"it's $?\"", "echo \"it's 7\""}, {"echo 'a \"'$?'\" b'", "echo 'a \"'7'\" b'"},
        {"echo $?>f", "echo '7'>f"}, {"echo 1$?>>f", "echo 1'7'>>f"}, {"echo $? > f", "echo 7 > f"}, {"echo \"$?>\"", "echo \"7>\""},
        {"echo $?>f $?", "echo '7'>f 7"}, {"echo $?2>f", "echo '7'2>f"}, {"a 2>&$?", "a 2>&'7'"}, {"a&&$?", "a&&'7'"}, {"echo $?$?>f", "echo '7''7'>f"}, {"echo $?2 >f", "echo 72 >f"}, {"echo $ ? $a $$ $", "echo $ ? $a $$ $"}, {"echo $$?", "echo $7"}, {"echo $??", "echo 7?"},
        {"", ""}, {"echo \\", "echo \\"}, {"echo '$?", "echo '$?"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char line[64];
        snprintf(line, sizeof(line), "%s", t[i].line);
        CHECK(words_put_status(line, SIZE_MAX, sizeof(line), 7));
        if (strcmp(line, t[i].with))
            fprintf(stderr, "  %s -> %s\n", t[i].line, line);
        CHECK(!strcmp(line, t[i].with));
        const size_t n = strlen(t[i].with) + 1;         // to the byte, and not one less
        snprintf(line, sizeof(line), "%s", t[i].line);
        const bool way = strstr(t[i].line, ">f $?");         // it needs more room on the way
        CHECK(words_put_status(line, SIZE_MAX, n > strlen(t[i].line) && !way ? n : sizeof(line), 7));
        if (n > strlen(t[i].line) + 1) {
            snprintf(line, sizeof(line), "%s", t[i].line);
            CHECK(!words_put_status(line, SIZE_MAX, n - 1, 7) && !strcmp(line, t[i].line));
        }
    }
    char line[16] = "a $? $?";
    CHECK(words_put_status(line, SIZE_MAX, sizeof(line), 127) && !strcmp(line, "a 127 127"));
    snprintf(line, sizeof(line), "a $? $?");
    CHECK(!words_put_status(line, SIZE_MAX, 9, 127) && !strcmp(line, "a $? $?"));
    // Longer on the way than at the end: refused if that has no room, and nothing is written behind it.
    static const char *const grows[] = {"$?>f $? $?", "$?>a $?>b $? $? $?", "$? $?>f $?", "$?>$?>$? $? $? $?"};
    for (unsigned i = 0; i < sizeof(grows) / sizeof(grows[0]); i++)
        for (size_t size = strlen(grows[i]) + 1; size < 40; size++) {
            char b[64];
            memset(b, '#', sizeof(b));
            memcpy(b, grows[i], strlen(grows[i]) + 1);
            const bool ok = words_put_status(b, SIZE_MAX, size, 1);
            CHECK(ok ? !strstr(b, "$?") : !strcmp(b, grows[i]));
            CHECK(size < strlen(grows[i]) + 3 || ok);
            for (size_t k = size; k < sizeof(b); k++)
                CHECK(b[k] == '#');
        }
    snprintf(line, sizeof(line), "$? $?;$?");           // the first bytes only
    CHECK(words_put_status(line, 5, sizeof(line), 127) && !strcmp(line, "127 127;$?"));
    words_t w;                                          // the characters, where they are quoted
    char esc[] = "echo \"\\$?\" '$?' \\$? \"\\$a\"";
    CHECK(!words_split(esc, &w) && w.n == 5 && !strcmp(w.v[1], "$?") && !strcmp(w.v[2], "$?") && !strcmp(w.v[3], "$?") &&
          !strcmp(w.v[4], "\\$a"));
}

TEST_MAIN(
    RUN(puts_the_status_in_a_line);
    RUN(refuses_the_operators_it_doesnt_have);
    RUN(puts_words_back_into_a_line);
    RUN(splits_every_rule);
    RUN(thirty_two_words_and_no_more);
    RUN(wildcards_are_marked);
    RUN(the_home_is_marked);
    RUN(storage_and_capacity);
    RUN(splits_in_place);
    RUN(join_gives_the_arguments_single_spaced);
    RUN(at_reports_the_word_at_the_cursor);
    RUN(at_reads_no_byte_behind_the_cursor);
    RUN(at_agrees_with_split);
    RUN(a_line_falls_into_its_parts);
    RUN(a_comment_starts_at_a_word);
    RUN(what_a_list_may_be);
)
