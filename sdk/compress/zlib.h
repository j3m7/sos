// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// zlib.h as programs for SOS include it: zlib's own, unchanged, in zlib/, between the marks that say which functions are a library's
// (docs/design/shared-code.md §11). Z_HAVE_UNISTD_H and z_off_t: a length is off_t, 64 bits, in every program as in the library.
#ifndef SOS_ZLIB_H
#define SOS_ZLIB_H

#ifndef Z_HAVE_UNISTD_H
#define Z_HAVE_UNISTD_H
#endif
#ifndef z_off_t                         // with Z_SOLO zlib would take a long
#include <sys/types.h>
#define z_off_t off_t
#endif
#include "zlib/zconf.h"                 // and what it includes, outside the marks

#ifdef __SOS_SHARED__
#pragma GCC visibility push(default)
#endif
#include "zlib/zlib.h"
#ifdef __SOS_SHARED__
#pragma GCC visibility pop
#endif

#endif
