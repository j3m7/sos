// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the interpreter (py_run.c) asks of the open files (py_files.c). A user of the library without that
// file gives its own (tests/py_no_sos.c).

#ifndef SOS_PYTHON_PY_FILES_H
#define SOS_PYTHON_PY_FILES_H

void py_files_begin(void);              // a new interpreter: nothing is open
void py_files_collected(void);          // the collector has run: files nobody can use any more
void py_files_end(void);                // the script is over: writes what files still hold; may raise
void py_files_line(void);               // a line of the prompt is over: the same, and closes lost files

void py_stack_mark(void);               // called by whoever has a file in hand (py_run.c)

#endif
