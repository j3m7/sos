// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The console password as `sudo` asks for it (docs/design/sudo.md §6): when an answer may be
// checked, how wrong ones are counted, and the check in slices. One check runs on the board at a
// time. Who may use `sudo` and what it then runs is not decided here.
//
// An answer is counted, in flash, before anything of its check is known: a reset, a Ctrl-C or a
// dropped connection leaves it counted. After a wrong one the whole board waits, as the console
// does after its own (failcount_delay_ms()), and after SUDOCHECK_TRIES in a row nothing is checked
// until a right password at the console (failflash_clear()).

#ifndef SOS_SUDOCHECK_H
#define SOS_SUDOCHECK_H

#include <stddef.h>
#include <stdint.h>

#define SUDOCHECK_TRIES 10u
#define SUDOCHECK_WHY_MAX 80

// Why `sudo` is off for everyone, a session that gave the password within the last minute too: none is
// set, or too many were wrong. NULL: it isn't.
const char *sudocheck_off(void);

// What a right answer is remembered with (sudo.c): it holds only while this number stays the same.
// Another password changes it, and so does `sudo` going off, though the console turns it on again.
uint64_t sudocheck_stamp(void);

// Why no answer would be checked now, in why, or NULL: before the question is asked.
const char *sudocheck_refused(char why[SUDOCHECK_WHY_MAX]);

// Start checking an answer. NULL when it runs: then step it. Otherwise why not, and the answer was
// not checked. It asks sudocheck_refused() again: other sessions may have answered since. The answer
// isn't kept: the caller wipes it when this returns.
const char *sudocheck_begin(const char *answer, char why[SUDOCHECK_WHY_MAX]);

// 0: more to do. 1: right, and the count is cleared. -1: wrong, or no check runs.
int sudocheck_step(void);

// Drop the check under way, if any: it stays counted, as a wrong one.
void sudocheck_abort(void);

#endif
