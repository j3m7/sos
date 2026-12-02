// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file forms of the filters (#715, docs/design/jobs.md §4.2): `head [<n>] <file>`,
// `grep [-v] [-i] [-n] <text> <file>` and `wc <file>` are `cat <file> | head [<n>]` and so on,
// with any stages typed after them kept. Done on the line's words, so the line then runs as any
// other pipeline. (`tail <file>` is a command of its own, files_tail(): it reads only the file's
// end.) Pure C over words_t, host tested.

#ifndef SOS_FILEFORM_H
#define SOS_FILEFORM_H

#include <stdbool.h>

#include "shell/words.h"

// If the line's command (its first *argc words) is head, grep or wc with a file after the
// filter's own words, rewrite `w` into `cat <file> | <filter words>` followed by the rest of the
// line, set *argc to 2 and return true. Otherwise (no file, another command, no room for the two
// words it adds) leave `w` alone and return false. A word of digits alone after `head` is its
// count, not a file.
bool fileform_rewrite(words_t *w, int *argc);

#endif
