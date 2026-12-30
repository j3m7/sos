// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file forms of the filters (#715, #986, docs/design/jobs.md §4.2): `head [-n <n>] <file>...`,
// `grep [-v] [-i] [-n] <text> <file>...` and `wc [-lwc] <file>...` run as `cat-files <filter> <file>...
// | <filter words>`, with any stages typed after them kept. Done on the line's words, so the line
// then runs as any other pipeline. cat-files (files.c) is cat that tells the filter where each
// file starts and ends (pipe_filter_t's file()), so with several files grep prefixes each line
// with its file, head prints a header per file and wc a line per file and a total, as GNU's do.
// (`tail <file>...` is a command of its own, tail.c: it reads only each file's end.) Pure C over
// words_t, host tested.

#ifndef SOS_FILEFORM_H
#define SOS_FILEFORM_H

#include <stdbool.h>

#include "shell/words.h"

// The hidden command the rewrite runs (files.c).
#define FILEFORM_CAT "cat-files"

// The options of head and wc (options.h): here and in the filters (pipe.c).
#define HEAD_OPTIONS "#n:c:"
#define WC_OPTIONS   "lwc"

// If the line's command (its first *argc words) is head, grep or wc with files after the
// filter's own words, rewrite `w` into `cat-files <filter> <file>... | <filter words>` followed by
// the rest of the line, set *argc to 2 + the number of files and return true. Otherwise (no file,
// another command, no room for the three words it adds) leave `w` alone and return false. A
// first word of digits after `head` is its count when files follow it and no option came; `head 5` alone
// isn't a file form. Options of head and wc typed after their files are moved in front of them. The words keep their kinds (a pattern's WORD_GLOB mark stays on its word).
bool fileform_rewrite(words_t *w, int *argc);

// The files after a head, grep or wc command's own words (argv[0..argc-1], options moved in front), 0 for
// none or another command: the filter reached as a command with files was a line too long to rewrite.
int fileform_files(int argc, char **argv);

// grep's text word: the index in argv[0..argc-1] of the first word after its options (-v, -i,
// -n and their letters together); argc when there is none. The expander never expands it.
int fileform_grep_text(int argc, char **argv);

#endif
