// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_OPTIONS_H
#define SOS_OPTIONS_H

// The options of a command's words, read as GNU's getopt() reads them: letters after a '-', joined or
// not (`-la`, `-l -a`), a value in the same word or the next (`-n5`, `-n 5`), options after the other
// words too (`ls dir -l`), and `--` ends them. A word that is only `-` is no option. An option the
// command doesn't know is an error, never a file name. Pure C, no heap.
//
//     options_t o;
//     options_begin(&o, argc, argv, "ln:");           // -l, and -n with a value
//     for (int c; (c = options_next(&o)) != OPTIONS_END;)
//         switch (c) { ... default: say o.why, then the usage; the command has failed }
//     // the other words: argv[o.at .. argc)
//
// `known` lists the letters, a ':' after one that takes a value. A '#' in front: a number is an option
// of its own (`head -5`), given as '#' with o.value at its first digit.

#include <stdbool.h>
#include <stddef.h>

#define OPTIONS_END 0
#define OPTIONS_BAD (-1)

typedef struct {
    const char *known;
    char **v;
    int n;                  // the option words end here, their values and `--` with them
    int at;                 // after OPTIONS_END: the first word that is no option
    const char *in;         // what is left of the word being read, or NULL
    const char *value;      // of the option just given; NULL for one without
    char why[64];           // after OPTIONS_BAD: "-x: unknown option"
} options_t;

// Puts the option words of argv in front of the others, each group in its order, and starts.
void options_begin(options_t *o, int argc, char **argv, const char *known);
int options_next(options_t *o);

// The value of '#' or of a count's option as a number from `least` to 999999. False: why says so.
bool options_count(options_t *o, unsigned long least, unsigned long *n);

// What head and tail show: the options of HEAD_OPTIONS (fileform.h).
typedef struct {
    unsigned long n;        // so many
    bool bytes;             // -c: bytes, else lines
    bool from;              // +n: from the n-th on (tail's alone)
} options_part_t;

// Reads one of them, just given by options_next(), into *part. `plus`: +n may be. False: why says so.
bool options_part(options_t *o, int c, bool plus, options_part_t *part);

// How many of buf's bytes `tail -n +n` leaves out: up to the end of *skip more lines (or *skip bytes), which goes
// down by them.
size_t options_part_skip(const char *buf, size_t len, bool bytes, unsigned long *skip);

// options_begin()'s order alone, with `kind` (words.h; may be NULL) moved along: where the other words
// begin.
int options_sort(int argc, char **argv, unsigned char *kind, const char *known);

// echo's, which are as bash has them: only words of n, e and E in front are options, any other word is
// text. Where the text begins, with whether a newline ends it; -1 for -e (\n in the text), which SOS
// doesn't have. -E is what it does anyway.
int options_echo(int argc, char **argv, bool *newline);

#endif
