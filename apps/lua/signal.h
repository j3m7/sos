// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A stand-in: the C library for programs has no signal.h. lstate.h wants sig_atomic_t; lua.c wants signal(), to catch Ctrl-C. SOS has no
// signals, so nothing calls the handler, and Ctrl-C ends the program. Step 3 of issue #2204 replaces this.
#ifndef SOS_LUA_SIGNAL_H
#define SOS_LUA_SIGNAL_H

typedef int sig_atomic_t;

#define SIGINT 2
#define SIG_DFL ((void (*)(int))0)
#define signal(sig, handler) ((void)(sig), (void)(handler), SIG_DFL)

#endif
