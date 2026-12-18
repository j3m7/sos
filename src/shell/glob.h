// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_GLOB_H
#define SOS_GLOB_H

// Wildcard matching for the shell's patterns (docs/design/globbing.md §3.2): one path component
// against one name. Pure C, no heap, no recursion: it builds on the host for unit tests and the
// words fuzz target. The expander that reads directories with it is phase 2 (#970).
//
// - `*` matches any run of characters, including none; `?` matches one character. A character
//   is a UTF-8 code point; a byte that doesn't start or continue a valid sequence counts as one
//   character of its own.
// - Every other character matches itself only, case included: a name is its bytes on the card
//   (ext4), so a pattern matches exactly the names that opening it would find.
// - A name starting with `.` matches only a pattern starting with `.` (POSIX), so `*` never
//   matches `.profile`. `/` gets no special treatment: callers pass one component.

#include <stdbool.h>
#include <stdint.h>

// Does `name` match `pattern`?
bool glob_match(const char *pattern, const char *name);

// Does `s` hold a `*` or `?` (the test words_split()'s WORD_GLOB mark stands for)?
bool glob_has_wildcard(const char *s);

// The order of a pattern's matches (§3.3): by name, code point by code point (a byte that isn't
// valid UTF-8 after every code point). <0, 0 or >0, as strcmp(); 0 only for equal strings.
int glob_compare(const char *a, const char *b);

#endif
