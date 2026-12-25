// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// yasos/atoi.c is written in the TinyCC fork's own C, whose extra words say who owns what a pointer points
// to. In plain C they say nothing. Its headers come first: the words are names like any other there.

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>

#define view
#define maybe
#define out
#define inout
#define borrows(what)
#define unsafe(what) (what)
#define nullptr NULL

#include "yasos/atoi.c"
