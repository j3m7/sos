// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_WORDS_H
#define SOS_WORDS_H

// The shell's words: a typed line split into words, quotes and backslashes removed, before
// anything else reads it (docs/design/shell-quoting.md §2). Pure C, no heap: it works in the
// line's own buffer, so it builds on the host for unit tests and a fuzz target.
//
// Rules, a subset of POSIX sh word splitting:
// - Words are separated by one or more spaces.
// - '...': everything up to the next ' is literal, including ", \, |, > and spaces.
// - "...": literal, except that \" is ", \\ is \ and \$? is $?; any other backslash is kept as it is.
// - \x outside quotes: x is literal, whatever it is (a space, a quote, |, >, \).
// - |, >, >>, 2>, 2>> and 2>&1 outside quotes are operators, the last three where a word would start. They end the word before them and need no spaces
//   ("a|b" is a, |, b); ">>" is one operator, ">>>" is ">>" then ">".
// - Quotes may open and close inside a word: a"b c"d is the one word "ab cd"; "" and '' are a
//   word that is the empty string.
// - * and ? are copied as they are, but a plain word with an unquoted, unescaped one is marked
//   WORD_GLOB: a pattern, which the shell may expand into the names that match
//   (docs/design/globbing.md). One from inside quotes or after \ is marked WORD_GLOB_QUOTED.
// - A ~ that starts a word and is all of it, or has an unquoted / after it, is copied as it is and
//   the word is marked WORD_HOME. Quoted, escaped (\~, '~', ~"/x") or anywhere else (a~, x/~,
//   ~bob), it is an ordinary character.
// - What sh would take for an operator that isn't here is an error, not a word: ;, &&, ||, <, >&, a
//   number right before > (but 2, above), and a & that isn't the line's last byte with a space before it
//   (words_unsupported()). As words they would be arguments: `rm a && cp b c` would delete b and c.
// - Nothing else is special: no variables (but $?, words_put_status()), #, backquotes or $(...).
// - An unmatched quote, a line ending in an unescaped backslash, or a 33rd word is an error.

#include <stdbool.h>
#include <stddef.h>

#define SHELL_WORDS_MAX 32                      // words in a line, operators included

typedef enum {
    WORD_PLAIN, WORD_PIPE,
    WORD_REDIRECT, WORD_APPEND,                 // > and >>: a path follows
    WORD_ERR, WORD_ERR_APPEND,                  // 2> and 2>>: the same, for messages
    WORD_ERR_OUT,                               // 2>&1: nothing follows
} word_kind_t;

// Marks on a plain word's kind, above word_kind_t's values: test a kind with word_kind(), not
// with == WORD_PLAIN. Operators never carry them.
#define WORD_GLOB        0x10   // an unquoted, unescaped * or ?: a pattern
#define WORD_GLOB_QUOTED 0x20   // a * or ? inside quotes or after \: a literal one
#define WORD_HOME        0x40   // starts with a bare ~ or ~/: the home
#define WORD_KIND_MASK   0x0f

typedef struct {
    // The words; NULL after the last and for operators, so that every command and stage segment
    // (the plain words between two operators) is a NULL-terminated slice of v that can be
    // passed as argv without copying. v has room for cap words and the NULL after them.
    char **v;
    unsigned char *kind;                        // word_kind_t, with the marks above
    int n;                                      // words, operators included
    int cap;                                    // most words v and kind hold
    // words_split()'s storage, which v and kind point at until something gives them a bigger
    // array (glob expansion). So a words_t is never copied by value: the copy would point
    // into the original.
    char *own_v[SHELL_WORDS_MAX + 1];
    unsigned char own_kind[SHELL_WORDS_MAX];
} words_t;

// Word i's kind without its marks.
static inline word_kind_t word_kind(const words_t *w, int i) {
    return (word_kind_t)(w->kind[i] & WORD_KIND_MASK);
}

// Is the word after an operator of this kind a path?
static inline bool word_before_path(word_kind_t kind) {
    return kind >= WORD_REDIRECT && kind <= WORD_ERR_APPEND;
}

// Does `line` hold, outside quotes and not after a backslash, an operator of sh's that this shell
// doesn't have? Why it can't run (a static text), or NULL. The one place that knows them: an
// operator that gets built is taken out here and becomes a word_kind_t.
const char *words_unsupported(const char *line);

// --- a line of several parts: `a && b || c; d` (docs/design/shell-operators.md) ---------------------

typedef enum {
    WORDS_LAST,                 // no operator: the line's last part
    WORDS_SEMI,                 // ;
    WORDS_AND,                  // &&
    WORDS_OR,                   // ||
} words_op_t;

// The part of `line` that starts at `from`: the operator behind it, *end where the part ends and *next
// where the one after it starts. For a line that words_list_check() took.
words_op_t words_part(const char *line, size_t from, size_t *end, size_t *next);

// Has `line` more than one part, or a last `;`?
bool words_many(const char *line);

// Where the comment of `line` starts: a # that starts a word, outside quotes. Its length: it has none.
size_t words_comment(const char *line);

// Cuts the spaces off the end of `line`, but not one after a backslash.
void words_trim(char *line);

// The part of `line` that starts at *at, without its operator, the spaces around it and the line's comment,
// copied into `part` (`size` bytes, room for the line). *at moves to the next part, or to the line's end when only
// spaces follow. False: there was none. For a line that words_list_check() has passed.
bool words_next_part(const char *line, size_t *at, char *part, size_t size);

// Why nothing of `line` may run (a static text), or NULL: an operator without a command on each side, an
// open quote, what words_unsupported() refuses but ;, && and ||, and what would make parts of a line that
// sh reads as one thing: ( and ), and {, }, !, `if`, `for`, `test` and their like where a command starts.
const char *words_list_check(const char *line);

// Puts `status` in the place of every $? in the first `len` bytes of `line` (`size` bytes) that is outside '...' and not after a
// backslash; before the split, so that its ? is no pattern. Before a > and behind an & the number is
// quoted, or it would be taken for a stream's (`echo $?>f`). False: no room, for the line or on the way to it; `line` is as it was.
bool words_put_status(char *line, size_t len, size_t size, unsigned status);

// Split `line` in place. Returns NULL, or why not: words_unsupported()'s texts (`line` is as it
// was then), "unmatched quote", "line ends in \", "too many words". `line` is
// unusable after one of those (partly rewritten), and `w` after any.
// `w` gets its own storage: v and kind point into it, cap is SHELL_WORDS_MAX.
//
// The contract callers rely on: every plain word is NUL-terminated inside the input's bytes
// (the output is never longer than the input), and the words lie in that buffer in line order
// without overlapping: v[i] + strlen(v[i]) < v[j] for every plain i < j. So the words can be
// joined in place (words_join()) by moving bytes left only.
const char *words_split(char *line, words_t *w);

// The same without words_unsupported(), which stay ordinary characters: for a prompt that isn't
// the shell's (`sftp>`).
const char *words_split_any(char *line, words_t *w);

// The arguments of a command as one string, for handlers that take free text (`echo`, `wall`,
// `lua -e`): argv[1..argc) joined with single spaces, in place, into the buffer argv[1] starts
// at. The words must be words_split()'s, in line order, with no operator among them (a command
// or stage segment: argv[argc] is NULL). Quoted spaces stay, being inside a word: `echo "a   b"`
// gives "a   b", `echo a   b` gives "a b", `echo "" ""` gives " ". Returns NULL when there is no
// argument (argc < 2) or the joined text is empty (`echo ""`), else the text as it is. argv[2]
// and later are clobbered.
char *words_join(int argc, char **argv);

// The split's reverse: adds `word`, whose kind the split gave as `kind`, to the line in line[0..size),
// *len bytes of it used so far (0 at first), with a space before it unless it is the first. It is
// quoted wherever the shell would take something in it for special, so that the split gives the same
// words back; a wildcard or a ~ that was typed bare stays bare, and means the same again. (One word
// with a wildcard of each sort has both quoted.) False, with the line as it was, if there is no room.
// For a plain word only. Whoever keeps a line made from words uses this (shell_args_line()).
bool words_unsplit(char *line, size_t size, size_t *len, const char *word, unsigned char kind);

// What comes before the word at the cursor (words_at()).
typedef enum {
    WORD_AFTER_NOTHING,         // the line's first word: only spaces before it
    WORD_AFTER_WORD,            // a plain word and a space
    WORD_AFTER_PIPE,            // an unquoted |: the word is a stage name
    WORD_AFTER_REDIRECT,        // an unquoted > or >>: the word is a path
} word_after_t;

typedef struct {
    size_t start;               // where the word begins in the line (a quote that opens it too)
    size_t len;                 // bytes of its de-quoted text
    char quote;                 // the quote open at the cursor: '\0', '\'' or '"'
    bool escape;                // the cursor follows an unquoted, unescaped backslash
    bool home;                  // it starts with a bare ~ or ~/ (WORD_HOME)
    unsigned char after;        // word_after_t
} word_at_t;

// The word Tab completes: line[0..len) is the line up to the cursor, scanned with the rules
// above (it needn't be complete: a quote may be open, the last byte may be a backslash). The
// word starts after the last unquoted space or operator; it is empty, starting at `len`, when
// the cursor follows one. Its de-quoted text goes to `text` (len + 1 bytes are enough), NUL-
// terminated: what words_split() would make of it once its quote is closed. A backslash that
// ends the line outside quotes isn't in it (`escape` says so); inside "..." one is, as the
// literal it is unless a " or \ follows. The words before it are whole, so words_split() takes
// line[0..start) without an error but "too many words".
void words_at(const char *line, size_t len, char *text, word_at_t *at);

#endif
